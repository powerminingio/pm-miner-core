// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file power_supervisor.h
 * @brief Power, thermal-hold and USB-PD supervision (docs/ERROR_HANDLING.md, "Voltage regulator and power")
 *
 * The 1 Hz supervisor. It runs on thermal_mon through the thermal
 * controller's state and shutdown callbacks and owns: the power-hold policy
 * (what may hash and when it resumes), regulator comm/power-good/input
 * supervision, USB-PD contract tracking and re-requests, fan-stall holds,
 * the frequency/power governor, and the thermal shutdown handling.
 *
 * It also owns the thermal_mon watchdog (THERMAL_CONTROL_UNAVAILABLE), which
 * has to run off thermal_mon: the stats task calls checkThermalMonLiveness().
 *
 * Single instance (instance()); only thermal_mon calls the tick entry points.
 * The composition root (system_init) binds its collaborators once, before
 * thermal_mon starts (bind()), and reports two boot facts: a failed boot PD
 * negotiation and the boot-loop hold. Nothing is looked up at run time.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/fault_registry.h"
#include "core/frequency_governor.h"
#include "core/generated/board_capacity.h"
#include "core/power_hold_policy.h"
#include "thermal/thermal_controller.h"
#include "voltage_regulator/vr_interface.h"
#include "voltage_regulator/vr_supervision_policy.h"
#include "esp_err.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace PMAsic
{
class IAsicDriver;
}

namespace PMMining
{
class MiningCoordinator;
}

namespace PMPowerDomain
{
class IPowerDomain;
}

namespace PMSupervision
{

class PowerSupervisor
{
  public:
    /// What the supervisor acts on; bound once by the composition root.
    struct Deps
    {
        /// Holds, the governor's clock moves and the no-gate stop go through it.
        PMMining::MiningCoordinator *coordinator = nullptr;
        /// Fan status and zone health.
        PMThermal::ThermalController *thermal = nullptr;
        /// Hash-engine regulators (VRRole::HashEngine): comm, power-good and input supervision.
        PMVoltageRegulator::IVoltageRegulator *const *hash_vrs = nullptr;
        size_t hash_vr_count = 0U;
        /// Auxiliary regulators: only the no-gate thermal stop cuts them.
        PMVoltageRegulator::IVoltageRegulator *const *aux_vrs = nullptr;
        size_t aux_vr_count = 0U;
        /// USB-PD sinks: contract tracking, re-requests and the governor's budget.
        PMPowerDomain::IPowerDomain *const *power_domains = nullptr;
        size_t power_domain_count = 0U;
        /// The governor reads the first chip's clock.
        PMAsic::IAsicDriver *const *asics = nullptr;
        size_t asic_count = 0U;
        /// A gateable hash rail exists: holds act through the hash gate.
        bool fault_hold_supported = false;
        /// Regulators that monitor their own PGOOD and recover the chain
        /// themselves (TPS53679 with a PGOOD GPIO); power-good is left to them.
        const PMVoltageRegulator::IVoltageRegulator *const *self_monitored_vrs = nullptr;
        size_t self_monitored_vr_count = 0U;
    };

    static PowerSupervisor &instance();

    // ===== thermal_mon entry points (registered by system_init) =====

    /// ThermalController state callback: faults, holds, governor - 1 Hz.
    static void thermalStateTrampoline(PMThermal::ThermalState state, float temperature,
                                       void *user_data);
    /// ThermalController shutdown callback: overheat / no-reading handling.
    static void thermalShutdownTrampoline(float temperature, void *user_data);

    // ===== boot wiring (system_init only) =====

    /// Called once, after every collaborator exists and before thermal_mon
    /// starts; the arrays are copied.
    void bind(const Deps &deps);

    /// Boot never got its USB-PD contract: hold hashing, retry the request.
    /// @p detail is what PD_NEGOTIATION_FAILED was raised with.
    void holdForBootPdFailure(const char *detail);

    /// A failed boot PD negotiation on a source that offers no PD at all, with the
    /// regulator's input at the requested contract voltage: not a failure, run on it.
    /// Called once the regulators read their input, and on every pass while it fails.
    void acceptSupplyWithoutPd();

    /// Hashing held after a boot loop until "Restart mining".
    void setBootLoopHold(bool hold);

