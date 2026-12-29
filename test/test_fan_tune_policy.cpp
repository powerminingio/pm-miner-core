// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_fan_tune_policy.cpp
 * @brief Host tests for the fan tune
 *
 * The policy runs against a simulated unit: a chip whose needed voltage rises with its clock,
 * a heatsink with a slow time constant, a fan that holds the target up to its limit, and a
 * governor that pulls the clock back at 95 C. Pinned: it settles with the fan at its limit
 * and the target held; a weak chip gets voltage and ends at a lower clock; a rail raised by
 * the old autotune comes down; a cold start does not overshoot; a warmer room moves a settled
 * point and it settles again; no endless hunting; no move while the governor holds the clock;
 * a lapse, a mode switch or a chip that fails at once starts again; only a settled point is
 * saved.
 */

#include "fan_tune_policy.h"
#include "host_test.h"

#include <algorithm>
#include <cmath>

using namespace PMCore;

namespace
{

/// A small cube: 22 W carries 63 C over the room at full fan.
struct Unit
{
    float room_c = 23.0f;
    float need_mv_at_620 = 332.0f; ///< voltage for quality 0.991 at 620 MHz
    uint8_t limit_pct = 100U;
    float slowest = 50.0f; ///< the minimum duty
    uint32_t mode = 1U;
    uint32_t preset_mhz = 620U;
    uint32_t preset_mv = 336U;
    uint32_t clock_mhz = 620U;
    uint32_t voltage_mv = 336U;
    bool hashing = true;
    bool silent = false; ///< the chip stopped reporting: no quality reading
    bool failed = false; ///< the chip hashes on, nearly every hash wrong

    float temp_c = 23.0f;
    float fan = 50.0f;
    uint32_t held_mhz = 0U;      ///< taken off by the governor
    uint32_t power_max_mhz = 0U; ///< the PD budget's clock; 0 = not in the way
    bool warning = false;
    int governor_s = 0;
    int moves = 0;
    int moves_while_held = 0;
    int saves = 0;
    uint32_t saved_mhz = 0U;
    uint32_t saved_mv = 0U;
    float hottest_c = 0.0f;
    FanTunePolicy policy;

    Unit()
    {
        policy.configure({6U, 2U, 360U, 0.991f});
    }

    uint32_t live() const
    {
        return clock_mhz - held_mhz;
    }
    float watts() const
    {
        const float v = static_cast<float>(voltage_mv) / 336.0f;
        return hashing ? (22.0f * (static_cast<float>(live()) / 620.0f) * v * v) : 1.0f;
    }
    float quality() const
    {
        const float need = need_mv_at_620 + ((static_cast<float>(live()) - 620.0f) * 0.08f);
        const float spare = static_cast<float>(voltage_mv) - need;
        return std::min(0.9988f, 0.991f + (spare * ((spare > 0.0f) ? 0.0022f : 0.004f)));
    }

    /// 10 MHz every 5 s while the warning (95 C, off below 92) or the power budget asks for
    /// it; back 10 MHz every 30 s once neither does. A power hold that would return stays.
    void governor()
    {
        warning = (temp_c >= 95.0f) || (warning && (temp_c >= 92.0f));
        const bool power = (power_max_mhz != 0U) && (live() > power_max_mhz);
        governor_s++;
        if ((warning || power) && (governor_s >= 5))
        {
            held_mhz += 10U;
            governor_s = 0;
        }
        else if (!warning && !power && (held_mhz > 0U) && (governor_s >= 30) &&
                 ((power_max_mhz == 0U) || ((live() + 10U) <= power_max_mhz)))
        {
            held_mhz -= std::min(10U, held_mhz);
            governor_s = 0;
        }
    }

