// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_asic_health_policy.cpp
 * @brief Host tests for the hash-engine watchdog and recovery ladder
 *
 * The policy is pure with time passed in, so these tests play the mining
 * coordinator: they tick a fake clock every 5 s with a hashrate and a nonce
 * count, execute the actions it asks for, and check the ladder against
 * docs/ERROR_HANDLING.md (ASIC).
 */

#include "core/asic_health_policy.h"

#include <cstdio>
#include "host_test.h"

using namespace PMCore;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
namespace
{

constexpr uint64_t kNominal = 540000000000ULL;
constexpr uint32_t kStepS = 5U;

/// The coordinator side: a clock, a nonce counter and the board's state.
struct Rig
{
    AsicHealthPolicy policy;
    uint32_t now_s = 0U;
    uint32_t nonces = 0U;
    uint8_t recovery_reboots = 0U;
    uint32_t hit_difficulty = 0U;

    /// Ticks until @p seconds pass or an action comes back; returns that action.
    AsicHealthAction run(uint32_t seconds, uint64_t hashrate, bool finding_nonces,
                         bool mining = true)
    {
        const uint32_t end = now_s + seconds;
        while (now_s < end)
        {
            now_s += kStepS;
            if (finding_nonces)
            {
                nonces++;
            }
            const AsicHealthAction action = policy.tick(
                AsicHealthSample{now_s, mining, hashrate, kNominal, nonces, 0U, hit_difficulty},
                recovery_reboots);
            if (action != AsicHealthAction::NONE)
            {
                return action;
            }
        }
        return AsicHealthAction::NONE;
    }

    /// Executes a re-init that works.
    void reinitOk()
    {
        policy.onActionResult(true, now_s);
        policy.onArmed(now_s);
    }
};

constexpr uint32_t kDetectS = kAsicHealthGraceS + kAsicHealthWindowS + 2U * kStepS;

} // namespace

/// Ticks every 5 s for @p seconds with @p nonces_per_step / @p errors_per_step.
static void runHw(AsicHealthPolicy &policy, uint32_t &now_s, uint32_t &nonces, uint32_t &errors,
                  uint32_t seconds, uint32_t nonces_per_step, uint32_t errors_per_step)
{
    const uint32_t end = now_s + seconds;
    while (now_s < end)
    {
        now_s += kStepS;
        nonces += nonces_per_step;
        errors += errors_per_step;
        (void)policy.tick(AsicHealthSample{now_s, true, kNominal, kNominal, nonces, errors}, 0U);
    }
}

TEST(hw_error_ratio_raises_above_5_and_clears_below_2_percent)
{
    AsicHealthPolicy policy;
    uint32_t now_s = 0U;
    uint32_t nonces = 0U;
    uint32_t errors = 0U;
    // Grace, then clean windows.
    runHw(policy, now_s, nonces, errors, kAsicHealthGraceS + 3U * kAsicHwErrorWindowS, 10U, 0U);
    ASSERT_TRUE(!policy.hwErrorRateHigh());
    ASSERT_EQ(policy.hwErrorPct(), 0);
    // 1 error per 10 nonces: ~9 %.
    runHw(policy, now_s, nonces, errors, 2U * kAsicHwErrorWindowS, 10U, 1U);
    ASSERT_TRUE(policy.hwErrorRateHigh());
    // 3 % sits between the thresholds: the verdict holds.
    runHw(policy, now_s, nonces, errors, 2U * kAsicHwErrorWindowS, 32U, 1U);
    ASSERT_TRUE(policy.hwErrorRateHigh());
    // Clean again: clears.
    runHw(policy, now_s, nonces, errors, 2U * kAsicHwErrorWindowS, 10U, 0U);
    ASSERT_TRUE(!policy.hwErrorRateHigh());
}

