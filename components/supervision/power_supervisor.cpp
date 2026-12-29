// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file power_supervisor.cpp
 * @brief Power, thermal-hold and USB-PD supervision implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "supervision/power_supervisor.h"
#include "asic/asic_interface.h"
#include "core/fan_tune_policy.h"
#include "core/fault_injection.h"
#include "core/mining_mode_settings.h"
#include "core/restart_sequence.h"
#include "core/generated/board_config.h"
#include "mining/mining_coordinator.h"
#include "power_domain/power_domain_interface.h"
#include "voltage_regulator/hash_rail_resolver.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include <cmath>
#include <cstdio>
#include <cstring>

static const char *const TAG = "PowerSupervisor";

namespace
{

/// Codes the policy owns, and the hold each one reports.
struct HoldFault
{
    PMCore::HoldCause cause;
    PMCore::FaultCode code;
};
static constexpr HoldFault K_HOLD_FAULTS[] = {
    {PMCore::HoldCause::THERMAL, PMCore::FaultCode::THERMAL_SHUTDOWN},
    {PMCore::HoldCause::THERMAL_SENSORS, PMCore::FaultCode::THERMAL_SENSORS_ALL_INVALID},
    {PMCore::HoldCause::VR_OVER_TEMP, PMCore::FaultCode::VR_OVER_TEMP},
    {PMCore::HoldCause::VR_OVER_CURRENT, PMCore::FaultCode::VR_OVER_CURRENT},
    {PMCore::HoldCause::VR_OVER_VOLTAGE, PMCore::FaultCode::VR_OVER_VOLTAGE},
    {PMCore::HoldCause::VR_POWER_GOOD, PMCore::FaultCode::VR_POWER_GOOD_LOST},
    {PMCore::HoldCause::VR_POWER_GOOD, PMCore::FaultCode::VR_UNDER_VOLTAGE},
    {PMCore::HoldCause::VR_COMM, PMCore::FaultCode::VR_COMM_LOST},
    {PMCore::HoldCause::INPUT_POWER, PMCore::FaultCode::VR_INPUT_POWER_LOST},
    {PMCore::HoldCause::INPUT_POWER, PMCore::FaultCode::VR_INPUT_OVER_VOLTAGE},
    {PMCore::HoldCause::INPUT_POWER, PMCore::FaultCode::PD_NEGOTIATION_FAILED},
    {PMCore::HoldCause::PD_CONTRACT, PMCore::FaultCode::PD_CONTRACT_CHANGED},
};

} // namespace

namespace PMSupervision
{

PowerSupervisor &PowerSupervisor::instance()
{
    static PowerSupervisor supervisor;
    return supervisor;
}

// ===== trampolines =====

void PowerSupervisor::thermalStateTrampoline(PMThermal::ThermalState state, float temperature,
                                             void * /*user_data*/)
{
    instance().thermalTick(state, temperature);
}

void PowerSupervisor::thermalShutdownTrampoline(float temperature, void * /*user_data*/)
{
    instance().onThermalShutdown(temperature);
}

// ===== boot wiring =====

/// Copy @p count entries of @p from into @p to (capacity @p capacity); returns the count kept.
template <typename T>
static size_t copyBound(T *const *from, size_t count, T **to, size_t capacity, const char *what)
{
    size_t kept = 0U;
    for (size_t i = 0U; (from != nullptr) && (i < count); i++)
    {
        if (kept >= capacity)
        {
            ESP_LOGE(TAG, "bind: more %s than the %zu slots; the rest are not supervised", what,
                     capacity);
            break;
        }
        to[kept] = from[i];
        kept++;
    }
    return kept;
}

void PowerSupervisor::bind(const Deps &deps)
{
    coordinator_ = deps.coordinator;
    thermal_controller_ = deps.thermal;
    hash_vr_count_ = copyBound(deps.hash_vrs, deps.hash_vr_count, hash_vrs_, K_MAX_VRS,
                               "hash regulators");
    aux_vr_count_ =
        copyBound(deps.aux_vrs, deps.aux_vr_count, aux_vrs_, K_MAX_VRS, "auxiliary regulators");
    power_domain_count_ = copyBound(deps.power_domains, deps.power_domain_count, power_domains_,
                                    K_MAX_POWER_DOMAINS, "power domains");
    governor_asic_ = ((deps.asics != nullptr) && (deps.asic_count > 0U)) ? deps.asics[0] : nullptr;
    fault_hold_supported_ = deps.fault_hold_supported;
    for (auto &entry : vr_pgood_self_monitored_)
    {
        entry = nullptr;
    }
    (void)copyBound(deps.self_monitored_vrs, deps.self_monitored_vr_count,
                    vr_pgood_self_monitored_, K_MAX_SELF_MONITORED_VRS, "self-monitored regulators");
}

#if defined(PM_HOST_TEST)
void PowerSupervisor::resetForTest()
{
    bind(Deps{});
    thermal_shutdown_latched_ = false;
    governor_ = PMCore::FrequencyGovernor{};
    vr_current_warn_ = false;
    power_hold_ = PMCore::PowerHoldPolicy{};
    restart_mining_requested_.store(false);
    fans_all_stalled_since_s_ = 0U;
    fan_any_stalled_since_s_ = 0U;
    fans_all_stalled_ = false;
    for (auto &entry : vr_debounce_)
    {
        entry = {};
    }
    input_bad_samples_ = 0U;
    pd_failed_ = false;
    boot_loop_hold_ = false;
    pd_retries_ = 0U;
    pd_next_retry_s_ = 0U;
    pd_drift_next_retry_s_ = 0U;
    pd_contract_trip_s_ = 0U;
    debug_pd_reset_done_ = false;
    pd_detail_[0] = '\0';
    vr_input_warn_ = false;
    thermal_last_cycles_ = 0U;
    thermal_stalled_checks_ = 0U;
    thermal_baseline_taken_ = false;
}
#endif

void PowerSupervisor::checkThermalMonLiveness()
{
    if ((coordinator_ == nullptr) || (thermal_controller_ == nullptr) ||
        !thermal_controller_->isRunning())
    {
        return;
    }
    checkThermalMonProgress(thermal_controller_->getMonitorCycles());
}

void PowerSupervisor::checkThermalMonProgress(uint32_t monitor_cycles)
{
    if (coordinator_ == nullptr)
    {
        return;
    }
    auto &faults = PMCore::FaultRegistry::instance();
    if (!thermal_baseline_taken_ || (monitor_cycles != thermal_last_cycles_))
    {
        if (thermal_stalled_checks_ > 0U)
        {
            ESP_LOGW(TAG, "thermal_mon running again");
            // updatePowerHold() on thermal_mon releases the hold
            // itself within a second, unless a real hold still applies.
            faults.set(PMCore::FaultCode::THERMAL_CONTROL_UNAVAILABLE, false);
        }
        thermal_last_cycles_ = monitor_cycles;
        thermal_stalled_checks_ = 0U;
        thermal_baseline_taken_ = true;
        return;
    }

    thermal_stalled_checks_++;
    ESP_LOGE(TAG, "thermal_mon made no progress for %lu stats cycle(s)",
             static_cast<unsigned long>(thermal_stalled_checks_));
    if (thermal_stalled_checks_ == 1U)
    {
        (void)faults.raise(PMCore::FaultCode::THERMAL_CONTROL_UNAVAILABLE, "thermal_mon stalled");
        coordinator_->requestFaultHold();
    }
    else
    {
        ESP_LOGE(TAG, "Restarting: temperature control dead for over 60 s");
        PMCore::runCoordinatedQuiesce("thermal_mon stalled", 0U);
        esp_restart();
    }
}

bool PowerSupervisor::vrMonitorsOwnPowerGood(
    const PMVoltageRegulator::IVoltageRegulator *vr) const
{
    for (const auto *entry : vr_pgood_self_monitored_)
    {
        if ((entry != nullptr) && (entry == vr))
        {
            return true;
        }
    }
    return false;
}

void PowerSupervisor::holdForBootPdFailure(const char *detail)
{
    pd_failed_ = true;
    pd_retries_ = 0U;
    pd_next_retry_s_ = uptimeS() + K_PD_RETRY_INTERVAL_S;
    (void)std::snprintf(pd_detail_, sizeof(pd_detail_), "%s", (detail != nullptr) ? detail : "");
}

void PowerSupervisor::setBootLoopHold(bool hold)
{
    boot_loop_hold_ = hold;
}

void PowerSupervisor::requestRestartMining()
{
    restart_mining_requested_.store(true);
}

// ===== helpers =====

uint32_t PowerSupervisor::uptimeS()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000000);
}