    void second()
    {
        // Heatsink: 240 s time constant; cooling grows with fan speed to the power 0.7.
        const float rise = watts() * (63.0f / 22.0f) * std::pow(100.0f / fan, 0.7f);
        temp_c += ((room_c + rise) - temp_c) / 240.0f;
        hottest_c = std::max(hottest_c, temp_c);
        const float ask = fan + ((temp_c - 85.0f) * 0.5f);
        fan += std::max(-1.0f, std::min(2.0f, ask - fan));
        fan = std::min(static_cast<float>(limit_pct), std::max(slowest, fan));
        governor();

        FanTuneInputs in = {};
        in.hashing = hashing;
        in.mode_index = mode;
        in.preset_mhz = preset_mhz;
        in.preset_mv = preset_mv;
        in.clock_mhz = clock_mhz;
        in.voltage_mv = voltage_mv;
        in.live_mhz = live();
        in.quality = silent ? -1.0f : (failed ? 0.02f : quality());
        in.heat = {true, std::round(temp_c), 85.0f, static_cast<uint8_t>(std::lround(fan)),
                   limit_pct, 0U, 0U};
        const FanTuneStep step = policy.tick(in);
        if (step.move)
        {
            moves++;
            moves_while_held += (held_mhz != 0U) ? 1 : 0;
            if (step.clock_mhz != clock_mhz)
            {
                held_mhz = 0U; // more than a step from the governor's own: its new base
            }
            clock_mhz = step.clock_mhz;
            voltage_mv = step.voltage_mv;
        }
        if (step.save)
        {
            saves++;
            saved_mhz = clock_mhz;
            saved_mv = voltage_mv;
            policy.saved(true);
        }
    }

    void run(int seconds)
    {
        for (int i = 0; i < seconds; i++)
        {
            second();
        }
    }
    /// Seconds until settled, or -1.
    int settle(int max_s)
    {
        for (int i = 1; i <= max_s; i++)
        {
            second();
            if (policy.status().state == FanTuneState::SETTLED)
            {
                return i;
            }
        }
        return -1;
    }
};

constexpr int kHour = 3600;

} // namespace

TEST(a_good_chip_settles_at_its_cap_holding_the_target)
{
    Unit unit;
    const int took = unit.settle(3 * kHour);
    std::printf("  settled in %d min at %u MHz %u mV, %.1f C, fan %.0f %%, %d moves\n", took / 60,
                static_cast<unsigned>(unit.clock_mhz), static_cast<unsigned>(unit.voltage_mv),
                static_cast<double>(unit.temp_c), static_cast<double>(unit.fan), unit.moves);
    ASSERT_TRUE(took > 0);
    ASSERT_TRUE(std::fabs(unit.temp_c - 85.0f) <= 2.0f);
    ASSERT_TRUE(unit.fan >= 95.0f);
    ASSERT_TRUE(unit.quality() >= 0.991f);
    ASSERT_TRUE(unit.voltage_mv < 336U); // it had voltage to give
    ASSERT_TRUE(unit.hottest_c < 95.0f);
}

TEST(quiet_settles_under_its_lower_fan_limit)
{
    Unit unit;
    unit.limit_pct = 65U;
    unit.mode = 0U;
    unit.preset_mhz = unit.clock_mhz = 430U;
    unit.preset_mv = unit.voltage_mv = 330U;
    const int took = unit.settle(3 * kHour);
    std::printf("  settled in %d min at %u MHz %u mV, %.1f C, fan %.0f %%\n", took / 60,
                static_cast<unsigned>(unit.clock_mhz), static_cast<unsigned>(unit.voltage_mv),
                static_cast<double>(unit.temp_c), static_cast<double>(unit.fan));
    ASSERT_TRUE(took > 0);
    ASSERT_TRUE(unit.fan <= 65.0f);
    ASSERT_TRUE(unit.fan >= 60.0f);
    ASSERT_TRUE(unit.clock_mhz > 430U);
}

// bitcube.local in Quiet: 2,100 RPM is 41 % duty, under the 50 % minimum, so the fan sits at its
// limit at any temperature. A cool zone is room all the same.
TEST(a_limit_below_the_minimum_duty_still_finds_the_room)
{
    Unit unit;
    unit.limit_pct = 41U;
    unit.mode = 0U;
    unit.preset_mhz = unit.clock_mhz = 300U; // far less heat than 41 % carries
    unit.preset_mv = unit.voltage_mv = 330U;
    ASSERT_TRUE(unit.settle(4 * kHour) > 0);
    ASSERT_TRUE(unit.clock_mhz > 300U);
    ASSERT_TRUE(std::fabs(unit.temp_c - 85.0f) <= 3.0f);
    ASSERT_TRUE(unit.fan <= 41.0f);
}

