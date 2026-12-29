// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file thermal_controller.cpp
 * @brief Thermal Controller implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "thermal_controller.h"
#include "core/fault_injection.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "helpers/memory/heap_caps_helper.h"
#include <cmath>
#include <algorithm>
#include <cstdint>
#include <cstring>

static const char *TAG = "ThermalCtrl";

namespace
{

static INTERNAL_STACK_BSS_ATTR StackType_t
    s_thermal_monitor_task_stack[GeneratedConfig::Thermal::kThermalMonStackSize] = {};
static StaticTask_t s_thermal_monitor_task_storage = {};

} // namespace

namespace PMThermal
{

// ===== Construction / Destruction =====

ThermalController::ThermalController(const ThermalConfig &config)
    : config_(config), last_fan_speed_(config.min_fan_speed),
      fan_pid_(static_cast<float>(config.min_fan_speed))
{
    resetPidState();
}

ThermalController::~ThermalController()
{
    if (running_)
    {
        stop();
    }

    if (mutex_ != nullptr)
    {
        mutex_ = nullptr;
    }
}

// ===== IComponent Interface =====

const char *ThermalController::getName() const
{
    return "thermal_controller";
}

esp_err_t ThermalController::initialize()
{
    ESP_LOGI(TAG, "Initializing thermal controller");
    ESP_LOGI(TAG, "  Default warning:  %.1f C", config_.warning_temp_c);
    ESP_LOGI(TAG, "  Default critical: %.1f C", config_.critical_temp_c);
    ESP_LOGI(TAG, "  Default shutdown: %.1f C", config_.shutdown_temp_c);
    ESP_LOGI(TAG, "  Hysteresis: %.1f C", config_.hysteresis_c);
    ESP_LOGI(TAG, "  Poll interval: %lu ms", config_.poll_interval_ms);
    ESP_LOGI(TAG, "  PID: target=%.1fC kp=%.3f ki=%.3f kd=%.3f out=[%u..%u]%%",
             config_.pid_target_temp_c, config_.pid_kp, config_.pid_ki, config_.pid_kd,
             config_.min_fan_speed, config_.max_fan_speed);

    // Validate configuration
    if (!validateConfig(config_,
                        "Invalid thermal thresholds: warning < critical < shutdown required"))
    {
        return ESP_ERR_INVALID_ARG;
    }

    for (const auto &entry : zone_thresholds_)
    {
        if (!validateThresholdOrder(entry.thresholds))
        {
            ESP_LOGE(TAG,
                     "Invalid thresholds for zone '%s': warning < critical < shutdown required",
                     entry.zone);
            return ESP_ERR_INVALID_ARG;
        }
        ESP_LOGI(TAG, "  Zone '%s': warn=%.1fC crit=%.1fC shut=%.1fC", entry.zone,
                 entry.thresholds.warning_temp_c, entry.thresholds.critical_temp_c,
                 entry.thresholds.shutdown_temp_c);
    }

    // Create mutex
    mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
    if (mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create mutex");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Thermal controller initialized");

    return ESP_OK;
}

esp_err_t ThermalController::start()
{
    if (running_)
    {
        ESP_LOGW(TAG, "Thermal controller already running");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Starting thermal controller (%zu sensors, %zu fans)", sensors_.size(),
             fans_.size());

    if (sensors_.empty())
    {
        ESP_LOGW(TAG, "No temperature sensors registered - monitoring will be limited");
    }

    if (fans_.empty())
    {
        ESP_LOGW(TAG, "No fan controllers registered - fan control will be unavailable");
    }

    stop_requested_ = false;
    all_invalid_streak_ = 0U;
    resetPidState();

    // Create monitoring task
    task_handle_ = xTaskCreateStatic(monitorTask, TASK_NAME, TASK_STACK_SIZE, this, TASK_PRIORITY,
                                     s_thermal_monitor_task_stack,
                                     &s_thermal_monitor_task_storage);

    if (task_handle_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create monitoring task");
        return ESP_ERR_NO_MEM;
    }

    running_ = true;

    ESP_LOGI(TAG, "Thermal controller started");

    return ESP_OK;
}

esp_err_t ThermalController::stop()
{
    if (!running_)
    {
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Stopping thermal controller");

    stop_requested_ = true;

    TaskHandle_t task_snapshot = task_handle_;

    // Wait for monitor task to clear task_handle_ on self-exit.
    if (task_snapshot != nullptr)
    {
        uint32_t timeout_ms = config_.poll_interval_ms * 3;
        uint32_t waited_ms = 0;
        while (task_handle_ != nullptr && waited_ms < timeout_ms)
        {
            vTaskDelay(pdMS_TO_TICKS(100));
            waited_ms += 100;
        }

        if (task_handle_ != nullptr)
        {
            ESP_LOGW(TAG, "Monitoring task did not stop gracefully, deleting");
            // Acquire and release the mutex before deletion to ensure the
            // task is not holding it mid-monitorCycle.  This prevents a
            // permanent mutex lock that would deadlock future callers.
            if (mutex_ != nullptr)
            {
                xSemaphoreTake(mutex_, pdMS_TO_TICKS(2000));
                xSemaphoreGive(mutex_);
            }
            // Prevent future reads from seeing a stale task handle.
            task_handle_ = nullptr;
            vTaskDelete(task_snapshot);
        }
    }

    running_ = false;

    // Set fans to a safe default speed
    setAllFanSpeed(config_.min_fan_speed);
    last_fan_speed_ = config_.min_fan_speed;
    resetPidState();

    // No state callback: the monitor task has ended (StateCallback).
    state_ = ThermalState::NORMAL;
    last_reported_state_ = ThermalState::NORMAL;
    last_reported_temperature_c_ = NAN;

    ESP_LOGI(TAG, "Thermal controller stopped");

    return ESP_OK;
}

bool ThermalController::isRunning() const
{
    return running_;
}

// ===== Sensor / Fan Management =====

esp_err_t ThermalController::addSensor(ITemperatureSensor *sensor)
{
    return addSensor(sensor, kZoneDefault);
}

esp_err_t ThermalController::addSensor(ITemperatureSensor *sensor, const char *zone)
{
    if (sensor == nullptr)
    {
        ESP_LOGE(TAG, "Sensor pointer is null");
        return ESP_ERR_INVALID_ARG;
    }

    if (mutex_ != nullptr && xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "Failed to acquire mutex");
        return ESP_ERR_TIMEOUT;
    }

    const char *zone_name = normalizeZone(zone);
    if (!sensors_.pushBack({sensor, zone_name, PMCore::SensorHealth{}}))
    {
        ESP_LOGE(TAG, "Thermal sensor list full: kThermalControllerMaxSensors=%zu",
                 BoardConfig::kThermalControllerMaxSensors);
        if (mutex_ != nullptr)
        {
            xSemaphoreGive(mutex_);
        }
        return ESP_ERR_NO_MEM;
    }

    if (mutex_ != nullptr)
    {
        xSemaphoreGive(mutex_);
    }

    ESP_LOGI(TAG, "Added temperature sensor: %s (zone: %s, total: %zu)", sensor->getName(),
             zone_name, sensors_.size());

    return ESP_OK;
}

esp_err_t ThermalController::addFan(IFanController *fan)
{
    if (fan == nullptr)
    {
        ESP_LOGE(TAG, "Fan pointer is null");
        return ESP_ERR_INVALID_ARG;
    }

    if (mutex_ != nullptr && xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "Failed to acquire mutex");
        return ESP_ERR_TIMEOUT;
    }