/// First uptime second @p condition held, kept in @p since; 0 while it does not.
uint32_t PowerSupervisor::sinceS(bool condition, uint32_t now_s, uint32_t since)
{
    if (!condition)
    {
        return 0U;
    }
    return (since == 0U) ? now_s : since;
}

PMVoltageRegulator::IVoltageRegulator *PowerSupervisor::findPrimaryVoltageControlVr() const
{
    return PMVoltageRegulator::findPrimaryVoltageControlVr(hash_vrs_, hash_vr_count_);
}

/**
 * @brief Input power the USB-PD contract actually covers, in watts
 *
 * Prefers the negotiated contract over the requested one: a source that granted
 * less than we asked for is exactly the case this guard exists for. Returns 0
 * when there is no PD sink, which disables the power half of the governor.
 */
float PowerSupervisor::governorPdBudgetW() const
{
    for (size_t i = 0U; i < power_domain_count_; i++)
    {
        const PMPowerDomain::IPowerDomain *pd = power_domains_[i];
        if (pd == nullptr)
        {
            continue;
        }
        uint32_t mv = pd->getNegotiatedVoltageMv();
        uint32_t ma = pd->getNegotiatedCurrentMa();
        if (mv == 0U || ma == 0U)
        {
            mv = pd->getRequestedVoltageMv();
            ma = pd->getRequestedCurrentMa();
        }
        if (mv > 0U && ma > 0U)
        {
            return (static_cast<float>(mv) * static_cast<float>(ma)) / 1000000.0f;
        }
    }
    return 0.0f;
}

// ===== thermal faults =====

/**
 * @brief Thermal faults from the controller's per-cycle state
 *
 * The fail-safe path reports CRITICAL with a NaN temperature: that is "no
 * sensor is reporting", not "too hot", and is published as such.
 */
void PowerSupervisor::updateThermalFaults(PMThermal::ThermalState state, float temperature)
{
    auto &faults = PMCore::FaultRegistry::instance();
    const bool no_reading = std::isnan(temperature);
    const bool elevated = (state == PMThermal::ThermalState::WARNING) ||
                          (state == PMThermal::ThermalState::CRITICAL);
    char detail[PMCore::kFaultDetailMaxChars] = {};
    // Only format while there is something to report: this runs every second on
    // thermal_mon, and float formatting is the deepest call it would otherwise make.
    if (elevated && !no_reading)
    {
        std::snprintf(detail, sizeof(detail), "%.1f C", static_cast<double>(temperature));
    }

    faults.set(PMCore::FaultCode::THERMAL_WARNING, state == PMThermal::ThermalState::WARNING,
               detail);
    faults.set(PMCore::FaultCode::THERMAL_CRITICAL,
               (state == PMThermal::ThermalState::CRITICAL) && !no_reading, detail);
    // Raised here, but cleared only once the hold or stop it caused is over:
    // it is the halting fault that tells the UI why nothing is hashing. Not
    // raised while another hold has the rail off: no reading is expected then
    // (see the shutdown callback), and the other hold is the reason shown.
    const PMMining::MiningCoordinator *coordinator = coordinator_;
    const bool thermal_hold = power_hold_.holding(PMCore::HoldCause::THERMAL) ||
                              power_hold_.holding(PMCore::HoldCause::THERMAL_SENSORS);
    const bool expected_offline = (coordinator != nullptr) &&
                                  (coordinator->isHashPowerGated() || coordinator->isFaultHeld()) &&
                                  !thermal_hold;
    const bool sensors_invalid =
        (state == PMThermal::ThermalState::CRITICAL) && no_reading && !expected_offline;
    if (sensors_invalid || (!thermal_hold && !thermal_shutdown_latched_))
    {
        faults.set(PMCore::FaultCode::THERMAL_SENSORS_ALL_INVALID, sensors_invalid);
    }

    // Per-sensor health. The ASIC zone may have no reading whenever the
    // chips are not hashing: held, gated, in a maintenance re-init, or simply
    // without work (pool or network down, before the gate closes). A missing
    // reading is offline then, not failed; a reading still counts.
    if (thermal_controller_ == nullptr)
    {
        return;
    }
    PMThermal::ThermalController &controller = *thermal_controller_;
    controller.setAsicZoneExpectedOffline(
        (coordinator != nullptr) && (!coordinator->isHashing() || coordinator->isFaultHeld()));
    const char *failed_name = nullptr;
    for (size_t i = 0U; i < controller.getSensorCount(); i++)
    {
        const char *name = nullptr;
        PMCore::SensorHealthState health = PMCore::SensorHealthState::WARMUP;
        if (controller.getSensorHealth(i, &name, &health) &&
            (health == PMCore::SensorHealthState::FAILED) && (failed_name == nullptr))
        {
            failed_name = name;
        }
    }
    // While every sensor is out the all-invalid fault says it better.
    const bool report_failed = (failed_name != nullptr) && !no_reading;
    if (report_failed && !faults.isActive(PMCore::FaultCode::THERMAL_SENSOR_FAILED))
    {
        ESP_LOGW(TAG, "Temperature sensor %s failed", failed_name);
        (void)faults.raise(PMCore::FaultCode::THERMAL_SENSOR_FAILED, failed_name);
    }
    else if (!report_failed)
    {
        faults.set(PMCore::FaultCode::THERMAL_SENSOR_FAILED, false);
    }
    else
    {
        // Still failed and already reported.
    }
}

