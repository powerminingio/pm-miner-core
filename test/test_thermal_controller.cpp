// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_thermal_controller.cpp
 * @brief Host tests for ThermalController::monitorCycle (escalation, fail-safe, sensor health,
 *        show fan)
 *
 * Rules pinned:
 *  - one hot reading must not escalate a zone
 *  - a sensor that failed one read is read again on the next poll
 *  - an ASIC zone expected offline reads OFFLINE, not FAILED
 *  - the all-sensors-invalid fail-safe is debounced over 5 polls
 *  - every cycle calls the state callback once, also while debouncing and on a mutex timeout
 */

#include "esp_timer.h"
#include "freertos/semphr.h"
#include "host_test.h"
#include "thermal_controller.h"

#include <cmath>
#include <vector>

using namespace PMThermal;

namespace
{

class FakeSensor : public ITemperatureSensor
{
  public:
    explicit FakeSensor(const char *name) : name_(name)
    {
    }
    const char *getName() const override
    {
        return name_;
    }
    bool isRunning() const override
    {
        return running;
    }
    float getTemperature() const override
    {
        reads++;
        return temperature;
    }
    bool isValid() const override
    {
        return valid;
    }

    void read(float value)
    {
        temperature = value;
        valid = true;
    }
    void fail()
    {
        temperature = NAN;
        valid = false;
    }

    float temperature = 40.0f;
    bool valid = true;
    bool running = true;
    mutable int reads = 0;

  private:
    const char *name_;
};

class FakeFan : public IFanController
{
  public:
    const char *getName() const override
    {
        return "fan";
    }
    esp_err_t setSpeed(uint8_t speed_percent) override
    {
        speed = speed_percent;
        sets++;
        return ESP_OK;
    }
    esp_err_t getStatus(FanStatus *status) const override
    {
        *status = {};
        status->speed_percent = speed;
        status->has_tach = has_tach;
        status->present = true;
        status->rpm = has_tach ? static_cast<uint16_t>(static_cast<float>(speed) * rpm_per_pct) : 0U;
        return ESP_OK;
    }

    bool has_tach = true;
    float rpm_per_pct = 31.6f; ///< a small fan, ~3200 RPM at full duty
    uint8_t speed = 0U;
    int sets = 0;
};

struct Calls
{
    int shutdowns = 0;
    float last_shutdown_temp = 0.0f;
    std::vector<ThermalState> states;
    std::vector<float> temperatures;
};

void onShutdown(float temperature, void *user)
{
    auto *calls = static_cast<Calls *>(user);
    calls->shutdowns++;
    calls->last_shutdown_temp = temperature;
}

void onState(ThermalState state, float temperature, void *user)
{
    static_cast<Calls *>(user)->states.push_back(state);
    static_cast<Calls *>(user)->temperatures.push_back(temperature);
}

struct Rig
{
    ThermalController ctrl;
    FakeSensor board{"board_sensor"};
    FakeSensor asic{"asic_sensor"};
    FakeFan fan;
    Calls calls;

    explicit Rig(bool with_asic = false)
    {
        test_stubs::timer::setTimeUs(1000000LL);
        test_stubs::semaphore::reset();
        if (ctrl.initialize() != ESP_OK)
        {
            throw 1;
        }
        ctrl.addSensor(&board, ThermalController::kZoneDefault);
        if (with_asic)
        {
            ctrl.addSensor(&asic, ThermalController::kZoneAsic);
        }
        ctrl.addFan(&fan);
        ctrl.registerShutdownCallback(onShutdown, &calls);
        ctrl.registerStateCallback(onState, &calls);
    }

    void poll(int count = 1)
    {
        for (int i = 0; i < count; i++)
        {
            ctrl.runMonitorCycleForTest();
            test_stubs::timer::advanceTimeUs(1000000LL); // poll_interval_ms = 1000
        }
    }