    if (!fans_.pushBack(fan))
    {
        ESP_LOGE(TAG, "Thermal fan list full: kThermalControllerMaxFans=%zu",
                 BoardConfig::kThermalControllerMaxFans);
        if (mutex_ != nullptr)
        {
            xSemaphoreGive(mutex_);
        }
        return ESP_ERR_NO_MEM;
    }

    if (mutex_ != nullptr)
    {
        xSemaphoreGive(mutex_);
    }

    ESP_LOGI(TAG, "Added fan controller: %s (total: %zu)", fan->getName(), fans_.size());

    return ESP_OK;
}

esp_err_t ThermalController::setZoneThreshold(const char *zone,
                                              const ZoneThresholdConfig &thresholds)
{
    const char *zone_name = normalizeZone(zone);
    if (!validateThresholdOrder(thresholds))
    {
        ESP_LOGE(TAG, "Invalid thresholds for zone '%s'", zone_name);
        return ESP_ERR_INVALID_ARG;
    }

    if (mutex_ != nullptr && xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "Failed to acquire mutex");
        return ESP_ERR_TIMEOUT;
    }

    bool updated = false;
    for (auto &entry : zone_thresholds_)
    {
        if (strcmp(entry.zone, zone_name) == 0)
        {
            entry.thresholds = thresholds;
            updated = true;
            break;
        }
    }
    if (!updated)
    {
        if (!zone_thresholds_.pushBack({zone_name, thresholds}))
        {
            ESP_LOGE(TAG, "Thermal zone threshold list full: kThermalControllerMaxZones=%zu",
                     BoardConfig::kThermalControllerMaxZones);
            if (mutex_ != nullptr)
            {
                xSemaphoreGive(mutex_);
            }
            return ESP_ERR_NO_MEM;
        }
    }

    if (mutex_ != nullptr)
    {
        xSemaphoreGive(mutex_);
    }

    ESP_LOGI(TAG, "Zone '%s' thresholds set: warn=%.1fC crit=%.1fC shut=%.1fC", zone_name,
             thresholds.warning_temp_c, thresholds.critical_temp_c, thresholds.shutdown_temp_c);
    return ESP_OK;
}