// ===== holds =====

/// Trip @p cause unless it already holds: publish @p code and hold hashing.
void PowerSupervisor::tripHold(PMCore::HoldCause cause, PMCore::FaultCode code,
                               const char *detail, uint32_t now_s)
{
    if (power_hold_.holding(cause))
    {
        return;
    }
    power_hold_.onTrip(cause, now_s);
    (void)PMCore::FaultRegistry::instance().raise(code, detail);
}

/**
 * @brief No USB-PD contract at boot: hold hashing, retry the request
 *
 * The board keeps running on the source's default 5 V (network, web, OTA,
 * display); only hashing waits. K_PD_RETRY_COUNT tries, K_PD_RETRY_INTERVAL_S
 * apart, on thermal_mon. A success ends the hold through the normal input-good
 * wait and re-arm. After the last try the hold stays until a reboot.
 */
void PowerSupervisor::updatePdContract(uint32_t now_s)
{
    acceptSupplyWithoutPd();
    if (!pd_failed_)
    {
        return;
    }
    tripHold(PMCore::HoldCause::INPUT_POWER, PMCore::FaultCode::PD_NEGOTIATION_FAILED, pd_detail_,
             now_s);
    if ((pd_retries_ >= K_PD_RETRY_COUNT) || (now_s < pd_next_retry_s_))
    {
        return;
    }
    pd_retries_++;
    pd_next_retry_s_ = now_s + K_PD_RETRY_INTERVAL_S;

    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (size_t i = 0U; i < power_domain_count_; i++)
    {
        PMPowerDomain::IPowerDomain *pd = power_domains_[i];
        if (pd != nullptr)
        {
            err = pd->renegotiate();
        }
    }
    if (err == ESP_OK)
    {
        ESP_LOGW(TAG, "USB-PD contract obtained on retry %u; hashing resumes once the input settles",
                 static_cast<unsigned int>(pd_retries_));
        pd_failed_ = false;
        return;
    }
    (void)std::snprintf(pd_detail_, sizeof(pd_detail_), "%s, retry %u/%u", esp_err_to_name(err),
                        static_cast<unsigned int>(pd_retries_),
                        static_cast<unsigned int>(K_PD_RETRY_COUNT));
    ESP_LOGE(TAG, "USB-PD retry %u/%u failed: %s%s", static_cast<unsigned int>(pd_retries_),
             static_cast<unsigned int>(K_PD_RETRY_COUNT), esp_err_to_name(err),
             (pd_retries_ >= K_PD_RETRY_COUNT) ? "; hashing stays off until reboot" : "");
}

/**
 * @brief Every sink saw a source without PD, and the input reads its requested voltage
 *
 * A PD source whose offer did not fit is not this: the HUSB238A then sits on its own
 * default contract, which can be the requested voltage at less current.
 */
bool PowerSupervisor::supplyWithoutPdInPlace(float *out_vin_v) const
{
    const PMVoltageRegulator::IVoltageRegulator *vr =
        PMVoltageRegulator::findPrimaryTelemetryVr(hash_vrs_, hash_vr_count_);
    const float vin_v = (vr != nullptr) ? vr->getInputVoltage() : -1.0f;
    *out_vin_v = vin_v;
    bool in_place = (vin_v >= 0.0f);
    bool sink_found = false;
    for (size_t i = 0U; i < power_domain_count_; i++)
    {
        const PMPowerDomain::IPowerDomain *pd = power_domains_[i];
        if (pd == nullptr)
        {
            continue;
        }
        sink_found = true;
        const float requested_v = static_cast<float>(pd->getRequestedVoltageMv()) / 1000.0f;
        if (!pd->sourceWithoutPd() || (requested_v <= 0.0f) ||
            (std::fabs(vin_v - requested_v) > (requested_v * K_SUPPLY_WITHOUT_PD_TOLERANCE)))
        {
            in_place = false;
        }
    }
    return in_place && sink_found;
}

void PowerSupervisor::acceptSupplyWithoutPd()
{
    float vin_v = -1.0f;
    if (pd_failed_ && supplyWithoutPdInPlace(&vin_v))
    {
        pd_failed_ = false;
        ESP_LOGI(TAG, "No USB-PD source; input %.2f V is the requested contract voltage: "
                      "running on it",
                 static_cast<double>(vin_v));
    }
}

/// Whether a USB-PD sink reports a live contract other than the one boot obtained.
bool PowerSupervisor::pdContractChanged() const
{
    bool any_changed = false;
    for (size_t i = 0U; i < power_domain_count_; i++)
    {
        const PMPowerDomain::IPowerDomain *pd = power_domains_[i];
        bool changed = false;
        if ((pd != nullptr) && (pd->checkContract(&changed) == ESP_OK) && changed)
        {
            any_changed = true;
        }
    }
    return any_changed;
}