TEST(a_weak_chip_gets_voltage_and_ends_lower)
{
    Unit good;
    ASSERT_TRUE(good.settle(3 * kHour) > 0);
    Unit weak;
    weak.need_mv_at_620 = 344.0f;
    const int took = weak.settle(4 * kHour);
    std::printf("  weak chip: %d min, %u MHz %u mV, %.1f C\n", took / 60,
                static_cast<unsigned>(weak.clock_mhz), static_cast<unsigned>(weak.voltage_mv),
                static_cast<double>(weak.temp_c));
    ASSERT_TRUE(took > 0);
    ASSERT_TRUE(weak.quality() >= 0.991f);
    ASSERT_TRUE(weak.voltage_mv > good.voltage_mv);
    ASSERT_TRUE(weak.clock_mhz < good.clock_mhz);
}

TEST(a_high_start_voltage_comes_down)
{
    Unit unit;
    unit.voltage_mv = 352U; // as the raise-only autotune could leave it
    ASSERT_TRUE(unit.settle(4 * kHour) > 0);
    ASSERT_TRUE(unit.voltage_mv <= 340U);
}

TEST(a_settled_unit_follows_the_room_and_does_not_hunt)
{
    Unit unit;
    ASSERT_TRUE(unit.settle(3 * kHour) > 0);
    const uint32_t cool_clock = unit.clock_mhz;
    const int settled_moves = unit.moves;
    unit.run(6 * kHour);
    ASSERT_TRUE((unit.moves - settled_moves) <= 2); // a steady room: it stays put

    unit.room_c = 31.0f;
    unit.run(3 * kHour);
    ASSERT_TRUE(unit.clock_mhz < cool_clock);
    ASSERT_TRUE(std::fabs(unit.temp_c - 85.0f) <= 2.0f);
    ASSERT_TRUE(unit.hottest_c < 95.0f);
    const int warm_moves = unit.moves;
    unit.run(6 * kHour);
    ASSERT_TRUE((unit.moves - warm_moves) <= 2);

    unit.room_c = 23.0f; // and back up
    unit.run(3 * kHour);
    ASSERT_TRUE(unit.clock_mhz + 18U >= cool_clock);
}

TEST(a_cold_start_at_the_saved_point_does_not_overshoot)
{
    Unit unit;
    ASSERT_TRUE(unit.settle(3 * kHour) > 0);
    Unit rebooted;
    rebooted.clock_mhz = unit.clock_mhz;
    rebooted.voltage_mv = unit.voltage_mv;
    rebooted.run(2 * kHour);
    ASSERT_TRUE(rebooted.clock_mhz <= (unit.clock_mhz + 12U));
    ASSERT_TRUE(rebooted.hottest_c < 89.0f);
}

TEST(no_move_while_the_governor_holds_the_clock_then_a_lower_one)
{
    Unit unit;
    unit.clock_mhz = unit.preset_mhz = 740U; // far too much heat
    unit.temp_c = 90.0f;
    unit.fan = 100.0f;
    unit.run(4 * kHour);
    ASSERT_EQ(unit.moves_while_held, 0);
    ASSERT_TRUE(unit.clock_mhz < 740U);
    ASSERT_TRUE(std::fabs(unit.temp_c - 85.0f) <= 2.0f);
}

// The PD budget never lets go of a clock that does not fit: waiting for it would end the tune.
TEST(a_governor_hold_that_stays_is_adopted)
{
    Unit unit;
    unit.room_c = 10.0f;        // plenty of cooling
    unit.power_max_mhz = 600U;  // but the charger gives no more than this
    unit.run(3 * kHour);
    ASSERT_TRUE(unit.clock_mhz <= 600U);
    ASSERT_TRUE(unit.clock_mhz >= 560U);
    ASSERT_EQ(unit.held_mhz, 0U);
    const int moves = unit.moves;
    unit.run(6 * kHour);
    ASSERT_TRUE((unit.moves - moves) <= 1); // it does not climb back into the limit
}

TEST(a_chip_at_the_voltage_ceiling_gives_up_clock)
{
    Unit unit;
    unit.need_mv_at_620 = 366.0f; // more than the 360 mV ceiling at 620 MHz
    unit.room_c = 5.0f;           // heat is not what stops it
    unit.run(6 * kHour);
    ASSERT_TRUE(unit.voltage_mv <= 360U);
    ASSERT_TRUE(unit.clock_mhz < 620U);
    ASSERT_TRUE(unit.quality() >= 0.990f);
}

