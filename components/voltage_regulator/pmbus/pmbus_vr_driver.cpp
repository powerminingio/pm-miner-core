// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pmbus_vr_driver.cpp
 * @brief Shared PMBus voltage-regulator driver helpers
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pmbus_vr_driver.h"
#include "core/fault_injection.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cmath>
#include <cstring>

namespace PMVoltageRegulator
{

namespace
{
static constexpr uint32_t K_PMBUS_RETRY_COUNT = 3U;

// Escalating backoff. A fixed delay re-collides with whatever caused the first
// failure; spreading the retries gives a contended or noisy bus time to settle.
static constexpr uint32_t K_PMBUS_RETRY_DELAY_MS[K_PMBUS_RETRY_COUNT] = {2U, 8U, 32U};

// A 3-byte transaction at 400 kHz takes ~90 us. The old 1000 ms default was
// applied to both the mutex wait and the transaction, so one register read
// could block ~6 s across its retries while holding the bus away from the
// touch controller, against CONFIG_ESP_INT_WDT_TIMEOUT_MS=800.
static constexpr int K_PMBUS_XFER_TIMEOUT_MS = 50;

// Exhausted transactions tolerated before escalating past a device-handle
// re-add to a full bus reset.
static constexpr uint32_t K_PMBUS_MAX_CONSECUTIVE_FAILURES = 3U;

// PMBus standard command, valid on every PMBus device.
static constexpr uint8_t K_PMBUS_STATUS_CML = 0x7EU;

// PMBus standard status registers and bits (PMBus Part II, sections 17.1-17.5),
// used only to fold injected faults into what the device reported.
static constexpr uint8_t K_PMBUS_STATUS_WORD = 0x79U;
static constexpr uint8_t K_PMBUS_STATUS_VOUT = 0x7AU;
static constexpr uint8_t K_PMBUS_STATUS_IOUT = 0x7BU;
static constexpr uint8_t K_PMBUS_STATUS_INPUT = 0x7CU;
static constexpr uint8_t K_PMBUS_READ_VIN = 0x88U;
static constexpr uint16_t K_STATUS_WORD_VOUT = 0x8000U;
static constexpr uint16_t K_STATUS_WORD_IOUT = 0x4000U;
static constexpr uint16_t K_STATUS_WORD_INPUT = 0x2000U;
static constexpr uint16_t K_STATUS_WORD_POWER_GOOD_N = 0x0800U;
static constexpr uint16_t K_STATUS_WORD_IOUT_OC_FAULT = 0x0010U;
static constexpr uint16_t K_STATUS_WORD_VIN_UV_FAULT = 0x0008U;
static constexpr uint8_t K_STATUS_VOUT_UV_FAULT = 0x10U;
static constexpr uint8_t K_STATUS_IOUT_OC_FAULT = 0x80U;
static constexpr uint8_t K_STATUS_IOUT_OC_WARN = 0x20U;
static constexpr uint8_t K_STATUS_INPUT_VIN_OV_FAULT = 0x80U;
static constexpr uint8_t K_STATUS_INPUT_VIN_UV_WARN = 0x20U;
static constexpr uint8_t K_STATUS_INPUT_VIN_UV_FAULT = 0x10U;
/// What READ_VIN reports while VR_INPUT_OV is injected: the 20 V an in-line
/// USB meter once delivered to a board that negotiated 12 V.
static constexpr float K_INJECTED_VIN_OV_V = 20.0F;

static constexpr TickType_t K_PMBUS_LOG_INTERVAL_TICKS = pdMS_TO_TICKS(10000U);

// Long enough that a busy bus does not spuriously fail the take, short enough
// that a wedged driver does not block a caller indefinitely.
static constexpr TickType_t K_PMBUS_LOCK_TIMEOUT_TICKS = pdMS_TO_TICKS(500U);

static bool isTransientI2CError(esp_err_t err)
{
    return (err == ESP_ERR_INVALID_RESPONSE) || (err == ESP_ERR_TIMEOUT) ||
           (err == ESP_ERR_NOT_FINISHED);
}

/// True once at least @p interval has passed since @p last_tick, which is updated in place.
static bool shouldLogNow(TickType_t *last_tick, TickType_t interval)
{
    const TickType_t now = xTaskGetTickCount();
    if ((*last_tick != 0) && ((now - *last_tick) < interval))
    {
        return false;
    }
    *last_tick = now;
    return true;
}
} // namespace

PMBusVRDriver::PMBusVRDriver(const BoardConfig::VRConfig &config, const char *log_tag)
    : config_(config), log_tag_(log_tag), target_voltage_mv_(config.default_voltage)
{
    mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
    if (mutex_ == nullptr)
    {
        ESP_LOGE(log_tag_, "Failed to create driver mutex for %s",
                 (config_.name != nullptr) ? config_.name : "unnamed");
    }
}

const char *PMBusVRDriver::getName() const
{
    return config_.name;
}

bool PMBusVRDriver::isRunning() const
{
    return running_;
}

bool PMBusVRDriver::isEnabled() const
{
    return output_enabled_;
}

uint32_t PMBusVRDriver::getVoltage() const
{
    return target_voltage_mv_;
}

float PMBusVRDriver::getInputVoltage() const
{
    const PMBusTelemetry snapshot = sampleTelemetry();
    return snapshot.valid ? snapshot.vin_v : -1.0f;
}

float PMBusVRDriver::getOutputVoltage() const
{
    const PMBusTelemetry snapshot = sampleTelemetry();
    return snapshot.valid ? snapshot.vout_v : -1.0f;
}

float PMBusVRDriver::getOutputCurrent() const
{
    const PMBusTelemetry snapshot = sampleTelemetry();
    return snapshot.valid ? snapshot.iout_a : -1.0f;
}

float PMBusVRDriver::getOutputPower() const
{
    const PMBusTelemetry snapshot = sampleTelemetry();
    return snapshot.valid ? snapshot.pout_w : -1.0f;
}

float PMBusVRDriver::getTemperature() const
{
    const PMBusTelemetry snapshot = sampleTelemetry();
    return snapshot.valid ? snapshot.temp_c : -1.0f;
}

bool PMBusVRDriver::isFaulted() const
{
    return getFaults() != 0U;
}

uint16_t PMBusVRDriver::getFaults() const
{
    if (!lock())
    {
        return fault_flags_;
    }

    // Faults are decoded as part of the refresh, so this is nearly free when a
    // recent sample exists, and fault state never depends on another caller
    // having invoked getStatus() first.
    ensureFreshTelemetryLocked();
    const uint16_t flags = fault_flags_;

    unlock();
    return flags;
}

VRStatus PMBusVRDriver::getStatus() const
{
    if (!lock())
    {
        return status_;
    }

    // Faults are decoded as part of the refresh, so this costs nothing when a
    // recent sample already exists.
    ensureFreshTelemetryLocked();
    const VRStatus current = status_;

    unlock();
    return current;
}

bool PMBusVRDriver::lock() const
{
    if (mutex_ == nullptr)
    {
        return false;
    }
    return xSemaphoreTake(mutex_, K_PMBUS_LOCK_TIMEOUT_TICKS) == pdTRUE;
}

void PMBusVRDriver::unlock() const
{
    if (mutex_ != nullptr)
    {
        (void)xSemaphoreGive(mutex_);
    }
}

bool PMBusVRDriver::acceptReading(float value, float min_value, float max_value, float *out) const
{
    if (!std::isfinite(value) || (value < min_value) || (value > max_value))
    {
        stats_.implausible++;
        return false;
    }

    *out = value;
    return true;
}

void PMBusVRDriver::ensureFreshTelemetryLocked() const
{
    const TickType_t now = xTaskGetTickCount();

    // Throttle on the last *attempt*, not the last success. Gating on validity
    // meant a dead bus made every getter re-run the whole batch, so the failure
    // path generated far more traffic than the healthy one.
    if (refresh_attempted_ && ((now - last_refresh_tick_) < pdMS_TO_TICKS(K_TELEMETRY_CACHE_MS)))
    {
        return;
    }

    last_refresh_tick_ = now;
    refresh_attempted_ = true;
    (void)refreshTelemetryLocked();
}

void PMBusVRDriver::invalidateTelemetryLocked() const
{
    telemetry_.valid = false;
    telemetry_.status_word_valid = false;
    refresh_attempted_ = false;
}

PMBusTelemetry PMBusVRDriver::sampleTelemetry() const
{
    PMBusTelemetry snapshot = {};

    if (!lock())
    {
        ESP_LOGW(log_tag_, "Telemetry lock timeout on %s",
                 (config_.name != nullptr) ? config_.name : "unnamed");
        return snapshot;
    }

    ensureFreshTelemetryLocked();
    snapshot = telemetry_;

    // A sample nobody could refresh eventually stops being reportable, rather
    // than being served indefinitely as if it were current.
    if (snapshot.valid &&
        ((xTaskGetTickCount() - snapshot.sampled_at) > pdMS_TO_TICKS(K_TELEMETRY_STALE_MS)))
    {
        snapshot.valid = false;
    }

    unlock();
    return snapshot;
}

PMBusVRDriver::~PMBusVRDriver()
{
    disconnectI2CBus();
}

esp_err_t PMBusVRDriver::connectI2CBus(uint8_t min_address, uint8_t max_address)
{
    min_i2c_address_ = min_address;
    max_i2c_address_ = max_address;

    if (config_.i2c_bus == nullptr)
    {
        ESP_LOGE(log_tag_, "I2C bus ID is null");
        return ESP_ERR_INVALID_ARG;
    }
    if (config_.i2c_address < min_i2c_address_ || config_.i2c_address > max_i2c_address_)
    {
        ESP_LOGE(log_tag_, "Invalid I2C address 0x%02X (must be 0x%02X..0x%02X)",
                 config_.i2c_address, min_i2c_address_, max_i2c_address_);
        return ESP_ERR_INVALID_ARG;
    }

    i2c_bus_ = PMHAL::I2CBus::get(config_.i2c_bus);
    if (i2c_bus_ == nullptr)
    {
        ESP_LOGE(log_tag_, "I2C bus '%s' not found", config_.i2c_bus);
        return ESP_ERR_NOT_FOUND;
    }

    return reconnectI2CBus();
}

esp_err_t PMBusVRDriver::reconnectI2CBus()
{
    if (i2c_bus_ == nullptr)
    {
        if (config_.i2c_bus == nullptr)
        {
            return ESP_ERR_INVALID_ARG;
        }
        i2c_bus_ = PMHAL::I2CBus::get(config_.i2c_bus);
        if (i2c_bus_ == nullptr)
        {
            ESP_LOGE(log_tag_, "I2C bus '%s' not found", config_.i2c_bus);
            return ESP_ERR_NOT_FOUND;
        }
    }

    if (dev_handle_ != nullptr)
    {
        esp_err_t rm_err = i2c_bus_->removeDevice(dev_handle_);
        if (rm_err != ESP_OK)
        {
            ESP_LOGW(log_tag_, "Failed to remove PMBus device before reconnect: %s",
                     esp_err_to_name(rm_err));
        }
        dev_handle_ = nullptr;
    }

    esp_err_t add_err = i2c_bus_->addDevice(config_.i2c_address, &dev_handle_);
    if (add_err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to add PMBus device 0x%02X on bus '%s': %s", config_.i2c_address,
                 config_.i2c_bus ? config_.i2c_bus : "null", esp_err_to_name(add_err));
        return add_err;
    }

