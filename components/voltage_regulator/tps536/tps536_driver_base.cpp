// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tps536_driver_base.cpp
 * @brief Code shared by the TPS53679 and TPS53647 drivers
 *
 * Moved unchanged from the two driver copies, where each was identical after renaming the part
 * number. Log lines keep the part's tag through log_tag_.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "tps536_driver_base.h"
#include "tps536_vid_tables.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <array>
#include <cmath>

namespace PMVoltageRegulator
{

uint16_t TPS536DriverBase::snapFrequency(uint32_t requested_khz)
{
    uint32_t clamped = requested_khz;
    if (clamped < K_MIN_FREQUENCY_KHZ)
    {
        clamped = K_MIN_FREQUENCY_KHZ;
    }
    if (clamped > K_MAX_FREQUENCY_KHZ)
    {
        clamped = K_MAX_FREQUENCY_KHZ;
    }

    uint32_t snapped =
        ((clamped + (K_FREQUENCY_STEP_KHZ / 2U)) / K_FREQUENCY_STEP_KHZ) * K_FREQUENCY_STEP_KHZ;
    if (snapped < K_MIN_FREQUENCY_KHZ)
    {
        snapped = K_MIN_FREQUENCY_KHZ;
    }
    if (snapped > K_MAX_FREQUENCY_KHZ)
    {
        snapped = K_MAX_FREQUENCY_KHZ;
    }
    return static_cast<uint16_t>(snapped);
}

static uint32_t absDiffU32(uint32_t lhs, uint32_t rhs)
{
    return (lhs >= rhs) ? (lhs - rhs) : (rhs - lhs);
}

int16_t TPS536DriverBase::clampTrimSteps(int32_t steps)
{
    if (steps < static_cast<int32_t>(K_VID_OFFSET_STEPS_MIN))
    {
        return K_VID_OFFSET_STEPS_MIN;
    }
    if (steps > static_cast<int32_t>(K_VID_OFFSET_STEPS_MAX))
    {
        return K_VID_OFFSET_STEPS_MAX;
    }
    return static_cast<int16_t>(steps);
}

static const std::array<uint16_t, 256> &selectVidTable(bool table_5mv)
{
    return table_5mv ? TPS536VidTable::kVid5mVToMv : TPS536VidTable::kVid10mVToMv;
}

static uint8_t findNearestVid(uint32_t voltage_mv_unscaled,
                              const std::array<uint16_t, 256> &vid_table)
{
    if (voltage_mv_unscaled < static_cast<uint32_t>(vid_table[1]))
    {
        return 0U;
    }
    if (voltage_mv_unscaled >= static_cast<uint32_t>(vid_table[255]))
    {
        return 0xFFU;
    }

    uint8_t best_code = 1U;
    uint32_t best_delta =
        absDiffU32(voltage_mv_unscaled, static_cast<uint32_t>(vid_table[best_code]));
    for (uint16_t code = 2U; code <= 255U; code++)
    {
        uint32_t delta = absDiffU32(voltage_mv_unscaled, static_cast<uint32_t>(vid_table[code]));
        if ((delta < best_delta) ||
            ((delta == best_delta) && (code > static_cast<uint16_t>(best_code))))
        {
            best_delta = delta;
            best_code = static_cast<uint8_t>(code);
        }
    }

    return best_code;
}

// =========================================================================
// Construction
// =========================================================================

TPS536DriverBase::TPS536DriverBase(const BoardConfig::VRConfig &config, const char *log_tag)
    : PMBusVRDriver(config, log_tag),
      current_limit_ma_(config.current_limit),
      trim_steps_(clampTrimSteps(config.default_trim_steps)),
      // The board's default_switching_frequency_khz; 0 means the yaml left it out.
      switching_frequency_khz_(snapFrequency((config.default_switching_frequency_khz != 0U)
                                                 ? config.default_switching_frequency_khz
                                                 : static_cast<uint32_t>(K_DEFAULT_FREQUENCY_KHZ)))
{
}

// =========================================================================
// IComponent — shared start/stop and initialisation steps
// =========================================================================

esp_err_t TPS536DriverBase::start()
{
    if (status_ != VRStatus::READY && status_ != VRStatus::ENABLED)
    {
        ESP_LOGE(log_tag_, "Cannot start: not initialized (status=%d)", static_cast<int>(status_));
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(log_tag_, "Starting TPS536: %s (default voltage: %lu mV)", config_.name,
             static_cast<unsigned long>(config_.default_voltage));

    esp_err_t err = setVoltage(config_.default_voltage);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to set default voltage: %s", esp_err_to_name(err));
        return err;
    }

    err = setCurrentLimit(config_.current_limit);
    if (err != ESP_OK)
    {
        ESP_LOGW(log_tag_, "Failed to set current limit: %s", esp_err_to_name(err));
    }

    err = enable();
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to enable output: %s", esp_err_to_name(err));
        return err;
    }

