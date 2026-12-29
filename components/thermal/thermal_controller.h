// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file thermal_controller.h
 * @brief Thermal Controller
 *
 * High-level thermal management controller that monitors temperature
 * sensors and controls fans to maintain safe operating temperatures.
 * Implements overheat protection with configurable warning, critical,
 * and shutdown thresholds per thermal zone.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "sensor_interface.h"
#include "fan_interface.h"
#include "fan_pid.h"
#include "fan_rpm_limiter.h"
#include "zone_state_filter.h"
#include <atomic>
#include "core/component_registry.h"
#include "core/fixed_storage.h"
#include "core/sensor_health_policy.h"
#include "core/generated/board_capacity.h"
#include "core/generated/component_manifest.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <cmath>
#include <cstdint>

namespace PMThermal
{

/**
 * @brief Thermal zone state
 */
enum class ThermalState
{
    NORMAL,   ///< Temperature within normal range
    WARNING,  ///< Temperature above warning threshold
    CRITICAL, ///< Temperature above critical threshold
    SHUTDOWN  ///< Temperature above shutdown threshold (emergency)
};

/**
 * @brief Thermal controller configuration
 */
struct ThermalConfig
{
    /// Warning threshold (degrees C). Sets the WARNING state (THERMAL_WARNING fault,
    /// power-governor backoff); fan speed stays PID-driven.
    float warning_temp_c;
    float critical_temp_c;     ///< Critical threshold (degrees C) - maximum fan speed
    float shutdown_temp_c;     ///< Shutdown threshold (degrees C) - emergency shutdown
    float hysteresis_c;        ///< Temperature hysteresis for state transitions (degrees C)
    uint32_t poll_interval_ms; ///< Temperature polling interval (milliseconds)
    uint8_t min_fan_speed;     ///< Minimum fan speed (percent, 0-100)
    uint8_t max_fan_speed;     ///< Maximum fan speed (percent, 0-100)
    float pid_target_temp_c;   ///< PID target temperature (degrees C)
    float pid_kp;              ///< PID proportional gain
    float pid_ki;              ///< PID integral gain
    float pid_kd;              ///< PID derivative gain
};

/**
 * @brief Default thermal configuration
 */
static constexpr ThermalConfig DEFAULT_THERMAL_CONFIG = {.warning_temp_c = 75.0f,
                                                         .critical_temp_c = 85.0f,
                                                         .shutdown_temp_c = 95.0f,
                                                         .hysteresis_c = 3.0f,
                                                         .poll_interval_ms = 1000,
                                                         .min_fan_speed = 20,
                                                         .max_fan_speed = 100,
                                                         .pid_target_temp_c = 55.0f,
                                                         .pid_kp = 6.0f,
                                                         .pid_ki = 0.1f,
                                                         .pid_kd = 10.0f};

static constexpr float kPidTargetTempMinC = 20.0f;
static constexpr float kPidTargetTempMaxC = 120.0f;

/**
 * @brief Per-zone thermal thresholds
 */
struct ZoneThresholdConfig
{
    float warning_temp_c;
    float critical_temp_c;
    float shutdown_temp_c;
};

/**
 * @brief Shutdown callback function type
 *
 * Called when temperature exceeds the shutdown threshold.
 * The callback should initiate an emergency system shutdown.
 *
 * @param temperature Current temperature in degrees Celsius
 * @param user_data User-provided context pointer
 */
using ShutdownCallback = void (*)(float temperature, void *user_data);

/**
 * @brief Per-cycle thermal state observer
 *
 * Invoked exactly once per monitor cycle (not only on change) with the state the
 * controller just settled on, so every state change reaches it. Exists so policy
 * that must react to sustained heat -- backing off ASIC frequency, re-arming a
 * tripped shutdown latch -- can live outside the controller, which only ever
 * actuates fans itself. PowerSupervisor's 1 Hz tick (thermal faults, power hold,
 * governor) runs on it.
 *
 * A cycle that holds the state repeats the last report (state and temperature):
 * one whose mutex take times out, and the first kAllInvalidTripCycles - 1
 * consecutive cycles with no valid reading (fans go to max while the sensor
 * debounces; the next one reports CRITICAL with NAN). Before the first report
 * the repeat is NORMAL with NAN. allZonesBelowWarning() is false after a poll
 * with no reading, so a debounce repeat never counts as cool. stop() resets the
 * state to NORMAL without a call: the monitor task has ended, and its observers
 * with it.
 *
 * @param state Thermal state for this cycle
 * @param temperature Controlling zone temperature, NAN if no sensor is valid
 * @param user_data User-provided context pointer
 */
using StateCallback = void (*)(ThermalState state, float temperature, void *user_data);

/**
 * @brief Thermal Controller
 *
 * Monitors temperature sensors and controls fans to maintain safe
 * operating temperatures. Runs a background FreeRTOS task that
 * periodically reads temperatures and adjusts fan speeds.
 *
 * Protection levels are evaluated per zone:
 * - Normal/Warning: PID-regulated fan speed
 * - Critical: Maximum fan speed, log warnings
 * - Shutdown: Emergency callback, maximum fan speed
 *
 * Implements IComponent for lifecycle management.
 */
class ThermalController : public PMCore::IComponent
{
  public:
    static constexpr const char *kZoneDefault = "board";
    static constexpr const char *kZoneAsic = "asic";
    static constexpr const char *kZoneVoltageRegulator = "voltage_regulator";