TEST(a_settled_point_is_saved_once_and_again_only_when_it_moved)
{
    Unit unit;
    const int took = unit.settle(3 * kHour);
    ASSERT_TRUE(took > 0);
    ASSERT_EQ(unit.saves, 0);
    unit.run(10);
    ASSERT_EQ(unit.saves, 1);
    ASSERT_EQ(unit.saved_mhz, unit.clock_mhz);
    ASSERT_EQ(unit.saved_mv, unit.voltage_mv);
    unit.room_c = 31.0f;
    unit.run(6 * kHour);
    ASSERT_TRUE((unit.saves >= 2) && (unit.saves <= 4)); // at most once an hour
    ASSERT_EQ(unit.saved_mhz, unit.clock_mhz);
}

TEST(a_lapse_and_a_mode_switch_start_new_windows)
{
    Unit unit;
    ASSERT_TRUE(unit.settle(3 * kHour) > 0);
    const int moves = unit.moves;
    unit.hashing = false;
    unit.run(600); // cools: must not read as room
    unit.hashing = true;
    unit.run(170);
    ASSERT_EQ(unit.moves, moves);
    unit.mode = 0U;
    unit.second();
    ASSERT_TRUE(unit.policy.status().state == FanTuneState::TUNING);
}

// bitcube-3: the chip stopped hashing and the tune raised its clock, cool as it was.
TEST(a_chip_that_reports_nothing_is_never_moved)
{
    Unit unit;
    unit.silent = true;
    unit.run(2 * kHour);
    ASSERT_EQ(unit.moves, 0);
    ASSERT_TRUE(unit.policy.status().state != FanTuneState::SETTLED);
    unit.silent = false;
    ASSERT_TRUE(unit.settle(3 * kHour) > 0);
}

// bitcube-3: every hash came back wrong, the tune read it as a rail too low (+8 mV), and the
// restarted chip ran hot and was saved 24 MHz slower.
TEST(a_chip_that_fails_at_once_is_not_tuned)
{
    Unit unit;
    ASSERT_TRUE(unit.settle(3 * kHour) > 0);
    unit.run(kHour);
    const uint32_t clock_mhz = unit.clock_mhz;
    const uint32_t voltage_mv = unit.voltage_mv;
    const int moves = unit.moves;
    for (int second = 0; second < static_cast<int>(FanTunePolicy::kWindowS); second++)
    {
        unit.run(600 + second); // the failure falls on every second of a window
        unit.failed = true;
        unit.run(40);
        unit.failed = false;
        unit.hashing = false; // the re-init
        unit.run(3);
        unit.hashing = true;
    }
    unit.run(600);
    ASSERT_EQ(unit.moves, moves);
    ASSERT_EQ(unit.clock_mhz, clock_mhz);
    ASSERT_EQ(unit.voltage_mv, voltage_mv);
}

TEST(without_a_clock_or_voltage_step_it_does_nothing)
{
    Unit unit;
    unit.policy.configure({0U, 2U, 360U, 0.991f});
    unit.run(kHour);
    ASSERT_EQ(unit.moves, 0);
    ASSERT_FALSE(unit.policy.status().enabled);
}

TEST(published_samples_read_back_whole)
{
    publishHeatSample({true, 84.5f, 85.0f, 63U, 65U, 2040U, 2100U});
    const HeatSample heat = heatSample();
    ASSERT_TRUE(heat.valid && (heat.temperature_c == 84.5f) && (heat.target_c == 85.0f));
    ASSERT_EQ(heat.fan_pct, 63U);
    ASSERT_EQ(heat.limit_pct, 65U);
    ASSERT_EQ(heat.rpm, 2040U);
    ASSERT_EQ(heat.cap_rpm, 2100U);
    publishFanTuneStatus({true, FanTuneState::SETTLED, HeatState::IN_BAND, 632U, 334U, 0.996f});
    const FanTuneStatus status = fanTuneStatus();
    ASSERT_TRUE(status.enabled && (status.state == FanTuneState::SETTLED) &&
                (status.heat == HeatState::IN_BAND) && (status.quality_mean == 0.996f));
    ASSERT_EQ(status.clock_mhz, 632U);
    ASSERT_EQ(status.voltage_mv, 334U);
    ASSERT_STREQ(fanTuneStateName(status.state), "settled");
    ASSERT_STREQ(heatStateName(status.heat), "in_band");
}

PM_HOST_TEST_MAIN()