    PMCore::SensorHealthState health(size_t index) const
    {
        PMCore::SensorHealthState state = PMCore::SensorHealthState::WARMUP;
        if (!ctrl.getSensorHealth(index, nullptr, &state))
        {
            throw 1;
        }
        return state;
    }
};

} // namespace

TEST(one_hot_reading_does_not_escalate)
{
    Rig rig;
    rig.board.read(50.0f);
    rig.poll();
    rig.board.read(120.0f);
    rig.poll();
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::NORMAL);
    ASSERT_EQ(rig.calls.shutdowns, 0);
    rig.board.read(50.0f);
    rig.poll();
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::NORMAL);
    ASSERT_EQ(rig.calls.shutdowns, 0);
}

TEST(two_hot_readings_in_a_row_shut_down)
{
    Rig rig;
    rig.board.read(120.0f);
    rig.poll(2);
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::SHUTDOWN);
    ASSERT_EQ(rig.calls.shutdowns, 1);
    ASSERT_NEAR(rig.calls.last_shutdown_temp, 120.0f, 0.001f);
    ASSERT_EQ(rig.fan.speed, 100U);
}

TEST(all_invalid_is_debounced_then_trips_critical)
{
    Rig rig;
    rig.board.read(45.0f);
    rig.poll();
    const size_t states_before = rig.calls.states.size();

    rig.board.fail();
    rig.poll(4);
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::NORMAL);
    ASSERT_EQ(rig.fan.speed, 100U); // max fan while waiting
    ASSERT_EQ(rig.calls.shutdowns, 0);
    // One state callback per poll while debouncing, repeating the held state.
    ASSERT_EQ(rig.calls.states.size(), states_before + 4U);
    ASSERT_TRUE(rig.calls.states.back() == ThermalState::NORMAL);

    rig.poll();
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::CRITICAL);
    ASSERT_EQ(rig.calls.shutdowns, 1);
    ASSERT_TRUE(std::isnan(rig.calls.last_shutdown_temp));
    ASSERT_TRUE(rig.calls.states.back() == ThermalState::CRITICAL);
    ASSERT_TRUE(std::isnan(rig.ctrl.getMaxTemperature()));
}

// ---- The state callback on cycles that hold the state -------------------

TEST(debounce_cycles_repeat_the_last_report)
{
    // Skipping the callback would pause PowerSupervisor's 1 Hz tick (holds, PD and regulator
    // supervision, governor) for up to four seconds.
    Rig rig;
    rig.board.read(80.0f);
    rig.poll(2); // WARNING needs two polls in a row
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::WARNING);
    ASSERT_EQ(rig.calls.states.size(), 2U);

    rig.board.fail();
    rig.poll(4);
    ASSERT_EQ(rig.calls.states.size(), 6U);
    for (size_t i = 2U; i < 6U; i++)
    {
        ASSERT_TRUE(rig.calls.states[i] == ThermalState::WARNING);
        ASSERT_NEAR(rig.calls.temperatures[i], 80.0f, 0.001f); // not NAN: not "no sensor"
    }
    ASSERT_EQ(rig.calls.shutdowns, 0);

    rig.poll(); // the fail-safe: CRITICAL with NAN
    ASSERT_EQ(rig.calls.states.size(), 7U);
    ASSERT_TRUE(rig.calls.states.back() == ThermalState::CRITICAL);
    ASSERT_TRUE(std::isnan(rig.calls.temperatures.back()));
}

TEST(boot_debounce_reports_normal_without_a_temperature)
{
    Rig rig;
    rig.board.fail();
    rig.poll(2);
    ASSERT_EQ(rig.calls.states.size(), 2U);
    ASSERT_TRUE(rig.calls.states.back() == ThermalState::NORMAL);
    ASSERT_TRUE(std::isnan(rig.calls.temperatures.back()));
}

