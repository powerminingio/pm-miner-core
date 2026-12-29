// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tps53647_driver.cpp
 * @brief TPS536xx PMBus Voltage Regulator Driver implementation
 *
 * Written from the TI TPS53647 datasheet.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "tps53647_driver.h"
#include "voltage_regulator/vr_registry.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <array>
#include <cmath>
#include <cstring>
#include <optional>

static const char *const TAG = "TPS53647";
namespace PMVoltageRegulator
{

static bool s_registered_tps53647 = []()
{
    VRRegistry::instance().registerDriver(
        "tps53647", [](const BoardConfig::VRConfig &config) -> IVoltageRegulator *
        {
            static std::array<std::optional<TPS53647Driver>, 8U> s_pool;
            for (auto &slot : s_pool)
            {
                if (!slot.has_value())
                {
                    slot.emplace(config);
                    return &slot.value();
                }
            }
            return nullptr;
        });
    return true;
}();

// =========================================================================
// TPS536xx-specific constants
// =========================================================================

/// Expected DEVICE_CODE.
static constexpr uint16_t K_EXPECTED_DEVICE_CODE_47 = 0x01F0U;

// ON_OFF_CONFIG: only CONTROL pin controls output (GPIO-based enable)
static constexpr uint8_t K_ON_OFF_CONFIG_CP = 0x04;

/// Map snapped kHz value to TPS53647 MFR_SPECIFIC_12[7:4] FSW code.
static uint8_t tps53647FswCodeFromKHz(uint16_t frequency_khz)
{
    switch (frequency_khz)
    {
    case 300:
        return 0x0U;
    case 350:
        return 0x8U;
    case 400:
        return 0x1U;
    case 450:
        return 0x9U;
    case 500:
        return 0x2U;
    case 550:
        return 0xAU;
    case 600:
        return 0x3U;
    case 650:
        return 0xBU;
    case 700:
        return 0x4U;
    case 750:
        return 0xCU;
    case 800:
        return 0x5U;
    case 850:
        return 0xDU;
    case 900:
        return 0x6U;
    case 950:
        return 0xEU;
    case 1000:
        return 0x7U;
    default:
        return 0x2U; // 500 kHz default (NVM default register value 0x20)
    }
}

// =========================================================================
// Construction / Destruction
// =========================================================================

TPS53647Driver::TPS53647Driver(const BoardConfig::VRConfig &config)
    : TPS536DriverBase(config, TAG)
{

    ESP_LOGI(TAG, "TPS536 driver created: %s (platform=%s addr=0x%02X, bus=%s, trim=%d steps)",
             config_.name, config_.platform ? config_.platform : "tps53647", config_.i2c_address,
             config_.i2c_bus ? config_.i2c_bus : "null", static_cast<int>(trim_steps_));
}

TPS53647Driver::~TPS53647Driver()
{
    if (running_)
    {
        stop();
    }
}

// =========================================================================
// IComponent
// =========================================================================

esp_err_t TPS53647Driver::initialize()
{
    esp_err_t err = beginInitialize();
    if (err != ESP_OK)
    {
        return err;
    }

    configurePowerGoodPin();

    // --- POR guard ---
    vTaskDelay(pdMS_TO_TICKS(15));

    // --- Validate device identity ---
    err = validateDeviceId();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Device validation failed for platform '%s'",
                 config_.platform ? config_.platform : "tps53647");
        status_ = VRStatus::ERROR;
        return err;
    }

    // Single channel: no PAGE command; force OFF directly.
    err = writeRegister8(TPS536Reg::OPERATION, 0x00);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to force OPERATION OFF on single-channel device");
    }

    // --- Startup hardening: clear latched PMBus faults before config ---
    err = sendCommand(TPS536Reg::CLEAR_FAULTS);
    err = finishStartupFaultClear(err);
    if (err != ESP_OK)
    {
        return err;
    }

    // --- ON_OFF_CONFIG: CONTROL-pin only ---
    err = writeRegister8(TPS536Reg::ON_OFF_CONFIG, K_ON_OFF_CONFIG_CP);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set ON_OFF_CONFIG");
        status_ = VRStatus::ERROR;
        return err;
    }

    // --- Write full register configuration ---
    err = writeEntireConfig();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "writeEntireConfig failed");
        status_ = VRStatus::ERROR;
        return err;
    }

    return finishInitialize();
}