    return ESP_OK;
}

void PMBusVRDriver::disconnectI2CBus()
{
    if (dev_handle_ != nullptr && i2c_bus_ != nullptr)
    {
        i2c_bus_->removeDevice(dev_handle_);
        dev_handle_ = nullptr;
    }
}

void PMBusVRDriver::waitForMinimumOffTime() const
{
    if (output_enabled_ || (rail_off_since_us_ < 0))
    {
        return;
    }
    const int64_t off_ms = (esp_timer_get_time() - rail_off_since_us_) / 1000;
    if (off_ms < static_cast<int64_t>(K_MIN_RAIL_OFF_MS))
    {
        const uint32_t remaining_ms = K_MIN_RAIL_OFF_MS - static_cast<uint32_t>(off_ms);
        ESP_LOGI(log_tag_, "Rail off for %ld ms; holding it off %lu ms more",
                 static_cast<long>(off_ms), static_cast<unsigned long>(remaining_ms));
        vTaskDelay(pdMS_TO_TICKS(remaining_ms));
    }
}

esp_err_t PMBusVRDriver::configureEnablePin(gpio_mode_t mode, uint32_t initial_level)
{
    if (config_.enable_pin == GPIO_NUM_NC)
    {
        return ESP_OK;
    }

    gpio_config_t gpio_cfg = {};
    gpio_cfg.pin_bit_mask = (1ULL << config_.enable_pin);
    gpio_cfg.mode = mode;
    gpio_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    gpio_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_cfg.intr_type = GPIO_INTR_DISABLE;

    esp_err_t err = gpio_config(&gpio_cfg);
    if (err != ESP_OK)
    {
        return err;
    }

    return gpio_set_level(config_.enable_pin, initial_level);
}