/// Ask every sink that holds a contract for that same contract again.
void PowerSupervisor::reassertPdContract(const char *why)
{
    for (size_t i = 0U; i < power_domain_count_; i++)
    {
        PMPowerDomain::IPowerDomain *pd = power_domains_[i];
        if ((pd == nullptr) || (pd->getNegotiatedVoltageMv() == 0U))
        {
            continue;
        }
        // Re-requesting is the remedy for a sink that answers a source
        // renegotiation with its pin default; a sink that keeps its contract
        // has nothing to re-select.
        if (!pd->revertsToDefaultOnSourceRenegotiation())
        {
            continue;
        }
        ESP_LOGW(TAG, "%s; re-requesting the %lu mV contract", why,
                 static_cast<unsigned long>(pd->getNegotiatedVoltageMv()));
        const esp_err_t pd_err = pd->renegotiate();
        if (pd_err != ESP_OK)
        {
            ESP_LOGE(TAG, "USB-PD re-request failed: %s", esp_err_to_name(pd_err));
        }
    }
}

/// Seconds a regulator may legitimately drop off its bus after a supply step:
/// the longest getSupplyStepBusGraceMs() any regulator declares (SiC450: 30 s).
uint32_t PowerSupervisor::supplyStepBusGraceS() const
{
    uint32_t grace_ms = 0U;
    for (size_t i = 0U; i < hash_vr_count_; i++)
    {
        const PMVoltageRegulator::IVoltageRegulator *vr = hash_vrs_[i];
        if ((vr != nullptr) && (vr->getSupplyStepBusGraceMs() > grace_ms))
        {
            grace_ms = vr->getSupplyStepBusGraceMs();
        }
    }
    return grace_ms / 1000U;
}

/// Highest supply voltage that is still the negotiated contract.
float PowerSupervisor::inputOverVoltageLimitV() const
{
    // The tightest input-OV limit any regulator programmed from board config:
    // the regulator is the source of truth for its own VIN_OV fault limit.
    // The fallback covers a board whose regulators report none.
    float limit_v = K_INPUT_OV_FALLBACK_V;
    bool vr_limit_found = false;
    for (size_t i = 0U; i < hash_vr_count_; i++)
    {
        const PMVoltageRegulator::IVoltageRegulator *vr = hash_vrs_[i];
        if (vr == nullptr)
        {
            continue;
        }
        const float vr_limit_v = vr->getInputOverVoltageLimitV();
        if ((vr_limit_v > 0.0f) && (!vr_limit_found || (vr_limit_v < limit_v)))
        {
            limit_v = vr_limit_v;
            vr_limit_found = true;
        }
    }
    for (size_t i = 0U; i < power_domain_count_; i++)
    {
        const PMPowerDomain::IPowerDomain *pd = power_domains_[i];
        if ((pd == nullptr) || (pd->getNegotiatedVoltageMv() == 0U))
        {
            continue;
        }
        const float contract_v =
            (static_cast<float>(pd->getNegotiatedVoltageMv()) / 1000.0f) * K_INPUT_OV_CONTRACT_MARGIN;
        if (contract_v < limit_v)
        {
            limit_v = contract_v;
        }
    }
    return limit_v;
}

/**
 * @brief Fan stall faults; true once all fans have been stalled long enough to hold
 *
 * Only fans with a tach count: a PWM fan without one (pm_bitcube) is always
 * present and never stalled, so such a board raises nothing.
 */
bool PowerSupervisor::updateFanStall(uint32_t now_s)
{
    auto &faults = PMCore::FaultRegistry::instance();
    if (thermal_controller_ == nullptr)
    {
        return false;
    }
    const PMThermal::ThermalController &tc = *thermal_controller_;
    size_t tracked = 0U;
    size_t stalled = 0U;
    const char *stalled_name = nullptr;
    for (size_t i = 0U; i < tc.getFanCount(); i++)
    {
        const char *name = nullptr;
        PMThermal::FanStatus status = {};
        if ((tc.getFanStatus(i, &name, &status) != ESP_OK) || !status.present)
        {
            continue;
        }
        tracked++;
        if (status.stalled)
        {
            stalled++;
            stalled_name = name;
        }
    }

    const bool all = (tracked > 0U) && (stalled == tracked);
    fans_all_stalled_since_s_ = sinceS(all, now_s, fans_all_stalled_since_s_);
    fan_any_stalled_since_s_ = sinceS(stalled > 0U, now_s, fan_any_stalled_since_s_);

    const bool any_reported = (fan_any_stalled_since_s_ != 0U) &&
                              ((now_s - fan_any_stalled_since_s_) >= K_FAN_STALL_DEBOUNCE_S);
    fans_all_stalled_ = (fans_all_stalled_since_s_ != 0U) &&
                        ((now_s - fans_all_stalled_since_s_) >= K_FAN_STALL_DEBOUNCE_S);
    if (any_reported && !faults.isActive(PMCore::FaultCode::FAN_STALLED))
    {
        (void)faults.raise(PMCore::FaultCode::FAN_STALLED, stalled_name);
    }
    else if (!any_reported)
    {
        faults.set(PMCore::FaultCode::FAN_STALLED, false);
    }
    faults.set(PMCore::FaultCode::FAN_ALL_STALLED, fans_all_stalled_);

    return fans_all_stalled_ && ((now_s - fans_all_stalled_since_s_) >= K_FAN_STALL_HOLD_S);
}

/// "Restart mining": end every hold and its faults, or re-initialise the chips when nothing holds.
void PowerSupervisor::handleRestartMiningRequest(PMMining::MiningCoordinator *coordinator)
{
    if (restart_mining_requested_.exchange(false))
    {
        auto &faults = PMCore::FaultRegistry::instance();
        const bool was_holding = power_hold_.holding();
        ESP_LOGW(TAG, "Restart mining requested (%s)",
                 was_holding ? "ending the hold" : "ASIC re-init");
        power_hold_.restartMining();
        coordinator->restartAsicRecovery();
        // A boot-loop hold ends here too; the run of crash resets is already
        // behind us if the board has stayed up long enough to be asked.
        boot_loop_hold_ = false;
        (void)faults.clear(PMCore::FaultCode::SYSTEM_BOOT_LOOP);
        (void)faults.acknowledge(PMCore::FaultCode::SYSTEM_BOOT_LOOP);
        (void)faults.clear(PMCore::FaultCode::THERMAL_SHUTDOWN_LATCHED);
        (void)faults.acknowledge(PMCore::FaultCode::THERMAL_SHUTDOWN_LATCHED);
        for (const HoldFault &entry : K_HOLD_FAULTS)
        {
            (void)faults.clear(entry.code);
            (void)faults.acknowledge(entry.code);
        }
        if (!was_holding)
        {
            // Nothing held: restart means re-initialising the chips (ASIC faults).
            (void)coordinator->requestPowerGoodRecoveryReset();
        }
    }
}

