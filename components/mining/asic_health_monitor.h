// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_health_monitor.h
 * @brief Runs the ASIC health ladder: the 5 s tick, the chain readings, the fault and
 *        boot-record writes, and the re-init requests from failing frequency changes or
 *        commands
 *
 * Owned by value by MiningCoordinator. PMCore::AsicHealthPolicy decides every recovery step; this
 * class feeds it the chain's readings and reports what it found (docs/ERROR_HANDLING.md, ASIC). The
 * coordinator keeps the mutex-protected flags (restart request, reboot request), the heavy-path
 * claim and the re-init itself. Poll task only, except noteFrequencyChange() (any task, through
 * adjustFrequency()) and the two hardware-error reads; those use atomics, as the coordinator's
 * members did.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"
#include "core/asic_health_policy.h"
#include "esp_err.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace PMMining
{

class AsicHealthMonitor
{
  public:
    /// How often the ladder ticks on mine_results.
    static constexpr uint32_t kTickMs = 5000U;
    /// Consecutive failed frequency changes that ask for an L1 re-init.
    static constexpr uint8_t kFreqFailuresBeforeReinit = 3U;
    /// Consecutive command timeouts that ask for an L1 re-init.
    static constexpr uint32_t kCmdTimeoutsBeforeReinit = 5U;
    /// A chip that stops again within this long of its re-init was not brought back by it...
    static constexpr uint32_t kStoppedAgainS = 90U;
    /// ...and after this many of those in a row the ladder's own windows take over.
    static constexpr uint32_t kStoppedReinits = 3U;
    /// A dropped-results report clears after this long without a new drop.
    static constexpr uint32_t kResultsDroppedClearS = 60U;

    /// True when kTickMs have passed since the last tick; stamps this one.
    bool tickDue(uint64_t now_ms);

    /**
     * @brief One health tick
     *
     * "Restart mining" first when @p restart_requested, then the chain's readings, the
     * ladder, a pending L1 re-init request (only while mining and when the ladder asks
     * for nothing), the hashrate, hardware-error, command-timeout and dropped-result
     * reports, and the recovery-reboot count after a stable stretch.
     *
     * @param sample now_s, mining and valid_nonces as the coordinator saw them; the
     *        chain's readings are added here
     * @return The step to execute (NONE most of the time)
     */
    PMCore::AsicHealthAction evaluate(PMCore::AsicHealthSample sample, bool restart_requested,
                                      PMAsic::IAsicDriver *const *asics, size_t asic_count);

    /// L3: log the reboot request; the coordinator flags it for the stats task.
    void reportRebootRequest() const;
    /// L4: log and raise asic_recovery_exhausted; the coordinator holds the gate.
    void reportLatch() const;
    /// The level a re-init is logged as: the ladder's, or L1 (L2 with a rail cycle) for
    /// a re-init asked outside it.
    unsigned int reinitLevel(bool cycle_vr) const;
    /// A maintenance or recovery re-init finished: tell the policy, report a failure.
    void noteReinitResult(esp_err_t err, const char *what, uint64_t end_ms);
    /// A gate arm brought the rail up: a grace period starts.
    void noteArmed(uint32_t now_s);

    /**
     * @brief A frequency change finished (refusals for the gate or maintenance are not
     *        passed here)
     *
     * Success clears asic_frequency_set_failed; each failure raises it, and
     * kFreqFailuresBeforeReinit in a row ask for an L1 re-init.
     */
    void noteFrequencyChange(uint32_t freq_mhz, esp_err_t err);

    /// Sum of every ASIC driver's hardware-error counter, from the last tick.
    uint32_t hardwareErrorCount() const
    {
        return hw_errors_total_.load(std::memory_order_relaxed);
    }
    /// Hardware errors / (errors + verified nonces) of the last judged window, %; -1 none yet.
    int32_t hardwareErrorPct() const
    {
        return hw_error_pct_.load(std::memory_order_relaxed);
    }

    /// Re-inits asked for because a chip had stopped hashing, since boot.
    uint32_t stoppedChipRestarts() const
    {
        return stopped_restarts_.load(std::memory_order_relaxed);
    }

  private:
    /// A chip stopped (IAsicDriver::hasStoppedHashing()): ask for a re-init, once per stop.
    void noteStoppedChip(bool stopped, uint32_t now_s);

    PMCore::AsicHealthPolicy policy_;
    bool stopped_seen_ = false;
    uint32_t last_stopped_s_ = 0U;   ///< 0 = none yet
    uint32_t stopped_in_a_row_ = 0U;
    std::atomic<uint32_t> stopped_restarts_{0U};
    uint64_t last_tick_ms_ = 0U;
    uint32_t results_dropped_seen_ = 0U;
    uint32_t last_drop_s_ = 0U; ///< 0 = no recent drop
    std::atomic<uint32_t> hw_errors_total_{0U};
    std::atomic<int32_t> hw_error_pct_{-1};
    std::atomic<uint8_t> freq_failures_{0U};
    std::atomic<bool> reinit_requested_{false};
};

} // namespace PMMining