    err = waitForPowerGood(5000);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Power good failed during start");
        status_ = VRStatus::FAULTED;
        return err;
    }

    err = startPowerGoodMonitor();
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to start PGOOD monitor: %s", esp_err_to_name(err));
        status_ = VRStatus::FAULTED;
        return err;
    }

    running_ = true;
    ESP_LOGI(log_tag_, "TPS536 started: %s (voltage=%lu mV, output enabled)", config_.name,
             static_cast<unsigned long>(target_voltage_mv_));

    return ESP_OK;
}

esp_err_t TPS536DriverBase::stop()
{
    ESP_LOGI(log_tag_, "Stopping TPS536: %s", config_.name);

    stopPowerGoodMonitor();

    esp_err_t err = disable();
    if (err != ESP_OK)
    {
        ESP_LOGW(log_tag_, "Failed to disable output during stop: %s", esp_err_to_name(err));
    }

    running_ = false;
    status_ = VRStatus::READY;
    return ESP_OK;
}

esp_err_t TPS536DriverBase::beginInitialize()
{
    ESP_LOGI(log_tag_, "Initializing TPS536: %s", config_.name);
    status_ = VRStatus::INITIALIZING;

    esp_err_t err = connectI2CBus(K_I2C_ADDRESS_MIN, K_I2C_ADDRESS_MAX);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to connect I2C device: %s", esp_err_to_name(err));
        status_ = VRStatus::ERROR;
        return err;
    }

    // --- Enable GPIO (start disabled) ---
    if (config_.enable_pin != GPIO_NUM_NC)
    {
        err = configureEnablePin(GPIO_MODE_INPUT_OUTPUT, 0U);
        if (err != ESP_OK)
        {
            ESP_LOGE(log_tag_, "Failed to configure enable GPIO %d: %s", config_.enable_pin,
                     esp_err_to_name(err));
            status_ = VRStatus::ERROR;
            return err;
        }
        gpio_set_drive_capability(config_.enable_pin, GPIO_DRIVE_CAP_3);
    }

    return ESP_OK;
}

esp_err_t TPS536DriverBase::finishStartupFaultClear(esp_err_t clear_err)
{
    if (clear_err != ESP_OK)
    {
        ESP_LOGW(log_tag_, "Failed to clear startup faults");
    }
    vTaskDelay(pdMS_TO_TICKS(K_CML_RETRY_DELAY_MS));

    // STATUS_CML=0x02 (COM_FAIL) can be transient after warm reboot.
    // Retry once after CLEAR_FAULTS; fail if persistent or hard bits set.
    {
        uint8_t startup_cml = 0;
        if (readRegister8(TPS536Reg::STATUS_CML, &startup_cml) == ESP_OK && startup_cml != 0U)
        {
            if ((startup_cml & K_STATUS_CML_HARD_MASK) != 0U)
            {
                ESP_LOGE(log_tag_, "STATUS_CML=0x%02X during init - hard PMBus fault", startup_cml);
                status_ = VRStatus::ERROR;
                return ESP_FAIL;
            }

            if ((startup_cml & K_STATUS_CML_COM_FAIL) != 0U)
            {
                ESP_LOGW(log_tag_, "STATUS_CML=0x%02X during init - retrying after CLEAR_FAULTS",
                         startup_cml);
                if (sendCommand(TPS536Reg::CLEAR_FAULTS) == ESP_OK)
                {
                    vTaskDelay(pdMS_TO_TICKS(K_CML_RETRY_DELAY_MS));
                }

                uint8_t retry_cml = 0;
                if (readRegister8(TPS536Reg::STATUS_CML, &retry_cml) == ESP_OK && retry_cml != 0U)
                {
                    ESP_LOGE(log_tag_, "STATUS_CML persists after retry: 0x%02X", retry_cml);
                    status_ = VRStatus::ERROR;
                    return ESP_FAIL;
                }
            }
            else
            {
                ESP_LOGE(log_tag_, "STATUS_CML=0x%02X during init - unsupported fault bits",
                         startup_cml);
                status_ = VRStatus::ERROR;
                return ESP_FAIL;
            }
        }
    }

    return ESP_OK;
}