// =========================================================================
// IVoltageRegulator — Voltage Control
// =========================================================================

esp_err_t TPS53647Driver::setSwitchingFrequencyKHz(uint32_t frequency_khz)
{
    if (frequency_khz == 0U)
    {
        ESP_LOGE(TAG, "Switching frequency must be greater than zero");
        return ESP_ERR_INVALID_ARG;
    }

    uint16_t applied_frequency_khz = snapFrequency(frequency_khz);
    switching_frequency_khz_ = applied_frequency_khz;

    if (dev_handle_ == nullptr || i2c_bus_ == nullptr)
    {
        return ESP_OK;
    }

    uint8_t mfr12 = 0x00U;
    esp_err_t err = readRegister8(TPS536Reg::MFR_SPECIFIC_12, &mfr12);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to read MFR_SPECIFIC_12 before FSW update: %s",
                 esp_err_to_name(err));
        mfr12 = 0x00U;
    }

    uint8_t trise = static_cast<uint8_t>(mfr12 & 0x03U);
    uint8_t fsw_code = tps53647FswCodeFromKHz(applied_frequency_khz);
    uint8_t new_mfr12 = static_cast<uint8_t>((fsw_code << 4U) | trise);

    err = writeRegister8(TPS536Reg::MFR_SPECIFIC_12, new_mfr12);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to write MFR_SPECIFIC_12 (FSW/TRISE): %s",
                 esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG,
             "Switching frequency set via MFR_SPECIFIC_12 to %u kHz (FSW=0x%X TRISE=0x%X)",
             static_cast<unsigned>(applied_frequency_khz), static_cast<unsigned>(fsw_code),
             static_cast<unsigned>(trise));
    return ESP_OK;
}

// =========================================================================
// IVoltageRegulator — Output Control
// =========================================================================

esp_err_t TPS53647Driver::enable()
{
    ESP_LOGI(TAG, "Enabling output: %s", config_.name);

    // Clear latched faults before enabling
    esp_err_t clear_err = clearFaults();
    if (clear_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to clear faults before enable");
    }

    esp_err_t err = setEnablePin(true);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to assert enable pin: %s", esp_err_to_name(err));
        return err;
    }

    err = reapplyTargetAfterVboot();
    if (err != ESP_OK)
    {
        return err;
    }

    output_enabled_ = true;
    status_ = VRStatus::ENABLED;
    return ESP_OK;
}

esp_err_t TPS53647Driver::disable()
{
    ESP_LOGI(TAG, "Disabling output: %s", config_.name);

    esp_err_t err = setEnablePin(false);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to deassert enable pin: %s", esp_err_to_name(err));
        return err;
    }

    output_enabled_ = false;
    if (status_ == VRStatus::ENABLED)
    {
        status_ = VRStatus::READY;
    }
    return ESP_OK;
}

// =========================================================================
// IVoltageRegulator — Telemetry
// =========================================================================