esp_err_t PMBusVRDriver::recoverInvalidState(const char *operation, uint8_t reg_hint) const
{
    ESP_LOGW(log_tag_,
             "PMBus %s returned ESP_ERR_INVALID_STATE (reg=0x%02X), reconnecting I2C device",
             operation, reg_hint);

    return const_cast<PMBusVRDriver *>(this)->reconnectI2CBus();
}

void PMBusVRDriver::logTransactionFailure(const char *operation, uint8_t reg, size_t write_size,
                                          size_t read_size, uint32_t attempt, esp_err_t err) const
{
    const char *const component_name = (config_.name != nullptr) ? config_.name : "unnamed";
    const char *const bus_name = (config_.i2c_bus != nullptr) ? config_.i2c_bus : "null";
    const char *result = "ERROR";
    if (err == ESP_ERR_INVALID_RESPONSE)
    {
        result = "NACK";
    }
    else if (err == ESP_ERR_NOT_FINISHED)
    {
        result = "BUSY";
    }

    // Per-attempt detail is debug-only: on production builds this is compiled
    // out, and a noisy bus would otherwise emit several warnings per read.
    // The counters in stats_ carry this information instead.
    ESP_LOGD(log_tag_,
             "PMBus %s failed: component=%s bus=%s addr=0x%02X reg=0x%02X tx=%lu rx=%lu "
             "attempt=%lu/%lu result=%s error=%s",
             operation, component_name, bus_name, config_.i2c_address, reg,
             static_cast<unsigned long>(write_size), static_cast<unsigned long>(read_size),
             static_cast<unsigned long>(attempt), static_cast<unsigned long>(K_PMBUS_RETRY_COUNT),
             result, esp_err_to_name(err));
}

