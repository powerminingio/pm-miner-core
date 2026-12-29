// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tps53679_driver.cpp
 * @brief TPS536xx PMBus Voltage Regulator Driver implementation
 *
 * Written from the TI TPS53679 datasheet.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "tps53679_driver.h"
#include "voltage_regulator/vr_registry.h"
#include "core/generated/board_capacity.h"
#include "helpers/memory/heap_caps_helper.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <array>
#include <cmath>
#include <cstring>
#include <optional>

static const char *const TAG = "TPS53679";
namespace PMVoltageRegulator
{

// One driver instance, and so one PGOOD monitor task, per VR the board declares. Sizing from the
// generated count rather than a fixed maximum keeps the static reservation proportional to the
// hardware: each monitor stack is 3 KB of internal DRAM. Clamped to at least one so a board that
// declares no regulator still yields a valid array.
static constexpr size_t K_VR_INSTANCE_LIMIT =
    (BoardConfig::kVRConfigCount > 0U) ? BoardConfig::kVRConfigCount : 1U;

static bool s_registered_tps53679 = []()
{
    VRRegistry::instance().registerDriver(
        "tps53679", [](const BoardConfig::VRConfig &config) -> IVoltageRegulator *
        {
            static std::array<std::optional<TPS53679Driver>, K_VR_INSTANCE_LIMIT> s_pool;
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

/// Expected IC_DEVICE_ID.
static constexpr uint8_t K_EXPECTED_DEVICE_ID_79 = 0x79;

// ON_OFF_CONFIG: control output with OPERATION. GPIO is still driven for boards that wire it.
static constexpr uint8_t K_ON_OFF_CONFIG_CMD = 0x08;
static constexpr uint8_t K_OPERATION_OFF = 0x00;
static constexpr uint8_t K_OPERATION_ON = 0x80;

// MFR_SPECIFIC_02: PMBus controls VID / VOUT_COMMAND
static constexpr uint8_t K_MFR02_VID_PMBUS = 0x01;

// MFR_SPECIFIC_13 masks for VR13 5 mV mode
static constexpr uint16_t K_MFR13_VR13_5MV = 0x00E0;
static constexpr uint16_t K_MFR13_CH_B_1PH = 0x1000;
// MFR_SPECIFIC_00 PAGE1 isolation bits (TRM table 2-96):
// XRLFLT=1: channel faults do not cross-shutdown the other channel.
// FXOVFB_EN=1: disable fixed OV fault on channel B.
// BVRFLT=1: VR_FLT may be asserted by channel A faults only.
static constexpr uint16_t K_MFR00_P1_XRLFLT = (1U << 12);
static constexpr uint16_t K_MFR00_P1_FXOVFB_EN = (1U << 11);
static constexpr uint16_t K_MFR00_P1_BVRFLT = (1U << 10);
static constexpr uint16_t K_MFR00_P1_ISOLATE_MASK =
    static_cast<uint16_t>(K_MFR00_P1_XRLFLT | K_MFR00_P1_FXOVFB_EN | K_MFR00_P1_BVRFLT);
// IOUT_OC_FAULT_RESPONSE: shutdown immediately, no restart
static constexpr uint8_t K_IOUT_OC_FAULT_RESPONSE = 0xC0;

// OT_FAULT_RESPONSE: shutdown and restart
static constexpr uint8_t K_OT_FAULT_RESPONSE = 0xC0;

// Default VOUT_SCALE_LOOP (no scaling)
static constexpr float K_DEFAULT_SCALE_LOOP = 1.0f;

// Default PHASE register value
static constexpr uint8_t K_DEFAULT_PHASE = 0xFF;

// Default operational phase count.
static constexpr uint8_t K_DEFAULT_PHASE_COUNT = 3U;

static constexpr uint32_t K_PGOOD_MONITOR_TASK_STACK = 3072U;
static constexpr UBaseType_t K_PGOOD_MONITOR_TASK_PRIORITY = 9U;
static constexpr uint32_t K_PGOOD_NOTIFY_DROP = 0x01U;
static constexpr uint8_t K_PGOOD_MONITOR_TASK_SLOT_COUNT =
    static_cast<uint8_t>(K_VR_INSTANCE_LIMIT);
static INTERNAL_STACK_BSS_ATTR StackType_t
    s_pgood_monitor_task_stack[K_PGOOD_MONITOR_TASK_SLOT_COUNT][K_PGOOD_MONITOR_TASK_STACK] = {};
static StaticTask_t s_pgood_monitor_task_storage[K_PGOOD_MONITOR_TASK_SLOT_COUNT] = {};
static bool s_pgood_monitor_task_slot_used[K_PGOOD_MONITOR_TASK_SLOT_COUNT] = {};

static uint8_t acquirePowerGoodMonitorTaskSlot()
{
    for (uint8_t i = 0U; i < K_PGOOD_MONITOR_TASK_SLOT_COUNT; i++)
    {
        if (!s_pgood_monitor_task_slot_used[i])
        {
            s_pgood_monitor_task_slot_used[i] = true;
            return i;
        }
    }
    return 0xFFU;
}

static void releasePowerGoodMonitorTaskSlot(uint8_t slot)
{
    if (slot < K_PGOOD_MONITOR_TASK_SLOT_COUNT)
    {
        s_pgood_monitor_task_slot_used[slot] = false;
    }
}

// VID trim controls (MFR_SPECIFIC_05, range K_VID_OFFSET_STEPS_MIN..MAX = +/-63) 1.25 mV per step
// in the VR13 5 mV mode this driver forces. That is VID step / 4, which suggests the LSB scales
// with the VID mode; not confirmed against the TRM, and only the 5 mV mode is ever used here.
// +/-78.75 mV.
static constexpr float K_VID_OFFSET_STEP_MV = 1.25f;

// =========================================================================
// VIN_ON snapping table (TPS53679-specific hardware thresholds)
// =========================================================================

struct SnapEntry16
{
    float value;
    uint16_t code;
};

static constexpr SnapEntry16 K_VIN_ON_TABLE[] = {
    {4.00f, 0xF010}, {5.25f, 0xF015}, {6.25f, 0xF019},  {7.25f, 0xF01D},
    {8.25f, 0xF021}, {9.25f, 0xF025}, {10.25f, 0xF029}, {11.25f, 0xF02D},
};

static constexpr SnapEntry16 K_VIN_UV_TABLE[] = {
    {4.25f, 0xF011}, {5.50f, 0xF80B}, {6.50f, 0xF80D},  {7.50f, 0xF80F},
    {8.50f, 0xF811}, {9.50f, 0xF813}, {10.50f, 0xF815}, {11.50f, 0xF817},
};

static constexpr SnapEntry16 K_TON_DELAY_TABLE[] = {
    {0.480f, 0xB1EC},
    {0.896f, 0xB396},
    {1.408f, 0xBAD1},
    {2.432f, 0xC26E},
};

// TPS53679 TRM table 2-20 VOUT_TRANSITION_RATE codes.
static constexpr SnapEntry16 K_VOUT_TRANSITION_RATE_TABLE[] = {
    {0.3125f, 0xE005U}, {0.625f, 0xE00AU}, {0.9375f, 0xE00FU}, {1.25f, 0xE014U},
    {1.5625f, 0xE019U}, {1.875f, 0xE01EU}, {2.1875f, 0xE023U}, {2.5f, 0xE028U},
    {5.0f, 0xE050U},    {10.0f, 0xE0A0U},  {15.0f, 0xE0F0U},   {20.0f, 0xE140U},
    {25.0f, 0xE190U},   {30.0f, 0xE1E0U},  {35.0f, 0xE230U},   {40.0f, 0xE280U},
};

static uint16_t snapToNearest(const SnapEntry16 *table, size_t count, float requested)
{
    size_t best = 0;
    float best_delta = fabsf(requested - table[0].value);

    for (size_t i = 1; i < count; i++)
    {
        float delta = fabsf(requested - table[i].value);
        if (delta < best_delta)
        {
            best_delta = delta;
            best = i;
        }
    }
    return table[best].code;
}

static float snapValueToNearest(const SnapEntry16 *table, size_t count, float requested)
{
    size_t best = 0;
    float best_delta = fabsf(requested - table[0].value);

    for (size_t i = 1; i < count; i++)
    {
        float delta = fabsf(requested - table[i].value);
        if (delta < best_delta)
        {
            best_delta = delta;
            best = i;
        }
    }
    return table[best].value;
}

static uint8_t encodePhaseNumField(uint32_t phase_count)
{
    // MFR_SPECIFIC_20.PHASE_NUM uses 3 bits where 0 => 1-phase ... 7 => 8-phase.
    uint32_t clamped = phase_count;
    if (clamped < 1U)
    {
        clamped = K_DEFAULT_PHASE_COUNT;
    }
    if (clamped > 8U)
    {
        clamped = 8U;
    }
    return static_cast<uint8_t>(clamped - 1U);
}

// =========================================================================
// Construction / Destruction
// =========================================================================

TPS53679Driver::TPS53679Driver(const BoardConfig::VRConfig &config)
    : TPS536DriverBase(config, TAG),
      slew_rate_mv_per_us_(snapValueToNearest(
          K_VOUT_TRANSITION_RATE_TABLE,
          sizeof(K_VOUT_TRANSITION_RATE_TABLE) / sizeof(K_VOUT_TRANSITION_RATE_TABLE[0]),
          config.default_slew_rate_uv_per_us > 0U
              ? (static_cast<float>(config.default_slew_rate_uv_per_us) / 1000.0f)
              : 40.0f))
{

    ESP_LOGI(TAG, "TPS536 driver created: %s (platform=%s addr=0x%02X, bus=%s, trim=%d steps)",
             config_.name, config_.platform ? config_.platform : "tps53679", config_.i2c_address,
             config_.i2c_bus ? config_.i2c_bus : "null", static_cast<int>(trim_steps_));
}

TPS53679Driver::~TPS53679Driver()
{
    if (running_)
    {
        stop();
    }
    stopPowerGoodMonitor();
    if (power_good_monitor_configured_)
    {
        (void)gpio_isr_handler_remove(config_.power_good_pin);
    }
}

// =========================================================================
// IComponent
// =========================================================================

esp_err_t TPS53679Driver::initialize()
{
    esp_err_t err = beginInitialize();
    if (err != ESP_OK)
    {
        return err;
    }

    err = configurePowerGoodMonitor();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to configure PGOOD monitor: %s", esp_err_to_name(err));
        status_ = VRStatus::ERROR;
        return err;
    }

    // --- POR guard ---
    vTaskDelay(pdMS_TO_TICKS(15));

    // --- Validate device identity ---
    err = validateDeviceId();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Device validation failed for platform '%s'",
                 config_.platform ? config_.platform : "tps53679");
        status_ = VRStatus::ERROR;
        return err;
    }

    // Keep PAGE B hard-disabled and operate only on PAGE A.
    err = forcePageBOff();
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    // Capture startup status before any CLEAR_FAULTS modifies fault latches.
    logStartupPreClearSnapshot();

    // --- Startup hardening: clear latched PMBus faults before config ---
    err = setPage(TPS536Reg::PAGE_CHANNEL_A);
    if (err == ESP_OK)
    {
        err = sendCommand(TPS536Reg::CLEAR_FAULTS);
    }
    if (setPage(TPS536Reg::PAGE_CHANNEL_B) == ESP_OK)
    {
        (void)sendCommand(TPS536Reg::CLEAR_FAULTS);
    }
    (void)setPage(TPS536Reg::PAGE_CHANNEL_A);
    err = finishStartupFaultClear(err);
    if (err != ESP_OK)
    {
        return err;
    }

    // --- ON_OFF_CONFIG: OPERATION command control ---
    err = writeRegister8(TPS536Reg::ON_OFF_CONFIG, K_ON_OFF_CONFIG_CMD);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set ON_OFF_CONFIG");
        status_ = VRStatus::ERROR;
        return err;
    }