esp_err_t ThermalController::getZoneThreshold(const char *zone,
                                              ZoneThresholdConfig *out_thresholds) const
{
    if (out_thresholds == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_thresholds = thresholdsForZone(zone);
    return ESP_OK;
}

// ===== Configuration =====

esp_err_t ThermalController::setConfig(const ThermalConfig &config)
{
    // Validate
    if (!validateConfig(config, "Invalid thermal thresholds"))
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (mutex_ != nullptr && xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "Failed to acquire mutex");
        return ESP_ERR_TIMEOUT;
    }

    // Bumpless: a retune keeps the integral's contribution and the fan's
    // current speed, so a thermal POST does not dip and rebuild the fan.
    fan_pid_.rescaleIntegral(config_.pid_ki, config.pid_ki);
    config_ = config;

    if (mutex_ != nullptr)
    {
        xSemaphoreGive(mutex_);
    }

    ESP_LOGI(TAG, "Thermal defaults updated: warn=%.1f C, crit=%.1f C, shut=%.1f C",
             config_.warning_temp_c, config_.critical_temp_c, config_.shutdown_temp_c);

    return ESP_OK;
}

const ThermalConfig &ThermalController::getConfig() const
{
    return config_;
}

// ===== Status =====

ThermalState ThermalController::getState() const
{
    return state_;
}

float ThermalController::getMaxTemperature() const
{
    return max_temperature_;
}

float ThermalController::getAverageTemperature() const
{
    return avg_temperature_;
}

float ThermalController::getZoneTemperature(const char *zone) const
{
    if (zone == nullptr || zone[0] == '\0')
    {
        return NAN;
    }

    for (const auto &entry : zone_temperatures_)
    {
        if (strcmp(entry.zone, zone) == 0)
        {
            return entry.temperature_c;
        }
    }
    return NAN;
}

const char *ThermalController::getHottestZone() const
{
    return hottest_zone_;
}

bool ThermalController::allZonesBelowWarning(float margin_c) const
{
    if ((mutex_ == nullptr) || (xSemaphoreTake(mutex_, pdMS_TO_TICKS(20)) != pdTRUE))
    {
        return false;
    }
    // During a no-reading streak zone_temperatures_ still holds the last reading.
    bool cool = !zone_temperatures_.empty() && (all_invalid_streak_ == 0U);
    for (const auto &entry : zone_temperatures_)
    {
        const ZoneThresholdConfig thresholds = thresholdsForZone(entry.zone);
        if (!std::isfinite(entry.temperature_c) ||
            (entry.temperature_c > (thresholds.warning_temp_c - margin_c)))
        {
            cool = false;
            break;
        }
    }
    xSemaphoreGive(mutex_);
    return cool;
}

size_t ThermalController::getZoneCount() const
{
    return zone_temperatures_.size();
}

size_t ThermalController::getFanCount() const
{
    return fans_.size();
}