void PMBusVRDriver::logTransactionRecovery(const char *operation, uint8_t reg, size_t write_size,
                                           size_t read_size, uint32_t failed_attempts,
                                           uint32_t success_attempt) const
{
    if (!shouldLogNow(&last_recovery_log_tick_, K_PMBUS_LOG_INTERVAL_TICKS))
    {
        suppressed_recovery_logs_++;
        return;
    }

    const char *const component_name = (config_.name != nullptr) ? config_.name : "unnamed";
    const char *const bus_name = (config_.i2c_bus != nullptr) ? config_.i2c_bus : "null";
    ESP_LOGW(log_tag_,
             "PMBus %s recovered: component=%s bus=%s addr=0x%02X reg=0x%02X tx=%lu rx=%lu "
             "failed_attempts=%lu success_attempt=%lu/%lu suppressed=%lu",
             operation, component_name, bus_name, config_.i2c_address, reg,
             static_cast<unsigned long>(write_size), static_cast<unsigned long>(read_size),
             static_cast<unsigned long>(failed_attempts),
             static_cast<unsigned long>(success_attempt),
             static_cast<unsigned long>(K_PMBUS_RETRY_COUNT),
             static_cast<unsigned long>(suppressed_recovery_logs_));
    suppressed_recovery_logs_ = 0U;
}

void PMBusVRDriver::logTransactionExhausted(const char *operation, uint8_t reg, size_t write_size,
                                            size_t read_size, uint32_t failed_attempts,
                                            esp_err_t final_error) const
{
    if (!shouldLogNow(&last_exhausted_log_tick_, K_PMBUS_LOG_INTERVAL_TICKS))
    {
        suppressed_exhausted_logs_++;
        return;
    }

    const char *const component_name = (config_.name != nullptr) ? config_.name : "unnamed";
    const char *const bus_name = (config_.i2c_bus != nullptr) ? config_.i2c_bus : "null";
    ESP_LOGE(log_tag_,
             "PMBus %s retries exhausted: component=%s bus=%s addr=0x%02X reg=0x%02X tx=%lu "
             "rx=%lu failed_attempts=%lu final_error=%s status_cml=0x%02X suppressed=%lu",
             operation, component_name, bus_name, config_.i2c_address, reg,
             static_cast<unsigned long>(write_size), static_cast<unsigned long>(read_size),
             static_cast<unsigned long>(failed_attempts), esp_err_to_name(final_error),
             stats_.last_status_cml, static_cast<unsigned long>(suppressed_exhausted_logs_));
    suppressed_exhausted_logs_ = 0U;
}

void PMBusVRDriver::logBusStatsSummary() const
{
    const char *const component_name = (config_.name != nullptr) ? config_.name : "unnamed";
    const char *const bus_name = (config_.i2c_bus != nullptr) ? config_.i2c_bus : "null";

    // INFO so it survives CONFIG_LOG_MAXIMUM_LEVEL=INFO on production builds.
    ESP_LOGI(log_tag_,
             "PMBus health: component=%s bus=%s addr=0x%02X tx=%lu retried=%lu recovered=%lu "
             "failed=%lu busy=%lu reconnects=%lu bus_resets=%lu implausible=%lu "
             "status_cml=0x%02X last_error=%s",
             component_name, bus_name, config_.i2c_address,
             static_cast<unsigned long>(stats_.transactions),
             static_cast<unsigned long>(stats_.retried),
             static_cast<unsigned long>(stats_.recovered),
             static_cast<unsigned long>(stats_.failed),
             static_cast<unsigned long>(stats_.contended),
             static_cast<unsigned long>(stats_.reconnects),
             static_cast<unsigned long>(stats_.bus_resets),
             static_cast<unsigned long>(stats_.implausible), stats_.last_status_cml,
             esp_err_to_name(stats_.last_error));
}

void PMBusVRDriver::resetBusStats() const
{
    stats_ = {};
    consecutive_failures_ = 0U;
    had_failure_ = false;
    last_failure_tick_ = 0;
}