esp_err_t TPS53647Driver::refreshTelemetryLocked() const
{
    // The physical UI starts before VR init and polls telemetry; with no device
    // handle yet every read would fail and be decoded as a COMMUNICATION fault.
    if (dev_handle_ == nullptr || i2c_bus_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t first_err = ESP_OK;
    bool any_ok = false;
    uint16_t raw = 0U;


    // READ_VIN - LINEAR11
    if (readRegister16(TPS536Reg::READ_VIN, &raw) == ESP_OK)
    {
        any_ok = true;
        (void)acceptReading(linear11ToFloat(raw), K_TELEM_VIN_MIN_V, K_TELEM_VIN_MAX_V,
                            &telemetry_.vin_v);
    }
    else if (first_err == ESP_OK)
    {
        first_err = ESP_FAIL;
    }

    // VOUT: the dual-channel part exposes a finer linear measurement in
    // MFR_SPECIFIC_04; fall back to READ_VOUT VID telemetry otherwise.
    bool vout_ok = false;
    if (!vout_ok)
    {
        raw = 0U;
        if (readRegister16(TPS536Reg::READ_VOUT, &raw) == ESP_OK)
        {
            any_ok = true;
            (void)acceptReading(static_cast<float>(vidToMv(raw)) / 1000.0f, K_TELEM_VOUT_MIN_V,
                                K_TELEM_VOUT_MAX_V, &telemetry_.vout_v);
        }
        else if (first_err == ESP_OK)
        {
            first_err = ESP_FAIL;
        }
    }

    // READ_IOUT - LINEAR11.
    raw = 0U;
    if (readRegister16(TPS536Reg::READ_IOUT, &raw) == ESP_OK)
    {
        any_ok = true;
        (void)acceptReading(linear11ToFloat(raw), K_TELEM_IOUT_MIN_A, K_TELEM_IOUT_MAX_A,
                            &telemetry_.iout_a);
    }
    else if (first_err == ESP_OK)
    {
        first_err = ESP_FAIL;
    }

    // READ_POUT - LINEAR11, with a V*I fallback from this same sample.
    raw = 0U;
    bool pout_ok = false;
    if (readRegister16(TPS536Reg::READ_POUT, &raw) == ESP_OK)
    {
        any_ok = true;
        pout_ok = acceptReading(linear11ToFloat(raw), K_TELEM_POWER_MIN_W, K_TELEM_POWER_MAX_W,
                                &telemetry_.pout_w);
    }
    if (!pout_ok && (telemetry_.vout_v >= 0.0f) && (telemetry_.iout_a >= 0.0f))
    {
        telemetry_.pout_w = telemetry_.vout_v * telemetry_.iout_a;
    }

    // READ_TEMPERATURE_1 - LINEAR11
    raw = 0U;
    if (readRegister16(TPS536Reg::READ_TEMPERATURE_1, &raw) == ESP_OK)
    {
        any_ok = true;
        (void)acceptReading(linear11ToFloat(raw), K_TELEM_TEMP_MIN_C, K_TELEM_TEMP_MAX_C,
                            &telemetry_.temp_c);
    }
    else if (first_err == ESP_OK)
    {
        first_err = ESP_FAIL;
    }

    uint16_t status_word = 0U;
    if (readRegister16(TPS536Reg::STATUS_WORD, &status_word) == ESP_OK)
    {
        telemetry_.status_word = status_word;
        telemetry_.status_word_valid = true;
        any_ok = true;
    }
    else
    {
        telemetry_.status_word_valid = false;
    }

    telemetry_.sampled_at = xTaskGetTickCount();
    telemetry_.valid = any_ok;

    // Fault decoding is part of the sample, so the per-page status sub-reads
    // happen once per refresh rather than once per caller.
    (void)updateFaultStatusLocked();

    return any_ok ? ESP_OK : first_err;
}

esp_err_t TPS53647Driver::clearFaults()
{
    uint8_t saved_page = readPage();

    // Clear faults on both channels
    setPage(TPS536Reg::PAGE_CHANNEL_BOTH);
    esp_err_t err = sendCommand(TPS536Reg::CLEAR_FAULTS);

    setPage(saved_page);

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to clear faults: %s", esp_err_to_name(err));
        return err;
    }

    fault_flags_ = 0;
    if (status_ == VRStatus::FAULTED)
    {
        status_ = output_enabled_ ? VRStatus::ENABLED : VRStatus::READY;
    }
    return ESP_OK;
}