/// Fault injection only (POST /api/debug/inject vr_current_limit_ma): nothing else sets it.
void PowerSupervisor::applyInjectedCurrentLimit()
{
    uint32_t injected_limit_ma = 0U;
    if (PMCore::takeInjectedCurrentLimit(&injected_limit_ma))
    {
        for (size_t vr_index = 0U; vr_index < hash_vr_count_; vr_index++)
        {
            PMVoltageRegulator::IVoltageRegulator *vr = hash_vrs_[vr_index];
            if (vr == nullptr)
            {
                continue;
            }
            uint32_t limit_ma = injected_limit_ma;
            if (limit_ma == 0U)
            {
                const BoardConfig::VRConfig *configs = BoardConfig::getVRConfigs();
                for (size_t i = 0U; i < BoardConfig::getVRCount(); i++)
                {
                    if (std::strcmp(configs[i].name, vr->getName()) == 0)
                    {
                        limit_ma = configs[i].current_limit;
                    }
                }
            }
            const esp_err_t limit_err = (limit_ma > 0U) ? vr->setCurrentLimit(limit_ma)
                                                        : ESP_ERR_INVALID_ARG;
            ESP_LOGW(TAG, "Bench: %s current limit -> %lu mA: %s", vr->getName(),
                     static_cast<unsigned long>(limit_ma), esp_err_to_name(limit_err));
        }
    }
}

/**
 * @brief Contract changed by the source
 *
 * A sink that revertsToDefaultOnSourceRenegotiation() answers a renegotiation with
 * its pin default, not the PDO boot selected, and a regulator may drop
 * off its bus for getSupplyStepBusGraceMs() after the VBUS step. Hold at
 * once and ask for the boot contract again; the drop-out and the high
 * input are this, not faults of their own. A lower-current offer is
 * refused: the hold stays and the request repeats until the source
 * offers the boot contract again.
 */
PowerSupervisor::PdPass PowerSupervisor::superviseSourceContract(
    PMMining::MiningCoordinator *coordinator, uint32_t now_s)
{
    PdPass pd = {};
    pd.changed = !pd_failed_ && pdContractChanged();
    pd.reasserted = false;
    if (pd.changed)
    {
        if (!power_hold_.holding(PMCore::HoldCause::PD_CONTRACT))
        {
            pd_contract_trip_s_ = now_s;
            pd_drift_next_retry_s_ = 0U;
        }
        tripHold(PMCore::HoldCause::PD_CONTRACT, PMCore::FaultCode::PD_CONTRACT_CHANGED,
                 "source renegotiated", now_s);
        // Now, not at the end of this pass: the re-request below takes ~1 s,
        // and the rail should not hash on the source's default meanwhile.
        coordinator->requestFaultHold();
        if (now_s >= pd_drift_next_retry_s_)
        {
            pd_drift_next_retry_s_ = now_s + K_PD_CONTRACT_RETRY_INTERVAL_S;
            reassertPdContract("USB-PD contract changed by the source");
            pd.reasserted = true;
        }
    }
    pd.hold = power_hold_.holding(PMCore::HoldCause::PD_CONTRACT);
    // From the trip on, not only while held: the CML latch can outlast the hold.
    const uint32_t pd_vr_grace_s = supplyStepBusGraceS();
    pd.vr_grace = (pd_contract_trip_s_ != 0U) && ((now_s - pd_contract_trip_s_) < pd_vr_grace_s);
    return pd;
}

/// One telemetry sample per hash regulator through the supervision policy; trips its holds
/// and returns what the supply and hold steps need.
PowerSupervisor::VrAggregate PowerSupervisor::sampleHashRegulators(
    PMMining::MiningCoordinator *coordinator, const PdPass &pd, uint32_t now_s)
{
    VrAggregate agg = {};
    agg.current_warn = false;
    agg.comm_ok = true;
    agg.all_answering = true;
    agg.input_warn = false;
    agg.input_low = false;
    agg.input_high = false;
    agg.input_vin_v = 0.0f;
    agg.input_ov_limit_v = inputOverVoltageLimitV();
    const bool gated = coordinator->isHashPowerGated();
    const PMVoltageRegulator::VrSupervisionContext vr_context = {gated, pd.hold, pd.vr_grace,
                                                                 agg.input_ov_limit_v};
    size_t slot = 0U;
    for (size_t vr_index = 0U; vr_index < hash_vr_count_; vr_index++)
    {
        PMVoltageRegulator::IVoltageRegulator *vr = hash_vrs_[vr_index];
        if (vr == nullptr)
        {
            continue;
        }
        const size_t index = slot;
        slot++;

        // Fresh telemetry (any read of the last refresh worked) means it
        // answers, even while COMMUNICATION holds: the CML bit latches through a
        // drop-out and keeps the regulator "silent" for 10 s after it is back
        // (recentCommunicationFailure()).
        PMVoltageRegulator::VrSample sample = {};
        sample.faults = vr->getFaults();
        sample.vin_v = vr->getInputVoltage();
        sample.answering = (sample.vin_v >= 0.0f);
        sample.monitors_own_power_good = vrMonitorsOwnPowerGood(vr);
        PMVoltageRegulator::VrDebounce *debounce =
            (index < K_MAX_HASH_VRS) ? &vr_debounce_[index] : nullptr;
        const PMVoltageRegulator::VrVerdict verdict =
            PMVoltageRegulator::evaluateVrSample(sample, vr_context, debounce);

        if (verdict.silent)
        {
            agg.comm_ok = false;
        }
        if (!sample.answering)
        {
            agg.all_answering = false;
        }
        if (verdict.comm_trip)
        {
            tripHold(PMCore::HoldCause::VR_COMM, PMCore::FaultCode::VR_COMM_LOST, vr->getName(),
                     now_s);
        }
        if (verdict.clear_input_faults)
        {
            (void)vr->clearFaults();
        }
        agg.input_warn = agg.input_warn || verdict.input_warn;
        agg.input_low = agg.input_low || verdict.input_low;
        if (verdict.input_high)
        {
            agg.input_high = true;
            agg.input_vin_v = sample.vin_v;
        }
        if (verdict.over_current_trip)
        {
            tripHold(PMCore::HoldCause::VR_OVER_CURRENT, PMCore::FaultCode::VR_OVER_CURRENT,
                     vr->getName(), now_s);
        }
        if (verdict.over_current_warn)
        {
            agg.current_warn = true;
            (void)vr->clearFaults();
        }
        if (verdict.power_good_trip)
        {
            tripHold(PMCore::HoldCause::VR_POWER_GOOD,
                     verdict.power_good_lost ? PMCore::FaultCode::VR_POWER_GOOD_LOST
                                             : PMCore::FaultCode::VR_UNDER_VOLTAGE,
                     vr->getName(), now_s);
        }
        if (verdict.over_temp_trip)
        {
            tripHold(PMCore::HoldCause::VR_OVER_TEMP, PMCore::FaultCode::VR_OVER_TEMP, vr->getName(),
                     now_s);
        }
        if (verdict.over_voltage_trip)
        {
            tripHold(PMCore::HoldCause::VR_OVER_VOLTAGE, PMCore::FaultCode::VR_OVER_VOLTAGE,
                     vr->getName(), now_s);
        }
        if (verdict.clear_latched_over_voltage)
        {
            ESP_LOGW(TAG, "%s: over-voltage latched with power-good held; cleared",
                     vr->getName());
            (void)vr->clearFaults();
        }
    }
    vr_current_warn_ = agg.current_warn;
    return agg;
}