esp_err_t ThermalController::getFanStatus(size_t index, const char **out_name,
                                          FanStatus *out_status) const
{
    if (out_status == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (index >= fans_.size())
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (mutex_ != nullptr && xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    IFanController *fan = fans_[index];
    if (fan == nullptr)
    {
        if (mutex_ != nullptr)
        {
            xSemaphoreGive(mutex_);
        }
        return ESP_ERR_INVALID_STATE;
    }

    if (out_name != nullptr)
    {
        *out_name = fan->getFanName();
    }
    esp_err_t err = fan->getStatus(out_status);

    if (mutex_ != nullptr)
    {
        xSemaphoreGive(mutex_);
    }

    return err;
}

// ===== Callbacks =====

esp_err_t ThermalController::registerShutdownCallback(ShutdownCallback callback, void *user_data)
{
    if (callback == nullptr)
    {
        ESP_LOGE(TAG, "Shutdown callback is null");
        return ESP_ERR_INVALID_ARG;
    }

    shutdown_callback_ = callback;
    shutdown_user_data_ = user_data;

    ESP_LOGI(TAG, "Shutdown callback registered");

    return ESP_OK;
}

esp_err_t ThermalController::registerStateCallback(StateCallback callback, void *user_data)
{
    if (callback == nullptr)
    {
        ESP_LOGE(TAG, "State callback is null");
        return ESP_ERR_INVALID_ARG;
    }

    state_callback_ = callback;
    state_user_data_ = user_data;

    ESP_LOGI(TAG, "Thermal state callback registered");

    return ESP_OK;
}

void ThermalController::setAsicZoneExpectedOffline(bool offline)
{
    asic_zone_offline_.store(offline, std::memory_order_relaxed);
}

bool ThermalController::getSensorHealth(size_t index, const char **out_name,
                                        PMCore::SensorHealthState *out_state) const
{
    if ((index >= sensors_.size()) || (out_state == nullptr))
    {
        return false;
    }
    const SensorBinding &binding = sensors_[index];
    if (out_name != nullptr)
    {
        *out_name = (binding.sensor != nullptr) ? binding.sensor->getName() : binding.zone;
    }
    *out_state = binding.health.state;
    return true;
}

// ===== Private Methods =====

void ThermalController::monitorTask(void *arg)
{
    auto *self = static_cast<ThermalController *>(arg);

    ESP_LOGI(TAG, "Thermal monitoring task started");

    while (!self->stop_requested_)
    {
        self->monitorCycle();
        // After the cycle and its callbacks (the governor and the holds), so a
        // task wedged anywhere in there stops the count.
        (void)self->monitor_cycles_.fetch_add(1U, std::memory_order_relaxed);
        vTaskDelay(pdMS_TO_TICKS(self->config_.poll_interval_ms));
        // Debug image only: a wedged task for the liveness check to find.
        while (PMCore::anyFaultInjected() && PMCore::faultInjected(PMCore::InjectedFault::THERMAL_STALL))
        {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    ESP_LOGI(TAG, "Thermal monitoring task exiting");

    self->running_ = false;
    self->task_handle_ = nullptr;
    vTaskDelete(nullptr);
}

void ThermalController::monitorCycle()
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGW(TAG, "Failed to acquire mutex in monitor cycle");
        repeatLastState();
        return;
    }

    // Read all sensor temperatures
    CycleReadings readings = {};
    readSensorsLocked(&readings);

    if (readings.valid_count == 0U)
    {
        const bool fail_safe = handleNoReadingLocked();
        xSemaphoreGive(mutex_);
        if (fail_safe)
        {
            notifyFailSafe();
        }
        else
        {
            repeatLastState(); // debouncing: the state is held
        }
        return;
    }
    publishReadingsLocked(readings);

    // Determine global state from per-zone states using per-zone thresholds
    const ControllingZone controlling = evaluateZoneStatesLocked();

    const ThermalState old_state = state_;
    state_ = controlling.state;

    // Calculate and apply fan speed using the controlling zone thresholds.
    const uint8_t fan_speed = applyFanSpeedLocked(controlling);

    xSemaphoreGive(mutex_);

    reportCycle(old_state, controlling, fan_speed);
}

void ThermalController::readSensorsLocked(CycleReadings *readings)
{
    readings->max_temp = -273.15f; // Absolute zero
    readings->sum_temp = 0.0f;
    readings->valid_count = 0U;

    const uint32_t now_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000);
    const bool asic_offline = asic_zone_offline_.load(std::memory_order_relaxed);
    for (auto &binding : sensors_)
    {
        auto *sensor = binding.sensor;
        const bool offline = asic_offline && (strcmp(binding.zone, kZoneAsic) == 0);
        if (sensor == nullptr)
        {
            PMCore::updateSensorHealth(&binding.health, false, offline, now_s);
            continue;
        }

        // Every running sensor is read every poll, valid or not: a sensor skipped after one failed
        // read would stay invalid until reboot. A reading counts only if the sensor still reports
        // itself valid afterwards.
        float temp = NAN;
        if (sensor->isRunning())
        {
            temp = sensor->getTemperature();
            if (!sensor->isValid())
            {
                temp = NAN;
            }
        }
        // An expected-offline ASIC zone is read too: an idle chip that still reports
        // its temperature is used, and only a missing reading is offline, not failed.
        const bool has_reading = !std::isnan(temp);
        PMCore::updateSensorHealth(&binding.health, has_reading, offline && !has_reading, now_s);
        if (has_reading)
        {
            if (temp > readings->max_temp)
            {
                readings->max_temp = temp;
            }
            readings->sum_temp += temp;
            readings->valid_count++;
            noteZoneMaximum(&readings->zone_maxima, binding.zone, temp);
        }
    }
}

void ThermalController::noteZoneMaximum(ZoneTemperatures *zone_maxima, const char *zone,
                                        float temp)
{
    for (auto &zone_entry : *zone_maxima)
    {
        if (strcmp(zone_entry.zone, zone) == 0)
        {
            if (temp > zone_entry.temperature_c)
            {
                zone_entry.temperature_c = temp;
            }
            return;
        }
    }
    if (!zone_maxima->pushBack({zone, temp}))
    {
        ESP_LOGE(TAG, "Thermal zone temperature list full: kThermalControllerMaxZones=%zu",
                 BoardConfig::kThermalControllerMaxZones);
    }
}

void ThermalController::publishReadingsLocked(const CycleReadings &readings)
{
    if (all_invalid_streak_ > 0U)
    {
        ESP_LOGI(TAG, "Temperature reading back after %u poll(s) without one",
                 static_cast<unsigned int>(all_invalid_streak_));
        all_invalid_streak_ = 0U;
    }
    max_temperature_ = readings.max_temp;
    avg_temperature_ = readings.sum_temp / static_cast<float>(readings.valid_count);
    zone_temperatures_ = readings.zone_maxima;
    hottest_zone_ = nullptr;
    float hottest_zone_temp = -273.15f;
    for (const auto &zone_entry : zone_temperatures_)
    {
        if (hottest_zone_ == nullptr || zone_entry.temperature_c > hottest_zone_temp)
        {
            hottest_zone_ = zone_entry.zone;
            hottest_zone_temp = zone_entry.temperature_c;
        }
    }
}

bool ThermalController::handleNoReadingLocked()
{
    if (all_invalid_streak_ < (kAllInvalidTripCycles - 1U))
    {
        // Not yet a fault: max fan now, but keep the state and wait for a reading.
        all_invalid_streak_++;
        ESP_LOGW(TAG, "No valid temperature reading (%u/%u), forcing max fan speed",
                 static_cast<unsigned int>(all_invalid_streak_),
                 static_cast<unsigned int>(kAllInvalidTripCycles));
        setAllFanSpeed(config_.max_fan_speed);
        return false;
    }

    // No valid readings for kAllInvalidTripCycles polls - fail-safe: max fan, trigger shutdown
    if (all_invalid_streak_ < UINT8_MAX)
    {
        all_invalid_streak_++;
    }
    ESP_LOGE(TAG, "FAIL-SAFE: All temperature sensors invalid for %u polls, forcing max fan speed",
             static_cast<unsigned int>(kAllInvalidTripCycles));
    max_temperature_ = NAN;
    avg_temperature_ = NAN;
    zone_temperatures_.clear();
    zone_states_.clear();
    hottest_zone_ = nullptr;
    state_ = ThermalState::CRITICAL;
    setAllFanSpeed(config_.max_fan_speed);
    resetPidState();
    return true;
}

void ThermalController::notifyFailSafe()
{
    if (shutdown_callback_ != nullptr)
    {
        shutdown_callback_(NAN, shutdown_user_data_);
    }
    notifyState(ThermalState::CRITICAL, NAN);
}

void ThermalController::notifyState(ThermalState state, float temperature)
{
    last_reported_state_ = state;
    last_reported_temperature_c_ = temperature;
    if (state_callback_ != nullptr)
    {
        state_callback_(state, temperature, state_user_data_);
    }
}

void ThermalController::repeatLastState()
{
    // The observers tick once a second on this callback (holds, PD and regulator supervision, the
    // governor): a held state must not pause them.
    notifyState(last_reported_state_, last_reported_temperature_c_);
}

ThermalController::ControllingZone ThermalController::evaluateZoneStatesLocked()
{
    ControllingZone controlling = {ThermalState::NORMAL, hottest_zone_, max_temperature_,
                                   thresholdsForZone(hottest_zone_)};
    float state_zone_load = -1000.0f;

    for (const auto &zone_temp : zone_temperatures_)
    {
        const ZoneThresholdConfig zone_thresholds = thresholdsForZone(zone_temp.zone);
        const ThermalState zone_state = confirmZoneStateLocked(zone_temp, zone_thresholds);

        const float warn_crit_span =
            zone_thresholds.critical_temp_c - zone_thresholds.warning_temp_c;
        float zone_load = 0.0f;
        if (warn_crit_span > 0.0f)
        {
            zone_load = (zone_temp.temperature_c - zone_thresholds.warning_temp_c) / warn_crit_span;
        }

        const uint8_t zone_rank = stateRank(zone_state);
        const uint8_t global_rank = stateRank(controlling.state);
        if (zone_rank > global_rank || (zone_rank == global_rank && zone_load > state_zone_load))
        {
            controlling.state = zone_state;
            controlling.zone = zone_temp.zone;
            controlling.temperature_c = zone_temp.temperature_c;
            controlling.thresholds = zone_thresholds;
            state_zone_load = zone_load;
        }
    }

    return controlling;
}

ThermalState ThermalController::confirmZoneStateLocked(const ZoneTemperature &zone_temp,
                                                       const ZoneThresholdConfig &zone_thresholds)
{
    ZoneStateEntry *zone_entry = nullptr;
    for (auto &entry : zone_states_)
    {
        if (strcmp(entry.zone, zone_temp.zone) == 0)
        {
            zone_entry = &entry;
            break;
        }
    }
    if (zone_entry == nullptr)
    {
        // A new zone starts NORMAL, so even its first reading needs confirming.
        if (zone_states_.pushBack({zone_temp.zone, ThermalState::NORMAL, {}}))
        {
            zone_entry = &zone_states_[zone_states_.size() - 1U];
        }
        else
        {
            ESP_LOGE(TAG, "Thermal zone state list full: kThermalControllerMaxZones=%zu",
                     BoardConfig::kThermalControllerMaxZones);
        }
    }

    const ThermalState previous_zone_state =
        (zone_entry != nullptr) ? zone_entry->state : ThermalState::NORMAL;
    // One reading per zone per poll: a single bad one must not shut hashing
    // down or back the clock off. Hotter only on the second poll in a row.
    ThermalState zone_state =
        determineState(previous_zone_state, zone_temp.temperature_c, zone_thresholds);
    if (zone_entry != nullptr)
    {
        zone_state = stateFromRank(confirmZoneRank(stateRank(previous_zone_state),
                                                   stateRank(zone_state),
                                                   &zone_entry->escalation));
        zone_entry->state = zone_state;
    }
    return zone_state;
}

void ThermalController::setFanCap(uint16_t max_rpm, uint8_t target_c, uint16_t full_duty_rpm)
{
    if ((mutex_ == nullptr) || (xSemaphoreTake(mutex_, pdMS_TO_TICKS(20)) != pdTRUE))
    {
        return; // the caller repeats it every second
    }
    fan_limiter_.setCap(max_rpm, full_duty_rpm);
    fan_target_c_ = static_cast<float>(target_c);
    xSemaphoreGive(mutex_);
}

uint8_t ThermalController::lowestDuty() const
{
    return std::min(config_.min_fan_speed, fan_limit_pct_.load(std::memory_order_relaxed));
}

void ThermalController::updateFanLimitLocked(ThermalState state)
{
    uint8_t limit = config_.max_fan_speed;
    if (fan_limiter_.capped())
    {
        // Every fan gets the same duty, so the fastest one decides.
        uint8_t duty = 0U;
        uint16_t rpm = 0U;
        for (const auto *fan : fans_)
        {
            FanStatus status = {};
            if ((fan != nullptr) && (fan->getStatus(&status) == ESP_OK) && status.has_tach &&
                status.present && (status.rpm > rpm))
            {
                duty = status.speed_percent;
                rpm = status.rpm;
            }
        }
        fan_limiter_.sample(duty, rpm);
        if (state == ThermalState::NORMAL)
        {
            // Wins over the minimum duty, which alone makes 2,129 RPM on a production fan.
            limit = std::max(kLowestCappedPct, fan_limiter_.limitPercent(config_.max_fan_speed));
        }
    }
    fan_limit_pct_.store(limit, std::memory_order_relaxed);
}

uint8_t ThermalController::applyFanSpeedLocked(const ControllingZone &controlling)
{
    updateFanLimitLocked(controlling.state);
    uint8_t fan_speed = calculateFanSpeed(controlling.temperature_c, controlling.thresholds);
    cooling_fan_speed_.store(fan_speed);
    if (controlling.state == ThermalState::NORMAL)
    {
        fan_speed = applyShow(fan_speed, max_temperature_);
    }
    setAllFanSpeed(fan_speed);
    return fan_speed;
}

void ThermalController::reportCycle(ThermalState old_state, const ControllingZone &controlling,
                                    uint8_t fan_speed)
{
    const ThermalState new_state = controlling.state;
    const char *zone_name = (controlling.zone != nullptr) ? controlling.zone : "none";

    // Log state transitions
    if (new_state != old_state)
    {
        const char *state_names[] = {"NORMAL", "WARNING", "CRITICAL", "SHUTDOWN"};
        ESP_LOGW(TAG, "Thermal state change: %s -> %s (max temp: %.1f C, zone: %s, fan: %u%%)",
                 state_names[static_cast<int>(old_state)], state_names[static_cast<int>(new_state)],
                 controlling.temperature_c, zone_name, fan_speed);
    }

    // Handle critical states
    switch (new_state)
    {
    case ThermalState::WARNING:
        // Log periodically
        ESP_LOGW(TAG, "Temperature warning: %.1f C in zone '%s' (threshold: %.1f C)",
                 controlling.temperature_c, zone_name, controlling.thresholds.warning_temp_c);
        break;

    case ThermalState::CRITICAL:
        ESP_LOGE(TAG, "CRITICAL temperature: %.1f C in zone '%s' (threshold: %.1f C)",
                 controlling.temperature_c, zone_name, controlling.thresholds.critical_temp_c);
        break;

    case ThermalState::SHUTDOWN:
        ESP_LOGE(TAG, "SHUTDOWN temperature reached: %.1f C in zone '%s' (threshold: %.1f C)",
                 controlling.temperature_c, zone_name, controlling.thresholds.shutdown_temp_c);

        // Invoke shutdown callback
        if (shutdown_callback_ != nullptr)
        {
            shutdown_callback_(controlling.temperature_c, shutdown_user_data_);
        }
        break;

    case ThermalState::NORMAL:
    default:
        break;
    }

    // Every cycle, not only on change: policy built on this needs to keep
    // backing off while the temperature stays high, and to see a sustained
    // return to NORMAL before it undoes anything.
    notifyState(new_state, controlling.temperature_c);
}

uint8_t ThermalController::calculateFanSpeed(float temperature,
                                             const ZoneThresholdConfig &thresholds)
{
    const float dt_s = std::max(0.001f, static_cast<float>(config_.poll_interval_ms) / 1000.0f);

    if (std::isnan(temperature))
    {
        last_fan_speed_ = config_.max_fan_speed;
        fan_pid_.reset(static_cast<float>(last_fan_speed_));
        return last_fan_speed_;
    }

    if (temperature >= thresholds.critical_temp_c)
    {
        // Max at once; the PID keeps tracking so it ramps down from here.
        last_fan_speed_ = config_.max_fan_speed;
        fan_pid_.hold(temperature, static_cast<float>(last_fan_speed_), dt_s);
        return last_fan_speed_;
    }

    const FanPidParams params = {.target_temp_c = fan_limiter_.capped() ? fan_target_c_
                                                                        : config_.pid_target_temp_c,
                                 .kp = config_.pid_kp,
                                 .ki = config_.pid_ki,
                                 .kd = config_.pid_kd,
                                 .output_min = static_cast<float>(lowestDuty()),
                                 .output_max = static_cast<float>(
                                     fan_limit_pct_.load(std::memory_order_relaxed)),
                                 .dt_s = dt_s};
    const float output = fan_pid_.step(temperature, params);

    last_fan_speed_ = static_cast<uint8_t>(std::lround(output));
    return last_fan_speed_;
}

ThermalState ThermalController::determineState(ThermalState previous_state, float temperature,
                                               const ZoneThresholdConfig &thresholds) const
{
    if (std::isnan(temperature))
    {
        return ThermalState::NORMAL;
    }

    // Apply hysteresis: use lower threshold when transitioning down
    float hysteresis = config_.hysteresis_c;

    switch (previous_state)
    {
    case ThermalState::SHUTDOWN:
        // Only leave shutdown state if temperature drops below critical with hysteresis
        if (temperature < thresholds.shutdown_temp_c - hysteresis)
        {
            if (temperature >= thresholds.critical_temp_c)
            {
                return ThermalState::CRITICAL;
            }
            else if (temperature >= thresholds.warning_temp_c)
            {
                return ThermalState::WARNING;
            }
            else
            {
                return ThermalState::NORMAL;
            }
        }
        return ThermalState::SHUTDOWN;

    case ThermalState::CRITICAL:
        if (temperature >= thresholds.shutdown_temp_c)
        {
            return ThermalState::SHUTDOWN;
        }
        if (temperature < thresholds.critical_temp_c - hysteresis)
        {
            if (temperature >= thresholds.warning_temp_c)
            {
                return ThermalState::WARNING;
            }
            return ThermalState::NORMAL;
        }
        return ThermalState::CRITICAL;

    case ThermalState::WARNING:
        if (temperature >= thresholds.shutdown_temp_c)
        {
            return ThermalState::SHUTDOWN;
        }
        if (temperature >= thresholds.critical_temp_c)
        {
            return ThermalState::CRITICAL;
        }
        if (temperature < thresholds.warning_temp_c - hysteresis)
        {
            return ThermalState::NORMAL;
        }
        return ThermalState::WARNING;

    case ThermalState::NORMAL:
    default:
        if (temperature >= thresholds.shutdown_temp_c)
        {
            return ThermalState::SHUTDOWN;
        }
        if (temperature >= thresholds.critical_temp_c)
        {
            return ThermalState::CRITICAL;
        }
        if (temperature >= thresholds.warning_temp_c)
        {
            return ThermalState::WARNING;
        }
        return ThermalState::NORMAL;
    }
}

uint8_t ThermalController::applyShow(uint8_t cooling_speed, float hottest_c) const
{
    const int16_t show = show_fan_speed_.load();
    if (show < 0)
    {
        return cooling_speed;
    }
    if (show == 0)
    {
        // A brief stop for the sound of the spin-up after it: only when cool,
        // and never longer than kShowStopMaxMs whatever the caller does.
        const int64_t stopped_ms = (esp_timer_get_time() / 1000) - show_stop_since_ms_.load();
        const bool stop_ok = std::isfinite(hottest_c) && (hottest_c < kShowStopMaxTempC) &&
                             (stopped_ms < kShowStopMaxMs);
        return stop_ok ? 0U : cooling_speed;
    }
    const uint8_t limit = fan_limit_pct_.load(std::memory_order_relaxed); // the mode's fan cap
    const uint8_t asked = static_cast<uint8_t>((show > 100) ? 100 : show);
    const uint8_t want = std::min(asked, limit);
    return (want > cooling_speed) ? want : cooling_speed;   // never less air than cooling asks
}

void ThermalController::setShowFanSpeed(int16_t percent)
{
    const int16_t clamped = (percent < -1) ? static_cast<int16_t>(-1) : percent;
    if (clamped == 0)
    {
        show_stop_since_ms_.store(esp_timer_get_time() / 1000);
    }
    if (show_fan_speed_.exchange(clamped) == clamped)
    {
        return;
    }
    // Apply now rather than at the next poll; only in NORMAL, as the poll would.
    // Under the controller's mutex, so it never interleaves with a poll's write.
    if ((mutex_ != nullptr) && (xSemaphoreTake(mutex_, pdMS_TO_TICKS(20)) == pdTRUE))
    {
        if (state_ == ThermalState::NORMAL)
        {
            setAllFanSpeed(applyShow(cooling_fan_speed_.load(), max_temperature_));
        }
        xSemaphoreGive(mutex_);
    }
}

void ThermalController::setAllFanSpeed(uint8_t speed_percent)
{
    uint8_t clamped_speed = speed_percent;
    if (clamped_speed > 100U)
    {
        clamped_speed = 100U;
    }
    if (clamped_speed > 0U)
    {
        clamped_speed =
            std::max(lowestDuty(), std::min(config_.max_fan_speed, clamped_speed));
    }

    for (auto *fan : fans_)
    {
        if (fan == nullptr)
        {
            continue;
        }

        esp_err_t err = fan->setSpeed(clamped_speed);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to set fan speed on %s: %s", fan->getName(),
                     esp_err_to_name(err));
        }
    }
}