TEST(hw_error_ratio_needs_enough_events_and_ignores_counter_resets)
{
    AsicHealthPolicy policy;
    uint32_t now_s = 0U;
    uint32_t nonces = 0U;
    uint32_t errors = 0U;
    runHw(policy, now_s, nonces, errors, kAsicHealthGraceS + kAsicHwErrorWindowS, 0U, 0U);
    // 12 events a window, all errors: too few to judge.
    runHw(policy, now_s, nonces, errors, 3U * kAsicHwErrorWindowS, 0U, 1U);
    ASSERT_TRUE(!policy.hwErrorRateHigh());
    ASSERT_EQ(policy.hwErrorPct(), -1);
    // A driver re-init zeroes its counter: not a wrap to billions of errors.
    errors = 0U;
    runHw(policy, now_s, nonces, errors, 3U * kAsicHwErrorWindowS, 10U, 0U);
    ASSERT_TRUE(!policy.hwErrorRateHigh());
}

TEST(healthy_miner_never_acts)
{
    Rig rig;
    ASSERT_EQ(rig.run(4U * 3600U, kNominal, true), AsicHealthAction::NONE);
    ASSERT_TRUE(!rig.policy.noNonces());
    ASSERT_TRUE(!rig.policy.degraded());
    ASSERT_TRUE(rig.policy.stableFor(rig.now_s, 3U * 3600U));
}

TEST(a_high_hit_difficulty_is_not_read_as_no_nonces)
{
    // OCEAN at 262,144 on a 540 GH/s Bitcube: one nonce every ~35 min. The old
    // check re-initialised the chip after one silent 10 min window.
    Rig rig;
    rig.hit_difficulty = 262144U;
    ASSERT_EQ(rig.run(kAsicHealthGraceS + 3600U, kNominal, false), AsicHealthAction::NONE);
    ASSERT_TRUE(!rig.policy.noNonces());
    // A nonce ends the silence; the count of expected ones starts again.
    ASSERT_EQ(rig.run(kStepS, kNominal, true), AsicHealthAction::NONE);
    ASSERT_EQ(rig.run(3U * 3600U, kNominal, false), AsicHealthAction::NONE);
    ASSERT_TRUE(!rig.policy.noNonces());
}

TEST(a_dead_chip_on_a_high_hit_difficulty_is_found_once_10_nonces_were_due)
{
    Rig rig;
    rig.hit_difficulty = 262144U;
    // 10 x 262144 x 2^32 / 540 GH/s = 20,852 s, judged at the next window end.
    const uint64_t due_s = (kAsicHealthMinExpectedNonces * 262144ULL * 4294967296ULL) / kNominal;
    ASSERT_EQ(rig.run(kAsicHealthGraceS + static_cast<uint32_t>(due_s) - kAsicHealthWindowS,
                      kNominal, false),
              AsicHealthAction::NONE);
    ASSERT_EQ(rig.run(2U * kAsicHealthWindowS + 2U * kStepS, kNominal, false),
              AsicHealthAction::REINIT);
    ASSERT_TRUE(rig.policy.noNonces());
}

TEST(a_low_hit_difficulty_still_judges_one_window)
{
    // 2048 on 540 GH/s: ~37 nonces expected in 10 min, so one silent window is enough.
    Rig rig;
    rig.hit_difficulty = 2048U;
    ASSERT_EQ(rig.run(kDetectS, kNominal, false), AsicHealthAction::REINIT);
    ASSERT_TRUE(rig.policy.noNonces());
}

TEST(no_nonces_walks_the_ladder)
{
    Rig rig;
    // Nothing judged inside the grace period plus one window.
    ASSERT_EQ(rig.run(kAsicHealthGraceS + kAsicHealthWindowS - kStepS, kNominal, false),
              AsicHealthAction::NONE);
    ASSERT_EQ(rig.run(kDetectS, kNominal, false), AsicHealthAction::REINIT);
    ASSERT_TRUE(rig.policy.noNonces());
    rig.reinitOk();
    ASSERT_EQ(rig.run(kDetectS, kNominal, false), AsicHealthAction::REINIT_VR);
    rig.reinitOk();
    ASSERT_EQ(rig.run(kDetectS, kNominal, false), AsicHealthAction::REBOOT);
    ASSERT_EQ(rig.policy.level(), 3U);
}