// =========================================================================
// Private — I2C helpers
// =========================================================================
// Shared PMBus register helpers are provided by PMBusVRDriver.

// =========================================================================
// Private — PAGE management
// =========================================================================

uint8_t TPS53647Driver::readPage() const
{
    // Single channel: no PAGE register; everything addresses channel A.
    return TPS536Reg::PAGE_CHANNEL_A;
}

esp_err_t TPS53647Driver::setPage(uint8_t page)
{
    // Single channel: no PAGE register to write.
    (void)page;
    return ESP_OK;
}

// =========================================================================
// Private — Device validation
// =========================================================================

esp_err_t TPS53647Driver::validateDeviceId()
{
    // The base class already retries each transaction 3x with backoff, so a
    // larger outer loop only multiplies the attempts.
    static constexpr int K_MAX_RETRIES = 2;
    static constexpr int K_RETRY_DELAY_MS = 3;

    // An absent or unpowered regulator must not reset a bus shared with the
    // display and temperature sensors, repeatedly, during boot.
    const EscalationGuard no_escalation(this);

    for (int attempt = 0; attempt < K_MAX_RETRIES; attempt++)
    {
        uint16_t code = 0;
        esp_err_t err = readRegister16(TPS536Reg::MFR_SPECIFIC_44, &code);
        if (err == ESP_OK)
        {
            ESP_LOGI(TAG, "MFR_SPECIFIC_44 DEVICE_CODE: 0x%04X", code);
            if (code == K_EXPECTED_DEVICE_CODE_47)
            {
                return ESP_OK;
            }
            ESP_LOGE(TAG, "DEVICE_CODE mismatch: expected 0x%04X, got 0x%04X",
                     K_EXPECTED_DEVICE_CODE_47, code);
            return ESP_FAIL;
        }

        if (attempt < K_MAX_RETRIES - 1)
        {
            vTaskDelay(pdMS_TO_TICKS(K_RETRY_DELAY_MS));
        }
    }

    ESP_LOGE(TAG, "Failed to read DEVICE_CODE after %d attempts", K_MAX_RETRIES);
    return ESP_FAIL;
}

// =========================================================================
// Private — VID trim and scale (TPS536DriverBase hooks)
// =========================================================================

// VID trim controls (MFR_SPECIFIC_05, range K_VID_OFFSET_STEPS_MIN..MAX = +/-63)
// SLUSC39B D5h: signed 8-bit VOUT_VID_OFFSET whose LSB is the VID step, 5 mV in
// VR12.0 and 10 mV in VR12.5 (vid_step_, read from VOUT_MODE): +/-315 mV in VR12.0.
float TPS53647Driver::trimStepMv() const
{
    return vid_step_ * 1000.0f;
}

void TPS53647Driver::cacheScaleLoopFromDevice()
{
    // This driver never reads (or writes) VOUT_SCALE_LOOP: scale_loop_ stays 1.0.
}

// The PGOOD GPIO (nerdqaxe++: VR_RDY on GPIO11, open drain with a pull-up) is read
// only while enabling the rail, in waitForPowerGood(), as the SiC450 does. There is
// no runtime monitor task and no recovery callback (TPS53679 only): after start(),
// power-good comes from STATUS_WORD alone.
esp_err_t TPS53647Driver::startPowerGoodMonitor()
{
    return ESP_OK;
}

void TPS53647Driver::stopPowerGoodMonitor()
{
    // No monitor task to stop (see startPowerGoodMonitor()).
}