TEST(mutex_timeout_cycle_repeats_the_last_report)
{
    Rig rig;
    rig.board.read(45.0f);
    rig.poll();
    const int reads = rig.board.reads;
    test_stubs::semaphore::queueTakeResult(pdFALSE);
    rig.poll();
    ASSERT_EQ(rig.board.reads, reads); // nothing read without the mutex
    ASSERT_EQ(rig.calls.states.size(), 2U);
    ASSERT_TRUE(rig.calls.states.back() == ThermalState::NORMAL);
    ASSERT_NEAR(rig.calls.temperatures.back(), 45.0f, 0.001f);
}

TEST(a_cycle_without_a_reading_is_never_cool)
{
    // The repeat keeps the observers ticking; the hold's cool window must not count it.
    Rig rig;
    rig.board.read(45.0f);
    rig.poll();
    ASSERT_TRUE(rig.ctrl.allZonesBelowWarning(10.0f));
    rig.board.fail();
    rig.poll();
    ASSERT_TRUE(!rig.ctrl.allZonesBelowWarning(10.0f));
    rig.board.read(45.0f);
    rig.poll();
    ASSERT_TRUE(rig.ctrl.allZonesBelowWarning(10.0f));
}

TEST(a_reading_coming_back_resets_the_invalid_streak)
{
    Rig rig;
    rig.board.fail();
    rig.poll(4);
    rig.board.read(45.0f);
    rig.poll();
    rig.board.fail();
    rig.poll(4);
    ASSERT_EQ(rig.calls.shutdowns, 0);
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::NORMAL);
}

TEST(trip_clears_once_readings_return)
{
    Rig rig;
    rig.board.fail();
    rig.poll(5);
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::CRITICAL);
    rig.board.read(45.0f);
    rig.poll();
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::NORMAL);
    ASSERT_TRUE(rig.calls.states.back() == ThermalState::NORMAL);
}

TEST(sensor_that_failed_a_read_is_read_again)
{
    Rig rig;
    rig.board.fail();
    rig.poll();
    const int reads_after_fail = rig.board.reads;
    ASSERT_EQ(reads_after_fail, 1);
    rig.board.read(48.0f);
    rig.poll();
    ASSERT_EQ(rig.board.reads, 2);
    ASSERT_NEAR(rig.ctrl.getMaxTemperature(), 48.0f, 0.001f);
}

TEST(stopped_sensor_is_not_read)
{
    Rig rig;
    rig.board.running = false;
    rig.poll();
    ASSERT_EQ(rig.board.reads, 0);
}

TEST(asic_zone_expected_offline_reads_offline_not_failed)
{
    Rig rig(true);
    rig.board.read(45.0f);
    rig.asic.read(60.0f);
    rig.poll();
    ASSERT_TRUE(rig.health(1) == PMCore::SensorHealthState::OK);

    rig.ctrl.setAsicZoneExpectedOffline(true);
    rig.asic.fail();
    rig.poll(30); // well past kSensorFailS
    ASSERT_TRUE(rig.health(1) == PMCore::SensorHealthState::OFFLINE);
    ASSERT_EQ(rig.asic.reads, 31); // still read, in case it reports while idle
    ASSERT_EQ(rig.calls.shutdowns, 0);
}

// An idle chip that still reports (the A3197 with the pool down) is used, not skipped:
// the zone being expected offline only excuses a missing reading.
TEST(asic_zone_expected_offline_still_uses_a_reading)
{
    Rig rig(true);
    rig.board.read(45.0f);
    rig.asic.read(60.0f);
    rig.ctrl.setAsicZoneExpectedOffline(true);
    rig.poll(3);
    ASSERT_TRUE(rig.health(1) == PMCore::SensorHealthState::OK);

    rig.asic.read(120.0f); // hot enough to matter: it must reach the controller
    rig.poll(5);
    ASSERT_TRUE(rig.ctrl.getState() != ThermalState::NORMAL);
}

