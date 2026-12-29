// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_health_policy.h
 * @brief Watches the hash engines for a collapse and walks the recovery ladder
 *
 * A pure state machine: no FreeRTOS, ESP-IDF or NVS calls, and time is passed
 * in (uptime seconds), so the host tests drive it directly. The mining
 * coordinator ticks it on the result-polling task and executes the action it
 * returns.
 *
 * Policy (docs/ERROR_HANDLING.md, ASIC):
 * - Grace: nothing is judged for 300 s after any arm (boot, hash gate,
 *   maintenance, recovery) or while not mining (no work, gated, maintenance).
 * - Window: 10 min of mining. No new valid nonce in it is "no nonces"; a mean
 *   hashrate below 70 % of nominal is "degraded" (off when nominal is unknown).
 *   A healthy window clears both. The chip only reports nonces at its hit
 *   difficulty, which follows the pool, so "no nonces" also needs at least
 *   kAsicHealthMinExpectedNonces expected at that difficulty: on a high-difficulty
 *   pool the silence is carried over windows until that many were expected.
 * - Ladder, one rung per bad window: L1 re-init, L2 re-init with a VR cycle,
 *   L3 reboot, L4 latch. Boards whose soft reset cannot recover a degraded
 *   chip start at L2. L3 latches instead once 2 recovery reboots happened
 *   without a stable stretch between them. 30 min healthy resets the ladder.
 * - A failed recovery or periodic maintenance retries with a VR cycle after
 *   30 s; the 3rd failure in a row goes to L3.
 * - A latch ends only on restartMining() (the "Restart mining" remedy).
 *
 * Not thread-safe: the caller serialises access.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMCore
{

static constexpr uint32_t kAsicHealthGraceS = 300U;
static constexpr uint32_t kAsicHealthWindowS = 600U;
/// Silence is judged only once this many nonces were expected (a false alarm is e^-10).
static constexpr uint64_t kAsicHealthMinExpectedNonces = 10U;
static constexpr uint32_t kAsicHealthLadderResetS = 1800U;
/// Stable this long and the recovery-reboot count in the boot record clears.
static constexpr uint32_t kAsicHealthRebootForgetS = 6U * 3600U;
static constexpr uint32_t kAsicHealthRetryS = 30U;
static constexpr uint8_t kAsicHealthMaxFailures = 3U;
static constexpr uint8_t kAsicHealthMaxRecoveryReboots = 2U;
/// Degraded below this share of nominal, in percent.
static constexpr uint64_t kAsicHealthDegradedPct = 70U;
/// Hardware-error ratio: errors / (errors + verified nonces) per window of mining.
static constexpr uint32_t kAsicHwErrorWindowS = 60U;
/// Fewer events than this in a window says nothing either way.
static constexpr uint32_t kAsicHwErrorMinEvents = 20U;
static constexpr uint32_t kAsicHwErrorRaisePct = 5U;
static constexpr uint32_t kAsicHwErrorClearPct = 2U;

enum class AsicHealthAction : uint8_t
{
    NONE = 0U,
    REINIT,    ///< L1: reset and re-initialise, rail left on
    REINIT_VR, ///< L2: the same with a hash-rail power cycle
    REBOOT,    ///< L3
    LATCH,     ///< L4: hold hashing until the user restarts mining
};

struct AsicHealthSample
{
    uint32_t now_s;
    bool mining;           ///< Has work, not gated, no maintenance running
    uint64_t hashrate_hps; ///< Raw measured rate (not the post-maintenance hold)
    uint64_t nominal_hps;  ///< Expected rate at the running clock; 0 = unknown
    uint32_t valid_nonces; ///< Running count of nonces that passed host validation
    uint32_t hw_errors;    ///< Running count of driver hardware errors (AsicStats)
    uint32_t hit_difficulty; ///< Difficulty the chips report nonces at; 0 = unknown
};

class AsicHealthPolicy
{
  public:
    AsicHealthPolicy();

    /// Boards whose soft reset cannot recover a degraded chip start the ladder at L2.
    void setStartAtVrCycle(bool start_at_vr_cycle);

    /// Any arm or re-initialisation finished at @p now_s: starts the grace period.
    void onArmed(uint32_t now_s);

    /// Result of a REINIT / REINIT_VR, or of a periodic maintenance.
    void onActionResult(bool ok, uint32_t now_s);

    /// Every few seconds. @p recovery_reboots: from the boot record.
    AsicHealthAction tick(const AsicHealthSample &sample, uint8_t recovery_reboots);

    /// Clears the ladder, the latch and every failure count.
    void restartMining(uint32_t now_s);

    bool noNonces() const;
    bool degraded() const;
    /// Test probe: the coordinator raises ASIC_MAINTENANCE_FAILED from the action result itself.
    bool maintenanceFailed() const;
    bool latched() const;
    /// Last rung taken: 0 (none) to 4 (latched).
    uint8_t level() const;
    /// True once the hash engines have been healthy for @p seconds.
    bool stableFor(uint32_t now_s, uint32_t seconds) const;

    /// Above kAsicHwErrorRaisePct in a window, until one below kAsicHwErrorClearPct.
    bool hwErrorRateHigh() const;
    /// Ratio of the last judged window, in percent; -1 before the first one.
    int32_t hwErrorPct() const;

  private:
    void updateHwErrors(const AsicHealthSample &sample);
    AsicHealthAction escalate(uint8_t recovery_reboots);
    void restartWindow(uint32_t now_s);
    bool judgeSilence(const AsicHealthSample &sample, uint64_t mean_hps);

    bool start_at_vr_cycle_;
    uint8_t level_;
    bool latched_;
    bool no_nonces_;
    bool degraded_;
    bool maintenance_failed_;
    uint8_t consecutive_failures_;
    uint32_t retry_at_s_;     ///< 0: no retry pending
    bool reboot_pending_;     ///< The failure budget is spent
    uint32_t grace_until_s_;
    bool window_open_;
    uint32_t window_start_s_;
    uint64_t hash_sum_;
    uint32_t hash_samples_;
    uint32_t healthy_since_s_; ///< 0 while not known healthy
    uint32_t silent_since_nonces_; ///< Nonce count when the current silence began
    uint64_t silent_expected_milli_; ///< Nonces expected over that silence, x1000
    bool hw_window_open_;
    uint32_t hw_window_start_s_;
    uint32_t hw_window_errors_;
    uint32_t hw_window_nonces_;
    bool hw_high_;
    int32_t hw_pct_;
};

} // namespace PMCore