esp_err_t TPS536DriverBase::finishInitialize()
{
    // --- Cache VID table parameters and scale from device ---
    esp_err_t err = cacheVidParametersFromDevice();
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to cache VID parameters");
        status_ = VRStatus::ERROR;
        return err;
    }

    ESP_LOGI(log_tag_, "TPS536 initialized: %s (base=%.3fV step=%.3fmV scale=%.3f)", config_.name,
             static_cast<double>(vid_base_), static_cast<double>(vid_step_ * 1000.0f),
             static_cast<double>(scale_loop_));

    status_ = VRStatus::READY;
    return ESP_OK;
}

esp_err_t TPS536DriverBase::reapplyTargetAfterVboot()
{
    // The part ramps to VBOOT on enable, and a VOUT_COMMAND written while it was off does not
    // survive that. Periodic maintenance sets the runtime voltage with the rail down, so once the
    // rail is up, re-issue the target if it differs. On the TPS53647 readPage()/setPage() touch no
    // register.
    if (vboot_mv_ != 0U && mvToVid(target_voltage_mv_) != mvToVid(vboot_mv_))
    {
        static constexpr uint32_t K_VBOOT_SETTLE_TIMEOUT_MS = 50U;
        if (waitForPowerGood(K_VBOOT_SETTLE_TIMEOUT_MS) != ESP_OK)
        {
            ESP_LOGW(log_tag_, "Rail not up %lu ms after enable; re-applying %lu mV anyway",
                     static_cast<unsigned long>(K_VBOOT_SETTLE_TIMEOUT_MS),
                     static_cast<unsigned long>(target_voltage_mv_));
        }
        const uint8_t vout_page = readPage();
        esp_err_t err = setPage(TPS536Reg::PAGE_CHANNEL_A);
        if (err == ESP_OK)
        {
            err = writeRegister16(TPS536Reg::VOUT_COMMAND, mvToVid(target_voltage_mv_));
        }
        (void)setPage(vout_page);
        if (err != ESP_OK)
        {
            ESP_LOGE(log_tag_, "Failed to re-apply %lu mV after enable: %s",
                     static_cast<unsigned long>(target_voltage_mv_), esp_err_to_name(err));
            return err;
        }
        ESP_LOGI(log_tag_, "Re-applied %lu mV after enable (VBOOT %lu mV)",
                 static_cast<unsigned long>(target_voltage_mv_),
                 static_cast<unsigned long>(vboot_mv_));
    }
    return ESP_OK;
}

// =========================================================================
// IVoltageRegulator — Voltage Control
// =========================================================================

uint32_t TPS536DriverBase::getVoltageStepUv() const
{
    float scale = scale_loop_;
    if (!std::isfinite(scale) || scale <= 0.0f)
    {
        scale = 1.0f;
    }
    return static_cast<uint32_t>((vid_step_ * scale * 1000000.0f) + 0.5f);
}

esp_err_t TPS536DriverBase::setVoltage(uint32_t voltage_mv)
{
    if (voltage_mv < config_.min_voltage || voltage_mv > config_.max_voltage)
    {
        ESP_LOGE(log_tag_, "Voltage %lu mV out of range [%lu, %lu]",
                 static_cast<unsigned long>(voltage_mv),
                 static_cast<unsigned long>(config_.min_voltage),
                 static_cast<unsigned long>(config_.max_voltage));
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t saved_page = readPage();
    setPage(TPS536Reg::PAGE_CHANNEL_A);

    // Apply configured VID trim before writing VOUT command.
    esp_err_t err = writeRegister8(TPS536Reg::MFR_SPECIFIC_05, encodeVidOffsetSteps(trim_steps_));
    if (err != ESP_OK)
    {
        setPage(saved_page);
        ESP_LOGE(log_tag_, "Failed to apply VID trim: %s", esp_err_to_name(err));
        return err;
    }

    uint16_t vid = mvToVid(voltage_mv);
    ESP_LOGI(log_tag_, "Setting voltage: %lu mV (VID: 0x%04X)", static_cast<unsigned long>(voltage_mv),
             vid);

    err = writeRegister16(TPS536Reg::VOUT_COMMAND, vid);

    setPage(saved_page);

    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to write VOUT_COMMAND: %s", esp_err_to_name(err));
        return err;
    }

    target_voltage_mv_ = voltage_mv;
    return ESP_OK;
}