    // --- VID source: PMBus controls VOUT_COMMAND ---
    err = writeRegister8(TPS536Reg::MFR_SPECIFIC_02, K_MFR02_VID_PMBUS);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set MFR_SPECIFIC_02");
        status_ = VRStatus::ERROR;
        return err;
    }

    // --- Enforce VR13 5 mV mode on channel A ---
    uint16_t ms13 = 0;
    if (readRegister16(TPS536Reg::MFR_SPECIFIC_13, &ms13) == ESP_OK)
    {
        uint16_t new_ms13 =
            static_cast<uint16_t>((ms13 & static_cast<uint16_t>(~0x00E0U)) | K_MFR13_VR13_5MV);
        // Single-rail on TPS53679: force channel B to 1-phase.
        new_ms13 |= K_MFR13_CH_B_1PH;
        if (new_ms13 != ms13)
        {
            ESP_LOGI(TAG, "MFR_SPECIFIC_13: 0x%04X -> 0x%04X", ms13, new_ms13);
            err = writeRegister16(TPS536Reg::MFR_SPECIFIC_13, new_ms13);
            if (err != ESP_OK)
            {
                ESP_LOGE(TAG, "Failed to set MFR_SPECIFIC_13: %s", esp_err_to_name(err));
                status_ = VRStatus::ERROR;
                return err;
            }
        }
    }
    else
    {
        ESP_LOGW(TAG, "Failed to read MFR_SPECIFIC_13; forcing VR13 5 mV");
        err = writeRegister16(TPS536Reg::MFR_SPECIFIC_13,
                              static_cast<uint16_t>(K_MFR13_VR13_5MV | K_MFR13_CH_B_1PH));
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to force MFR_SPECIFIC_13: %s", esp_err_to_name(err));
            status_ = VRStatus::ERROR;
            return err;
        }
    }

    // --- Write full register configuration ---
    err = writeEntireConfig();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "writeEntireConfig failed");
        status_ = VRStatus::ERROR;
        return err;
    }

    if (forcePageBOff() != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to force PAGE B off after configuration");
        status_ = VRStatus::ERROR;
        return ESP_FAIL;
    }

    return finishInitialize();
}

// =========================================================================
// IVoltageRegulator — Voltage Control
// =========================================================================

esp_err_t TPS53679Driver::setSwitchingFrequencyKHz(uint32_t frequency_khz)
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

    uint8_t saved_page = readPage();
    esp_err_t page_err = setPage(TPS536Reg::PAGE_CHANNEL_A);
    if (page_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to select PAGE A for FREQUENCY_SWITCH: %s",
                 esp_err_to_name(page_err));
        return page_err;
    }

    esp_err_t err = writeRegister16(TPS536Reg::FREQUENCY_SWITCH, applied_frequency_khz);
    setPage(saved_page);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to write FREQUENCY_SWITCH: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Switching frequency set to %u kHz (requested %lu kHz)",
             static_cast<unsigned>(applied_frequency_khz),
             static_cast<unsigned long>(frequency_khz));
    return ESP_OK;
}

// =========================================================================
// IVoltageRegulator — Output Control
// =========================================================================

esp_err_t TPS53679Driver::enable()
{
    ESP_LOGI(TAG, "Enabling output: %s", config_.name);

    // Clear latched faults before enabling
    esp_err_t clear_err = clearFaults();
    if (clear_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to clear faults before enable");
    }

    if (forcePageBOff() != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to keep PAGE B disabled before enable");
        return ESP_FAIL;
    }
    logControlState("Enable pre-command");

    uint8_t saved_page = readPage();
    esp_err_t err = setPage(TPS536Reg::PAGE_CHANNEL_A);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to select PAGE A before enable: %s", esp_err_to_name(err));
        return err;
    }

    err = writeRegister8(TPS536Reg::OPERATION, K_OPERATION_ON);
    (void)setPage(saved_page);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to command OPERATION ON: %s", esp_err_to_name(err));
        return err;
    }
    logControlState("Enable after OPERATION ON");

    err = setEnablePin(true);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to assert enable pin: %s", esp_err_to_name(err));
        return err;
    }
    logControlState("Enable after EN high");

    if (forcePageBOff() != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to keep PAGE B disabled after enable");
        return ESP_FAIL;
    }
    logControlState("Enable after PAGE B off");

    err = reapplyTargetAfterVboot();
    if (err != ESP_OK)
    {
        return err;
    }

    pgood_expected_low_ = false;
    output_enabled_ = true;
    status_ = VRStatus::ENABLED;
    return ESP_OK;
}

float TPS53679Driver::getInputOverVoltageLimitV() const
{
    // The board limit writeEntireConfig() programs into VIN_OV_FAULT_LIMIT. LINEAR11
    // whole volts round it (13.5 V programs 14 V), so this is the stricter value.
    // Unset means the part only got input_max_voltage: report none, as the SiC450.
    if (config_.vin_ov_fault_limit_voltage == 0U)
    {
        return -1.0f;
    }
    return static_cast<float>(config_.vin_ov_fault_limit_voltage) / 1000.0f;
}

esp_err_t TPS53679Driver::setSlewRateMvPerUs(float slew_rate_mv_per_us)
{
    if (!std::isfinite(slew_rate_mv_per_us) || slew_rate_mv_per_us <= 0.0f)
    {
        ESP_LOGE(TAG, "Slew rate must be greater than zero");
        return ESP_ERR_INVALID_ARG;
    }

    constexpr size_t table_count =
        sizeof(K_VOUT_TRANSITION_RATE_TABLE) / sizeof(K_VOUT_TRANSITION_RATE_TABLE[0]);
    float applied_slew_rate = snapValueToNearest(K_VOUT_TRANSITION_RATE_TABLE, table_count,
                                                 slew_rate_mv_per_us);
    uint16_t slew_code =
        snapToNearest(K_VOUT_TRANSITION_RATE_TABLE, table_count, applied_slew_rate);
    slew_rate_mv_per_us_ = applied_slew_rate;

    if (dev_handle_ == nullptr || i2c_bus_ == nullptr)
    {
        return ESP_OK;
    }

    uint8_t saved_page = readPage();
    esp_err_t page_err = setPage(TPS536Reg::PAGE_CHANNEL_A);
    if (page_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to select PAGE A for VOUT_TRANSITION_RATE: %s",
                 esp_err_to_name(page_err));
        return page_err;
    }

    esp_err_t err = writeRegister16(TPS536Reg::VOUT_TRANSITION_RATE, slew_code);
    setPage(saved_page);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to write VOUT_TRANSITION_RATE: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "VOUT slew rate set to %.4f mV/us (requested %.4f mV/us)",
             static_cast<double>(applied_slew_rate), static_cast<double>(slew_rate_mv_per_us));
    return ESP_OK;
}

float TPS53679Driver::getSlewRateMvPerUs() const
{
    return slew_rate_mv_per_us_;
}