void TPS53647Driver::configurePowerGoodPin()
{
    power_good_pin_ready_ = false;
    if (config_.power_good_pin == GPIO_NUM_NC)
    {
        return;
    }

    // A plain input: no interrupt, so no ISR service (AGENTS.md). The board pulls
    // the open-drain output up, so no internal pull either.
    gpio_config_t pgood_cfg = {};
    pgood_cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(config_.power_good_pin));
    pgood_cfg.mode = GPIO_MODE_INPUT;
    pgood_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    pgood_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    pgood_cfg.intr_type = GPIO_INTR_DISABLE;

    const esp_err_t err = gpio_config(&pgood_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "PGOOD GPIO%d not configured (%s); power-good from STATUS_WORD only",
                 static_cast<int>(config_.power_good_pin), esp_err_to_name(err));
        return;
    }

    power_good_pin_ready_ = true;
    ESP_LOGI(TAG, "PGOOD GPIO%d read while enabling (active_%s)",
             static_cast<int>(config_.power_good_pin),
             config_.power_good_active_high ? "high" : "low");
}

bool TPS53647Driver::powerGoodPinShowsGood() const
{
    if (!power_good_pin_ready_)
    {
        return false;
    }
    const int level = gpio_get_level(config_.power_good_pin);
    return config_.power_good_active_high ? (level != 0) : (level == 0);
}

// SLUSC39B D5h VOUT_VID_OFFSET is plain 8-bit two's complement. (The TPS53679's
// 6-bit base plus 2-bit extension format would turn -4 steps into +60 here.)
uint8_t TPS53647Driver::encodeVidOffsetSteps(int16_t steps_in) const
{
    int16_t steps = steps_in;
    if (steps < K_VID_OFFSET_STEPS_MIN)
    {
        steps = K_VID_OFFSET_STEPS_MIN;
    }
    if (steps > K_VID_OFFSET_STEPS_MAX)
    {
        steps = K_VID_OFFSET_STEPS_MAX;
    }

    return static_cast<uint8_t>(static_cast<uint16_t>(steps) & 0xFFU);
}

// =========================================================================
// Private — Full register programming
// =========================================================================