bool PMBusVRDriver::recentCommunicationFailure() const
{
    if (!had_failure_)
    {
        return false;
    }
    return (xTaskGetTickCount() - last_failure_tick_) < pdMS_TO_TICKS(K_COMM_FAULT_WINDOW_MS);
}

void PMBusVRDriver::captureCommunicationFault() const
{
    // The diagnostic read goes through the same retry path that just failed,
    // so it must not be able to re-enter this function.
    if (capturing_cml_)
    {
        return;
    }
    if (i2c_bus_ == nullptr || dev_handle_ == nullptr)
    {
        return;
    }

    // The bus has just failed three times with backoff; retrying a diagnostic
    // read on every exhaustion would roughly double the cost of a bad patch.
    // One sample per interval is enough to classify the failure mode.
    if (!shouldLogNow(&last_cml_capture_tick_, K_PMBUS_LOG_INTERVAL_TICKS))
    {
        return;
    }

    capturing_cml_ = true;

    // Read only. CLEAR_FAULTS (0x03) clears every bit in every status register,
    // not just CML, so issuing it here would erase latched OV/UV/OC/OT state
    // behind the driver's back. Several drivers gate initialization on exactly
    // that latched state, so an auto-clear can turn a designed fail-stop on a
    // hard PMBus fault into a silent pass. Only clearFaults() and each driver's
    // own init sequence may write 0x03.
    const uint8_t reg = K_PMBUS_STATUS_CML;
    uint8_t status_cml = 0U;
    if (writeReadWithRecovery(&reg, 1U, &status_cml, 1U) == ESP_OK)
    {
        stats_.last_status_cml = status_cml;
    }

    capturing_cml_ = false;
}