esp_err_t TPS53679Driver::getSlewRateRangeMvPerUs(float *out_min_mv_per_us,
                                                  float *out_max_mv_per_us) const
{
    if (out_min_mv_per_us == nullptr || out_max_mv_per_us == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out_min_mv_per_us = K_VOUT_TRANSITION_RATE_TABLE[0].value;
    *out_max_mv_per_us =
        K_VOUT_TRANSITION_RATE_TABLE[(sizeof(K_VOUT_TRANSITION_RATE_TABLE) /
                                      sizeof(K_VOUT_TRANSITION_RATE_TABLE[0])) -
                                     1U]
            .value;
    return ESP_OK;
}

esp_err_t TPS53679Driver::disable()
{
    ESP_LOGI(TAG, "Disabling output: %s", config_.name);

    uint8_t saved_page = readPage();
    esp_err_t err = setPage(TPS536Reg::PAGE_CHANNEL_A);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to select PAGE A before disable: %s", esp_err_to_name(err));
        return err;
    }

    // Before OPERATION OFF, not after: the priority-9 PGOOD task preempts on the
    // falling edge and would otherwise latch our own power-down as a lost rail,
    // which then made the coordinator run a second full ASIC reset.
    pgood_expected_low_ = true;
    err = writeRegister8(TPS536Reg::OPERATION, K_OPERATION_OFF);
    if (err != ESP_OK)
    {
        // The rail may still be up, so a drop from here on is real again.
        pgood_expected_low_ = false;
        (void)setPage(saved_page);
        ESP_LOGE(TAG, "Failed to command OPERATION OFF: %s", esp_err_to_name(err));
        return err;
    }

    err = setEnablePin(false);
    (void)setPage(saved_page);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to deassert enable pin: %s", esp_err_to_name(err));
        return err;
    }

    if (forcePageBOff() != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to keep PAGE B disabled after disable");
        return ESP_FAIL;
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

esp_err_t TPS53679Driver::refreshTelemetryLocked() const
{
    // The physical UI starts before VR init and polls telemetry; with no device
    // handle yet every read would fail and be decoded as a COMMUNICATION fault.
    if (dev_handle_ == nullptr || i2c_bus_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    TPS53679Driver *const self = const_cast<TPS53679Driver *>(this);
    esp_err_t first_err = ESP_OK;
    bool any_ok = false;
    uint16_t raw = 0U;

    // Select PAGE A once for the whole batch: with no driver lock, two tasks that each did readPage
    // + setPage + read + setPage could interleave and read the wrong channel.
    const uint8_t saved_page = readPage();
    (void)self->setPage(TPS536Reg::PAGE_CHANNEL_A);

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
    raw = 0U;
    if (readRegister16(TPS536Reg::MFR_SPECIFIC_04, &raw) == ESP_OK)
    {
        const float volts = linear11ToFloat(raw);
        const float max_valid_v = static_cast<float>(config_.max_voltage + 500U) / 1000.0f;
        if (std::isfinite(volts) && (volts >= 0.0f) && (volts <= max_valid_v))
        {
            vout_ok = acceptReading(volts, K_TELEM_VOUT_MIN_V, K_TELEM_VOUT_MAX_V,
                                    &telemetry_.vout_v);
            any_ok = any_ok || vout_ok;
        }
    }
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

    // READ_IOUT - LINEAR11. TRM 2.4.55: PHASE=0x80 selects total phase current
    // readback, distinct from 0xFF (all phases simultaneously).
    uint8_t saved_phase = 0U;
    (void)readRegister8(TPS536Reg::PHASE, &saved_phase);
    (void)self->writeRegister8(TPS536Reg::PHASE, TPS536Reg::PHASE_TOTAL_CURRENT);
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
    (void)self->writeRegister8(TPS536Reg::PHASE, saved_phase);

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

    (void)self->setPage(saved_page);

    telemetry_.sampled_at = xTaskGetTickCount();
    telemetry_.valid = any_ok;

    // Fault decoding is part of the sample, so the per-page status sub-reads
    // happen once per refresh rather than once per caller.
    (void)updateFaultStatusLocked();

    return any_ok ? ESP_OK : first_err;
}

esp_err_t TPS53679Driver::clearFaults()
{
    uint8_t saved_page = readPage();
    esp_err_t err = ESP_OK;

    // CLEAR_FAULTS is paged; clear channel A first, then channel B.
    err = setPage(TPS536Reg::PAGE_CHANNEL_A);
    if (err == ESP_OK)
    {
        err = sendCommand(TPS536Reg::CLEAR_FAULTS);
    }
    if (setPage(TPS536Reg::PAGE_CHANNEL_B) == ESP_OK)
    {
        (void)sendCommand(TPS536Reg::CLEAR_FAULTS);
    }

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

esp_err_t TPS53679Driver::setPowerGoodRecoveryCallback(PowerGoodRecoveryCallback callback,
                                                       void *ctx)
{
    power_good_recovery_callback_ = callback;
    power_good_recovery_ctx_ = ctx;
    return ESP_OK;
}

// =========================================================================
// Private — I2C helpers
// =========================================================================
// Shared PMBus register helpers are provided by PMBusVRDriver.

// =========================================================================
// Private — PAGE management
// =========================================================================

uint8_t TPS53679Driver::readPage() const
{
    uint8_t page = TPS536Reg::PAGE_CHANNEL_A;
    readRegister8(TPS536Reg::PAGE, &page);
    return page;
}

esp_err_t TPS53679Driver::setPage(uint8_t page)
{
    return writeRegister8(TPS536Reg::PAGE, page);
}

// =========================================================================
// Private — Device validation
// =========================================================================

esp_err_t TPS53679Driver::validateDeviceId()
{

    // The base class already retries each transaction 3x with backoff, so a
    // larger outer loop only multiplies the attempts.
    static constexpr int K_MAX_RETRIES = 2;
    static constexpr int K_RETRY_DELAY_MS = 3;

    // An absent or unpowered regulator must not reset a bus shared with the
    // display and temperature sensors, repeatedly, during boot.
    const EscalationGuard no_escalation(this);
    const uint8_t expected_id = K_EXPECTED_DEVICE_ID_79;

    for (int attempt = 0; attempt < K_MAX_RETRIES; attempt++)
    {
        uint8_t raw[2] = {};
        const uint8_t cmd = TPS536Reg::IC_DEVICE_ID;
        esp_err_t err = writeReadWithRecovery(&cmd, 1U, raw, sizeof(raw));
        if (err == ESP_OK && raw[0] >= 1U)
        {
            const uint8_t id = raw[1];
            ESP_LOGI(TAG, "IC_DEVICE_ID: 0x%02X (count=%u)", id, static_cast<unsigned>(raw[0]));
            if (id == expected_id)
            {
                return ESP_OK;
            }
            ESP_LOGE(TAG, "IC_DEVICE_ID mismatch: expected 0x%02X, got 0x%02X", expected_id,
                     id);
            return ESP_FAIL;
        }

        if (attempt < K_MAX_RETRIES - 1)
        {
            vTaskDelay(pdMS_TO_TICKS(K_RETRY_DELAY_MS));
        }
    }

    ESP_LOGE(TAG, "Failed to read IC_DEVICE_ID after %d attempts", K_MAX_RETRIES);
    return ESP_FAIL;
}

// =========================================================================
// Private — VID trim and scale (TPS536DriverBase hooks)
// =========================================================================

float TPS53679Driver::trimStepMv() const
{
    return K_VID_OFFSET_STEP_MV;
}

void TPS53679Driver::cacheScaleLoopFromDevice()
{
    uint16_t scale_raw = 0;
    if (readRegister16(TPS536Reg::VOUT_SCALE_LOOP, &scale_raw) == ESP_OK)
    {
        float decoded_scale = linear11ToFloat(scale_raw);
        if (std::isfinite(decoded_scale) && decoded_scale > 0.0f)
        {
            scale_loop_ = decoded_scale;
        }
        else
        {
            ESP_LOGW(TAG, "Invalid VOUT_SCALE_LOOP raw=0x%04X, using 1.0", scale_raw);
        }
    }
    else
    {
        ESP_LOGW(TAG, "Failed to read VOUT_SCALE_LOOP, using 1.0");
    }
}

uint8_t TPS53679Driver::encodeVidOffsetSteps(int16_t steps_in) const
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

    uint8_t ext = 0x00U;
    int16_t base = steps;

    if (steps > 31)
    {
        ext = 0x01U;
        base = static_cast<int16_t>(steps - 32);
    }
    else if (steps < -32)
    {
        ext = 0x03U;
        base = static_cast<int16_t>(steps + 31);
    }

    uint8_t base_raw = static_cast<uint8_t>(base) & 0x3FU;
    return static_cast<uint8_t>((ext << 6) | base_raw);
}

// =========================================================================
// Private — PAGE B and the PGOOD GPIO monitor
// =========================================================================

esp_err_t TPS53679Driver::forcePageBOff()
{

    esp_err_t err = setPage(TPS536Reg::PAGE_CHANNEL_B);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to select PAGE B: %s", esp_err_to_name(err));
        return err;
    }

    // Keep channel B command-controlled and permanently off.
    err = writeRegister8(TPS536Reg::ON_OFF_CONFIG, K_ON_OFF_CONFIG_CMD);
    if (err == ESP_OK)
    {
        err = writeRegister8(TPS536Reg::OPERATION, K_OPERATION_OFF);
    }

    (void)setPage(TPS536Reg::PAGE_CHANNEL_A);

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to force PAGE B OFF: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t TPS53679Driver::configurePowerGoodMonitor()
{
    if (config_.power_good_pin == GPIO_NUM_NC)
    {
        power_good_monitor_configured_ = false;
        ESP_LOGI(TAG, "PGOOD GPIO monitor disabled; using PMBus status only");
        return ESP_OK;
    }

    gpio_config_t pgood_cfg = {};
    pgood_cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(config_.power_good_pin));
    pgood_cfg.mode = GPIO_MODE_INPUT;
    pgood_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    pgood_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    pgood_cfg.intr_type =
        config_.power_good_active_high ? GPIO_INTR_NEGEDGE : GPIO_INTR_POSEDGE;

    esp_err_t err = gpio_config(&pgood_cfg);
    if (err != ESP_OK)
    {
        return err;
    }

    err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        return err;
    }

    err = gpio_isr_handler_add(config_.power_good_pin, powerGoodIsr, this);
    if (err != ESP_OK)
    {
        return err;
    }

    err = gpio_intr_disable(config_.power_good_pin);
    if (err != ESP_OK)
    {
        (void)gpio_isr_handler_remove(config_.power_good_pin);
        return err;
    }

    power_good_monitor_configured_ = true;
    ESP_LOGI(TAG, "PGOOD GPIO monitor configured on GPIO%d (active_%s)",
             config_.power_good_pin, config_.power_good_active_high ? "high" : "low");
    return ESP_OK;
}