TEST(asic_sensor_lost_while_online_fails_after_ten_seconds)
{
    Rig rig(true);
    rig.board.read(45.0f);
    rig.asic.read(60.0f);
    rig.poll();
    rig.asic.fail();
    rig.poll();
    ASSERT_TRUE(rig.health(1) == PMCore::SensorHealthState::DEGRADED);
    rig.poll(10);
    ASSERT_TRUE(rig.health(1) == PMCore::SensorHealthState::FAILED);
    ASSERT_EQ(rig.calls.shutdowns, 0); // the board sensor still reads
}

TEST(show_fan_never_gives_less_air_than_cooling)
{
    Rig rig;
    rig.board.read(40.0f);
    rig.poll(3);
    const uint8_t cooling = rig.fan.speed;
    rig.ctrl.setShowFanSpeed(90);
    ASSERT_EQ(rig.fan.speed, 90U);
    rig.ctrl.setShowFanSpeed(1); // below cooling: cooling wins (then clamped to min)
    ASSERT_TRUE(rig.fan.speed >= cooling);
}

TEST(show_stop_only_when_cool_and_capped)
{
    Rig rig;
    rig.board.read(40.0f);
    rig.poll(3);
    rig.ctrl.setShowFanSpeed(0);
    ASSERT_EQ(rig.fan.speed, 0U);
    test_stubs::timer::advanceTimeUs(1600000LL); // past kShowStopMaxMs
    rig.poll();
    ASSERT_TRUE(rig.fan.speed > 0U);
}

TEST(show_stop_refused_when_warm)
{
    Rig rig;
    rig.board.read(65.0f);
    rig.poll(3);
    rig.ctrl.setShowFanSpeed(0);
    rig.poll();
    ASSERT_TRUE(rig.fan.speed > 0U);
}

TEST(show_ignored_outside_normal)
{
    Rig rig;
    rig.board.read(80.0f);
    rig.poll(2);
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::WARNING);
    const uint8_t cooling = rig.fan.speed;
    rig.ctrl.setShowFanSpeed(0);
    rig.poll();
    ASSERT_TRUE(rig.fan.speed >= cooling);
    ASSERT_TRUE(rig.fan.speed > 0U);
}

// ---- Fan-speed cap -----------------------------------------------------------------------

TEST(a_capped_mode_keeps_the_fan_under_its_rpm_until_the_warning)
{
    Rig rig; // DEFAULT_THERMAL_CONFIG: warning 75 C
    rig.ctrl.setFanCap(2100U, 60U, 4500U);
    rig.board.read(72.0f); // 12 C over the target: the PID wants everything
    rig.poll(60);
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::NORMAL);
    ASSERT_EQ(rig.fan.speed, 65U); // 2,079 of 31.6 RPM per percent, rounded down
    ASSERT_TRUE(static_cast<float>(rig.fan.speed) * 31.6f <= 2100.0f);
    ASSERT_EQ(rig.ctrl.getFanLimitPercent(), 65U);

    rig.board.read(78.0f); // WARNING: the cap gives way
    rig.poll(40);
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::WARNING);
    ASSERT_EQ(rig.fan.speed, 100U);

    rig.board.read(70.0f); // below the warning less its hysteresis: quiet again at once
    rig.poll(2);
    ASSERT_TRUE(rig.ctrl.getState() == ThermalState::NORMAL);
    ASSERT_TRUE(rig.fan.speed <= 65U);
}

TEST(a_missing_reading_ignores_the_cap)
{
    Rig rig;
    rig.ctrl.setFanCap(2100U, 60U, 4500U);
    rig.board.read(50.0f);
    rig.poll(5);
    rig.board.fail();
    rig.poll();
    ASSERT_EQ(rig.fan.speed, 100U);
}