esp_err_t TPS53647Driver::writeEntireConfig()
{
    esp_err_t result = ESP_OK;

    // Derive limits from board config
    float vout_cmd_v = static_cast<float>(config_.default_voltage) / 1000.0f;
    float vout_min_v = static_cast<float>(config_.min_voltage) / 1000.0f;
    float vout_max_v = static_cast<float>(config_.max_voltage) / 1000.0f;
    float vin_ov_v = static_cast<float>(config_.input_max_voltage) / 1000.0f;
    float iout_oc_warn_a = static_cast<float>(config_.current_limit) / 1000.0f;
    float iout_oc_fault_a = iout_oc_warn_a * 1.15f;

    float margin_high_v = K_MARGIN_HIGH_V;
    float margin_low_v = K_MARGIN_LOW_V;
    if (margin_high_v > vout_max_v)
    {
        margin_high_v = vout_max_v;
    }
    if (margin_low_v < vout_min_v)
    {
        margin_low_v = vout_min_v;
    }
    if (margin_low_v > margin_high_v)
    {
        margin_low_v = margin_high_v;
    }

    ESP_LOGI(TAG, "--- Writing TPS53647 config ---");

    if (writeRegister8(TPS536Reg::ON_OFF_CONFIG, K_ON_OFF_CONFIG_CP) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set ON_OFF_CONFIG");
        result = ESP_FAIL;
    }

    if (writeRegister8(TPS536Reg::OPERATION, 0x00U) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set OPERATION OFF");
        result = ESP_FAIL;
    }

    uint16_t freq_code = snapFrequency(static_cast<uint32_t>(switching_frequency_khz_));
    uint8_t mfr12 = 0x00U;
    if (readRegister8(TPS536Reg::MFR_SPECIFIC_12, &mfr12) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to read MFR_SPECIFIC_12; using TRISE=0");
        mfr12 = 0x00U;
    }
    uint8_t trise = static_cast<uint8_t>(mfr12 & 0x03U);
    uint8_t fsw_code = tps53647FswCodeFromKHz(freq_code);
    uint8_t new_mfr12 = static_cast<uint8_t>((fsw_code << 4U) | trise);
    ESP_LOGI(TAG, "MFR_SPECIFIC_12 FSW/TRISE: 0x%02X (target %d kHz)", new_mfr12,
             static_cast<int>(freq_code));
    if (writeRegister8(TPS536Reg::MFR_SPECIFIC_12, new_mfr12) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set MFR_SPECIFIC_12; continuing with controller default");
    }

    // Zero droop percentage (single-channel TPS53647 command set).
    if (writeRegister8(TPS536Reg::MFR_SPECIFIC_08, 0x00U) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set MFR_SPECIFIC_08 droop");
        result = ESP_FAIL;
    }

    uint16_t vout_cmd_vid = mvToVid(config_.default_voltage);
    ESP_LOGI(TAG, "VOUT_COMMAND: %.3f V (VID 0x%04X)", vout_cmd_v, vout_cmd_vid);
    if (writeRegister16(TPS536Reg::VOUT_COMMAND, vout_cmd_vid) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_COMMAND");
        result = ESP_FAIL;
    }

    if (writeRegister8(TPS536Reg::MFR_SPECIFIC_11, static_cast<uint8_t>(vout_cmd_vid & 0xFFU)) !=
        ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VBOOT_VID");
        result = ESP_FAIL;
    }
    else
    {
        vboot_mv_ = config_.default_voltage;
    }

    ESP_LOGI(TAG, "VOUT_MAX: %.3f V", vout_max_v);
    if (writeRegister16(TPS536Reg::VOUT_MAX, mvToVid(config_.max_voltage)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_MAX");
        result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "VOUT_MARGIN_HIGH: %.3f V", margin_high_v);
    if (writeRegister16(TPS536Reg::VOUT_MARGIN_HIGH,
                        mvToVid(static_cast<uint32_t>(lroundf(margin_high_v * 1000.0f)))) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_MARGIN_HIGH");
        result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "VOUT_MARGIN_LOW: %.3f V", margin_low_v);
    if (writeRegister16(TPS536Reg::VOUT_MARGIN_LOW,
                        mvToVid(static_cast<uint32_t>(lroundf(margin_low_v * 1000.0f)))) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_MARGIN_LOW");
        result = ESP_FAIL;
    }

    if (writeRegister8(TPS536Reg::MFR_SPECIFIC_05, encodeVidOffsetSteps(trim_steps_)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to apply VID trim (MFR_SPECIFIC_05)");
        result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "IOUT_OC_WARN_LIMIT: %.1f A", iout_oc_warn_a);
    if (writeRegister16(TPS536Reg::IOUT_OC_WARN_LIMIT, floatToLinear11(iout_oc_warn_a, 0)) !=
        ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set IOUT_OC_WARN_LIMIT");
        result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "IOUT_OC_FAULT_LIMIT: %.1f A", iout_oc_fault_a);
    if (writeRegister16(TPS536Reg::IOUT_OC_FAULT_LIMIT, floatToLinear11(iout_oc_fault_a, 0)) !=
        ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set IOUT_OC_FAULT_LIMIT");
        result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "OT_WARN_LIMIT: %.0f C", K_OT_WARN_LIMIT);
    if (writeRegister16(TPS536Reg::OT_WARN_LIMIT, floatToLinear11(K_OT_WARN_LIMIT, 0)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set OT_WARN_LIMIT");
        result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "OT_FAULT_LIMIT: %.0f C", K_OT_FAULT_LIMIT);
    if (writeRegister16(TPS536Reg::OT_FAULT_LIMIT, floatToLinear11(K_OT_FAULT_LIMIT, 0)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set OT_FAULT_LIMIT");
        result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "VIN_OV_FAULT_LIMIT: %.1f V", vin_ov_v);
    if (writeRegister16(TPS536Reg::VIN_OV_FAULT_LIMIT, floatToLinear11(vin_ov_v, 0)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VIN_OV_FAULT_LIMIT");
        result = ESP_FAIL;
    }

    if (result != ESP_OK)
    {
        ESP_LOGW(TAG, "TPS53647 config had partial failures");
    }
    return result;
}

// =========================================================================
// Private — Fault status polling
// =========================================================================

esp_err_t TPS53647Driver::updateFaultStatusLocked() const
{
    uint8_t saved_page = readPage();
    const_cast<TPS53647Driver *>(this)->setPage(TPS536Reg::PAGE_CHANNEL_A);

    uint16_t status_word = 0;
    esp_err_t err = readRegister16(TPS536Reg::STATUS_WORD, &status_word);

    if (err != ESP_OK)
    {
        const_cast<TPS53647Driver *>(this)->setPage(saved_page);
        fault_flags_ |= static_cast<uint16_t>(VRFault::COMMUNICATION);
        status_ = VRStatus::FAULTED;
        return err;
    }

    fault_flags_ = 0;

    // PGOOD# (bit 11): 1 = output not within regulation window. It is always set
    // while the rail is off (between initialize() and start()), so it is only a
    // fault once the output has been enabled; otherwise status_ stays FAULTED and
    // start() refuses to run.
    if (output_enabled_ && ((status_word & K_STATUS_PGOOD) != 0U))
    {
        fault_flags_ |= static_cast<uint16_t>(VRFault::POWER_GOOD_LOST);
    }

    // Detail registers (STATUS_VOUT, STATUS_IOUT, STATUS_TEMPERATURE,
    // STATUS_CML) are paged — read them while PAGE remains on channel A.
    // TPS53679 TRM §2.4.46-§2.4.50: these are paged commands.

    // VOUT summary (bit 15)
    if (status_word & K_STATUS_VOUT)
    {
        uint8_t sv = 0;
        if (readRegister8(TPS536Reg::STATUS_VOUT, &sv) == ESP_OK)
        {
            // Fault bit only (0x80): the latched OV warning (0x40) is not a fault.
            if ((sv & 0x80U) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_VOLTAGE);
            }
            // Fault bit only (0x10): the UV warning (0x20) latches on a voltage move.
            if ((sv & 0x10U) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::UNDER_VOLTAGE);
            }
        }
    }

    // IOUT summary (bit 14)
    if (status_word & K_STATUS_IOUT)
    {
        uint8_t si = 0;
        if (readRegister8(TPS536Reg::STATUS_IOUT, &si) == ESP_OK)
        {
            if ((si & 0x80U) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_CURRENT);
            }
            if ((si & 0x20U) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_CURRENT_WARN);
            }
        }
    }

    // Temperature (bit 2)
    if (status_word & K_STATUS_TEMP)
    {
        uint8_t st = 0;
        if (readRegister8(TPS536Reg::STATUS_TEMPERATURE, &st) == ESP_OK)
        {
            if (st & 0xC0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_TEMP);
            }
        }
    }

    // CML (bit 1). The CML bit latches until CLEAR_FAULTS, so on its own it would report a
    // communication fault forever after one historical glitch. Gate it on the transport failing
    // recently, as the other PMBus drivers do.
    if (((status_word & K_STATUS_CML) != 0U) && recentCommunicationFailure())
    {
        uint8_t sc = 0;
        if (readRegister8(TPS536Reg::STATUS_CML, &sc) == ESP_OK)
        {
            if (sc != 0)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::COMMUNICATION);
            }
        }
    }

    // Restore PAGE only after all paged detail registers have been read
    const_cast<TPS53647Driver *>(this)->setPage(saved_page);

    if (vrFlagsHaveFault(fault_flags_))
    {
        ESP_LOGW(TAG, "Fault: STATUS_WORD=0x%04X, flags=0x%04X", status_word, fault_flags_);
        status_ = VRStatus::FAULTED;
    }

    return ESP_OK;
}

} // namespace PMVoltageRegulator