esp_err_t TPS53679Driver::startPowerGoodMonitor()
{
    if (!power_good_monitor_configured_)
    {
        return ESP_OK;
    }
    if (power_good_monitor_task_ != nullptr)
    {
        return ESP_OK;
    }

    power_good_monitor_running_ = true;
    power_good_monitor_task_slot_ = acquirePowerGoodMonitorTaskSlot();
    if (power_good_monitor_task_slot_ == 0xFFU)
    {
        power_good_monitor_running_ = false;
        ESP_LOGE(TAG, "No free PGOOD monitor task slots (max=%u)",
                 static_cast<unsigned int>(K_PGOOD_MONITOR_TASK_SLOT_COUNT));
        return ESP_ERR_NO_MEM;
    }
    power_good_monitor_task_ =
        xTaskCreateStatic(powerGoodMonitorTask, "tps_pgood", K_PGOOD_MONITOR_TASK_STACK, this,
                          K_PGOOD_MONITOR_TASK_PRIORITY,
                          s_pgood_monitor_task_stack[power_good_monitor_task_slot_],
                          &s_pgood_monitor_task_storage[power_good_monitor_task_slot_]);
    if (power_good_monitor_task_ == nullptr)
    {
        power_good_monitor_running_ = false;
        power_good_monitor_task_ = nullptr;
        releasePowerGoodMonitorTaskSlot(power_good_monitor_task_slot_);
        power_good_monitor_task_slot_ = 0xFFU;
        return ESP_FAIL;
    }

    esp_err_t err = gpio_intr_enable(config_.power_good_pin);
    if (err != ESP_OK)
    {
        stopPowerGoodMonitor();
        return err;
    }

    if (!isPowerGoodPinAsserted())
    {
        handlePowerGoodPinDrop();
    }

    ESP_LOGI(TAG, "PGOOD GPIO runtime monitor started");
    return ESP_OK;
}

void TPS53679Driver::stopPowerGoodMonitor()
{
    if (!power_good_monitor_configured_)
    {
        return;
    }

    (void)gpio_intr_disable(config_.power_good_pin);
    power_good_monitor_running_ = false;

    TaskHandle_t task = power_good_monitor_task_;
    if (task != nullptr)
    {
        (void)xTaskNotify(task, K_PGOOD_NOTIFY_DROP, eSetBits);
        vTaskDelay(pdMS_TO_TICKS(2U));
        if (power_good_monitor_task_ != nullptr)
        {
            power_good_monitor_task_ = nullptr;
            vTaskDelete(task);
        }
    }
    releasePowerGoodMonitorTaskSlot(power_good_monitor_task_slot_);
    power_good_monitor_task_slot_ = 0xFFU;
}

bool TPS53679Driver::isPowerGoodPinAsserted() const
{
    if (config_.power_good_pin == GPIO_NUM_NC)
    {
        return true;
    }

    int level = gpio_get_level(config_.power_good_pin);
    return config_.power_good_active_high ? (level != 0) : (level == 0);
}

void TPS53679Driver::handlePowerGoodPinDrop()
{
    ESP_LOGE(TAG, "PGOOD GPIO deasserted on GPIO%d", config_.power_good_pin);

    // Take the driver lock: this runs on the priority-9 PGOOD task, and without
    // it a concurrent getStatus() would overwrite fault_flags_ wholesale and
    // silently erase the POWER_GOOD_LOST bit set here. The lock also keeps the
    // ~45-transaction, page-switching snapshot below from interleaving with a
    // telemetry batch.
    const bool locked = lock();

    fault_flags_ |= static_cast<uint16_t>(VRFault::POWER_GOOD_LOST);
    status_ = VRStatus::FAULTED;

    // The snapshot reflects the fault, so drop any cached sample taken before it.
    if (locked)
    {
        invalidateTelemetryLocked();
    }

    logAllStatusRegisterSnapshot("PGOOD GPIO drop");

    if (locked)
    {
        unlock();
    }
}

void TPS53679Driver::waitForPowerGoodPinRecovery()
{
    while (power_good_monitor_running_ && !isPowerGoodPinAsserted())
    {
        vTaskDelay(pdMS_TO_TICKS(10U));
    }
}

void TPS53679Driver::notifyPowerGoodRecovered()
{
    ESP_LOGW(TAG, "PGOOD GPIO recovered on GPIO%d", config_.power_good_pin);
    if (power_good_recovery_callback_ != nullptr)
    {
        esp_err_t err = power_good_recovery_callback_(power_good_recovery_ctx_);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "PGOOD recovery callback failed: %s", esp_err_to_name(err));
        }
    }
}

void IRAM_ATTR TPS53679Driver::powerGoodIsr(void *arg)
{
    auto *self = static_cast<TPS53679Driver *>(arg);
    if (self == nullptr || self->power_good_monitor_task_ == nullptr)
    {
        return;
    }

    BaseType_t higher_priority_woken = pdFALSE;
    (void)xTaskNotifyFromISR(self->power_good_monitor_task_, K_PGOOD_NOTIFY_DROP, eSetBits,
                             &higher_priority_woken);
    if (higher_priority_woken == pdTRUE)
    {
        portYIELD_FROM_ISR();
    }
}

void TPS53679Driver::powerGoodMonitorTask(void *arg)
{
    auto *self = static_cast<TPS53679Driver *>(arg);
    if (self == nullptr)
    {
        vTaskDelete(nullptr);
        return;
    }

    while (self->power_good_monitor_running_)
    {
        uint32_t notify_value = 0U;
        BaseType_t notified =
            xTaskNotifyWait(0U, K_PGOOD_NOTIFY_DROP, &notify_value, portMAX_DELAY);
        if (notified == pdTRUE && (notify_value & K_PGOOD_NOTIFY_DROP) != 0U)
        {
            if (!self->power_good_monitor_running_)
            {
                break;
            }
            if (self->pgood_expected_low_)
            {
                // disable() dropped the rail on purpose: not a fault, and nothing to
                // recover from once enable() brings it back.
                ESP_LOGI(TAG, "PGOOD low on GPIO%d: output disabled",
                         self->config_.power_good_pin);
                continue;
            }
            if (!self->isPowerGoodPinAsserted())
            {
                self->handlePowerGoodPinDrop();
                self->waitForPowerGoodPinRecovery();
                if (self->power_good_monitor_running_)
                {
                    self->notifyPowerGoodRecovered();
                }
            }
        }
    }

    self->power_good_monitor_task_ = nullptr;
    releasePowerGoodMonitorTaskSlot(self->power_good_monitor_task_slot_);
    self->power_good_monitor_task_slot_ = 0xFFU;
    vTaskDelete(nullptr);
}

// =========================================================================
// Private — Full register programming
// =========================================================================

// Global setup on PAGE A (PHASE, FREQUENCY_SWITCH, VOUT_SCALE_LOOP), then channel A's phase
// count, ON_OFF_CONFIG, OPERATION off and slew rate.
void TPS53679Driver::programControlRegisters(esp_err_t *result)
{
    // ---- Global setup on PAGE A only; PAGE B is intentionally disabled ----
    esp_err_t err = setPage(TPS536Reg::PAGE_CHANNEL_A);
    if (err != ESP_OK)
    {
        *result = err;
    }

    // PHASE
    if (writeRegister8(TPS536Reg::PHASE, K_DEFAULT_PHASE) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set PHASE");
        *result = ESP_FAIL;
    }

    // Switching frequency
    uint16_t freq_code = snapFrequency(static_cast<uint32_t>(switching_frequency_khz_));
    ESP_LOGI(TAG, "FREQUENCY_SWITCH: %d kHz", static_cast<int>(freq_code));
    if (writeRegister16(TPS536Reg::FREQUENCY_SWITCH, freq_code) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set FREQUENCY_SWITCH; continuing with controller default");
    }

    // VOUT_SCALE_LOOP (SLINEAR11 with exp=-3)
    ESP_LOGI(TAG, "VOUT_SCALE_LOOP: %.2f", K_DEFAULT_SCALE_LOOP);
    if (writeRegister16(TPS536Reg::VOUT_SCALE_LOOP, floatToLinear11(K_DEFAULT_SCALE_LOOP, -3)) !=
        ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_SCALE_LOOP");
        *result = ESP_FAIL;
    }

    // ---- Per-channel registers (PAGE=A) ----
    if (setPage(TPS536Reg::PAGE_CHANNEL_A) != ESP_OK)
    {
        *result = ESP_FAIL;
    }

    // Phase number
    const uint8_t phase_num = encodePhaseNumField(config_.phases);
    ESP_LOGI(TAG, "MFR_SPECIFIC_20 PHASE_NUM=%u (phases=%lu)", phase_num,
             static_cast<unsigned long>(phase_num + 1U));
    if (writeRegister8(TPS536Reg::MFR_SPECIFIC_20, phase_num) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set PHASE_NUM");
        *result = ESP_FAIL;
    }

    // ON_OFF_CONFIG + OPERATION OFF (channel A)
    if (writeRegister8(TPS536Reg::ON_OFF_CONFIG, K_ON_OFF_CONFIG_CMD) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set ON_OFF_CONFIG in config");
        *result = ESP_FAIL;
    }
    if (writeRegister8(TPS536Reg::OPERATION, K_OPERATION_OFF) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set OPERATION OFF in config");
        *result = ESP_FAIL;
    }

    constexpr size_t slew_table_count =
        sizeof(K_VOUT_TRANSITION_RATE_TABLE) / sizeof(K_VOUT_TRANSITION_RATE_TABLE[0]);
    const uint16_t slew_code =
        snapToNearest(K_VOUT_TRANSITION_RATE_TABLE, slew_table_count, slew_rate_mv_per_us_);
    ESP_LOGI(TAG, "VOUT_TRANSITION_RATE: %.4f mV/us", static_cast<double>(slew_rate_mv_per_us_));
    if (writeRegister16(TPS536Reg::VOUT_TRANSITION_RATE, slew_code) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_TRANSITION_RATE");
        *result = ESP_FAIL;
    }
}

