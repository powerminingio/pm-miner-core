// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_health_monitor.cpp
 * @brief Runs the ASIC health ladder
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/asic_health_monitor.h"

#include "core/boot_record.h"
#include "core/fault_registry.h"
#include "esp_log.h"

#include <cstdio>

static const char *TAG = "MiningCoordinator";

namespace PMMining
{

bool AsicHealthMonitor::tickDue(uint64_t now_ms)
{
    if ((now_ms - last_tick_ms_) < static_cast<uint64_t>(kTickMs))
    {
        return false;
    }
    last_tick_ms_ = now_ms;
    return true;
}

PMCore::AsicHealthAction AsicHealthMonitor::evaluate(PMCore::AsicHealthSample sample,
                                                     bool restart_requested,
                                                     PMAsic::IAsicDriver *const *asics,
                                                     size_t asic_count)
{
    const uint32_t now_s = sample.now_s;
    auto &faults = PMCore::FaultRegistry::instance();
    if (restart_requested)
    {
        policy_.restartMining(now_s);
        PMCore::bootRecordClearRecoveryReboots();
        (void)faults.clear(PMCore::FaultCode::ASIC_RECOVERY_EXHAUSTED);
        (void)faults.acknowledge(PMCore::FaultCode::ASIC_RECOVERY_EXHAUSTED);
        (void)faults.clear(PMCore::FaultCode::ASIC_MAINTENANCE_FAILED);
        (void)faults.acknowledge(PMCore::FaultCode::ASIC_MAINTENANCE_FAILED);
    }

    bool start_at_vr_cycle = false;
    bool stopped = false;
    uint32_t max_consecutive_timeouts = 0U;
    uint32_t results_dropped = 0U;
    for (size_t i = 0U; i < asic_count; i++)
    {
        PMAsic::IAsicDriver *asic = asics[i];
        if (asic == nullptr)
        {
            continue;
        }
        sample.hashrate_hps += asic->getHashrate();
        sample.nominal_hps += asic->getNominalHashrate();
        PMAsic::AsicStats asic_stats = {};
        if (asic->getStatistics(&asic_stats) == ESP_OK)
        {
            sample.hw_errors += asic_stats.hardware_errors;
        }
        PMAsic::IAsicDriver::TransportHealth transport = {};
        if (asic->getTransportHealth(&transport))
        {
            if (transport.consecutive_timeouts > max_consecutive_timeouts)
            {
                max_consecutive_timeouts = transport.consecutive_timeouts;
            }
            results_dropped += transport.results_dropped;
        }
        if (!asic->softResetRecoversDegradedState())
        {
            start_at_vr_cycle = true;
        }
        stopped = stopped || asic->hasStoppedHashing();
    }
    noteStoppedChip(stopped && sample.mining, now_s);
    policy_.setStartAtVrCycle(start_at_vr_cycle);

    const uint8_t recovery_reboots = PMCore::bootRecordRecoveryReboots();
    PMCore::AsicHealthAction action = policy_.tick(sample, recovery_reboots);
    // Repeated frequency-change failures or command timeouts: an L1
    // re-init, outside the ladder's window logic, since the chips may be stuck in
    // a state no hashrate window would judge in time.
    if ((action == PMCore::AsicHealthAction::NONE) && sample.mining &&
        reinit_requested_.exchange(false, std::memory_order_relaxed))
    {
        ESP_LOGW(TAG, "ASIC recovery L1: re-init requested (frequency changes or commands failing)");
        action = PMCore::AsicHealthAction::REINIT;
    }

    char detail[PMCore::kFaultDetailMaxChars] = {};
    (void)std::snprintf(detail, sizeof(detail), "%llu of %llu GH/s",
                        static_cast<unsigned long long>(sample.hashrate_hps / 1000000000ULL),
                        static_cast<unsigned long long>(sample.nominal_hps / 1000000000ULL));
    faults.set(PMCore::FaultCode::ASIC_NO_NONCES, policy_.noNonces(), "none for 10 min");
    faults.set(PMCore::FaultCode::ASIC_HASHRATE_DEGRADED, policy_.degraded(), detail);

    // Hardware errors against verified nonces: reported, not acted on.
    hw_errors_total_.store(sample.hw_errors, std::memory_order_relaxed);
    hw_error_pct_.store(policy_.hwErrorPct(), std::memory_order_relaxed);
    char hw_detail[PMCore::kFaultDetailMaxChars] = {};
    if (policy_.hwErrorRateHigh())
    {
        (void)std::snprintf(hw_detail, sizeof(hw_detail), "%ld%% of results",
                            static_cast<long>(policy_.hwErrorPct()));
    }
    faults.set(PMCore::FaultCode::ASIC_HW_ERROR_RATE_HIGH, policy_.hwErrorRateHigh(), hw_detail);

    // Command queue. A chain that stops answering: report, and after
    // kCmdTimeoutsBeforeReinit in a row ask for an L1 re-init once.
    const bool timing_out = max_consecutive_timeouts >= kCmdTimeoutsBeforeReinit;
    if (timing_out && !faults.isActive(PMCore::FaultCode::ASIC_COMMAND_TIMEOUTS))
    {
        char timeout_detail[PMCore::kFaultDetailMaxChars] = {};
        (void)std::snprintf(timeout_detail, sizeof(timeout_detail), "%lu in a row",
                            static_cast<unsigned long>(max_consecutive_timeouts));
        (void)faults.raise(PMCore::FaultCode::ASIC_COMMAND_TIMEOUTS, timeout_detail);
        ESP_LOGE(TAG, "ASIC commands timing out (%lu in a row): requesting re-init",
                 static_cast<unsigned long>(max_consecutive_timeouts));
        reinit_requested_.store(true, std::memory_order_relaxed);
    }
    else if (max_consecutive_timeouts == 0U)
    {
        faults.set(PMCore::FaultCode::ASIC_COMMAND_TIMEOUTS, false);
    }
    else
    {
        // Some timeouts, not yet enough to act on, or already reported.
    }
    // Dropped results: shown while drops continue, cleared after a quiet minute.
    if (results_dropped > results_dropped_seen_)
    {
        char drop_detail[PMCore::kFaultDetailMaxChars] = {};
        (void)std::snprintf(drop_detail, sizeof(drop_detail), "%lu since boot",
                            static_cast<unsigned long>(results_dropped));
        if (!faults.isActive(PMCore::FaultCode::ASIC_RESULTS_DROPPED))
        {
            (void)faults.raise(PMCore::FaultCode::ASIC_RESULTS_DROPPED, drop_detail);
        }
        results_dropped_seen_ = results_dropped;
        last_drop_s_ = now_s;
    }
    else if ((last_drop_s_ != 0U) && ((now_s - last_drop_s_) >= kResultsDroppedClearS))
    {
        faults.set(PMCore::FaultCode::ASIC_RESULTS_DROPPED, false);
        last_drop_s_ = 0U;
    }
    else
    {
        // No new drops, or the quiet minute is not over.
    }

    if ((recovery_reboots != 0U) && policy_.stableFor(now_s, PMCore::kAsicHealthRebootForgetS))
    {
        PMCore::bootRecordClearRecoveryReboots();
    }

    return action;
}

void AsicHealthMonitor::noteStoppedChip(bool stopped, uint32_t now_s)
{
    if (!stopped)
    {
        stopped_seen_ = false;
        return;
    }
    if (stopped_seen_)
    {
        return; // asked for already
    }
    stopped_seen_ = true;
    const bool again = (last_stopped_s_ != 0U) && ((now_s - last_stopped_s_) < kStoppedAgainS);
    stopped_in_a_row_ = again ? (stopped_in_a_row_ + 1U) : 1U;
    last_stopped_s_ = now_s;
    if (stopped_in_a_row_ > kStoppedReinits)
    {
        return;
    }
    stopped_restarts_.fetch_add(1U, std::memory_order_relaxed);
    ESP_LOGW(TAG, "ASIC stopped hashing with work out: requesting re-init (%lu since boot)",
             static_cast<unsigned long>(stoppedChipRestarts()));
    reinit_requested_.store(true, std::memory_order_relaxed);
}

void AsicHealthMonitor::reportRebootRequest() const
{
    ESP_LOGE(TAG, "ASIC recovery L3: reboot requested (%u recovery reboots before)",
             static_cast<unsigned int>(PMCore::bootRecordRecoveryReboots()));
}

void AsicHealthMonitor::reportLatch() const
{
    ESP_LOGE(TAG, "ASIC recovery L4: exhausted, holding hashing until Restart mining");
    (void)PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::ASIC_RECOVERY_EXHAUSTED,
                                                  "2 recovery reboots did not help");
}