/// Test images: one PD soft reset per arming, to reproduce the drift superviseInputSupply()
/// re-asserts against.
void PowerSupervisor::applyInjectedPdSoftReset()
{
    const bool pd_reset_injected = PMCore::anyFaultInjected() &&
                                   PMCore::faultInjected(PMCore::InjectedFault::PD_SOFT_RESET);
    if (pd_reset_injected && !debug_pd_reset_done_)
    {
        debug_pd_reset_done_ = true;
        for (size_t i = 0U; i < power_domain_count_; i++)
        {
            PMPowerDomain::IPowerDomain *pd = power_domains_[i];
            if (pd != nullptr)
            {
                ESP_LOGW(TAG, "TEST IMAGE: USB-PD soft reset: %s",
                         esp_err_to_name(pd->debugSoftReset()));
            }
        }
    }
    else if (!pd_reset_injected)
    {
        debug_pd_reset_done_ = false;
    }
}

/// The regulators' input supply: the contract tracker, the supply trips and the drift re-assert.
void PowerSupervisor::superviseInputSupply(const PdPass &pd, const VrAggregate &agg,
                                           uint32_t now_s)
{
    updatePdContract(now_s);

    // Supply: two bad samples in a row hold; over-voltage is reported as itself.
    // Not while the sink reports a changed contract, or in the pass that just
    // re-requested it: that input is the contract change, held for above.
    if (PMVoltageRegulator::inputSupplyTrips(agg.input_low, agg.input_high, pd.changed,
                                             pd.reasserted, &input_bad_samples_))
    {
        char input_detail[PMCore::kFaultDetailMaxChars] = {};
        if (agg.input_high)
        {
            (void)std::snprintf(input_detail, sizeof(input_detail), "%.1f V, limit %.1f V",
                                static_cast<double>(agg.input_vin_v),
                                static_cast<double>(agg.input_ov_limit_v));
            tripHold(PMCore::HoldCause::INPUT_POWER, PMCore::FaultCode::VR_INPUT_OVER_VOLTAGE,
                     input_detail, now_s);
        }
        else
        {
            tripHold(PMCore::HoldCause::INPUT_POWER, PMCore::FaultCode::VR_INPUT_POWER_LOST,
                     "regulator input under-voltage", now_s);
        }
    }
    applyInjectedPdSoftReset();

    // The same drift seen from READ_VIN, for a sink whose live contract cannot be
    // read (or that still reports the boot contract while VBUS is high).
    // Re-select the configured PDO while the input reads high; a PDO select is a
    // voltage step, VBUS stays up.
    if (agg.input_high && !pd_failed_ &&
        (input_bad_samples_ >= PMVoltageRegulator::kVrInputTripSamples) &&
        (now_s >= pd_drift_next_retry_s_))
    {
        pd_drift_next_retry_s_ = now_s + K_PD_RETRY_INTERVAL_S;
        char why[64] = {};
        (void)std::snprintf(why, sizeof(why), "Input reads %.2f V against the contract",
                            static_cast<double>(agg.input_vin_v));
        reassertPdContract(why);
    }

    vr_input_warn_ = agg.input_warn && !agg.input_low;
}

/// PowerHoldPolicy's tick with this pass's inputs; then the faults of ended holds, the
/// thermal latch, and the coordinator's fault hold.
void PowerSupervisor::tickHoldPolicy(PMMining::MiningCoordinator *coordinator, const PdPass &pd,
                                     const VrAggregate &agg, uint32_t now_s)
{
    auto &faults = PMCore::FaultRegistry::instance();
    PMCore::HoldInputs hold_inputs = {};
    hold_inputs.fans_all_stalled = updateFanStall(now_s);
    hold_inputs.cool = (thermal_controller_ != nullptr) &&
                       thermal_controller_->allZonesBelowWarning(K_HOLD_COOL_MARGIN_C);
    hold_inputs.vr_comm_ok = agg.comm_ok;
    hold_inputs.input_ok = agg.comm_ok && !agg.input_low && !agg.input_high && !pd_failed_;
    // Answering, not vr_comm_ok: the CML latch would add 10 s for nothing. The
    // re-arm clears the regulator's faults before enabling it.
    hold_inputs.pd_contract_ok =
        agg.all_answering && !agg.input_low && !agg.input_high && !pd_failed_ && !pd.changed;
    power_hold_.tick(now_s, hold_inputs);

    // A hold that ended clears its fault (latched codes stay outstanding until
    // dismissed, so the user still sees that it happened).
    for (const HoldFault &entry : K_HOLD_FAULTS)
    {
        if (!power_hold_.holding(entry.cause) && faults.isActive(entry.code))
        {
            ESP_LOGW(TAG, "Fault hold over, resuming");
            (void)faults.clear(entry.code);
        }
    }
    if (power_hold_.latched(PMCore::HoldCause::THERMAL) &&
        !faults.isActive(PMCore::FaultCode::THERMAL_SHUTDOWN_LATCHED))
    {
        (void)faults.clear(PMCore::FaultCode::THERMAL_SHUTDOWN);
        (void)faults.raise(PMCore::FaultCode::THERMAL_SHUTDOWN_LATCHED, "4 trips within an hour");
    }

    // The thermal_mon watchdog (checkThermalMonLiveness(), on the stats task) owns
    // thermal_control_unavailable; keep its hold until it sees progress and clears
    // it, so the banner and the rail agree.
    if (power_hold_.holding() || boot_loop_hold_ ||
        faults.isActive(PMCore::FaultCode::THERMAL_CONTROL_UNAVAILABLE))
    {
        coordinator->requestFaultHold();
    }
    else if (coordinator->isFaultHeld())
    {
        coordinator->releaseFaultHold();
    }
}