const char *ThermalController::normalizeZone(const char *zone)
{
    if (zone == nullptr || zone[0] == '\0')
    {
        return kZoneDefault;
    }
    return zone;
}

bool ThermalController::validateConfig(const ThermalConfig &config, const char *threshold_error)
{
    if (!validateThresholdOrder(
            {config.warning_temp_c, config.critical_temp_c, config.shutdown_temp_c}))
    {
        ESP_LOGE(TAG, "%s", threshold_error);
        return false;
    }
    if (!validateFanBounds(config))
    {
        ESP_LOGE(TAG, "Invalid fan/PID bounds");
        return false;
    }
    if (!validatePidTarget(config.pid_target_temp_c))
    {
        ESP_LOGE(TAG, "Invalid PID target temperature: %.1f C (allowed %.1f..%.1f C)",
                 config.pid_target_temp_c, kPidTargetTempMinC, kPidTargetTempMaxC);
        return false;
    }
    return true;
}

bool ThermalController::validateThresholdOrder(const ZoneThresholdConfig &thresholds)
{
    return thresholds.warning_temp_c < thresholds.critical_temp_c &&
           thresholds.critical_temp_c < thresholds.shutdown_temp_c;
}

bool ThermalController::validateFanBounds(const ThermalConfig &config)
{
    return config.min_fan_speed <= config.max_fan_speed;
}

