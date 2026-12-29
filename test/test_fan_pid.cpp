// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_fan_pid.cpp
 * @brief Host tests for the filtered, slew-limited fan PID
 */

#include "thermal/fan_pid.h"
#include "thermal/fan_rpm_limiter.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include "host_test.h"

using PMThermal::FanPid;
using PMThermal::FanPidParams;

static constexpr float kEps = 1e-4f;

/** Gains that make the fan twitch on a sensor that flips by one LSB. */
static FanPidParams oneParams()
{
    FanPidParams params = {};
    params.target_temp_c = 70.0f;
    params.kp = 6.0f;
    params.ki = 0.1f;
    params.kd = 10.0f;
    params.output_min = 50.0f;
    params.output_max = 100.0f;
    params.dt_s = 1.0f;
    return params;
}

/**
 * First-order heatsink: settles at 100 - 0.4 * fan degrees C (70 C at 75 %),
 * 60 s time constant. The sensor reads whole degrees with a little
 * deterministic noise, like the SiC450, so the reading dithers by one LSB.
 */
struct Plant
{
    float temperature_c = 70.0f;
    uint32_t lcg = 12345U;

    float sense()
    {
        lcg = (lcg * 1103515245U) + 12345U;
        const float noise = (static_cast<float>((lcg >> 16) & 0x7FFFU) / 32767.0f - 0.5f) * 1.4f;
        return std::round(temperature_c + noise);
    }

    void advance(float fan_pct)
    {
        const float settle_c = 100.0f - (0.4f * fan_pct);
        temperature_c += (settle_c - temperature_c) / 60.0f;
    }
};

/** Runs the closed loop for @p cycles; records the integer duty commanded. */
static void runLoop(FanPid &pid, Plant &plant, const FanPidParams &params, int cycles,
                    int *duty_out)
{
    for (int i = 0; i < cycles; ++i)
    {
        const float out = pid.step(plant.sense(), params);
        const int duty = static_cast<int>(std::lround(out));
        if (duty_out != nullptr)
        {
            duty_out[i] = duty;
        }
        plant.advance(static_cast<float>(duty));
    }
}

TEST(closed_loop_with_lsb_dither_is_smooth)
{
    FanPid pid(50.0f);
    Plant plant;
    const FanPidParams params = oneParams();
    runLoop(pid, plant, params, 900, nullptr); // settle

    static int duty[600];
    runLoop(pid, plant, params, 600, duty);

    int max_step = 0;
    int max_window_p2p = 0;
    for (int i = 1; i < 600; ++i)
    {
        max_step = std::max(max_step, std::abs(duty[i] - duty[i - 1]));
    }
    for (int i = 0; i + 30 <= 600; i += 30)
    {
        const int hi = *std::max_element(&duty[i], &duty[i + 30]);
        const int lo = *std::min_element(&duty[i], &duty[i + 30]);
        max_window_p2p = std::max(max_window_p2p, hi - lo);
    }
    std::printf("  max step %d, max p2p/30 s %d, T %.2f C\n", max_step, max_window_p2p,
                static_cast<double>(plant.temperature_c));
    ASSERT_TRUE(max_step <= 2);
    ASSERT_TRUE(max_window_p2p <= 6);
    ASSERT_TRUE(std::fabs(plant.temperature_c - params.target_temp_c) <= 1.0f);
}

TEST(rise_is_slew_limited)
{
    FanPid pid(50.0f);
    const FanPidParams params = oneParams();
    float previous = pid.output();
    for (int i = 0; i < 120; ++i)
    {
        const float out = pid.step(85.0f, params);
        ASSERT_TRUE(out - previous <= FanPid::SLEW_UP_PCT_PER_S * params.dt_s + kEps);
        ASSERT_TRUE(out <= params.output_max + kEps);
        previous = out;
    }
    ASSERT_TRUE(std::fabs(previous - params.output_max) < kEps);
}

TEST(no_windup_after_long_saturation)
{
    FanPid pid(50.0f);
    const FanPidParams params = oneParams();
    for (int i = 0; i < 600; ++i)
    {
        (void)pid.step(90.0f, params);
    }
    ASSERT_TRUE(std::fabs(pid.output() - params.output_max) < kEps);

    // Well below target: the fan has to start down as soon as the filtered
    // error turns negative, not after unwinding ten minutes of integral.
    int first_fall = -1;
    for (int i = 0; i < 200; ++i)
    {
        const float before = pid.output();
        const float out = pid.step(60.0f, params);
        ASSERT_TRUE(before - out <= FanPid::SLEW_DOWN_PCT_PER_S * params.dt_s + kEps);
        if ((first_fall < 0) && (out < params.output_max - kEps))
        {
            first_fall = i;
        }
    }
    ASSERT_TRUE((first_fall >= 0) && (first_fall < 20));
    ASSERT_TRUE(std::fabs(pid.output() - params.output_min) < kEps);
}