esp_err_t PMBusVRDriver::checkDeviceResponds() const
{
    if (i2c_bus_ == nullptr || dev_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = i2c_bus_->probe(config_.i2c_address);
    if (err != ESP_OK)
    {
        return err;
    }

    // Straight to the bus, not writeReadWithRecovery(): this runs inside the
    // recovery ladder and must not retry or re-enter it.
    const uint8_t reg = K_PMBUS_STATUS_CML;
    uint8_t value = 0U;
    return i2c_bus_->writeRead(dev_handle_, &reg, 1U, &value, 1U, K_PMBUS_XFER_TIMEOUT_MS);
}

esp_err_t PMBusVRDriver::escalateRecovery(const char *operation) const
{
    if (i2c_bus_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGW(log_tag_, "PMBus %s: %lu consecutive failures on 0x%02X, escalating recovery",
             operation, static_cast<unsigned long>(consecutive_failures_), config_.i2c_address);

    // Step 1: re-add the device handle. Cheap, and enough when only the handle's state machine is
    // confused. It counts only if a register read works too: a bare probe ACK would stop the ladder
    // here while reads keep failing, and the bus reset below would never be reached.
    esp_err_t err = const_cast<PMBusVRDriver *>(this)->reconnectI2CBus();
    stats_.reconnects++;
    if (err == ESP_OK && checkDeviceResponds() == ESP_OK)
    {
        consecutive_failures_ = 0U;
        return ESP_OK;
    }

    // Step 2: reset the bus itself. Only this can release a peripheral that is
    // holding SDA low. Affects every device on the bus.
    err = i2c_bus_->resetBus();
    stats_.bus_resets++;
    if (err != ESP_OK)
    {
        return err;
    }

    err = const_cast<PMBusVRDriver *>(this)->reconnectI2CBus();
    if (err != ESP_OK)
    {
        return err;
    }

    err = checkDeviceResponds();
    if (err == ESP_OK)
    {
        ESP_LOGW(log_tag_, "PMBus device 0x%02X responded after bus reset", config_.i2c_address);
        consecutive_failures_ = 0U;
    }
    else
    {
        ESP_LOGE(log_tag_, "PMBus device 0x%02X silent after bus reset: %s", config_.i2c_address,
                 esp_err_to_name(err));
    }

    return err;
}

esp_err_t PMBusVRDriver::writeWithRecovery(const uint8_t *data, size_t size) const
{
    if (i2c_bus_ == nullptr || dev_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (data == nullptr || size == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    stats_.transactions++;
    if (injectedTransportFailure())
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = ESP_OK;
    uint32_t failed_attempts = 0U;
    for (uint32_t attempt = 0U; attempt < K_PMBUS_RETRY_COUNT; attempt++)
    {
        err = i2c_bus_->write(dev_handle_, data, size, K_PMBUS_XFER_TIMEOUT_MS);
        if (err == ESP_OK)
        {
            if (failed_attempts > 0U)
            {
                stats_.recovered++;
                logTransactionRecovery("write", data[0], size, 0U, failed_attempts, attempt + 1U);
            }
            consecutive_failures_ = 0U;
            return ESP_OK;
        }

        if (failed_attempts == 0U)
        {
            stats_.retried++;
        }
        failed_attempts++;
        stats_.last_error = err;
        if (err == ESP_ERR_NOT_FINISHED)
        {
            stats_.contended++;
        }
        logTransactionFailure("write", data[0], size, 0U, attempt + 1U, err);

        if (err == ESP_ERR_INVALID_STATE)
        {
            esp_err_t recover_err = recoverInvalidState("write", data[0]);
            stats_.reconnects++;
            if (recover_err != ESP_OK)
            {
                return recover_err;
            }
        }
        else if (!isTransientI2CError(err))
        {
            return err;
        }

        if ((attempt + 1U) < K_PMBUS_RETRY_COUNT)
        {
            vTaskDelay(pdMS_TO_TICKS(K_PMBUS_RETRY_DELAY_MS[attempt]));
        }
    }

    stats_.failed++;
    consecutive_failures_++;
    last_failure_tick_ = xTaskGetTickCount();
    had_failure_ = true;
    captureCommunicationFault();
    logTransactionExhausted("write", data[0], size, 0U, failed_attempts, err);

    if (!capturing_cml_ && !suppress_escalation_ &&
        (consecutive_failures_ >= K_PMBUS_MAX_CONSECUTIVE_FAILURES))
    {
        (void)escalateRecovery("write");
    }

    return err;
}

esp_err_t PMBusVRDriver::writeReadWithRecovery(const uint8_t *write_data, size_t write_size,
                                               uint8_t *read_data, size_t read_size) const
{
    if (i2c_bus_ == nullptr || dev_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (write_data == nullptr || write_size == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    stats_.transactions++;
    if (injectedTransportFailure())
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = ESP_OK;
    uint32_t failed_attempts = 0U;
    for (uint32_t attempt = 0U; attempt < K_PMBUS_RETRY_COUNT; attempt++)
    {
        err = i2c_bus_->writeRead(dev_handle_, write_data, write_size, read_data, read_size,
                                  K_PMBUS_XFER_TIMEOUT_MS);
        if (err == ESP_OK)
        {
            if (failed_attempts > 0U)
            {
                stats_.recovered++;
                logTransactionRecovery("write-read", write_data[0], write_size, read_size,
                                       failed_attempts, attempt + 1U);
            }
            consecutive_failures_ = 0U;
            return ESP_OK;
        }

        if (failed_attempts == 0U)
        {
            stats_.retried++;
        }
        failed_attempts++;
        stats_.last_error = err;
        if (err == ESP_ERR_NOT_FINISHED)
        {
            stats_.contended++;
        }
        logTransactionFailure("write-read", write_data[0], write_size, read_size, attempt + 1U,
                              err);

        if (err == ESP_ERR_INVALID_STATE)
        {
            esp_err_t recover_err = recoverInvalidState("write-read", write_data[0]);
            stats_.reconnects++;
            if (recover_err != ESP_OK)
            {
                return recover_err;
            }
        }
        else if (!isTransientI2CError(err))
        {
            return err;
        }

        if ((attempt + 1U) < K_PMBUS_RETRY_COUNT)
        {
            vTaskDelay(pdMS_TO_TICKS(K_PMBUS_RETRY_DELAY_MS[attempt]));
        }
    }

    stats_.failed++;
    consecutive_failures_++;
    last_failure_tick_ = xTaskGetTickCount();
    had_failure_ = true;
    captureCommunicationFault();
    logTransactionExhausted("write-read", write_data[0], write_size, read_size, failed_attempts,
                            err);

    if (!capturing_cml_ && !suppress_escalation_ &&
        (consecutive_failures_ >= K_PMBUS_MAX_CONSECUTIVE_FAILURES))
    {
        (void)escalateRecovery("write-read");
    }

    return err;
}

esp_err_t PMBusVRDriver::writeRegister8(uint8_t reg, uint8_t value) const
{
    uint8_t buf[2] = {reg, value};
    esp_err_t err = writeWithRecovery(buf, sizeof(buf));
    if (err == ESP_OK)
    {
        ESP_LOGD(log_tag_, "PMBus W8 reg=0x%02X val=0x%02X", reg, value);
    }
    else
    {
        ESP_LOGD(log_tag_, "PMBus W8 reg=0x%02X val=0x%02X err=%s", reg, value, esp_err_to_name(err));
    }
    return err;
}

esp_err_t PMBusVRDriver::writeRegister16(uint8_t reg, uint16_t value) const
{
    // PMBus uses little-endian for 16-bit values.
    uint8_t buf[3] = {reg, static_cast<uint8_t>(value & 0xFFU),
                      static_cast<uint8_t>((value >> 8) & 0xFFU)};
    esp_err_t err = writeWithRecovery(buf, sizeof(buf));
    if (err == ESP_OK)
    {
        ESP_LOGD(log_tag_, "PMBus W16 reg=0x%02X val=0x%04X", reg, value);
    }
    else
    {
        ESP_LOGD(log_tag_, "PMBus W16 reg=0x%02X val=0x%04X err=%s", reg, value,
                 esp_err_to_name(err));
    }
    return err;
}

esp_err_t PMBusVRDriver::readRegister8(uint8_t reg, uint8_t *value) const
{
    if (i2c_bus_ == nullptr || dev_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = writeReadWithRecovery(&reg, 1, value, 1);
    if (err == ESP_OK)
    {
        *value = static_cast<uint8_t>(*value | injectedStatusBits8(reg));
        ESP_LOGD(log_tag_, "PMBus R8 reg=0x%02X val=0x%02X", reg, *value);
    }
    else
    {
        ESP_LOGD(log_tag_, "PMBus R8 reg=0x%02X err=%s", reg, esp_err_to_name(err));
    }
    return err;
}

esp_err_t PMBusVRDriver::readRegister16(uint8_t reg, uint16_t *value) const
{
    if (i2c_bus_ == nullptr || dev_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t buf[2] = {};
    esp_err_t err = writeReadWithRecovery(&reg, 1, buf, sizeof(buf));
    if (err != ESP_OK)
    {
        return err;
    }

    *value = static_cast<uint16_t>(buf[0]) | (static_cast<uint16_t>(buf[1]) << 8);
    applyInjectedRead16(reg, value);
    ESP_LOGD(log_tag_, "PMBus R16 reg=0x%02X val=0x%04X", reg, *value);
    return ESP_OK;
}

// ===== Fault injection (core/fault_injection.h) =====
//
// Armed only through the debug endpoint. Folded in at the register level so the
// chip driver's own STATUS decode, the transport counters and the recovery
// policy all run exactly as they would for the real fault.

bool PMBusVRDriver::injectedTransportFailure() const
{
    if (!PMCore::anyFaultInjected() || !PMCore::faultInjected(PMCore::InjectedFault::VR_COMM_LOST))
    {
        return false;
    }
    // Counted like an exhausted transaction, but the recovery ladder is not
    // walked: resetting the shared bus would take the touch controller and the
    // USB-PD sink down with a fault that exists only in software.
    stats_.failed++;
    last_failure_tick_ = xTaskGetTickCount();
    had_failure_ = true;
    return true;
}

uint8_t PMBusVRDriver::injectedStatusBits8(uint8_t reg)
{
    if (!PMCore::anyFaultInjected())
    {
        return 0U;
    }
    uint8_t bits = 0U;
    switch (reg)
    {
    case K_PMBUS_STATUS_VOUT:
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_UNDER_VOLTAGE))
        {
            bits |= K_STATUS_VOUT_UV_FAULT;
        }
        break;
    case K_PMBUS_STATUS_IOUT:
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_OC_FAULT))
        {
            bits |= K_STATUS_IOUT_OC_FAULT;
        }
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_OC_WARN))
        {
            bits |= K_STATUS_IOUT_OC_WARN;
        }
        break;
    case K_PMBUS_STATUS_INPUT:
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_INPUT_OV))
        {
            bits |= K_STATUS_INPUT_VIN_OV_FAULT;
        }
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_INPUT_UV_WARN))
        {
            bits |= K_STATUS_INPUT_VIN_UV_WARN;
        }
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_INPUT_UV_FAULT))
        {
            bits |= K_STATUS_INPUT_VIN_UV_FAULT;
        }
        break;
    default:
        break;
    }
    return bits;
}