bool ThermalController::validatePidTarget(float target_temp_c)
{
    return std::isfinite(target_temp_c) && target_temp_c >= kPidTargetTempMinC &&
           target_temp_c <= kPidTargetTempMaxC;
}

ZoneThresholdConfig ThermalController::thresholdsForZone(const char *zone) const
{
    const char *zone_name = normalizeZone(zone);
    for (const auto &entry : zone_thresholds_)
    {
        if (strcmp(entry.zone, zone_name) == 0)
        {
            return entry.thresholds;
        }
    }
    return {config_.warning_temp_c, config_.critical_temp_c, config_.shutdown_temp_c};
}

uint8_t ThermalController::stateRank(ThermalState state)
{
    switch (state)
    {
    case ThermalState::SHUTDOWN:
        return 3U;
    case ThermalState::CRITICAL:
        return 2U;
    case ThermalState::WARNING:
        return 1U;
    case ThermalState::NORMAL:
    default:
        return 0U;
    }
}

ThermalState ThermalController::stateFromRank(uint8_t rank)
{
    switch (rank)
    {
    case 3U:
        return ThermalState::SHUTDOWN;
    case 2U:
        return ThermalState::CRITICAL;
    case 1U:
        return ThermalState::WARNING;
    case 0U:
    default:
        return ThermalState::NORMAL;
    }
}

void ThermalController::resetPidState()
{
    fan_pid_.reset(static_cast<float>(last_fan_speed_));
}

} // namespace PMThermal