    /**
     * @brief Construct thermal controller with configuration
     *
     * @param config Thermal controller configuration
     */
    explicit ThermalController(const ThermalConfig &config = DEFAULT_THERMAL_CONFIG);

    ~ThermalController() override;

    // ===== IComponent Interface =====

    /** @brief Get component name */
    const char *getName() const override;

    /** @brief Initialize thermal controller */
    esp_err_t initialize() override;

    /** @brief Start thermal monitoring task */
    esp_err_t start() override;

    /** @brief Stop thermal monitoring task */
    esp_err_t stop() override;

    /** @brief Check if monitoring task is running */
    bool isRunning() const override;

    // ===== Sensor / Fan Management =====

    /**
     * @brief Add a temperature sensor to monitor
     *
     * @param sensor Pointer to temperature sensor (not owned)
     * @param zone Thermal zone name (must remain valid for controller lifetime)
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t addSensor(ITemperatureSensor *sensor, const char *zone);

    /**
     * @brief Add a temperature sensor in the default zone
     *
     * @param sensor Pointer to temperature sensor (not owned)
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t addSensor(ITemperatureSensor *sensor);

    /**
     * @brief Add a fan controller
     *
     * @param fan Pointer to fan controller (not owned)
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t addFan(IFanController *fan);

    /**
     * @brief Fan choreography for a celebration (Block Found), on top of cooling
     *
     * percent >= 1: the fans run at least this fast. 0: a short stop, only honoured
     * while every zone is NORMAL and the hottest is below kShowStopMaxTempC (the
     * caller keeps stops to ~1 s, and a stop ends by itself after kShowStopMaxMs
     * should the caller never send -1). -1: off, the PID alone. Ignored entirely in
     * WARNING, CRITICAL, SHUTDOWN and the fail-safe path. Applies at once.
     */
    void setShowFanSpeed(int16_t percent);

    /**
     * @brief The active mining mode's fan-speed cap
     *
     * While every zone is NORMAL the fan stays at or under @p max_rpm, the Block Found show
     * included, and holds @p target_c instead of the configured PID target. WARNING and
     * above, and a poll with no reading, ignore the cap. Takes effect at the next poll; safe
     * from any task.
     *
     * @param max_rpm       Cap; 0 = none (the configured bounds and target alone)
     * @param target_c      Temperature to hold in a capped mode
     * @param full_duty_rpm What 100 % duty is taken to make until the tach has answered
     */
    void setFanCap(uint16_t max_rpm, uint8_t target_c, uint16_t full_duty_rpm);

    /// Highest duty the last poll allowed (percent); the configured maximum without a cap.
    uint8_t getFanLimitPercent() const
    {
        return fan_limit_pct_.load(std::memory_order_relaxed);
    }

    /// The cooling duty the last poll asked for (percent), without a show on top.
    uint8_t getCoolingFanSpeed() const
    {
        return cooling_fan_speed_.load(std::memory_order_relaxed);
    }

    /**
     * @brief True when every zone has a reading at or below its warning - @p margin_c
     *
     * False with no zone reading at all, and while the last poll had no reading
     * (the zone values are then the previous poll's): a missing reading is never "cool".
     */
    bool allZonesBelowWarning(float margin_c) const;

    /**
     * @brief The ASIC zone is expected to have no reading (hash power held or gated)
     *
     * Its sensors then count as offline: neither failed nor in the
     * all-sensors-invalid fail-safe's way. Coming back starts a fresh warm-up.
     * Safe from any task.
     */
    void setAsicZoneExpectedOffline(bool offline);

    /**
     * @brief Health of sensor @p index (registration order), from the last poll
     *
     * @return false when @p index is out of range
     */
    bool getSensorHealth(size_t index, const char **out_name,
                         PMCore::SensorHealthState *out_state) const;