esp_err_t TPS536DriverBase::setVoltageTrimSteps(int32_t trim_steps)
{
    if (trim_steps < static_cast<int32_t>(K_VID_OFFSET_STEPS_MIN) ||
        trim_steps > static_cast<int32_t>(K_VID_OFFSET_STEPS_MAX))
    {
        ESP_LOGE(log_tag_, "Trim steps %ld out of range [%d, %d]", static_cast<long>(trim_steps),
                 static_cast<int>(K_VID_OFFSET_STEPS_MIN),
                 static_cast<int>(K_VID_OFFSET_STEPS_MAX));
        return ESP_ERR_INVALID_ARG;
    }

    trim_steps_ = static_cast<int16_t>(trim_steps);

    if (dev_handle_ == nullptr || i2c_bus_ == nullptr)
    {
        return ESP_OK;
    }

    uint8_t saved_page = readPage();
    esp_err_t err = setPage(TPS536Reg::PAGE_CHANNEL_A);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to select PAGE A for trim write: %s", esp_err_to_name(err));
        return err;
    }

    err = writeRegister8(TPS536Reg::MFR_SPECIFIC_05, encodeVidOffsetSteps(trim_steps_));
    setPage(saved_page);
    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to write VID trim: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(log_tag_, "VID trim set to %d steps (%.3f mV)", static_cast<int>(trim_steps_),
             static_cast<float>(trim_steps_) * trimStepMv());
    return ESP_OK;
}

int32_t TPS536DriverBase::getVoltageTrimSteps() const
{
    return static_cast<int32_t>(trim_steps_);
}