// ---- Single-rail safety bits (MFR_SPECIFIC_00) ----
// TRM section 2.4.81: MFR_SPECIFIC_00 is paged but PAGE 0/1 control
// different safety functionality (not simply "channel A/B").
// PAGE 0: TSNSB, RSTVIDPALT, BEN bits
// PAGE 1: XRLFLT, FXOVFB_EN, BVRFLT bits
void TPS53679Driver::isolateChannelB(esp_err_t *result)
{
    uint16_t ms00_p0 = 0;
    if (readRegister16(TPS536Reg::MFR_SPECIFIC_00, &ms00_p0) == ESP_OK)
    {
        // PAGE 0: TSNSB (bit 13) + RSTVIDPALT (bit 10), keep BEN mode (clear bit 12)
        uint16_t new_p0 =
            static_cast<uint16_t>((ms00_p0 | (1U << 13) | (1U << 10)) & ~(1U << 12));
        if (new_p0 != ms00_p0)
        {
            ESP_LOGI(TAG, "MFR_SPECIFIC_00 PAGE0: 0x%04X -> 0x%04X", ms00_p0, new_p0);
            if (writeRegister16(TPS536Reg::MFR_SPECIFIC_00, new_p0) != ESP_OK)
            {
                ESP_LOGW(TAG, "Failed to set MFR_SPECIFIC_00 PAGE0");
                *result = ESP_FAIL;
            }
        }
    }

    if (setPage(TPS536Reg::PAGE_CHANNEL_B) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to select MFR_SPECIFIC_00 PAGE1");
        *result = ESP_FAIL;
    }
    uint16_t ms00_p1 = 0;
    if (readRegister16(TPS536Reg::MFR_SPECIFIC_00, &ms00_p1) == ESP_OK)
    {
        // PAGE 1 isolation:
        // - XRLFLT=1  : channel B faults must not shut down channel A
        // - FXOVFB_EN=1: disable fixed OV faulting for channel B
        // - BVRFLT=1  : VR_FLT assertion sourced from channel A faults only
        uint16_t new_p1 = static_cast<uint16_t>(ms00_p1 | K_MFR00_P1_ISOLATE_MASK);
        if (new_p1 != ms00_p1)
        {
            ESP_LOGI(TAG, "MFR_SPECIFIC_00 PAGE1: 0x%04X -> 0x%04X", ms00_p1, new_p1);
            if (writeRegister16(TPS536Reg::MFR_SPECIFIC_00, new_p1) != ESP_OK)
            {
                ESP_LOGW(TAG, "Failed to set MFR_SPECIFIC_00 PAGE1");
                *result = ESP_FAIL;
            }
        }

    }
    else
    {
        // Preserve legacy behaviour when readback is unavailable (some units/NVM states).
        // Write the required PAGE1 isolation bits directly and continue.
        const uint16_t fallback_p1 = K_MFR00_P1_ISOLATE_MASK;
        ESP_LOGW(TAG,
                 "Failed to read MFR_SPECIFIC_00 PAGE1; forcing isolation bits to 0x%04X",
                 fallback_p1);
        if (writeRegister16(TPS536Reg::MFR_SPECIFIC_00, fallback_p1) != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to force MFR_SPECIFIC_00 PAGE1 isolation");
            *result = ESP_FAIL;
        }
    }

    setPage(TPS536Reg::PAGE_CHANNEL_A);
}

// VID control source (MFR_SPECIFIC_02) and VR13 5 mV mode (MFR_SPECIFIC_13).
void TPS53679Driver::programVidMode(esp_err_t *result)
{
    // ---- VID control source ----
    if (writeRegister8(TPS536Reg::MFR_SPECIFIC_02, K_MFR02_VID_PMBUS) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set MFR_SPECIFIC_02 in config");
        *result = ESP_FAIL;
    }

    // ---- VR13 5 mV mode ----
    {
        uint16_t ms13 = 0;
        if (readRegister16(TPS536Reg::MFR_SPECIFIC_13, &ms13) == ESP_OK)
        {
            uint16_t new_ms13 =
                static_cast<uint16_t>((ms13 & static_cast<uint16_t>(~0x00E0U)) | K_MFR13_VR13_5MV);
            new_ms13 |= K_MFR13_CH_B_1PH;
            if (new_ms13 != ms13)
            {
                if (writeRegister16(TPS536Reg::MFR_SPECIFIC_13, new_ms13) != ESP_OK)
                {
                    ESP_LOGW(TAG, "Failed to set MFR_SPECIFIC_13");
                    *result = ESP_FAIL;
                }
            }
        }
        else
        {
            ESP_LOGW(TAG, "Failed to read MFR_SPECIFIC_13 in config; forcing VR13 5mV");
            if (writeRegister16(TPS536Reg::MFR_SPECIFIC_13,
                                static_cast<uint16_t>(K_MFR13_VR13_5MV | K_MFR13_CH_B_1PH)) !=
                ESP_OK)
            {
                ESP_LOGW(TAG, "Failed to force MFR_SPECIFIC_13");
                *result = ESP_FAIL;
            }
        }
    }
}

// ---- Zero DC load-line (channel A only) ----
// Force VOUT_DROOP = 0 mOhm so output does not intentionally droop
// with current. TRM Table 2-22: bin 0 (0 mOhm) is encoded as 0xD000.
// Channel B is unused in this configuration — skip to avoid CML errors.
void TPS53679Driver::programZeroLoadLine(esp_err_t *result)
{
    static constexpr uint16_t K_VOUT_DROOP_ZERO_CODE = 0xD000U;
    if (setPage(TPS536Reg::PAGE_CHANNEL_A) != ESP_OK)
    {
        *result = ESP_FAIL;
    }
    ESP_LOGI(TAG, "VOUT_DROOP target: 0x%04X (0 mOhm)", K_VOUT_DROOP_ZERO_CODE);
    if (writeRegister16(TPS536Reg::VOUT_DROOP, K_VOUT_DROOP_ZERO_CODE) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_DROOP");
        *result = ESP_FAIL;
    }
    uint16_t vout_droop_readback = 0;
    if (readRegister16(TPS536Reg::VOUT_DROOP, &vout_droop_readback) == ESP_OK)
    {
        if (vout_droop_readback != K_VOUT_DROOP_ZERO_CODE)
        {
            ESP_LOGE(TAG, "VOUT_DROOP mismatch: wrote 0x%04X, read 0x%04X", K_VOUT_DROOP_ZERO_CODE,
                     vout_droop_readback);
            *result = ESP_FAIL;
        }
        else
        {
            ESP_LOGI(TAG, "VOUT_DROOP readback verified: 0x%04X", vout_droop_readback);
        }
    }
    else
    {
        ESP_LOGW(TAG, "Failed to read back VOUT_DROOP");
        *result = ESP_FAIL;
    }

    // ---- Neutralize dynamic DC load-line (MFR_SPECIFIC_06, channel A) ----
    // Clear DAC_DOWN_DCLL [14:12] and DAC_UP_DCLL [10:8] so VID transitions
    // do not add temporary droop.  Preserve ACLL bits [6:4] and [3:0].
    static constexpr uint16_t K_DCLL_MASK = 0x7700U; // bits [14:12] | [10:8]
    {
        uint16_t ms06 = 0;
        if (readRegister16(TPS536Reg::MFR_SPECIFIC_06, &ms06) == ESP_OK)
        {
            uint16_t new_ms06 = static_cast<uint16_t>(ms06 & ~K_DCLL_MASK);
            ESP_LOGI(TAG, "MFR_SPECIFIC_06 PAGE_A: 0x%04X -> 0x%04X", ms06, new_ms06);
            if (new_ms06 != ms06)
            {
                if (writeRegister16(TPS536Reg::MFR_SPECIFIC_06, new_ms06) != ESP_OK)
                {
                    ESP_LOGW(TAG, "Failed to set MFR_SPECIFIC_06 PAGE_A");
                    *result = ESP_FAIL;
                }
            }
            uint16_t ms06_readback = 0;
            if (readRegister16(TPS536Reg::MFR_SPECIFIC_06, &ms06_readback) == ESP_OK)
            {
                if ((ms06_readback & K_DCLL_MASK) != 0U)
                {
                    ESP_LOGE(TAG, "MFR_SPECIFIC_06 DCLL bits not zero: read 0x%04X", ms06_readback);
                    *result = ESP_FAIL;
                }
                else
                {
                    ESP_LOGI(TAG, "MFR_SPECIFIC_06 DCLL readback verified: 0x%04X", ms06_readback);
                }
            }
            else
            {
                ESP_LOGW(TAG, "Failed to read back MFR_SPECIFIC_06 PAGE_A");
                *result = ESP_FAIL;
            }
        }
        else
        {
            ESP_LOGW(TAG, "Failed to read MFR_SPECIFIC_06 PAGE_A");
            *result = ESP_FAIL;
        }
    }
}