unsigned int AsicHealthMonitor::reinitLevel(bool cycle_vr) const
{
    // The ladder's level stays 0 for a re-init requested outside it (frequency or
    // command failures); that is still the L1 action.
    return (policy_.level() == 0U) ? (cycle_vr ? 2U : 1U)
                                   : static_cast<unsigned int>(policy_.level());
}

void AsicHealthMonitor::noteReinitResult(esp_err_t err, const char *what, uint64_t end_ms)
{
    const uint32_t end_s = static_cast<uint32_t>(end_ms / 1000ULL);
    policy_.onActionResult(err == ESP_OK, end_s);
    if (err == ESP_OK)
    {
        policy_.onArmed(end_s);
        return;
    }
    char detail[PMCore::kFaultDetailMaxChars] = {};
    (void)std::snprintf(detail, sizeof(detail), "%s: %s", what, esp_err_to_name(err));
    (void)PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::ASIC_MAINTENANCE_FAILED,
                                                  detail);
}

void AsicHealthMonitor::noteArmed(uint32_t now_s)
{
    policy_.onArmed(now_s);
}

void AsicHealthMonitor::noteFrequencyChange(uint32_t freq_mhz, esp_err_t err)
{
    auto &faults = PMCore::FaultRegistry::instance();
    if (err == ESP_OK)
    {
        freq_failures_.store(0U, std::memory_order_relaxed);
        faults.set(PMCore::FaultCode::ASIC_FREQUENCY_SET_FAILED, false);
        return;
    }

    const uint8_t failures =
        static_cast<uint8_t>(freq_failures_.fetch_add(1U, std::memory_order_relaxed) + 1U);
    char detail[PMCore::kFaultDetailMaxChars] = {};
    (void)std::snprintf(detail, sizeof(detail), "%lu MHz: %s, try %u",
                        static_cast<unsigned long>(freq_mhz), esp_err_to_name(err),
                        static_cast<unsigned int>(failures));
    (void)faults.raise(PMCore::FaultCode::ASIC_FREQUENCY_SET_FAILED, detail);
    if (failures >= kFreqFailuresBeforeReinit)
    {
        // The health tick runs the re-init on the polling task, under the usual
        // maintenance claim.
        ESP_LOGE(TAG, "Frequency change failed %u times in a row: requesting ASIC re-init",
                 static_cast<unsigned int>(failures));
        freq_failures_.store(0U, std::memory_order_relaxed);
        reinit_requested_.store(true, std::memory_order_relaxed);
    }
}

} // namespace PMMining