/**
 * @brief Thermal, regulator and fan holds, once a second on thermal_mon
 *
 * Trips come from the shutdown callback and from the regulators' latched STATUS_WORD faults;
 * PowerHoldPolicy decides when hashing may resume and when it latches. The coordinator does the
 * hold itself, through the hash gate. One step per helper, in this order.
 */
void PowerSupervisor::updatePowerHold()
{
    PMMining::MiningCoordinator *coordinator = coordinator_;
    if (!fault_hold_supported_ || coordinator == nullptr)
    {
        return;
    }
    const uint32_t now_s = uptimeS();

    handleRestartMiningRequest(coordinator);
    applyInjectedCurrentLimit();
    const PdPass pd = superviseSourceContract(coordinator, now_s);
    const VrAggregate agg = sampleHashRegulators(coordinator, pd, now_s);
    superviseInputSupply(pd, agg, now_s);
    tickHoldPolicy(coordinator, pd, agg, now_s);
}

// ===== governor =====

void PowerSupervisor::superviseFanCap(float temperature)
{
    if (thermal_controller_ == nullptr)
    {
        return;
    }
    const PMCore::ModeFanCap cap = PMCore::activeModeFanCap();
    thermal_controller_->setFanCap(static_cast<uint16_t>(cap.max_rpm),
                                   static_cast<uint8_t>(cap.target_c),
                                   static_cast<uint16_t>(cap.full_duty_rpm));

    PMCore::HeatSample sample = {};
    sample.valid = (cap.max_rpm != 0U) && !std::isnan(temperature);
    sample.temperature_c = temperature;
    sample.target_c = static_cast<float>(cap.target_c);
    sample.fan_pct = thermal_controller_->getCoolingFanSpeed();
    sample.limit_pct = thermal_controller_->getFanLimitPercent();
    sample.cap_rpm = static_cast<uint16_t>(cap.max_rpm);
    PMThermal::FanStatus fan = {};
    if (thermal_controller_->getFanStatus(0U, nullptr, &fan) == ESP_OK)
    {
        sample.rpm = fan.rpm;
    }
    PMCore::publishHeatSample(sample);
}

void PowerSupervisor::thermalTick(PMThermal::ThermalState state, float temperature)
{
    superviseFanCap(temperature);
    updateThermalFaults(state, temperature);
    updatePowerHold();
    governorStep(state, temperature);
    PMCore::FaultRegistry::instance().set(PMCore::FaultCode::POWER_BUDGET_THROTTLED,
                                          governor_.powerLimited());
    PMCore::FaultRegistry::instance().set(
        PMCore::FaultCode::VR_OVER_CURRENT_WARNING,
        governor_.currentWarnSustained() || governor_.currentLimited());
    PMCore::FaultRegistry::instance().set(
        PMCore::FaultCode::VR_INPUT_UNDER_VOLTAGE,
        governor_.inputWarnSustained() || governor_.inputLimited());
}

void PowerSupervisor::governorStep(PMThermal::ThermalState state, float temperature)
{
    PMMining::MiningCoordinator *coordinator = coordinator_;
    const PMAsic::IAsicDriver *asic = governor_asic_;
    if ((coordinator == nullptr) || (asic == nullptr))
    {
        return;
    }

    PMCore::GovernorInputs inputs = {};
    inputs.rail_gated = coordinator->isHashPowerGated();
    inputs.thermal_backoff = (state == PMThermal::ThermalState::WARNING) ||
                             (state == PMThermal::ThermalState::CRITICAL) ||
                             (state == PMThermal::ThermalState::SHUTDOWN) || fans_all_stalled_;
    inputs.fans_all_stalled = fans_all_stalled_;
    inputs.vr_current_warn = vr_current_warn_;
    inputs.vr_input_warn = vr_input_warn_;
    if (!inputs.rail_gated)
    {
        // Input power is the right side of the regulator to measure: output power
        // omits the regulator's own losses, and it is the input the contract covers.
        inputs.budget_w = governorPdBudgetW();
        if (inputs.budget_w > 0.0f)
        {
            const PMVoltageRegulator::IVoltageRegulator *vr = findPrimaryVoltageControlVr();
            if (vr != nullptr)
            {
                inputs.has_power_sample = true;
                inputs.power_sample_w = vr->getInputPower();
            }
        }
        inputs.live_freq_mhz = asic->getFrequency();
    }

    const PMCore::GovernorStep step = governor_.step(inputs);
    if (step.clock_moved_externally)
    {
        ESP_LOGI(TAG, "Governor: clock moved to %lu MHz externally, new base",
                 static_cast<unsigned long>(inputs.live_freq_mhz));
    }
    if (step.sustained_clear && thermal_shutdown_latched_)
    {
        ESP_LOGW(TAG, "Governor: thermal shutdown latch re-armed after %lu s clear",
                 static_cast<unsigned long>(governor_.clearCycles()));
        thermal_shutdown_latched_ = false;
    }

    if (step.action == PMCore::GovernorAction::BACK_OFF)
    {
        ESP_LOGW(TAG, "Governor: backing off %lu -> %lu MHz (%s, %.1f C, %.2f W of %.2f W)",
                 static_cast<unsigned long>(inputs.live_freq_mhz),
                 static_cast<unsigned long>(step.target_mhz), PMCore::governorCauseName(step.cause),
                 static_cast<double>(temperature), static_cast<double>(step.input_w),
                 static_cast<double>(inputs.budget_w));
        governor_.applied(step, coordinator->adjustFrequency(step.target_mhz) == ESP_OK);
    }
    else if (step.action == PMCore::GovernorAction::RESTORE)
    {
        ESP_LOGI(TAG, "Governor: restoring %lu -> %lu MHz (%.1f C)",
                 static_cast<unsigned long>(inputs.live_freq_mhz),
                 static_cast<unsigned long>(step.target_mhz), static_cast<double>(temperature));
        const bool ok = coordinator->adjustFrequency(step.target_mhz) == ESP_OK;
        governor_.applied(step, ok);
        if (ok && !governor_.throttled())
        {
            ESP_LOGI(TAG, "Governor: back-off fully unwound at %lu MHz",
                     static_cast<unsigned long>(step.target_mhz));
        }
    }
    else
    {
        // Nothing to change this pass.
    }
}