// ---- Post-write safety: check STATUS_CML ----
// IV_CMD/IV_DATA/PEC_FAIL/MEM are hard failures.
// COM_FAIL may be transient after warm reboot: clear and retry once.
void TPS53679Driver::checkConfigCml(esp_err_t *result)
{
    uint8_t cml = 0;
    if (readRegister8(TPS536Reg::STATUS_CML, &cml) == ESP_OK && cml != 0U)
    {
        if ((cml & K_STATUS_CML_HARD_MASK) != 0U)
        {
            ESP_LOGE(TAG, "STATUS_CML=0x%02X after load-line config - hard PMBus fault", cml);
            *result = ESP_FAIL;
            (void)sendCommand(TPS536Reg::CLEAR_FAULTS);
        }
        else if ((cml & K_STATUS_CML_COM_FAIL) != 0U)
        {
            ESP_LOGW(TAG, "STATUS_CML=0x%02X after load-line config - retrying", cml);
            if (sendCommand(TPS536Reg::CLEAR_FAULTS) == ESP_OK)
            {
                vTaskDelay(pdMS_TO_TICKS(K_CML_RETRY_DELAY_MS));
            }
            else
            {
                *result = ESP_FAIL;
            }

            uint8_t retry_cml = 0;
            if (readRegister8(TPS536Reg::STATUS_CML, &retry_cml) == ESP_OK &&
                retry_cml != 0U)
            {
                ESP_LOGE(TAG, "STATUS_CML persists after retry: 0x%02X", retry_cml);
                *result = ESP_FAIL;
                (void)sendCommand(TPS536Reg::CLEAR_FAULTS);
            }
        }
        else
        {
            ESP_LOGE(TAG, "STATUS_CML=0x%02X after load-line config - unknown bits", cml);
            *result = ESP_FAIL;
            (void)sendCommand(TPS536Reg::CLEAR_FAULTS);
        }
    }
}