    size_t getSensorCount() const
    {
        return sensors_.size();
    }

    /// Completed monitor cycles (with their callbacks); a liveness heartbeat.
    uint32_t getMonitorCycles() const
    {
        return monitor_cycles_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Configure threshold profile for a thermal zone
     *
     * @param zone Zone name
     * @param thresholds Zone threshold profile
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t setZoneThreshold(const char *zone, const ZoneThresholdConfig &thresholds);

    /**
     * @brief Read threshold profile for a thermal zone
     *
     * Falls back to global controller defaults when zone is not configured.
     *
     * @param zone Zone name
     * @param out_thresholds Output threshold profile
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t getZoneThreshold(const char *zone, ZoneThresholdConfig *out_thresholds) const;

    // ===== Configuration =====

    /**
     * @brief Update thermal configuration
     *
     * @param config New thermal configuration
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t setConfig(const ThermalConfig &config);

    /**
     * @brief Get current thermal configuration
     *
     * @return Current thermal configuration
     */
    const ThermalConfig &getConfig() const;

    // ===== Status =====

    /**
     * @brief Get current thermal state
     *
     * @return Current thermal state
     */
    ThermalState getState() const;

    /**
     * @brief Get maximum temperature across all sensors
     *
     * @return Maximum temperature in degrees Celsius, NAN if no sensors
     */
    float getMaxTemperature() const;

    /**
     * @brief Get average temperature across all sensors
     *
     * @return Average temperature in degrees Celsius, NAN if no sensors
     */
    float getAverageTemperature() const;

    /**
     * @brief Get temperature for a specific thermal zone
     *
     * Zone temperature is the maximum temperature across all sensors
     * registered for that zone.
     *
     * @param zone Zone name
     * @return Zone temperature in degrees Celsius, NAN if unavailable
     */
    float getZoneTemperature(const char *zone) const;

    /**
     * @brief Get hottest active thermal zone name
     *
     * @return Zone name, or nullptr if no valid readings
     */
    const char *getHottestZone() const;

    /**
     * @brief Get count of zones with valid readings in last cycle
     *
     * @return Number of zones
     */
    size_t getZoneCount() const;

    /**
     * @brief Get number of registered fan controllers
     *
     * @return Fan controller count
     */
    size_t getFanCount() const;

    /**
     * @brief Get per-fan status for a registered fan controller
     *
     * @param index Fan index [0, getFanCount())
     * @param out_name Optional output fan name pointer
     * @param out_status Output status structure
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t getFanStatus(size_t index, const char **out_name, FanStatus *out_status) const;

    // ===== Callbacks =====

    /**
     * @brief Register shutdown callback
     *
     * Called when temperature exceeds the shutdown threshold.
     * Only one callback can be registered at a time.
     *
     * @param callback Shutdown callback function
     * @param user_data User-provided context pointer
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t registerShutdownCallback(ShutdownCallback callback, void *user_data);

    /**
     * @brief Register the per-cycle state observer (see StateCallback)
     */
    esp_err_t registerStateCallback(StateCallback callback, void *user_data);

#if defined(PM_HOST_TEST)
    /** @brief Run one monitor cycle synchronously (host tests drive the task loop). */
    void runMonitorCycleForTest()
    {
        monitorCycle();
    }
#endif

  private:
    /**
     * @brief Thermal monitoring task (FreeRTOS task entry point)
     *
     * @param arg Pointer to ThermalController instance
     */
    static void monitorTask(void *arg);

    /**
     * @brief Run one monitoring cycle
     *
     * Reads all sensors, determines thermal state, adjusts fan speeds.
     */
    void monitorCycle();

    /**
     * @brief Calculate fan speed for given temperature
     *
     * PID on the filtered temperature with a slew-limited output (FanPid).
     * NaN or a critical temperature give max fan at once, bypassing both.
     *
     * @param temperature Controlling zone temperature
     * @return Fan speed (0-100%)
     */
    uint8_t calculateFanSpeed(float temperature, const ZoneThresholdConfig &thresholds);

    /**
     * @brief Determine thermal state based on temperature
     *
     * Applies hysteresis to prevent rapid state transitions.
     *
     * @param temperature Current maximum temperature
     * @return Appropriate thermal state
     */
    ThermalState determineState(ThermalState previous_state, float temperature,
                                const ZoneThresholdConfig &thresholds) const;

    /**
     * @brief Set fan speed on all registered fans
     *
     * @param speed_percent Fan speed (0-100%)
     */
    void setAllFanSpeed(uint8_t speed_percent);

    /**
     * @brief Normalize zone input, fallback to default when unset
     *
     * @param zone Input zone string (may be null/empty)
     * @return Normalized zone string
     */
    static const char *normalizeZone(const char *zone);

    /**
     * @brief The checks initialize() and setConfig() share: threshold order, fan/PID
     *        bounds, PID target; logs the one that fails
     *
     * @param config Configuration to check
     * @param threshold_error Log text for a bad threshold order (the two callers differ)
     * @return true when all three pass
     */
    static bool validateConfig(const ThermalConfig &config, const char *threshold_error);

    /**
     * @brief Validate warning/critical/shutdown ordering
     */
    static bool validateThresholdOrder(const ZoneThresholdConfig &thresholds);

    /**
     * @brief Validate controller fan/PID bounds
     */
    static bool validateFanBounds(const ThermalConfig &config);

    /**
     * @brief Validate configured PID target temperature
     */
    static bool validatePidTarget(float target_temp_c);

    /**
     * @brief Get thresholds for a zone (fallback to global config)
     */
    ZoneThresholdConfig thresholdsForZone(const char *zone) const;

    /**
     * @brief Rank thermal state severity for comparisons
     */
    static uint8_t stateRank(ThermalState state);

    /**
     * @brief Inverse of stateRank()
     */
    static ThermalState stateFromRank(uint8_t rank);

    /**
     * @brief Reset PID internal state
     */
    void resetPidState();

    struct SensorBinding
    {
        ITemperatureSensor *sensor;
        const char *zone;
        PMCore::SensorHealth health;
    };
    std::atomic<bool> asic_zone_offline_{false};
    std::atomic<uint32_t> monitor_cycles_{0U};

    struct ZoneTemperature
    {
        const char *zone;
        float temperature_c;
    };

    struct ZoneThresholdEntry
    {
        const char *zone;
        ZoneThresholdConfig thresholds;
    };

    struct ZoneStateEntry
    {
        const char *zone;
        ThermalState state;          ///< Confirmed state, the one acted on
        ZoneEscalation escalation;   ///< A hotter state waiting for confirmation
    };

    using ZoneTemperatures =
        PMCore::FixedVector<ZoneTemperature, BoardConfig::kThermalControllerMaxZones>;

    /// One poll's valid readings
    struct CycleReadings
    {
        float max_temp;               ///< Hottest valid reading
        float sum_temp;               ///< Sum of the valid readings
        uint32_t valid_count;         ///< Number of valid readings
        ZoneTemperatures zone_maxima; ///< Hottest reading per zone
    };

    /// The zone that decides this poll's state and fan speed
    struct ControllingZone
    {
        ThermalState state;             ///< Global state (the zone's confirmed state)
        const char *zone;               ///< The zone, or nullptr
        float temperature_c;            ///< Its temperature
        ZoneThresholdConfig thresholds; ///< Its thresholds
    };

    // ===== monitorCycle() steps; ...Locked = mutex_ held =====

    /// Read every sensor, update its health, collect the valid readings
    void readSensorsLocked(CycleReadings *readings);
    /// Raise a zone's maximum, or add the zone
    static void noteZoneMaximum(ZoneTemperatures *zone_maxima, const char *zone, float temp);
    /// Store the readings: max, average, zone maxima, hottest zone; end a no-reading streak
    void publishReadingsLocked(const CycleReadings &readings);
    /**
     * @brief No valid reading this poll: max fan; after kAllInvalidTripCycles the fail-safe
     * @return true when the fail-safe tripped (notifyFailSafe() after the mutex is released)
     */
    bool handleNoReadingLocked();
    /// Shutdown and state callbacks for a fail-safe trip; mutex_ released
    void notifyFailSafe();
    /// The state callback, remembering what it reported; mutex_ released, monitor task only
    void notifyState(ThermalState state, float temperature);
    /// A cycle that holds the state: the last report again; mutex_ released
    void repeatLastState();
    /// Per-zone confirmed states and the zone that controls the poll
    ControllingZone evaluateZoneStatesLocked();
    /// One zone's state after hysteresis and the escalation confirm filter
    ThermalState confirmZoneStateLocked(const ZoneTemperature &zone_temp,
                                        const ZoneThresholdConfig &zone_thresholds);
    /// Learn the fan's RPM per percent (the fastest fan's) and set this poll's duty limit
    void updateFanLimitLocked(ThermalState state);
    /// The configured minimum duty, or this poll's limit where the cap is below it
    uint8_t lowestDuty() const;
    /// A cap never asks for less: a fan may not turn reliably below it
    static constexpr uint8_t kLowestCappedPct = 30U;
    /// Cooling speed (plus the show in NORMAL) to every fan; returns the speed set
    uint8_t applyFanSpeedLocked(const ControllingZone &controlling);
    /// Transition and state logs, shutdown and state callbacks; mutex_ released
    void reportCycle(ThermalState old_state, const ControllingZone &controlling,
                     uint8_t fan_speed);

    // Configuration
    ThermalConfig config_; ///< Thermal configuration

    // Registered devices (not owned)
    PMCore::FixedVector<SensorBinding, BoardConfig::kThermalControllerMaxSensors>
        sensors_; ///< Temperature sensors and zone bindings
    PMCore::FixedVector<IFanController *, BoardConfig::kThermalControllerMaxFans>
        fans_; ///< Fan controllers
    ZoneTemperatures zone_temperatures_; ///< Per-zone max temperatures
    PMCore::FixedVector<ZoneThresholdEntry, BoardConfig::kThermalControllerMaxZones>
        zone_thresholds_; ///< Per-zone threshold profiles
    PMCore::FixedVector<ZoneStateEntry, BoardConfig::kThermalControllerMaxZones>
        zone_states_; ///< Per-zone thermal states

    // State
    ThermalState state_ = ThermalState::NORMAL; ///< Current thermal state
    float max_temperature_ = NAN;          ///< Last read max temperature (NAN until first reading)
    float avg_temperature_ = NAN;          ///< Last read avg temperature (NAN until first reading)
    const char *hottest_zone_ = nullptr;   ///< Zone with highest temperature in last cycle
    uint8_t last_fan_speed_ = 0;           ///< Last cooling speed the PID produced
    /** Consecutive polls with no valid reading; the fail-safe trips at kAllInvalidTripCycles. */
    uint8_t all_invalid_streak_ = 0U;
    /**
     * At boot the ASIC sensor has no reading until mining polls it, so the VR
     * sensor is the only one; a single failed PMBus read must not trip.
     */
    static constexpr uint8_t kAllInvalidTripCycles = 5U;
    std::atomic<int16_t> show_fan_speed_{-1}; ///< setShowFanSpeed; -1 = off
    /** Show stops are skipped above this (the hottest zone). */
    static constexpr float kShowStopMaxTempC = 60.0f;
    /** A show stop ends on its own after this, even if -1 never arrives. */
    static constexpr int64_t kShowStopMaxMs = 1500;
    /** esp_timer ms when the current show stop began. */
    std::atomic<int64_t> show_stop_since_ms_{0};
    /** The cooling speed the last poll wanted, so a show can sit on top of it. */
    std::atomic<uint8_t> cooling_fan_speed_{0};
    /** Cooling speed combined with the show, for the NORMAL path. */
    uint8_t applyShow(uint8_t cooling_speed, float hottest_c) const;
    FanPid fan_pid_;                       ///< Filtered, slew-limited fan PID
    FanRpmLimiter fan_limiter_;            ///< The active mode's cap; mutex_ held
    float fan_target_c_ = 0.0f;            ///< What the fan holds in a capped mode; mutex_ held
    std::atomic<uint8_t> fan_limit_pct_{100U}; ///< This poll's duty limit
    bool running_ = false;                 ///< Task running flag
    volatile bool stop_requested_ = false; ///< Stop request flag

    // FreeRTOS
    TaskHandle_t task_handle_ = nullptr; ///< Monitoring task handle
    SemaphoreHandle_t mutex_ = nullptr;  ///< State protection mutex
    StaticSemaphore_t mutex_storage_ = {};

    // Callbacks
    ShutdownCallback shutdown_callback_ = nullptr; ///< Shutdown callback
    StateCallback state_callback_ = nullptr;       ///< Per-cycle state observer
    void *state_user_data_ = nullptr;              ///< Observer context
    /// What the state callback was last given (monitor task only, so read without mutex_)
    ThermalState last_reported_state_ = ThermalState::NORMAL;
    float last_reported_temperature_c_ = NAN;
    void *shutdown_user_data_ = nullptr;           ///< Shutdown callback user data

    // Task constants from generated manifest
    static constexpr uint32_t TASK_STACK_SIZE = GeneratedConfig::Thermal::kThermalMonStackSize;
    static constexpr UBaseType_t TASK_PRIORITY = GeneratedConfig::Thermal::kThermalMonPriority;
    static constexpr const char *TASK_NAME = GeneratedConfig::Thermal::kThermalMonName;
};

} // namespace PMThermal