esp_err_t TPS536DriverBase::getVoltageTrimStepsRange(int32_t *out_min_steps,
                                       int32_t *out_max_steps) const
{
    if (out_min_steps == nullptr || out_max_steps == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out_min_steps = static_cast<int32_t>(K_VID_OFFSET_STEPS_MIN);
    *out_max_steps = static_cast<int32_t>(K_VID_OFFSET_STEPS_MAX);
    return ESP_OK;
}

uint32_t TPS536DriverBase::getSwitchingFrequencyKHz() const
{
    return static_cast<uint32_t>(switching_frequency_khz_);
}

esp_err_t TPS536DriverBase::getSwitchingFrequencyRangeKHz(uint32_t *out_min_khz,
                                                      uint32_t *out_max_khz) const
{
    if (out_min_khz == nullptr || out_max_khz == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out_min_khz = static_cast<uint32_t>(K_MIN_FREQUENCY_KHZ);
    *out_max_khz = static_cast<uint32_t>(K_MAX_FREQUENCY_KHZ);
    return ESP_OK;
}

esp_err_t TPS536DriverBase::setCurrentLimit(uint32_t current_ma)
{
    if (config_.max_current > 0 && current_ma > config_.max_current)
    {
        ESP_LOGE(log_tag_, "Current limit %lu mA exceeds IC max %lu mA",
                 static_cast<unsigned long>(current_ma),
                 static_cast<unsigned long>(config_.max_current));
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t saved_page = readPage();
    setPage(TPS536Reg::PAGE_CHANNEL_A);

    float current_a = static_cast<float>(current_ma) / 1000.0f;
    uint16_t code = floatToLinear11(current_a, 0);

    ESP_LOGI(log_tag_, "Setting current limit: %lu mA (SLINEAR11: 0x%04X)",
             static_cast<unsigned long>(current_ma), code);

    esp_err_t err = writeRegister16(TPS536Reg::IOUT_OC_FAULT_LIMIT, code);

    setPage(saved_page);

    if (err != ESP_OK)
    {
        ESP_LOGE(log_tag_, "Failed to write IOUT_OC_FAULT_LIMIT: %s", esp_err_to_name(err));
        return err;
    }

    current_limit_ma_ = current_ma;
    return ESP_OK;
}

// =========================================================================
// IVoltageRegulator — Output Control
// =========================================================================

esp_err_t TPS536DriverBase::waitForPowerGood(uint32_t timeout_ms)
{
    static constexpr uint32_t K_POLL_INTERVAL_MS = 5;

    // STATUS_WORD is a paged command (TRM §2.4.45) — force PAGE A
    uint8_t saved_page = readPage();
    setPage(TPS536Reg::PAGE_CHANNEL_A);

    // Wall-clock deadline. Counting only the poll interval ignored the time
    // spent in the STATUS_WORD read, so on a failing bus this "5 second" wait
    // could block startup for minutes while repeatedly tripping bus recovery.
    const TickType_t start_tick = xTaskGetTickCount();
    const TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    while ((xTaskGetTickCount() - start_tick) < timeout_ticks)
    {
        if (powerGoodPinShowsGood())
        {
            ESP_LOGI(log_tag_, "Power good (PGOOD GPIO%d) after %lu ms",
                     static_cast<int>(config_.power_good_pin),
                     static_cast<unsigned long>(pdTICKS_TO_MS(xTaskGetTickCount() - start_tick)));
            setPage(saved_page);
            return ESP_OK;
        }

        uint16_t status_word = 0;
        esp_err_t err = readRegister16(TPS536Reg::STATUS_WORD, &status_word);
        if (err == ESP_OK && (status_word & K_STATUS_PGOOD) == 0 &&
            (status_word & K_STATUS_OFF) == 0)
        {
            ESP_LOGI(log_tag_, "Power good after %lu ms",
                     static_cast<unsigned long>(pdTICKS_TO_MS(xTaskGetTickCount() - start_tick)));
            setPage(saved_page);
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(K_POLL_INTERVAL_MS));
    }

    uint16_t status_word = 0;
    uint8_t status_input = 0;
    uint8_t status_vout = 0;
    uint8_t status_cml = 0;
    uint16_t read_vin = 0;
    uint16_t read_vout = 0;

    (void)readRegister16(TPS536Reg::STATUS_WORD, &status_word);
    (void)readRegister8(TPS536Reg::STATUS_INPUT, &status_input);
    (void)readRegister8(TPS536Reg::STATUS_VOUT, &status_vout);
    (void)readRegister8(TPS536Reg::STATUS_CML, &status_cml);
    (void)readRegister16(TPS536Reg::READ_VIN, &read_vin);
    (void)readRegister16(TPS536Reg::READ_VOUT, &read_vout);

    setPage(saved_page);
    ESP_LOGE(log_tag_, "Power good timeout after %lu ms", static_cast<unsigned long>(timeout_ms));
    ESP_LOGE(log_tag_,
             "PGOOD timeout details: STATUS_WORD=0x%04X STATUS_INPUT=0x%02X STATUS_VOUT=0x%02X "
             "STATUS_CML=0x%02X READ_VIN=0x%04X READ_VOUT=0x%04X",
             status_word, status_input, status_vout, status_cml, read_vin, read_vout);
    return ESP_ERR_TIMEOUT;
}

// =========================================================================
// VID conversion (VR13 mode from VOUT_MODE)
// =========================================================================

esp_err_t TPS536DriverBase::cacheVidParametersFromDevice()
{
    // Defaults match the TPS53679's VR13 5 mV mode.
    vid_table_5mv_ = true;
    vid_base_ = 0.25f;
    vid_step_ = 0.005f;
    scale_loop_ = 1.0f;

    uint8_t saved_page = readPage();
    esp_err_t err = setPage(TPS536Reg::PAGE_CHANNEL_A);
    if (err != ESP_OK)
    {
        return err;
    }

    uint8_t vout_mode = 0;
    if (readRegister8(TPS536Reg::VOUT_MODE, &vout_mode) == ESP_OK)
    {
        uint8_t vid_type = static_cast<uint8_t>(vout_mode & 0x1FU);
        bool is_5mv = (vid_type == 0x01U) || (vid_type == 0x05U) || (vid_type == 0x07U);
        vid_table_5mv_ = is_5mv;
        vid_step_ = is_5mv ? 0.005f : 0.01f;
        vid_base_ = is_5mv ? 0.25f : 0.5f;
        ESP_LOGI(log_tag_, "VOUT_MODE=0x%02X (VID type=0x%02X, %s mode)", vout_mode, vid_type,
                 is_5mv ? "5mV" : "10mV");
    }
    else
    {
        ESP_LOGW(log_tag_, "Failed to read VOUT_MODE, using default 5mV VID table");
    }

    cacheScaleLoopFromDevice();

    esp_err_t restore_err = setPage(saved_page);
    if (restore_err != ESP_OK)
    {
        return restore_err;
    }

    return ESP_OK;
}

uint16_t TPS536DriverBase::mvToVid(uint32_t voltage_mv) const
{
    if (voltage_mv == 0U)
    {
        return 0;
    }

    float scale = scale_loop_;
    if (!std::isfinite(scale) || scale <= 0.0f)
    {
        scale = 1.0f;
    }

    float voltage_mv_unscaled_f = static_cast<float>(voltage_mv) / scale;
    if (!std::isfinite(voltage_mv_unscaled_f) || voltage_mv_unscaled_f <= 0.0f)
    {
        return 0;
    }
    uint32_t voltage_mv_unscaled = static_cast<uint32_t>(lroundf(voltage_mv_unscaled_f));

    const std::array<uint16_t, 256> &vid_table = selectVidTable(vid_table_5mv_);
    return static_cast<uint16_t>(findNearestVid(voltage_mv_unscaled, vid_table));
}

uint32_t TPS536DriverBase::vidToMv(uint16_t vid_code) const
{
    uint8_t vid = static_cast<uint8_t>(vid_code & 0xFFU);
    if (vid == 0)
    {
        return 0;
    }

    float scale = scale_loop_;
    if (!std::isfinite(scale) || scale <= 0.0f)
    {
        scale = 1.0f;
    }

    const std::array<uint16_t, 256> &vid_table = selectVidTable(vid_table_5mv_);
    float scaled_mv = static_cast<float>(vid_table[vid]) * scale;
    if (!std::isfinite(scaled_mv) || scaled_mv <= 0.0f)
    {
        return 0;
    }
    return static_cast<uint32_t>(lroundf(scaled_mv));
}

esp_err_t TPS536DriverBase::readOutputVoltageLinearMv(uint32_t *voltage_mv) const
{
    if (voltage_mv == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t saved_page = readPage();
    esp_err_t err = const_cast<TPS536DriverBase *>(this)->setPage(TPS536Reg::PAGE_CHANNEL_A);
    if (err != ESP_OK)
    {
        return err;
    }

    uint16_t raw = 0;
    err = readRegister16(TPS536Reg::MFR_SPECIFIC_04, &raw);

    const_cast<TPS536DriverBase *>(this)->setPage(saved_page);

    if (err != ESP_OK)
    {
        return err;
    }

    float volts = linear11ToFloat(raw);
    if (!std::isfinite(volts) || volts < 0.0f)
    {
        return ESP_FAIL;
    }

    *voltage_mv = static_cast<uint32_t>(lroundf(volts * 1000.0f));
    return ESP_OK;
}

// =========================================================================
// GPIO enable
// =========================================================================

esp_err_t TPS536DriverBase::setEnablePin(bool level)
{
    if (config_.enable_pin == GPIO_NUM_NC)
    {
        return ESP_OK; // No GPIO, nothing to do
    }

    int expected = level ? 1 : 0;
    int attempts = level ? 10 : 1; // Retry for enable (reference pattern)

    gpio_reset_pin(config_.enable_pin);
    gpio_set_direction(config_.enable_pin, GPIO_MODE_INPUT_OUTPUT);
    gpio_set_drive_capability(config_.enable_pin, GPIO_DRIVE_CAP_3);

    for (int i = 0; i < attempts; i++)
    {
        gpio_set_level(config_.enable_pin, expected);
        int actual = gpio_get_level(config_.enable_pin);
        if (actual == expected)
        {
            return ESP_OK;
        }
        if (level)
        {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }

    ESP_LOGE(log_tag_, "Enable pin GPIO%d stuck (expected %d)", config_.enable_pin, expected);
    return ESP_FAIL;
}

} // namespace PMVoltageRegulator