// VIN_ON, VIN_UV_FAULT_LIMIT and VIN_OV_FAULT_LIMIT from the board limits.
void TPS53679Driver::programVinLimits(esp_err_t *result)
{
    float vin_on_v = static_cast<float>(
        (config_.vin_on_voltage > 0U) ? config_.vin_on_voltage : config_.input_min_voltage) /
                     1000.0f;
    float vin_uv_v = static_cast<float>(
        (config_.vin_uv_fault_limit_voltage > 0U) ? config_.vin_uv_fault_limit_voltage :
                                                     config_.input_min_voltage) /
                     1000.0f;
    float vin_ov_v = static_cast<float>(
        (config_.vin_ov_fault_limit_voltage > 0U) ? config_.vin_ov_fault_limit_voltage :
                                                     config_.input_max_voltage) /
                     1000.0f;

    // ---- VIN limits ----
    uint16_t vin_on_code = snapToNearest(
        K_VIN_ON_TABLE, sizeof(K_VIN_ON_TABLE) / sizeof(K_VIN_ON_TABLE[0]), vin_on_v);
    ESP_LOGI(TAG, "VIN_ON: %.1f V (0x%04X)", vin_on_v, vin_on_code);
    if (writeRegister16(TPS536Reg::VIN_ON, vin_on_code) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VIN_ON");
        *result = ESP_FAIL;
    }

    uint16_t vin_uv_code = snapToNearest(
        K_VIN_UV_TABLE, sizeof(K_VIN_UV_TABLE) / sizeof(K_VIN_UV_TABLE[0]), vin_uv_v);
    ESP_LOGI(TAG, "VIN_UV_FAULT_LIMIT: %.2f V (0x%04X)", vin_uv_v, vin_uv_code);
    if (writeRegister16(TPS536Reg::VIN_UV_FAULT_LIMIT, vin_uv_code) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VIN_UV_FAULT_LIMIT");
        *result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "VIN_OV_FAULT_LIMIT: %.1f V", vin_ov_v);
    if (writeRegister16(TPS536Reg::VIN_OV_FAULT_LIMIT, floatToLinear11(vin_ov_v, 0)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VIN_OV_FAULT_LIMIT");
        *result = ESP_FAIL;
    }
}

// VBOOT_VID, VOUT_COMMAND, VOUT_MAX/MIN, the margins (clamped to range) and the VID trim.
void TPS53679Driver::programVoutLimits(esp_err_t *result)
{
    float vout_cmd_v = static_cast<float>(config_.default_voltage) / 1000.0f;
    float vout_min_v = static_cast<float>(config_.min_voltage) / 1000.0f;
    float vout_max_v = static_cast<float>(config_.max_voltage) / 1000.0f;

    // Margin voltages, clamped to range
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

    // ---- VOUT limits (VID format) ----
    // VBOOT_VID must match VOUT_COMMAND to avoid boot-up voltage mismatch
    uint16_t vout_cmd_vid = mvToVid(config_.default_voltage);
    ESP_LOGI(TAG, "VBOOT_VID: 0x%02X", static_cast<uint8_t>(vout_cmd_vid));
    if (writeRegister8(TPS536Reg::MFR_SPECIFIC_11, static_cast<uint8_t>(vout_cmd_vid & 0xFFU)) !=
        ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VBOOT_VID");
        *result = ESP_FAIL;
    }
    else
    {
        vboot_mv_ = config_.default_voltage;
    }

    ESP_LOGI(TAG, "VOUT_COMMAND: %.3f V (VID 0x%04X)", vout_cmd_v, vout_cmd_vid);
    if (writeRegister16(TPS536Reg::VOUT_COMMAND, vout_cmd_vid) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_COMMAND");
        *result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "VOUT_MAX: %.3f V", vout_max_v);
    if (writeRegister16(TPS536Reg::VOUT_MAX, mvToVid(config_.max_voltage)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_MAX");
        *result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "VOUT_MIN: %.3f V", vout_min_v);
    if (writeRegister16(TPS536Reg::VOUT_MIN, mvToVid(config_.min_voltage)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_MIN");
        *result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "VOUT_MARGIN_HIGH: %.3f V", margin_high_v);
    if (writeRegister16(TPS536Reg::VOUT_MARGIN_HIGH,
                        mvToVid(static_cast<uint32_t>(lroundf(margin_high_v * 1000.0f)))) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_MARGIN_HIGH");
        *result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "VOUT_MARGIN_LOW: %.3f V", margin_low_v);
    if (writeRegister16(TPS536Reg::VOUT_MARGIN_LOW,
                        mvToVid(static_cast<uint32_t>(lroundf(margin_low_v * 1000.0f)))) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set VOUT_MARGIN_LOW");
        *result = ESP_FAIL;
    }

    // Apply configured VID offset trim.
    if (writeRegister8(TPS536Reg::MFR_SPECIFIC_05, encodeVidOffsetSteps(trim_steps_)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to apply VID trim (MFR_SPECIFIC_05)");
        *result = ESP_FAIL;
    }
}

// IOUT and temperature limits and responses, then TON_DELAY.
void TPS53679Driver::programProtectionLimits(esp_err_t *result)
{
    float iout_oc_warn_a = static_cast<float>(config_.current_limit) / 1000.0f;
    float iout_oc_fault_a = iout_oc_warn_a * 1.15f;

    // ---- IOUT limits (SLINEAR11, exponent 0) ----
    ESP_LOGI(TAG, "IOUT_OC_WARN_LIMIT: %.1f A", iout_oc_warn_a);
    if (writeRegister16(TPS536Reg::IOUT_OC_WARN_LIMIT, floatToLinear11(iout_oc_warn_a, 0)) !=
        ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set IOUT_OC_WARN_LIMIT");
        *result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "IOUT_OC_FAULT_LIMIT: %.1f A", iout_oc_fault_a);
    if (writeRegister16(TPS536Reg::IOUT_OC_FAULT_LIMIT, floatToLinear11(iout_oc_fault_a, 0)) !=
        ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set IOUT_OC_FAULT_LIMIT");
        *result = ESP_FAIL;
    }

    if (writeRegister8(TPS536Reg::IOUT_OC_FAULT_RESPONSE, K_IOUT_OC_FAULT_RESPONSE) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set IOUT_OC_FAULT_RESPONSE");
        *result = ESP_FAIL;
    }

    // ---- Temperature limits ----
    ESP_LOGI(TAG, "OT_WARN_LIMIT: %.0f C", K_OT_WARN_LIMIT);
    if (writeRegister16(TPS536Reg::OT_WARN_LIMIT, floatToLinear11(K_OT_WARN_LIMIT, 0)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set OT_WARN_LIMIT");
        *result = ESP_FAIL;
    }

    ESP_LOGI(TAG, "OT_FAULT_LIMIT: %.0f C", K_OT_FAULT_LIMIT);
    if (writeRegister16(TPS536Reg::OT_FAULT_LIMIT, floatToLinear11(K_OT_FAULT_LIMIT, 0)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set OT_FAULT_LIMIT");
        *result = ESP_FAIL;
    }

    if (writeRegister8(TPS536Reg::OT_FAULT_RESPONSE, K_OT_FAULT_RESPONSE) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set OT_FAULT_RESPONSE");
        *result = ESP_FAIL;
    }

    // ---- Timing ----
    uint16_t ton_code = snapToNearest(
        K_TON_DELAY_TABLE, sizeof(K_TON_DELAY_TABLE) / sizeof(K_TON_DELAY_TABLE[0]), 0.0f);
    if (writeRegister16(TPS536Reg::TON_DELAY, ton_code) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set TON_DELAY");
        *result = ESP_FAIL;
    }
}

esp_err_t TPS53679Driver::writeEntireConfig()
{
    uint8_t saved_page = readPage();
    esp_err_t result = ESP_OK;

    ESP_LOGI(TAG, "--- Writing TPS536 config ---");

    // PAGE B is intentionally disabled: everything but its isolation bits is channel A.
    programControlRegisters(&result);
    isolateChannelB(&result);
    programVidMode(&result);
    programZeroLoadLine(&result);
    checkConfigCml(&result);
    programVinLimits(&result);
    programVoutLimits(&result);
    programProtectionLimits(&result);

    // Restore PAGE
    setPage(saved_page);

    if (result != ESP_OK)
    {
        ESP_LOGW(TAG, "TPS536 config had partial failures");
    }
    return result;
}

// =========================================================================
// Private — Fault status polling
// =========================================================================

void TPS53679Driver::logStartupPreClearSnapshot()
{

    struct PageSnapshot
    {
        uint16_t status_word = 0U;
        uint8_t status_input = 0U;
        uint8_t status_vout = 0U;
        uint8_t status_iout = 0U;
        uint8_t status_temp = 0U;
        uint8_t status_cml = 0U;
        uint8_t status_mfr = 0U;
    };

    auto read_page_snapshot = [this](uint8_t page, PageSnapshot *out) -> esp_err_t
    {
        if (out == nullptr)
        {
            return ESP_ERR_INVALID_ARG;
        }
        esp_err_t err = setPage(page);
        if (err != ESP_OK)
        {
            return err;
        }

        (void)readRegister16(TPS536Reg::STATUS_WORD, &out->status_word);
        (void)readRegister8(TPS536Reg::STATUS_INPUT, &out->status_input);
        (void)readRegister8(TPS536Reg::STATUS_VOUT, &out->status_vout);
        (void)readRegister8(TPS536Reg::STATUS_IOUT, &out->status_iout);
        (void)readRegister8(TPS536Reg::STATUS_TEMPERATURE, &out->status_temp);
        (void)readRegister8(TPS536Reg::STATUS_CML, &out->status_cml);
        (void)readRegister8(TPS536Reg::STATUS_MFR_SPECIFIC, &out->status_mfr);
        return ESP_OK;
    };

    uint8_t saved_page = readPage();
    PageSnapshot page_a = {};
    PageSnapshot page_b = {};
    uint8_t mfr08 = 0U;
    uint16_t mfr00_p0 = 0U;
    uint16_t mfr00_p1 = 0U;

    (void)read_page_snapshot(TPS536Reg::PAGE_CHANNEL_A, &page_a);
    (void)read_page_snapshot(TPS536Reg::PAGE_CHANNEL_B, &page_b);
    (void)readRegister8(TPS536Reg::MFR_SPECIFIC_08, &mfr08);

    if (setPage(TPS536Reg::PAGE_CHANNEL_A) == ESP_OK)
    {
        (void)readRegister16(TPS536Reg::MFR_SPECIFIC_00, &mfr00_p0);
    }
    if (setPage(TPS536Reg::PAGE_CHANNEL_B) == ESP_OK)
    {
        (void)readRegister16(TPS536Reg::MFR_SPECIFIC_00, &mfr00_p1);
    }
    (void)setPage(saved_page);

    const uint8_t cf_cha = static_cast<uint8_t>((mfr08 >> 3) & 0x07U);
    const uint8_t cf_chb = static_cast<uint8_t>(mfr08 & 0x07U);
    ESP_LOGI(TAG, "Startup pre-clear PAGE_A: STATUS_WORD=0x%04X STATUS_INPUT=0x%02X "
                  "STATUS_VOUT=0x%02X STATUS_IOUT=0x%02X STATUS_TEMP=0x%02X STATUS_CML=0x%02X "
                  "STATUS_MFR=0x%02X",
             page_a.status_word, page_a.status_input, page_a.status_vout, page_a.status_iout,
             page_a.status_temp, page_a.status_cml, page_a.status_mfr);
    ESP_LOGI(TAG, "Startup pre-clear PAGE_B: STATUS_WORD=0x%04X STATUS_INPUT=0x%02X "
                  "STATUS_VOUT=0x%02X STATUS_IOUT=0x%02X STATUS_TEMP=0x%02X STATUS_CML=0x%02X "
                  "STATUS_MFR=0x%02X",
             page_b.status_word, page_b.status_input, page_b.status_vout, page_b.status_iout,
             page_b.status_temp, page_b.status_cml, page_b.status_mfr);
    ESP_LOGI(TAG,
             "Startup pre-clear MFR_SPECIFIC_08=0x%02X (CF_CHA=%u CF_CHB=%u) MFR00_PAGE0=0x%04X "
             "MFR00_PAGE1=0x%04X",
             mfr08, cf_cha, cf_chb, mfr00_p0, mfr00_p1);
}

void TPS53679Driver::logFaultRegisterSnapshot(uint16_t status_word)
{
    uint8_t status_input = 0U;
    uint8_t status_vout = 0U;
    uint8_t status_iout = 0U;
    uint8_t status_temp = 0U;
    uint8_t status_cml = 0U;
    uint8_t status_mfr = 0U;
    uint8_t operation = 0U;
    uint8_t phase_sel = 0U;

    uint16_t read_vin = 0U;
    uint16_t read_vout = 0U;
    uint16_t read_iout = 0U;
    uint16_t read_temp1 = 0U;
    uint16_t mfr00_a = 0U;
    uint16_t mfr13_a = 0U;
    uint16_t mfr20_a = 0U;
    uint16_t mfr20_b = 0U;

    (void)readRegister8(TPS536Reg::STATUS_INPUT, &status_input);
    (void)readRegister8(TPS536Reg::STATUS_VOUT, &status_vout);
    (void)readRegister8(TPS536Reg::STATUS_IOUT, &status_iout);
    (void)readRegister8(TPS536Reg::STATUS_TEMPERATURE, &status_temp);
    (void)readRegister8(TPS536Reg::STATUS_CML, &status_cml);
    (void)readRegister8(TPS536Reg::STATUS_MFR_SPECIFIC, &status_mfr);
    (void)readRegister8(TPS536Reg::OPERATION, &operation);
    (void)readRegister8(TPS536Reg::PHASE, &phase_sel);

    (void)readRegister16(TPS536Reg::READ_VIN, &read_vin);
    (void)readRegister16(TPS536Reg::READ_VOUT, &read_vout);
    (void)readRegister16(TPS536Reg::READ_IOUT, &read_iout);
    (void)readRegister16(TPS536Reg::READ_TEMPERATURE_1, &read_temp1);
    (void)readRegister16(TPS536Reg::MFR_SPECIFIC_00, &mfr00_a);
    (void)readRegister16(TPS536Reg::MFR_SPECIFIC_13, &mfr13_a);
    (void)readRegister16(TPS536Reg::MFR_SPECIFIC_20, &mfr20_a);

    if (setPage(TPS536Reg::PAGE_CHANNEL_B) == ESP_OK)
    {
        (void)readRegister16(TPS536Reg::MFR_SPECIFIC_20, &mfr20_b);
    }
    (void)setPage(TPS536Reg::PAGE_CHANNEL_A);

    ESP_LOGW(TAG,
             "Fault snapshot: STATUS_WORD=0x%04X STATUS_INPUT=0x%02X STATUS_VOUT=0x%02X "
             "STATUS_IOUT=0x%02X STATUS_TEMP=0x%02X STATUS_CML=0x%02X STATUS_MFR=0x%02X",
             status_word, status_input, status_vout, status_iout, status_temp, status_cml,
             status_mfr);
    ESP_LOGW(TAG,
             "Fault telemetry(raw): READ_VIN=0x%04X READ_VOUT=0x%04X READ_IOUT=0x%04X "
             "READ_TEMP1=0x%04X",
             read_vin, read_vout, read_iout, read_temp1);
    ESP_LOGW(TAG,
             "Fault config: OPERATION=0x%02X PHASE=0x%02X MFR00_A=0x%04X MFR13_A=0x%04X "
             "MFR20_A=0x%04X MFR20_B=0x%04X",
             operation, phase_sel, mfr00_a, mfr13_a, mfr20_a, mfr20_b);
}

void TPS53679Driver::logAllStatusRegisterSnapshot(const char *reason)
{
    struct StatusSnapshot
    {
        uint8_t status_byte = 0U;
        uint16_t status_word = 0U;
        uint8_t status_vout = 0U;
        uint8_t status_iout = 0U;
        uint8_t status_input = 0U;
        uint8_t status_temperature = 0U;
        uint8_t status_cml = 0U;
        uint8_t status_mfr = 0U;
    };

    auto read_status_page = [this](uint8_t page, StatusSnapshot *out) -> void
    {
        if (out == nullptr)
        {
            return;
        }
        if (setPage(page) != ESP_OK)
        {
            return;
        }
        (void)readRegister8(TPS536Reg::STATUS_BYTE, &out->status_byte);
        (void)readRegister16(TPS536Reg::STATUS_WORD, &out->status_word);
        (void)readRegister8(TPS536Reg::STATUS_VOUT, &out->status_vout);
        (void)readRegister8(TPS536Reg::STATUS_IOUT, &out->status_iout);
        (void)readRegister8(TPS536Reg::STATUS_INPUT, &out->status_input);
        (void)readRegister8(TPS536Reg::STATUS_TEMPERATURE, &out->status_temperature);
        (void)readRegister8(TPS536Reg::STATUS_CML, &out->status_cml);
        (void)readRegister8(TPS536Reg::STATUS_MFR_SPECIFIC, &out->status_mfr);
    };

    uint8_t saved_page = readPage();
    StatusSnapshot page_a = {};
    StatusSnapshot page_b = {};
    uint16_t read_vin = 0U;
    uint16_t read_vout = 0U;
    uint16_t read_iout = 0U;
    uint16_t read_temp1 = 0U;
    uint8_t operation = 0U;
    uint8_t on_off_config = 0U;
    uint8_t phase = 0U;
    uint16_t mfr00_a = 0U;
    uint16_t mfr00_b = 0U;
    uint8_t mfr08 = 0U;
    uint16_t mfr13 = 0U;
    uint16_t mfr20_a = 0U;
    uint16_t mfr20_b = 0U;

    read_status_page(TPS536Reg::PAGE_CHANNEL_A, &page_a);
    read_status_page(TPS536Reg::PAGE_CHANNEL_B, &page_b);

    (void)setPage(TPS536Reg::PAGE_CHANNEL_A);
    (void)readRegister8(TPS536Reg::ON_OFF_CONFIG, &on_off_config);
    (void)readRegister8(TPS536Reg::OPERATION, &operation);
    (void)readRegister8(TPS536Reg::PHASE, &phase);
    (void)readRegister16(TPS536Reg::READ_VIN, &read_vin);
    (void)readRegister16(TPS536Reg::READ_VOUT, &read_vout);
    (void)readRegister16(TPS536Reg::READ_IOUT, &read_iout);
    (void)readRegister16(TPS536Reg::READ_TEMPERATURE_1, &read_temp1);
    (void)readRegister16(TPS536Reg::MFR_SPECIFIC_00, &mfr00_a);
    (void)readRegister8(TPS536Reg::MFR_SPECIFIC_08, &mfr08);
    (void)readRegister16(TPS536Reg::MFR_SPECIFIC_13, &mfr13);
    (void)readRegister16(TPS536Reg::MFR_SPECIFIC_20, &mfr20_a);
    (void)setPage(TPS536Reg::PAGE_CHANNEL_B);
    (void)readRegister16(TPS536Reg::MFR_SPECIFIC_00, &mfr00_b);
    (void)readRegister16(TPS536Reg::MFR_SPECIFIC_20, &mfr20_b);
    (void)setPage(saved_page);

    ESP_LOGE(TAG,
             "%s PAGE_A: STATUS_BYTE=0x%02X STATUS_WORD=0x%04X STATUS_VOUT=0x%02X "
             "STATUS_IOUT=0x%02X STATUS_INPUT=0x%02X STATUS_TEMP=0x%02X STATUS_CML=0x%02X "
             "STATUS_MFR=0x%02X",
             reason, page_a.status_byte, page_a.status_word, page_a.status_vout,
             page_a.status_iout, page_a.status_input, page_a.status_temperature,
             page_a.status_cml, page_a.status_mfr);
    ESP_LOGE(TAG,
             "%s PAGE_B: STATUS_BYTE=0x%02X STATUS_WORD=0x%04X STATUS_VOUT=0x%02X "
             "STATUS_IOUT=0x%02X STATUS_INPUT=0x%02X STATUS_TEMP=0x%02X STATUS_CML=0x%02X "
             "STATUS_MFR=0x%02X",
             reason, page_b.status_byte, page_b.status_word, page_b.status_vout,
             page_b.status_iout, page_b.status_input, page_b.status_temperature,
             page_b.status_cml, page_b.status_mfr);
    ESP_LOGE(TAG,
             "%s telemetry/config: READ_VIN=0x%04X READ_VOUT=0x%04X READ_IOUT=0x%04X "
             "READ_TEMP1=0x%04X ON_OFF_CONFIG=0x%02X OPERATION=0x%02X PHASE=0x%02X "
             "MFR00_A=0x%04X MFR00_B=0x%04X MFR08=0x%02X MFR13=0x%04X MFR20_A=0x%04X "
             "MFR20_B=0x%04X",
             reason, read_vin, read_vout, read_iout, read_temp1, on_off_config, operation, phase,
             mfr00_a, mfr00_b, mfr08, mfr13, mfr20_a, mfr20_b);
    logControlState(reason);
}

void TPS53679Driver::logControlState(const char *reason)
{
    uint8_t saved_page = readPage();
    uint8_t on_off_config_a = 0U;
    uint8_t operation_a = 0U;
    uint8_t on_off_config_b = 0U;
    uint8_t operation_b = 0U;
    int enable_level = -1;
    int pgood_level = -1;
    int pgood_asserted = -1;

    if (config_.enable_pin != GPIO_NUM_NC)
    {
        enable_level = gpio_get_level(config_.enable_pin);
    }
    if (config_.power_good_pin != GPIO_NUM_NC)
    {
        pgood_level = gpio_get_level(config_.power_good_pin);
        if (config_.power_good_active_high)
        {
            pgood_asserted = pgood_level;
        }
        else
        {
            pgood_asserted = (pgood_level == 0) ? 1 : 0;
        }
    }

    if (setPage(TPS536Reg::PAGE_CHANNEL_A) == ESP_OK)
    {
        (void)readRegister8(TPS536Reg::ON_OFF_CONFIG, &on_off_config_a);
        (void)readRegister8(TPS536Reg::OPERATION, &operation_a);
    }

    if (setPage(TPS536Reg::PAGE_CHANNEL_B) == ESP_OK)
    {
        (void)readRegister8(TPS536Reg::ON_OFF_CONFIG, &on_off_config_b);
        (void)readRegister8(TPS536Reg::OPERATION, &operation_b);
    }
    (void)setPage(saved_page);

    ESP_LOGW(TAG,
             "%s control: EN_GPIO=%d PGOOD_GPIO=%d PGOOD_ASSERTED=%d "
             "ON_OFF_CONFIG_A=0x%02X OPERATION_A=0x%02X ON_OFF_CONFIG_B=0x%02X "
             "OPERATION_B=0x%02X",
             reason, enable_level, pgood_level, pgood_asserted, on_off_config_a, operation_a,
             on_off_config_b, operation_b);
}

esp_err_t TPS53679Driver::updateFaultStatusLocked() const
{
    struct ChannelFaultState
    {
        uint16_t status_word = 0U;
        uint8_t status_vout = 0U;
        uint8_t status_iout = 0U;
        uint8_t status_temp = 0U;
        uint8_t status_cml = 0U;
        uint16_t flags = 0U;
        esp_err_t err = ESP_OK;
    };

    // `expect_on` says whether this page's rail is supposed to be up. PAGE B is held
    // off for the whole life of the driver, so its POWER_GOOD# is always set; judging
    // it by channel A's output_enabled_ logged a PAGE B warning on every telemetry
    // refresh (2 Hz) while A was mining.
    auto decode_faults_for_page = [this](uint8_t page, bool expect_on,
                                         ChannelFaultState *out) -> esp_err_t
    {
        if (out == nullptr)
        {
            return ESP_ERR_INVALID_ARG;
        }

        if (const_cast<TPS53679Driver *>(this)->setPage(page) != ESP_OK)
        {
            out->flags |= static_cast<uint16_t>(VRFault::COMMUNICATION);
            out->err = ESP_FAIL;
            return out->err;
        }

        esp_err_t err = readRegister16(TPS536Reg::STATUS_WORD, &out->status_word);
        if (err != ESP_OK)
        {
            out->flags |= static_cast<uint16_t>(VRFault::COMMUNICATION);
            out->err = err;
            return err;
        }

        // POWER_GOOD# is always set while the rail is off (STATUS_WORD 0x0840
        // between initialize() and start()), so it is only a fault once the
        // output has been enabled. The physical UI polls telemetry during that
        // window, and treating it as a fault left status_ FAULTED so start()
        // refused to run.
        if (expect_on && ((out->status_word & K_STATUS_PGOOD) != 0U))
        {
            out->flags |= static_cast<uint16_t>(VRFault::POWER_GOOD_LOST);
        }
        if ((out->status_word & K_STATUS_VOUT) != 0U)
        {
            (void)readRegister8(TPS536Reg::STATUS_VOUT, &out->status_vout);
            // Fault bit only (0x80): the latched OV warning (0x40) is not a fault.
            if ((out->status_vout & 0x80U) != 0U)
            {
                out->flags |= static_cast<uint16_t>(VRFault::OVER_VOLTAGE);
            }
            // Fault bit only (0x10): the UV warning (0x20) latches on a voltage move.
            if ((out->status_vout & 0x10U) != 0U)
            {
                out->flags |= static_cast<uint16_t>(VRFault::UNDER_VOLTAGE);
            }
        }
        if ((out->status_word & K_STATUS_IOUT) != 0U)
        {
            (void)readRegister8(TPS536Reg::STATUS_IOUT, &out->status_iout);
            if ((out->status_iout & 0x80U) != 0U)
            {
                out->flags |= static_cast<uint16_t>(VRFault::OVER_CURRENT);
            }
            if ((out->status_iout & 0x20U) != 0U)
            {
                out->flags |= static_cast<uint16_t>(VRFault::OVER_CURRENT_WARN);
            }
        }
        if ((out->status_word & K_STATUS_TEMP) != 0U)
        {
            (void)readRegister8(TPS536Reg::STATUS_TEMPERATURE, &out->status_temp);
            if ((out->status_temp & 0xC0U) != 0U)
            {
                out->flags |= static_cast<uint16_t>(VRFault::OVER_TEMP);
            }
        }
        // The CML bit latches until CLEAR_FAULTS, so on its own it would report a
        // communication fault forever after one historical glitch. Gate it on
        // the transport actually failing recently.
        if (((out->status_word & K_STATUS_CML) != 0U) && recentCommunicationFailure())
        {
            (void)readRegister8(TPS536Reg::STATUS_CML, &out->status_cml);
            if (out->status_cml != 0U)
            {
                out->flags |= static_cast<uint16_t>(VRFault::COMMUNICATION);
            }
        }

        out->err = ESP_OK;
        return ESP_OK;
    };

    uint8_t saved_page = readPage();
    ChannelFaultState page_a = {};
    ChannelFaultState page_b = {};

    (void)decode_faults_for_page(TPS536Reg::PAGE_CHANNEL_A, output_enabled_, &page_a);
    (void)decode_faults_for_page(TPS536Reg::PAGE_CHANNEL_B, false, &page_b);
    (void)const_cast<TPS53679Driver *>(this)->setPage(saved_page);

    // Ignore PAGE B faults for state decisions, but still read and report them.
    fault_flags_ = page_a.flags;

    if (page_b.flags != 0U)
    {
        ESP_LOGW(TAG, "Ignoring PAGE B faults: STATUS_WORD=0x%04X flags=0x%04X STATUS_VOUT=0x%02X "
                      "STATUS_IOUT=0x%02X STATUS_TEMP=0x%02X STATUS_CML=0x%02X",
                 page_b.status_word, page_b.flags, page_b.status_vout, page_b.status_iout,
                 page_b.status_temp, page_b.status_cml);
    }

    if (vrFlagsHaveFault(fault_flags_))
    {
        ESP_LOGW(TAG, "Fault: STATUS_WORD=0x%04X, flags=0x%04X", page_a.status_word, fault_flags_);
        const_cast<TPS53679Driver *>(this)->logFaultRegisterSnapshot(page_a.status_word);
        status_ = VRStatus::FAULTED;
        return ESP_OK;
    }

    if (page_a.err != ESP_OK)
    {
        status_ = VRStatus::FAULTED;
        return page_a.err;
    }

    return ESP_OK;
}

} // namespace PMVoltageRegulator