    bool pdFailed() const
    {
        return pd_failed_;
    }

    bool bootLoopHold() const
    {
        return boot_loop_hold_;
    }

    /// "Restart mining" (gateway action): applied by thermal_mon within a
    /// second, so the policy stays single-task.
    void requestRestartMining();

    // ===== stats task entry point =====

    /**
     * @brief thermal_mon watchdog, once per stats cycle (30 s), off thermal_mon
     *
     * thermal_mon runs the fan control, the governor and every hold, so a
     * wedged thermal_mon leaves the board unprotected. One stats cycle without
     * a monitor cycle: raise THERMAL_CONTROL_UNAVAILABLE and hold hashing; two:
     * quiesce and restart. Progress clears the fault; updatePowerHold() then
     * releases the hold. Needs a bound coordinator and a running thermal
     * controller.
     */
    void checkThermalMonLiveness();

    /// checkThermalMonLiveness() with thermal_mon's cycle count given (host tests).
    void checkThermalMonProgress(uint32_t monitor_cycles);

#if defined(PM_HOST_TEST)
    /// Host tests only: back to the never-bound, nothing-held state.
    void resetForTest();
#endif

  private:
    PowerSupervisor() = default;
    PowerSupervisor(const PowerSupervisor &) = delete;
    PowerSupervisor &operator=(const PowerSupervisor &) = delete;

    /// One pass's view of the USB-PD contract (superviseSourceContract()).
    struct PdPass
    {
        bool changed;    ///< the sink reports a contract other than the boot one
        bool reasserted; ///< this pass asked for the boot contract again
        bool hold;       ///< the PD_CONTRACT hold is on
        bool vr_grace;   ///< within the regulators' bus grace after the supply step
    };

    /// What one pass read from the hash regulators (sampleHashRegulators()).
    struct VrAggregate
    {
        bool current_warn;
        bool comm_ok;       ///< none is silent
        bool all_answering; ///< every one returned telemetry
        bool input_warn;
        bool input_low;
        bool input_high;
        float input_vin_v;      ///< the high reading, when input_high
        float input_ov_limit_v; ///< inputOverVoltageLimitV() for this pass
    };

    // ===== 1 Hz pipeline =====
    void thermalTick(PMThermal::ThermalState state, float temperature);
    void onThermalShutdown(float temperature);
    void updateThermalFaults(PMThermal::ThermalState state, float temperature);
    void updatePowerHold();
    // updatePowerHold()'s steps, in order.
    void handleRestartMiningRequest(PMMining::MiningCoordinator *coordinator);
    void applyInjectedCurrentLimit();
    PdPass superviseSourceContract(PMMining::MiningCoordinator *coordinator, uint32_t now_s);
    VrAggregate sampleHashRegulators(PMMining::MiningCoordinator *coordinator, const PdPass &pd,
                                     uint32_t now_s);
    void superviseInputSupply(const PdPass &pd, const VrAggregate &agg, uint32_t now_s);
    void applyInjectedPdSoftReset();
    void tickHoldPolicy(PMMining::MiningCoordinator *coordinator, const PdPass &pd,
                        const VrAggregate &agg, uint32_t now_s);
    /// The running mode's fan-speed cap down to the thermal controller, and how hard the
    /// cooling works up to the fan tune (PMCore::FanTunePolicy).
    void superviseFanCap(float temperature);
    void governorStep(PMThermal::ThermalState state, float temperature);
    void updatePdContract(uint32_t now_s);
    bool supplyWithoutPdInPlace(float *out_vin_v) const;
    void reassertPdContract(const char *why);
    float inputOverVoltageLimitV() const;
    uint32_t supplyStepBusGraceS() const;
    bool updateFanStall(uint32_t now_s);
    void tripHold(PMCore::HoldCause cause, PMCore::FaultCode code, const char *detail,
                  uint32_t now_s);
    bool vrMonitorsOwnPowerGood(const PMVoltageRegulator::IVoltageRegulator *vr) const;
    bool pdContractChanged() const;
    float governorPdBudgetW() const;
    PMVoltageRegulator::IVoltageRegulator *findPrimaryVoltageControlVr() const;
    static uint32_t uptimeS();
    static uint32_t sinceS(bool condition, uint32_t now_s, uint32_t since);