// ===== thermal shutdown =====

void PowerSupervisor::onThermalShutdown(float temperature)
{
    PMMining::MiningCoordinator *coordinator = coordinator_;

    // While gated or held the ASIC zone legitimately has no readings,
    // which is what trips the all-sensors-invalid fail-safe in the first
    // place: a no-reading trip with the rail off, or being switched off,
    // is not an overheat. Any hold counts, not only a network gate: a
    // regulator that went silent took its own sensor with it, and stacking
    // a 180 s thermal hold on the comm hold kept a healthy board idle.
    if (coordinator != nullptr && std::isnan(temperature) &&
        (coordinator->isHashPowerGated() || coordinator->isFaultHeld()))
    {
        return;
    }

    // Hold through the hash gate (auxiliary rails stay on) and
    // let updatePowerHold() resume once the board has cooled.
    // No reading is not an overheat: it holds on its own cause, which
    // resumes once readings are back and cool and never latches, and the
    // fault it shows is thermal_sensors_all_invalid ("No temperature"),
    // raised by updateThermalFaults() right after this callback.
    const bool no_reading = std::isnan(temperature);
    if (fault_hold_supported_ && coordinator != nullptr)
    {
        auto &faults = PMCore::FaultRegistry::instance();
        if (power_hold_.holding(PMCore::HoldCause::THERMAL))
        {
            // The trip re-fires every cycle while hot. Real heat after a
            // no-reading hold must still be reported as an overheat.
            if (!no_reading && !faults.isActive(PMCore::FaultCode::THERMAL_SHUTDOWN) &&
                !faults.isActive(PMCore::FaultCode::THERMAL_SHUTDOWN_LATCHED))
            {
                char heat_detail[PMCore::kFaultDetailMaxChars] = {};
                std::snprintf(heat_detail, sizeof(heat_detail), "%.1f C",
                              static_cast<double>(temperature));
                (void)faults.raise(PMCore::FaultCode::THERMAL_SHUTDOWN, heat_detail);
            }
            return;
        }
        if (no_reading)
        {
            ESP_LOGE(TAG, "THERMAL SHUTDOWN: no temperature reading, holding hash power");
            power_hold_.onTrip(PMCore::HoldCause::THERMAL_SENSORS, uptimeS());
        }
        else
        {
            ESP_LOGE(TAG, "THERMAL SHUTDOWN at %.1f C: holding hash power",
                     static_cast<double>(temperature));
            char hold_detail[PMCore::kFaultDetailMaxChars] = {};
            std::snprintf(hold_detail, sizeof(hold_detail), "%.1f C",
                          static_cast<double>(temperature));
            tripHold(PMCore::HoldCause::THERMAL, PMCore::FaultCode::THERMAL_SHUTDOWN,
                     hold_detail, uptimeS());
        }
        coordinator->requestFaultHold();
        return;
    }

    // No gateable hash rail: a plain stop, until reboot. Every board in boards/ has a gateable hash
    // rail, so this path is not reached; a restart path needs a board to validate it on.
    if (coordinator != nullptr && coordinator->isHashPowerGated())
    {
        return;
    }

    // The fail-safe re-fires every poll cycle, so without this the
    // shutdown would re-issue PMBus writes and errors at 1 Hz forever.
    // The latch is supervisor state rather than a function-local static so
    // the governor can clear it after a sustained return to NORMAL: as a
    // one-shot it made the first excursion of a device's life the last
    // one the protection could ever act on.
    if (thermal_shutdown_latched_)
    {
        return;
    }
    thermal_shutdown_latched_ = true;

    ESP_LOGE(TAG, "THERMAL SHUTDOWN triggered at %.1f C — stopping mining and disabling VR",
             temperature);

    // Mining stays stopped until a reboot, so the fault stays active: it is
    // what tells the UI why nothing is hashing after the board cools. With
    // no reading that fault is thermal_sensors_all_invalid, which
    // updateThermalFaults() keeps active while this latch holds.
    if (!no_reading)
    {
        char shutdown_detail[PMCore::kFaultDetailMaxChars] = {};
        std::snprintf(shutdown_detail, sizeof(shutdown_detail), "%.1f C",
                      static_cast<double>(temperature));
        (void)PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::THERMAL_SHUTDOWN,
                                                      shutdown_detail);
    }

    if (coordinator != nullptr)
    {
        coordinator->stop();
    }

    // Disable all voltage regulators, hash then auxiliary (best-effort — log
    // failures but continue shutdown to cut as many rails as possible)
    PMVoltageRegulator::IVoltageRegulator *const *const lists[] = {hash_vrs_, aux_vrs_};
    const size_t counts[] = {hash_vr_count_, aux_vr_count_};
    for (size_t list = 0U; list < 2U; list++)
    {
        for (size_t i = 0U; i < counts[list]; i++)
        {
            PMVoltageRegulator::IVoltageRegulator *vr = lists[list][i];
            if (vr != nullptr)
            {
                esp_err_t vr_err = vr->disable();
                if (vr_err != ESP_OK)
                {
                    ESP_LOGE(TAG, "CRITICAL: VR %s disable failed: %s", vr->getName(),
                             esp_err_to_name(vr_err));
                }
            }
        }
    }
}

} // namespace PMSupervision