TEST(two_recovery_reboots_latch_instead)
{
    Rig rig;
    rig.recovery_reboots = kAsicHealthMaxRecoveryReboots;
    ASSERT_EQ(rig.run(kDetectS, kNominal, false), AsicHealthAction::REINIT);
    rig.reinitOk();
    ASSERT_EQ(rig.run(kDetectS, kNominal, false), AsicHealthAction::REINIT_VR);
    rig.reinitOk();
    ASSERT_EQ(rig.run(kDetectS, kNominal, false), AsicHealthAction::LATCH);
    ASSERT_TRUE(rig.policy.latched());
    // Latched: nothing more until the user restarts mining.
    ASSERT_EQ(rig.run(3600U, kNominal, false), AsicHealthAction::NONE);
    rig.policy.restartMining(rig.now_s);
    ASSERT_TRUE(!rig.policy.latched());
    ASSERT_EQ(rig.policy.level(), 0U);
}

TEST(degraded_below_70_percent_only)
{
    Rig rig;
    ASSERT_EQ(rig.run(3U * kDetectS, (kNominal * 72U) / 100U, true), AsicHealthAction::NONE);
    ASSERT_EQ(rig.run(kDetectS, kNominal / 8U, true), AsicHealthAction::REINIT);
    ASSERT_TRUE(rig.policy.degraded());
    ASSERT_TRUE(!rig.policy.noNonces());
    rig.reinitOk();
    // Back at full rate: the next window clears the fault.
    ASSERT_EQ(rig.run(kDetectS, kNominal, true), AsicHealthAction::NONE);
    ASSERT_TRUE(!rig.policy.degraded());
}

TEST(not_mining_is_never_judged)
{
    Rig rig;
    ASSERT_EQ(rig.run(4U * 3600U, 0U, false, false), AsicHealthAction::NONE);
    ASSERT_TRUE(!rig.policy.noNonces());
}

TEST(vr_cycle_boards_start_at_l2)
{
    Rig rig;
    rig.policy.setStartAtVrCycle(true);
    ASSERT_EQ(rig.run(kDetectS, kNominal / 2U, true), AsicHealthAction::REINIT_VR);
    ASSERT_EQ(rig.policy.level(), 2U);
}

TEST(healthy_half_hour_resets_the_ladder)
{
    Rig rig;
    ASSERT_EQ(rig.run(kDetectS, kNominal, false), AsicHealthAction::REINIT);
    rig.reinitOk();
    ASSERT_EQ(rig.run(kAsicHealthGraceS + kAsicHealthLadderResetS + kAsicHealthWindowS, kNominal,
                      true),
              AsicHealthAction::NONE);
    ASSERT_EQ(rig.policy.level(), 0U);
    ASSERT_EQ(rig.run(kDetectS, kNominal, false), AsicHealthAction::REINIT);
}

TEST(failed_recovery_retries_then_reboots)
{
    Rig rig;
    ASSERT_EQ(rig.run(kDetectS, kNominal, false), AsicHealthAction::REINIT);
    for (uint8_t attempt = 1U; attempt < kAsicHealthMaxFailures; attempt++)
    {
        rig.policy.onActionResult(false, rig.now_s);
        ASSERT_TRUE(rig.policy.maintenanceFailed());
        ASSERT_EQ(rig.run(kAsicHealthRetryS - kStepS, kNominal, false), AsicHealthAction::NONE);
        ASSERT_EQ(rig.run(kStepS, kNominal, false), AsicHealthAction::REINIT_VR);
    }
    rig.policy.onActionResult(false, rig.now_s);
    ASSERT_EQ(rig.run(kStepS, kNominal, false), AsicHealthAction::REBOOT);
}

TEST(success_resets_the_failure_count)
{
    Rig rig;
    rig.policy.onActionResult(false, rig.now_s);
    rig.policy.onActionResult(false, rig.now_s);
    rig.policy.onActionResult(true, rig.now_s);
    ASSERT_TRUE(!rig.policy.maintenanceFailed());
    rig.policy.onActionResult(false, rig.now_s);
    ASSERT_EQ(rig.run(kAsicHealthRetryS, kNominal, true), AsicHealthAction::REINIT_VR);
}

PM_HOST_TEST_MAIN()