TEST(a_capped_mode_holds_its_own_target_and_caps_the_show)
{
    Rig rig; // configured target 55 C
    rig.board.read(58.0f);
    rig.poll(60);
    const uint8_t uncapped = rig.fan.speed;
    rig.ctrl.setFanCap(2100U, 70U, 4500U);
    rig.poll(120);
    ASSERT_TRUE(rig.fan.speed < uncapped); // 58 C is cool for a 70 C target
    rig.ctrl.setShowFanSpeed(100);
    ASSERT_TRUE(static_cast<float>(rig.fan.speed) * 31.6f <= 2100.0f);

    rig.ctrl.setShowFanSpeed(-1);
    rig.ctrl.setFanCap(0U, 0U, 0U); // a mode without a cap: the configured target again
    rig.poll(120);
    ASSERT_EQ(rig.ctrl.getFanLimitPercent(), 100U);
    ASSERT_TRUE(rig.fan.speed >= uncapped);
}

TEST(a_fan_without_a_tach_goes_by_the_boards_full_speed_figure)
{
    Rig rig;
    rig.fan.has_tach = false;
    rig.ctrl.setFanCap(2100U, 60U, 4500U);
    rig.board.read(72.0f);
    rig.poll(60);
    ASSERT_EQ(rig.fan.speed, 46U); // 2,079 of 45 RPM per percent
}

// bitcube-3: the 50 % minimum duty alone made 2,129 RPM, over Quiet's cap.
TEST(the_cap_wins_over_the_minimum_duty)
{
    Rig rig;
    ThermalConfig cfg = DEFAULT_THERMAL_CONFIG;
    cfg.min_fan_speed = 50U;
    ASSERT_EQ(rig.ctrl.setConfig(cfg), ESP_OK);
    rig.fan.rpm_per_pct = 42.6f;
    rig.ctrl.setFanCap(2100U, 60U, 4500U);
    for (const float temp : {40.0f, 72.0f}) // far below the target, and above it
    {
        rig.board.read(temp);
        rig.poll(90);
        ASSERT_EQ(rig.fan.speed, 48U);
        ASSERT_TRUE(static_cast<float>(rig.fan.speed) * 42.6f <= 2100.0f);
    }
    rig.ctrl.setFanCap(0U, 0U, 0U);
    rig.board.read(40.0f);
    rig.poll(90);
    ASSERT_EQ(rig.fan.speed, 50U); // without a cap the configured minimum holds again
}

namespace
{
/// The three shared config checks, each broken on its own.
ThermalConfig brokenConfig(int which)
{
    ThermalConfig cfg = DEFAULT_THERMAL_CONFIG;
    if (which == 0)
    {
        cfg.critical_temp_c = cfg.warning_temp_c; // threshold order
    }
    else if (which == 1)
    {
        cfg.min_fan_speed = 90U; // fan bounds
        cfg.max_fan_speed = 80U;
    }
    else
    {
        cfg.pid_target_temp_c = 130.0f; // PID target
    }
    return cfg;
}
} // namespace

TEST(initialize_and_set_config_share_the_config_checks)
{
    for (int which = 0; which < 3; which++)
    {
        ThermalController rejected(brokenConfig(which));
        ASSERT_TRUE(rejected.initialize() == ESP_ERR_INVALID_ARG);

        ThermalController ctrl;
        ASSERT_TRUE(ctrl.initialize() == ESP_OK);
        ASSERT_TRUE(ctrl.setConfig(brokenConfig(which)) == ESP_ERR_INVALID_ARG);
        // A rejected config leaves the old one in force.
        ASSERT_EQ(ctrl.getConfig().critical_temp_c, DEFAULT_THERMAL_CONFIG.critical_temp_c);
        ASSERT_EQ(ctrl.getConfig().min_fan_speed, DEFAULT_THERMAL_CONFIG.min_fan_speed);
        ASSERT_EQ(ctrl.getConfig().pid_target_temp_c, DEFAULT_THERMAL_CONFIG.pid_target_temp_c);
    }
    ThermalController ctrl;
    ASSERT_TRUE(ctrl.initialize() == ESP_OK);
    ASSERT_TRUE(ctrl.setConfig(DEFAULT_THERMAL_CONFIG) == ESP_OK);
}

PM_HOST_TEST_MAIN()