TEST(hold_then_ramps_down_from_max)
{
    FanPid pid(60.0f);
    const FanPidParams params = oneParams();
    for (int i = 0; i < 10; ++i)
    {
        pid.hold(101.0f, params.output_max, params.dt_s);
    }
    ASSERT_TRUE(std::fabs(pid.output() - params.output_max) < kEps);
    const float out = pid.step(95.0f, params);
    ASSERT_TRUE(params.output_max - out <= FanPid::SLEW_DOWN_PCT_PER_S * params.dt_s + kEps);
}

TEST(reset_keeps_output_continuous)
{
    FanPid pid(50.0f);
    const FanPidParams params = oneParams();
    pid.reset(73.0f);
    const float out = pid.step(params.target_temp_c, params);
    ASSERT_TRUE(std::fabs(out - 73.0f) <= FanPid::SLEW_DOWN_PCT_PER_S * params.dt_s + kEps);
}

TEST(warm_up_leaves_the_floor_promptly)
{
    // Boot: fan at its floor, die below target, then crossing it. The fan
    // must start rising as soon as the filtered error turns positive, not
    // after the integral has climbed through the whole floor.
    FanPid pid(50.0f);
    const FanPidParams params = oneParams();
    for (int i = 0; i < 300; ++i)
    {
        ASSERT_TRUE(std::fabs(pid.step(60.0f, params) - params.output_min) < kEps);
    }
    int first_rise = -1;
    for (int i = 0; i < 120; ++i)
    {
        if (pid.step(72.0f, params) > params.output_min + kEps)
        {
            first_rise = i;
            break;
        }
    }
    ASSERT_TRUE((first_rise >= 0) && (first_rise < 15));
}

TEST(retune_ki_does_not_move_the_fan)
{
    FanPid pid(50.0f);
    Plant plant;
    FanPidParams params = oneParams();
    runLoop(pid, plant, params, 900, nullptr);
    const float before = pid.output();

    pid.rescaleIntegral(params.ki, 0.2f);
    params.ki = 0.2f;
    static int duty[60];
    runLoop(pid, plant, params, 60, duty);
    for (int i = 0; i < 60; ++i)
    {
        ASSERT_TRUE(std::fabs(static_cast<float>(duty[i]) - before) <= 4.0f);
    }
}

TEST(output_stays_within_bounds)
{
    FanPid pid(50.0f);
    FanPidParams params = oneParams();
    uint32_t lcg = 7U;
    for (int i = 0; i < 2000; ++i)
    {
        lcg = (lcg * 1103515245U) + 12345U;
        const float temp = 40.0f + static_cast<float>((lcg >> 16) % 60U);
        const float out = pid.step(temp, params);
        ASSERT_TRUE((out >= params.output_min - kEps) && (out <= params.output_max + kEps));
    }

    // Pinned fan (min == max): the PID has no say.
    params.output_min = 80.0f;
    params.output_max = 80.0f;
    for (int i = 0; i < 10; ++i)
    {
        ASSERT_TRUE(std::fabs(pid.step(95.0f, params) - 80.0f) < kEps);
    }
}

// FanRpmLimiter

TEST(the_limiter_learns_each_fans_own_ratio_and_rounds_down)
{
    PMThermal::FanRpmLimiter limiter;
    ASSERT_EQ(limiter.limitPercent(100U), 100U); // no cap
    limiter.setCap(2100U, 3300U);
    ASSERT_EQ(limiter.limitPercent(100U), 63U); // nothing measured: 33 RPM per percent
    for (int i = 0; i < 20; i++)
    {
        limiter.sample(static_cast<uint8_t>(70 + (i % 2)), static_cast<uint16_t>((70 + (i % 2)) * 40));
    }
    ASSERT_EQ(limiter.limitPercent(100U), 51U); // a faster fan: 2,079 / 40, rounded down
    ASSERT_EQ(limiter.limitPercent(45U), 45U);  // the configured maximum still holds
}

TEST(the_limiter_ignores_a_moving_duty_a_stall_and_a_missing_tach)
{
    PMThermal::FanRpmLimiter limiter;
    limiter.setCap(2100U, 3300U);
    for (int i = 0; i < 20; i++)
    {
        limiter.sample(static_cast<uint8_t>(40 + (3 * i)), 3000U); // the rotor lags the duty
    }
    for (int i = 0; i < 20; i++)
    {
        limiter.sample(80U, 0U);
    }
    ASSERT_EQ(limiter.limitPercent(100U), 63U);
}

PM_HOST_TEST_MAIN()