void PMBusVRDriver::applyInjectedRead16(uint8_t reg, uint16_t *value) const
{
    if ((value == nullptr) || !PMCore::anyFaultInjected())
    {
        return;
    }
    if (reg == K_PMBUS_STATUS_WORD)
    {
        uint16_t bits = 0U;
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_PG_LOST))
        {
            bits |= K_STATUS_WORD_POWER_GOOD_N;
        }
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_UNDER_VOLTAGE))
        {
            bits |= K_STATUS_WORD_VOUT;
        }
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_OC_FAULT))
        {
            bits |= static_cast<uint16_t>(K_STATUS_WORD_IOUT | K_STATUS_WORD_IOUT_OC_FAULT);
        }
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_OC_WARN))
        {
            bits |= K_STATUS_WORD_IOUT;
        }
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_INPUT_UV_FAULT))
        {
            bits |= static_cast<uint16_t>(K_STATUS_WORD_INPUT | K_STATUS_WORD_VIN_UV_FAULT);
        }
        if (PMCore::faultInjected(PMCore::InjectedFault::VR_INPUT_UV_WARN) ||
            PMCore::faultInjected(PMCore::InjectedFault::VR_INPUT_OV))
        {
            bits |= K_STATUS_WORD_INPUT;
        }
        *value = static_cast<uint16_t>(*value | bits);
    }
    else if ((reg == K_PMBUS_READ_VIN) &&
             PMCore::faultInjected(PMCore::InjectedFault::VR_INPUT_OV))
    {
        *value = floatToLinear11(K_INJECTED_VIN_OV_V);
    }
    else
    {
        // Other registers are reported as read.
    }
}