    // ===== policy constants =====
    static constexpr uint32_t K_FAN_STALL_DEBOUNCE_S = 5U;
    static constexpr uint32_t K_FAN_STALL_HOLD_S = 30U;
    /// Cool enough to resume: every zone at or below its warning minus this.
    static constexpr float K_HOLD_COOL_MARGIN_C = 10.0f;
    /// Hash regulators tracked for comm / power-good debouncing.
    static constexpr size_t K_MAX_HASH_VRS = 4U;
    /// Input-OV cap when no regulator reports its own programmed limit
    /// (IVoltageRegulator::getInputOverVoltageLimitV() is the source of truth).
    static constexpr float K_INPUT_OV_FALLBACK_V = 13.0f;
    /// Over the negotiated PD voltage by more than this is not that contract.
    static constexpr float K_INPUT_OV_CONTRACT_MARGIN = 1.10f;
    /// A supply without PD this close to the requested voltage stands in for the contract.
    static constexpr float K_SUPPLY_WITHOUT_PD_TOLERANCE = 0.10f;
    /// Re-request interval while the sink reports a contract other than the
    /// boot one. A select that fails costs no VBUS transition.
    static constexpr uint32_t K_PD_CONTRACT_RETRY_INTERVAL_S = 5U;
    static constexpr uint8_t K_PD_RETRY_COUNT = 3U;
    static constexpr uint32_t K_PD_RETRY_INTERVAL_S = 30U;
    static constexpr size_t K_MAX_SELF_MONITORED_VRS = 4U;
    static constexpr size_t K_MAX_VRS = BoardConfig::kVRConfigCount + 1U;
    static constexpr size_t K_MAX_POWER_DOMAINS = BoardConfig::kPowerDomainConfigCount + 1U;

    // ===== bound collaborators (bind()) =====
    PMMining::MiningCoordinator *coordinator_ = nullptr;
    PMThermal::ThermalController *thermal_controller_ = nullptr;
    PMVoltageRegulator::IVoltageRegulator *hash_vrs_[K_MAX_VRS] = {};
    size_t hash_vr_count_ = 0U;
    PMVoltageRegulator::IVoltageRegulator *aux_vrs_[K_MAX_VRS] = {};
    size_t aux_vr_count_ = 0U;
    PMPowerDomain::IPowerDomain *power_domains_[K_MAX_POWER_DOMAINS] = {};
    size_t power_domain_count_ = 0U;
    PMAsic::IAsicDriver *governor_asic_ = nullptr;

    // ===== state =====
    /// Set once the thermal shutdown callback has cut the rails; cleared by
    /// the governor after a sustained return to NORMAL.
    bool thermal_shutdown_latched_ = false;
    PMCore::FrequencyGovernor governor_;
    bool vr_current_warn_ = false;
    /// Thermal, regulator and fan holds. Only thermal_mon touches the policy.
    PMCore::PowerHoldPolicy power_hold_;
    bool fault_hold_supported_ = false;
    std::atomic<bool> restart_mining_requested_{false};
    uint32_t fans_all_stalled_since_s_ = 0U;
    uint32_t fan_any_stalled_since_s_ = 0U;
    bool fans_all_stalled_ = false;
    PMVoltageRegulator::VrDebounce vr_debounce_[K_MAX_HASH_VRS] = {};
    const PMVoltageRegulator::IVoltageRegulator
        *vr_pgood_self_monitored_[K_MAX_SELF_MONITORED_VRS] = {};
    uint8_t input_bad_samples_ = 0U;
    bool pd_failed_ = false;
    bool boot_loop_hold_ = false;
    uint8_t pd_retries_ = 0U;
    uint32_t pd_next_retry_s_ = 0U;
    uint32_t pd_drift_next_retry_s_ = 0U;
    uint32_t pd_contract_trip_s_ = 0U;
    bool debug_pd_reset_done_ = false;
    char pd_detail_[PMCore::kFaultDetailMaxChars] = {};
    bool vr_input_warn_ = false;
    /// thermal_mon heartbeat as of the last stats cycle, and how many cycles it
    /// stood still (stats task only).
    uint32_t thermal_last_cycles_ = 0U;
    uint32_t thermal_stalled_checks_ = 0U;
    bool thermal_baseline_taken_ = false;
};

} // namespace PMSupervision