esp_err_t PMBusVRDriver::sendCommand(uint8_t cmd) const
{
    esp_err_t err = writeWithRecovery(&cmd, 1);
    if (err == ESP_OK)
    {
        ESP_LOGD(log_tag_, "PMBus CMD reg=0x%02X", cmd);
    }
    else
    {
        ESP_LOGD(log_tag_, "PMBus CMD reg=0x%02X err=%s", cmd, esp_err_to_name(err));
    }
    return err;
}

esp_err_t PMBusVRDriver::readBlock(uint8_t reg, uint8_t *buf, size_t buf_len, size_t *out_len) const
{
    if (i2c_bus_ == nullptr || dev_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (buf == nullptr && buf_len > 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    // Phase 1: read count byte.
    uint8_t count = 0;
    esp_err_t err = writeReadWithRecovery(&reg, 1, &count, 1);
    if (err != ESP_OK)
    {
        return err;
    }

    if (count == 0U)
    {
        if (out_len != nullptr)
        {
            *out_len = 0;
        }
        return ESP_OK;
    }
    if (count > 32U)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    // Phase 2: re-issue command and read [count][payload...].
    uint8_t raw[33] = {};
    size_t read_len = static_cast<size_t>(count) + 1U;
    err = writeReadWithRecovery(&reg, 1, raw, read_len);
    if (err != ESP_OK)
    {
        return err;
    }

    size_t data_len = (count > buf_len) ? buf_len : count;
    if (data_len > 0U)
    {
        std::memcpy(buf, &raw[1], data_len);
    }
    if (out_len != nullptr)
    {
        *out_len = data_len;
    }

    return ESP_OK;
}

float PMBusVRDriver::linear11ToFloat(uint16_t value)
{
    int16_t exponent = static_cast<int16_t>(value >> 11);
    int16_t mantissa = static_cast<int16_t>(value & 0x07FF);

    if ((exponent & 0x10) != 0)
    {
        exponent |= static_cast<int16_t>(0xFFE0);
    }
    if ((mantissa & 0x0400) != 0)
    {
        mantissa |= static_cast<int16_t>(0xF800);
    }

    return static_cast<float>(mantissa) * std::pow(2.0f, static_cast<float>(exponent));
}

uint16_t PMBusVRDriver::floatToLinear11(float value)
{
    if (value == 0.0f)
    {
        return 0U;
    }

    int exponent = 0;
    float mantissa_f = value;

    while (mantissa_f >= 1024.0f && exponent < 15)
    {
        mantissa_f /= 2.0f;
        exponent++;
    }
    while (mantissa_f < 512.0f && mantissa_f > -512.0f && exponent > -16)
    {
        mantissa_f *= 2.0f;
        exponent--;
    }

    int mantissa = static_cast<int>(mantissa_f + (mantissa_f >= 0 ? 0.5f : -0.5f));
    if (mantissa > 1023)
    {
        mantissa = 1023;
    }
    if (mantissa < -1024)
    {
        mantissa = -1024;
    }

    uint16_t exp_field = static_cast<uint16_t>(exponent & 0x1F);
    uint16_t mant_field = static_cast<uint16_t>(mantissa & 0x07FF);
    return static_cast<uint16_t>((exp_field << 11) | mant_field);
}

uint16_t PMBusVRDriver::floatToLinear11(float value, int fixed_exponent)
{
    if (fixed_exponent < -16)
    {
        fixed_exponent = -16;
    }
    if (fixed_exponent > 15)
    {
        fixed_exponent = 15;
    }

    float scaled = std::ldexp(value, -fixed_exponent);
    int mantissa = static_cast<int>(std::round(scaled));
    if (mantissa > 1023)
    {
        mantissa = 1023;
    }
    if (mantissa < -1024)
    {
        mantissa = -1024;
    }

    uint16_t exp_field = static_cast<uint16_t>(fixed_exponent & 0x1F);
    uint16_t mant_field = static_cast<uint16_t>(mantissa & 0x07FF);
    return static_cast<uint16_t>((exp_field << 11) | mant_field);
}

} // namespace PMVoltageRegulator
