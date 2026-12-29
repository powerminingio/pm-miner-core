// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sic450_driver.cpp
 * @brief Vishay SiC450 PMBus voltage regulator driver implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "sic450_driver.h"
#include "core/fault_injection.h"
#include "core/generated/board_capacity.h"
#include "helpers/memory/heap_caps_helper.h"
#include "voltage_regulator/vr_registry.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <optional>

static const char *const TAG = "SiC450";
static constexpr uint8_t K_I2C_ADDRESS_MIN = 0x08U;
static constexpr uint8_t K_I2C_ADDRESS_MAX = 0x77U;
static constexpr uint8_t K_EXPECTED_PMBUS_REVISION = 0x33U;
static constexpr uint8_t K_CAPABILITY_MASK = 0xF8U;
static constexpr uint8_t K_EXPECTED_CAPABILITY = 0xD0U;
// Datasheet OPERATION default is 0x88 (MRGNFLT[3:2]=10 supported).
// Keep MRGNFLT bits at 10 for both ON/OFF commands.
static constexpr uint8_t K_OPERATION_ENABLE = 0x88U;
static constexpr uint8_t K_OPERATION_DISABLE = 0x08U;
static constexpr uint8_t K_WRITE_PROTECT_UNLOCK = 0x00U;
static constexpr uint8_t K_ON_OFF_CONFIG_PIN_AND_PMBUS = 0x1FU;
static constexpr uint8_t K_ON_OFF_CONFIG_PMBUS_ONLY = 0x1BU;
static constexpr uint16_t K_VOUT_SCALE_LOOP_1P0 = 0xE808U;
static constexpr float K_VIN_ON_V = 4.5F;
static constexpr float K_VIN_OFF_V = 4.0F;
static constexpr float K_VIN_UV_WARN_LIMIT_V = 4.5F;
static constexpr uint16_t K_TON_MAX_FAULT_LIMIT_MS = 100U;
static constexpr uint32_t K_INIT_DELAY_MS = 10U;
static constexpr uint32_t K_POLL_INTERVAL_MS = 5U;
static constexpr uint32_t K_POST_ENABLE_SETTLE_MS = 10U;
// The rail normally settles a little above the commanded value - tens of mV,
// varying with the board and its switching frequency - so a 20 mV trigger fires
// continuously on healthy operation. Real excursions are 70-100 mV. Clearing at a
// lower value than it triggers keeps a rail parked near the line from logging on
// every poll.
static constexpr uint32_t K_VOUT_DEVIATION_LOG_MV = 50U;
static constexpr uint32_t K_VOUT_DEVIATION_CLEAR_MV = 35U;
static constexpr uint32_t K_POWER_GOOD_ON_PERCENT = 90U;
static constexpr uint32_t K_POWER_GOOD_OFF_PERCENT = 85U;
static constexpr uint32_t K_POWER_GOOD_MIN_MV = 240U;
// VOUT_TRIM step range, matching the asic_trim_steps gateway/NVS contract.
static constexpr int32_t K_TRIM_STEPS_MIN = -63;
static constexpr int32_t K_TRIM_STEPS_MAX = 63;
static constexpr uint32_t K_MIN_FREQUENCY_KHZ = 300U;
static constexpr uint32_t K_MAX_FREQUENCY_KHZ = 1500U;
static constexpr uint32_t K_FREQUENCY_STEP_KHZ = 50U;
static constexpr uint32_t K_CURRENT_LIMIT_STEP_MA = 500U;
static constexpr uint32_t K_MAX_CURRENT_LIMIT_MA = 56000U;
static constexpr uint16_t K_STATUS_WORD_VOUT = 0x8000U;
static constexpr uint16_t K_STATUS_WORD_IOUT = 0x4000U;
static constexpr uint16_t K_STATUS_WORD_PG_NEGATED = 0x0800U;
static constexpr uint16_t K_STATUS_BYTE_OFF = 0x0040U;
static constexpr uint16_t K_STATUS_BYTE_VOUT_OV = 0x0020U;
static constexpr uint16_t K_STATUS_BYTE_IOUT_OC = 0x0010U;
static constexpr uint16_t K_STATUS_BYTE_TEMPERATURE = 0x0004U;
static constexpr uint16_t K_STATUS_BYTE_CML = 0x0002U;
static constexpr uint8_t K_STATUS_IOUT_OC_FAULT = 0x80U;
static constexpr uint8_t K_STATUS_IOUT_OC_WARN = 0x20U;
static constexpr uint16_t K_STATUS_WORD_INPUT = 0x2000U;
static constexpr uint16_t K_STATUS_BYTE_VIN_UV = 0x0008U;
static constexpr uint8_t K_STATUS_INPUT_VIN_OV_FAULT = 0x80U;
static constexpr uint8_t K_STATUS_INPUT_VIN_UV_WARN = 0x20U;
static constexpr uint8_t K_STATUS_INPUT_VIN_UV_FAULT = 0x10U;
static constexpr uint8_t K_STATUS_INPUT_LOW_VIN_OFF = 0x08U;
// The warning limit sits this far up the fault limit: 49.5 A against 50 A on pm_bitcube, whose
// turbo preset draws ~40 A. At 90 % (45 A) the latched bit catches turbo's current peaks and
// throttles it constantly. Never leave it unprogrammed: that is the part's NVM default.
static constexpr uint32_t K_OC_WARN_PERCENT_OF_FAULT = 99U;

// CAPABILITY (0x19) bit fields, datasheet page 12.
static constexpr uint8_t K_CAPABILITY_PEC = 0x80U;
static constexpr uint8_t K_CAPABILITY_SPEED_MASK = 0x60U;
static constexpr uint8_t K_CAPABILITY_SPEED_SHIFT = 5U;
static constexpr uint8_t K_CAPABILITY_SMBALERT = 0x10U;

// Plausibility bounds for decoded telemetry. A corrupted read that still ACKs
// produces a well-formed float, and the repo has already seen a NaN reading
// reach thermal control and trigger an immediate shutdown.
// Ranges are the datasheet's declared valid ranges for each READ_ command.
static constexpr float K_TEMP_MIN_C = -40.0F;
static constexpr float K_TEMP_MAX_C = 150.0F;
static constexpr float K_VIN_MIN_V = 0.0F;
static constexpr float K_VIN_MAX_V = 80.0F;
static constexpr float K_VOUT_MIN_V = 0.0F;
static constexpr float K_VOUT_MAX_V = 48.0F;
static constexpr float K_IOUT_MIN_A = 0.0F;
static constexpr float K_IOUT_MAX_A = 56.0F;
static constexpr float K_POWER_MIN_W = 0.0F;
static constexpr float K_POWER_MAX_W = 1000.0F;

static constexpr uint32_t K_VALIDATE_ATTEMPTS = 3U;
static constexpr uint32_t K_VALIDATE_RETRY_DELAY_MS = 20U;

// Power-good runtime monitor (FUTURE-01), as on the TPS53679. One slot per declared
// regulator. The stacks are in PSRAM: pm_bitcube's internal DRAM is the tightest in the
// product, and the task never runs from an ISR or with the cache off.
static constexpr size_t K_PGOOD_MONITOR_SLOT_COUNT =
    (BoardConfig::kVRConfigCount > 0U) ? BoardConfig::kVRConfigCount : 1U;
static constexpr uint32_t K_PGOOD_MONITOR_TASK_STACK = 4096U;
static constexpr UBaseType_t K_PGOOD_MONITOR_TASK_PRIORITY = 9U;
static constexpr uint32_t K_PGOOD_NOTIFY_DROP = 0x01U;
static constexpr uint32_t K_PGOOD_RECOVERY_POLL_MS = 10U;
EXT_RAM_BSS_ATTR static StackType_t
    s_pgood_monitor_stack[K_PGOOD_MONITOR_SLOT_COUNT][K_PGOOD_MONITOR_TASK_STACK];
static StaticTask_t s_pgood_monitor_tcb[K_PGOOD_MONITOR_SLOT_COUNT] = {};
static bool s_pgood_monitor_slot_used[K_PGOOD_MONITOR_SLOT_COUNT] = {};

static uint8_t acquirePowerGoodMonitorSlot()
{
    for (uint8_t i = 0U; i < K_PGOOD_MONITOR_SLOT_COUNT; i++)
    {
        if (!s_pgood_monitor_slot_used[i])
        {
            s_pgood_monitor_slot_used[i] = true;
            return i;
        }
    }
    return 0xFFU;
}

static void releasePowerGoodMonitorSlot(uint8_t slot)
{
    if (slot < K_PGOOD_MONITOR_SLOT_COUNT)
    {
        s_pgood_monitor_slot_used[slot] = false;
    }
}

namespace PMVoltageRegulator
{

static bool s_registered = []()
{
    VRRegistry::instance().registerDriver(
        "sic450", [](const BoardConfig::VRConfig &config) -> IVoltageRegulator *
        {
            static std::array<std::optional<SiC450Driver>, 8U> s_pool;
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

SiC450Driver::SiC450Driver(const BoardConfig::VRConfig &config)
    : PMBusVRDriver(config, TAG),
      current_limit_ma_(config.current_limit),
      switching_frequency_khz_(config.default_switching_frequency_khz)
{
    ESP_LOGI(TAG, "SiC450 driver created: %s (addr=0x%02X, bus=%s)", config_.name,
             config_.i2c_address, config_.i2c_bus ? config_.i2c_bus : "null");
}

esp_err_t SiC450Driver::readTelemetryFieldsLocked(bool *any_ok) const
{
    uint16_t raw = 0U;
    esp_err_t first_err = ESP_OK;

    // READ_VIN and READ_TEMPERATURE are LINEAR11; READ_IOUT, READ_PIN and
    // READ_POUT are ULINEAR11; READ_VOUT is ULINEAR16 scaled by VOUT_MODE.
    // Datasheet pages 33-34.
    struct Field
    {
        uint8_t reg;
        float min_value;
        float max_value;
        float *out;
        bool unsigned_mantissa;
        bool vout_mode;
    };

    const Field fields[] = {
        {SiC450Reg::READ_VIN, K_VIN_MIN_V, K_VIN_MAX_V, &telemetry_.vin_v, false, false},
        {SiC450Reg::READ_VOUT, K_VOUT_MIN_V, K_VOUT_MAX_V, &telemetry_.vout_v, false, true},
        {SiC450Reg::READ_IOUT, K_IOUT_MIN_A, K_IOUT_MAX_A, &telemetry_.iout_a, true, false},
        {SiC450Reg::READ_PIN, K_POWER_MIN_W, K_POWER_MAX_W, &telemetry_.pin_w, true, false},
        {SiC450Reg::READ_POUT, K_POWER_MIN_W, K_POWER_MAX_W, &telemetry_.pout_w, true, false},
        {SiC450Reg::READ_TEMPERATURE, K_TEMP_MIN_C, K_TEMP_MAX_C, &telemetry_.temp_c, false, false},
    };

    for (const Field &field : fields)
    {
        raw = 0U;
        const esp_err_t err = readRegister16(field.reg, &raw);
        if (err != ESP_OK)
        {
            if (first_err == ESP_OK)
            {
                first_err = err;
            }
            continue;
        }

        *any_ok = true;

        float value = 0.0f;
        if (field.vout_mode)
        {
            value = static_cast<float>(pmbusToMv(raw)) / 1000.0f;
        }
        else if (field.unsigned_mantissa)
        {
            value = ulinear11ToFloat(raw);
        }
        else
        {
            value = linear11ToFloat(raw);
        }

        // On rejection the previous good value is deliberately kept.
        (void)acceptReading(value, field.min_value, field.max_value, field.out);
    }

    return first_err;
}

// Any EN cycle -- including one caused by a brownout rather than by us --
// reloads the volatile register set from NVM, which puts the switching
// frequency back on the RT-strapped default (600 kHz on this board,
// R16 = 2.87k). getSwitchingFrequencyKHz() reports what the driver last
// *wrote*, so a reload of this kind would leave the API confidently reporting
// a frequency the hardware is not running. Verify against the hardware rather
// than the cache, and put it back if it moved.
//
// This guards a documented reload path. Not gated on output_enabled_: the frequency is worth
// holding to whenever the part is configured, and keeping the check unconditional keeps the
// telemetry batch one fixed shape.
void SiC450Driver::holdSwitchingFrequencyLocked() const
{
    if (switching_frequency_khz_ == 0U)
    {
        return;
    }

    uint16_t raw_fsw = 0U;
    if (readRegister16(SiC450Reg::FREQUENCY_SWITCH, &raw_fsw) != ESP_OK)
    {
        return;
    }

    const float decoded_khz = ulinear11ToFloat(raw_fsw);
    const uint32_t actual_khz = static_cast<uint32_t>(decoded_khz + 0.5f);
    const uint32_t want_khz = switching_frequency_khz_;
    const uint32_t delta_khz =
        (actual_khz > want_khz) ? (actual_khz - want_khz) : (want_khz - actual_khz);
    // One PMBus step is 50 kHz, so anything past half a step is real
    // drift rather than an encoding round-trip.
    if ((actual_khz > 0U) && (delta_khz > 25U))
    {
        if (!switching_frequency_drift_)
        {
            switching_frequency_drift_ = true;
            ESP_LOGW(TAG,
                     "%s: switching frequency drifted to %lu kHz, re-asserting %lu kHz "
                     "(raw=0x%04X)",
                     getName(), static_cast<unsigned long>(actual_khz),
                     static_cast<unsigned long>(want_khz), raw_fsw);
        }
        (void)writeRegister16(SiC450Reg::FREQUENCY_SWITCH,
                              static_cast<uint16_t>(want_khz & 0xFFFFU));
    }
    else
    {
        switching_frequency_drift_ = false;
    }
}

void SiC450Driver::readStatusWordLocked(bool *any_ok) const
{
    uint16_t status_word = 0U;
    if (readRegister16(SiC450Reg::STATUS_WORD, &status_word) == ESP_OK)
    {
        telemetry_.status_word = status_word;
        telemetry_.status_word_valid = true;
        *any_ok = true;
    }
    else
    {
        telemetry_.status_word_valid = false;
    }
}

// The hash rail can step tens of mV away from VOUT_COMMAND on its own, which either means a
// register moved underneath us or the part is not regulating to what it was told. Those need
// completely different fixes, so read the deciding registers back at the moment it happens. Once
// per excursion, not once per poll.
//
// Only while this sample's STATUS_WORD says the output is on: a check during
// bring-up reported 260 mV against 330 mV on one cold boot in 48, with the
// part reporting OFF (STATUS_WORD 0x0842). POWER_GOOD# is deliberately not a
// condition, since a part misregulating by more than 15 % drops it too.
void SiC450Driver::checkVoutDeviationLocked() const
{
    const bool output_on = telemetry_.status_word_valid &&
                           ((telemetry_.status_word & K_STATUS_BYTE_OFF) == 0U);
    if (!voltage_programmed_ || !output_enabled_ || !output_on || !(telemetry_.vout_v > 0.0f))
    {
        return;
    }

    const uint32_t measured_mv = static_cast<uint32_t>((telemetry_.vout_v * 1000.0f) + 0.5f);
    const uint32_t expected_mv = effectiveVoltageMv(target_voltage_mv_, trim_steps_);
    const uint32_t delta_mv = (measured_mv > expected_mv) ? (measured_mv - expected_mv)
                                                          : (expected_mv - measured_mv);
    if (!vout_deviation_active_ && delta_mv > K_VOUT_DEVIATION_LOG_MV)
    {
        vout_deviation_active_ = true;
        reportVoutDeviationLocked(measured_mv, expected_mv);
    }
    else if (vout_deviation_active_ && delta_mv < K_VOUT_DEVIATION_CLEAR_MV)
    {
        vout_deviation_active_ = false;
    }
}

esp_err_t SiC450Driver::refreshTelemetryLocked() const
{
    bool any_ok = false;
    const esp_err_t first_err = readTelemetryFieldsLocked(&any_ok);
    holdSwitchingFrequencyLocked();
    readStatusWordLocked(&any_ok);
    checkVoutDeviationLocked();

    telemetry_.sampled_at = xTaskGetTickCount();
    telemetry_.valid = any_ok;

    // Fault decoding is part of the sample, so the STATUS_VOUT/IOUT/TEMPERATURE
    // /CML sub-reads happen once per refresh rather than once per caller.
    (void)updateFaultStatusLocked();

    return any_ok ? ESP_OK : first_err;
}

SiC450Driver::~SiC450Driver()
{
    if (running_)
    {
        stop();
    }
    stopPowerGoodMonitor();
    if (power_good_isr_added_)
    {
        (void)gpio_isr_handler_remove(config_.power_good_pin);
    }
}

esp_err_t SiC450Driver::initialize()
{
    status_ = VRStatus::INITIALIZING;

    esp_err_t err = connectI2CBus(K_I2C_ADDRESS_MIN, K_I2C_ADDRESS_MAX);
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    if (config_.enable_pin != GPIO_NUM_NC)
    {
        err = configureEnablePin(GPIO_MODE_OUTPUT, 0U);
        if (err != ESP_OK)
        {
            status_ = VRStatus::ERROR;
            return err;
        }
    }

    configurePowerGoodPin();

    vTaskDelay(pdMS_TO_TICKS(K_INIT_DELAY_MS));

    err = validateDevice();
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }

    // Datasheet: WRITE_PROTECT (0x10) controls PMBus write access.
    // Unlock writes before issuing OPERATION/ON_OFF_CONFIG commands.
    err = writeRegister8(SiC450Reg::WRITE_PROTECT, K_WRITE_PROTECT_UNLOCK);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to clear WRITE_PROTECT: %s", esp_err_to_name(err));
        status_ = VRStatus::ERROR;
        return err;
    }
    ESP_LOGI(TAG, "WRITE_PROTECT cleared");

    // Logged once for bring-up: the NVM value the part powers up with, before
    // programVolatileConfig() overwrites it.
    uint16_t vout_scale_loop = 0U;
    err = readRegister16(SiC450Reg::VOUT_SCALE_LOOP, &vout_scale_loop);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to read VOUT_SCALE_LOOP: %s", esp_err_to_name(err));
        status_ = VRStatus::ERROR;
        return err;
    }
    ESP_LOGI(TAG, "VOUT_SCALE_LOOP NVM default=0x%04X",
             static_cast<unsigned int>(vout_scale_loop));

    err = programVolatileConfig();
    if (err != ESP_OK)
    {
        status_ = VRStatus::ERROR;
        return err;
    }
    // The output is off from here (it may have stayed on through an ESP reset until now).
    rail_off_since_us_ = esp_timer_get_time();

    // VOUT_TRIM powers up holding a per-device factory calibration value, and
    // the datasheet requires a user trim to be added to it rather than written
    // absolutely. Cache it once so every later trim is baseline + steps.
    uint16_t trim_baseline = 0U;
    err = readRegister16(SiC450Reg::VOUT_TRIM, &trim_baseline);
    if (err != ESP_OK)
    {
        // Not fatal - the rail still regulates on its factory trim. Trim writes
        // are refused instead, because writing without the baseline would
        // discard that calibration.
        trim_baseline_valid_ = false;
        ESP_LOGW(TAG, "Failed to read VOUT_TRIM baseline: %s; trim unavailable",
                 esp_err_to_name(err));
    }
    else
    {
        trim_baseline_ = trim_baseline;
        trim_baseline_valid_ = true;
        ESP_LOGI(TAG, "VOUT_TRIM factory baseline=0x%04X",
                 static_cast<unsigned int>(trim_baseline_));
    }

    err = sendCommand(SiC450Reg::CLEAR_FAULTS);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to send CLEAR_FAULTS: %s", esp_err_to_name(err));
        status_ = VRStatus::ERROR;
        return err;
    }
    ESP_LOGI(TAG, "CLEAR_FAULTS sent");

    status_ = VRStatus::READY;
    return ESP_OK;
}

esp_err_t SiC450Driver::start()
{
    if (status_ != VRStatus::READY && status_ != VRStatus::ENABLED)
    {
        return ESP_ERR_INVALID_STATE;
    }

    // Bench only: fail as a power-good timeout would, without turning the rail on.
    if (PMCore::faultInjected(PMCore::InjectedFault::VR_ENABLE_FAIL))
    {
        ESP_LOGW(TAG, "%s: start() failing on purpose (injected vr_enable_fail)", getName());
        status_ = VRStatus::FAULTED;
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = setVoltage(config_.default_voltage);
    if (err != ESP_OK)
    {
        return err;
    }

    // Always assert the trim, including zero: VOUT_TRIM only reloads its NVM
    // default on a rail power cycle, so an ESP reboot alone would otherwise
    // leave the previous session offset in place.
    esp_err_t trim_err = setVoltageTrimSteps(config_.default_trim_steps);
    if (trim_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Board default trim of %ld steps rejected: %s; running untrimmed",
                 static_cast<long>(config_.default_trim_steps), esp_err_to_name(trim_err));
    }

    if (config_.current_limit > 0U)
    {
        err = setCurrentLimit(config_.current_limit);
        if (err != ESP_OK)
        {
            return err;
        }
    }

    if (switching_frequency_khz_ > 0U)
    {
        err = setSwitchingFrequencyKHz(switching_frequency_khz_);
        if (err != ESP_OK)
        {
            return err;
        }
    }

    err = enable();
    if (err != ESP_OK)
    {
        return err;
    }

    // Root cause: immediate STATUS_WORD reads after OPERATION=ON can fail while
    // the regulator is transitioning into regulation. Give PMBus a brief settle
    // window before polling power-good/status.
    vTaskDelay(pdMS_TO_TICKS(K_POST_ENABLE_SETTLE_MS));

    err = waitForPowerGood(5000U);
    if (err != ESP_OK)
    {
        status_ = VRStatus::FAULTED;
        return err;
    }
    logPowerGoodPinLevel("on");

    running_ = true;
    const esp_err_t monitor_err = startPowerGoodMonitor();
    if (monitor_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Power-good monitor not started: %s; STATUS_WORD only",
                 esp_err_to_name(monitor_err));
    }
    return ESP_OK;
}

void SiC450Driver::configurePowerGoodPin()
{
    if ((config_.power_good_pin == GPIO_NUM_NC) || power_good_pin_ready_)
    {
        return;
    }

    gpio_config_t pg_cfg = {};
    pg_cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(config_.power_good_pin));
    pg_cfg.mode = GPIO_MODE_INPUT;
    pg_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    pg_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    // The edge on which "good" ends; the interrupt stays off until the monitor starts.
    pg_cfg.intr_type = config_.power_good_active_high ? GPIO_INTR_NEGEDGE : GPIO_INTR_POSEDGE;
    esp_err_t err = gpio_config(&pg_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Power-good pin GPIO%d not configured: %s; using STATUS_WORD only",
                 static_cast<int>(config_.power_good_pin), esp_err_to_name(err));
        return;
    }
    power_good_pin_ready_ = true;

    // Flag mask 0: no IRAM interrupts on this product (AGENTS.md).
    err = gpio_install_isr_service(0);
    if ((err == ESP_OK) || (err == ESP_ERR_INVALID_STATE))
    {
        err = gpio_isr_handler_add(config_.power_good_pin, powerGoodIsr, this);
    }
    if (err == ESP_OK)
    {
        power_good_isr_added_ = true;
        err = gpio_intr_disable(config_.power_good_pin);
    }
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Power-good pin GPIO%d interrupt not set up: %s; no runtime monitor",
                 static_cast<int>(config_.power_good_pin), esp_err_to_name(err));
    }
}

esp_err_t SiC450Driver::setPowerGoodRecoveryCallback(PowerGoodRecoveryCallback callback,
                                                     void *ctx)
{
    if (config_.power_good_pin == GPIO_NUM_NC)
    {
        return ESP_ERR_NOT_SUPPORTED;
    }
    power_good_recovery_callback_ = callback;
    power_good_recovery_ctx_ = ctx;
    return ESP_OK;
}

esp_err_t SiC450Driver::startPowerGoodMonitor()
{
    if (!power_good_isr_added_ || (power_good_monitor_task_ != nullptr))
    {
        return ESP_OK;
    }

    power_good_monitor_task_slot_ = acquirePowerGoodMonitorSlot();
    if (power_good_monitor_task_slot_ == 0xFFU)
    {
        return ESP_ERR_NO_MEM;
    }
    power_good_monitor_running_ = true;
    power_good_monitor_task_ = xTaskCreateStatic(
        powerGoodMonitorTask, "sic450_pgood", K_PGOOD_MONITOR_TASK_STACK, this,
        K_PGOOD_MONITOR_TASK_PRIORITY, s_pgood_monitor_stack[power_good_monitor_task_slot_],
        &s_pgood_monitor_tcb[power_good_monitor_task_slot_]);
    if (power_good_monitor_task_ == nullptr)
    {
        power_good_monitor_running_ = false;
        releasePowerGoodMonitorSlot(power_good_monitor_task_slot_);
        power_good_monitor_task_slot_ = 0xFFU;
        return ESP_FAIL;
    }

    const esp_err_t err = gpio_intr_enable(config_.power_good_pin);
    if (err != ESP_OK)
    {
        stopPowerGoodMonitor();
        return err;
    }
    // A drop between waitForPowerGood() and the interrupt going live has no edge left.
    if (!isPowerGoodPinAsserted())
    {
        (void)xTaskNotify(power_good_monitor_task_, K_PGOOD_NOTIFY_DROP, eSetBits);
    }
    ESP_LOGI(TAG, "Power-good monitor started on GPIO%d",
             static_cast<int>(config_.power_good_pin));
    return ESP_OK;
}

void SiC450Driver::stopPowerGoodMonitor()
{
    if (!power_good_isr_added_)
    {
        return;
    }
    (void)gpio_intr_disable(config_.power_good_pin);
    power_good_monitor_running_ = false;

    TaskHandle_t task = power_good_monitor_task_;
    if (task != nullptr)
    {
        // The task exits on its own once it sees the flag; delete it if it has not.
        (void)xTaskNotify(task, K_PGOOD_NOTIFY_DROP, eSetBits);
        vTaskDelay(pdMS_TO_TICKS(2U));
        if (power_good_monitor_task_ != nullptr)
        {
            power_good_monitor_task_ = nullptr;
            vTaskDelete(task);
        }
    }
    releasePowerGoodMonitorSlot(power_good_monitor_task_slot_);
    power_good_monitor_task_slot_ = 0xFFU;
}

bool SiC450Driver::isPowerGoodPinAsserted() const
{
    if (!power_good_pin_ready_)
    {
        return true;
    }
    if (PMCore::faultInjected(PMCore::InjectedFault::VR_PG_LOST))
    {
        return false;
    }
    const int level = gpio_get_level(config_.power_good_pin);
    return config_.power_good_active_high ? (level != 0) : (level == 0);
}

void SiC450Driver::handlePowerGoodPinDrop()
{
    ESP_LOGE(TAG, "%s: power-good lost on GPIO%d", getName(),
             static_cast<int>(config_.power_good_pin));
    // Under the driver lock, or a concurrent refresh rewrites fault_flags_ wholesale.
    // The next STATUS_WORD decode is the source of truth; this is the fast path.
    const bool locked = lock();
    fault_flags_ |= static_cast<uint16_t>(VRFault::POWER_GOOD_LOST);
    status_ = VRStatus::FAULTED;
    if (locked)
    {
        invalidateTelemetryLocked();
    }
    logStatusSnapshot("power-good drop");
    if (locked)
    {
        unlock();
    }
}

bool SiC450Driver::waitForPowerGoodPinRecovery()
{
    while (power_good_monitor_running_ && !isPowerGoodPinAsserted())
    {
        if (pgood_expected_low_)
        {
            // A hold or the gate switched the rail off; its re-arm re-inits the chips.
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(K_PGOOD_RECOVERY_POLL_MS));
    }
    return power_good_monitor_running_ && !pgood_expected_low_;
}

void SiC450Driver::notifyPowerGoodRecovered()
{
    ESP_LOGW(TAG, "%s: power-good back on GPIO%d", getName(),
             static_cast<int>(config_.power_good_pin));
    if (power_good_recovery_callback_ != nullptr)
    {
        const esp_err_t err = power_good_recovery_callback_(power_good_recovery_ctx_);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Power-good recovery callback failed: %s", esp_err_to_name(err));
        }
    }
}

void IRAM_ATTR SiC450Driver::powerGoodIsr(void *arg)
{
    auto *self = static_cast<SiC450Driver *>(arg);
    if ((self == nullptr) || (self->power_good_monitor_task_ == nullptr))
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

void SiC450Driver::powerGoodMonitorTask(void *arg)
{
    auto *self = static_cast<SiC450Driver *>(arg);
    if (self == nullptr)
    {
        vTaskDelete(nullptr);
        return;
    }

    while (self->power_good_monitor_running_)
    {
        uint32_t notify_value = 0U;
        const BaseType_t notified =
            xTaskNotifyWait(0U, K_PGOOD_NOTIFY_DROP, &notify_value, portMAX_DELAY);
        if ((notified != pdTRUE) || ((notify_value & K_PGOOD_NOTIFY_DROP) == 0U) ||
            !self->power_good_monitor_running_)
        {
            continue;
        }
        if (self->pgood_expected_low_)
        {
            // disable() dropped the rail on purpose: not a fault.
            continue;
        }
        if (!self->isPowerGoodPinAsserted())
        {
            self->handlePowerGoodPinDrop();
            if (self->waitForPowerGoodPinRecovery())
            {
                self->notifyPowerGoodRecovered();
            }
        }
    }

    self->power_good_monitor_task_ = nullptr;
    vTaskDelete(nullptr);
}

int SiC450Driver::readPowerGoodPinLevel() const
{
    if (!power_good_pin_ready_)
    {
        return -1;
    }
    return gpio_get_level(config_.power_good_pin);
}

void SiC450Driver::logPowerGoodPinLevel(const char *rail_state) const
{
    if (power_good_pin_ready_)
    {
        ESP_LOGI(TAG, "Power-good pin GPIO%d level=%d with the rail %s (active_%s)",
                 static_cast<int>(config_.power_good_pin), readPowerGoodPinLevel(), rail_state,
                 config_.power_good_active_high ? "high" : "low");
    }
}

esp_err_t SiC450Driver::stop()
{
    stopPowerGoodMonitor();
    esp_err_t err = disable();
    running_ = false;
    if (status_ != VRStatus::ERROR)
    {
        status_ = VRStatus::READY;
    }
    return err;
}

esp_err_t SiC450Driver::setVoltage(uint32_t voltage_mv)
{
    if (voltage_mv < config_.min_voltage || voltage_mv > config_.max_voltage)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (voltage_programmed_ && voltage_mv == target_voltage_mv_)
    {
        return ESP_OK;
    }

    const uint16_t raw_value = mvToPmbus(voltage_mv);
    esp_err_t err = writeRegister16(SiC450Reg::VOUT_COMMAND, raw_value);
    if (err != ESP_OK)
    {
        return err;
    }

    err = applyVoutLimits(effectiveVoltageMv(voltage_mv, trim_steps_));
    if (err != ESP_OK)
    {
        return err;
    }

    target_voltage_mv_ = voltage_mv;
    voltage_programmed_ = true;
    return ESP_OK;
}

esp_err_t SiC450Driver::applyVoutLimits(uint32_t effective_mv) const
{
    // Keep VOUT fault/warn thresholds aligned to the voltage the rail actually
    // regulates to, which is the commanded VOUT plus any active trim.
    // Datasheet nominal defaults are OV=115 %, OV_WARN=110 %, UV_WARN=90 %,
    // UV_FAULT=80 % of VOUT.
    const uint32_t ov_fault_mv = (effective_mv * 115U) / 100U;
    const uint32_t ov_warn_mv = (effective_mv * 110U) / 100U;
    const uint32_t uv_warn_mv = (effective_mv * 70U) / 100U;
    const uint32_t uv_fault_mv = (effective_mv * 60U) / 100U;
    uint32_t pg_on_mv = (effective_mv * K_POWER_GOOD_ON_PERCENT) / 100U;
    uint32_t pg_off_mv = (effective_mv * K_POWER_GOOD_OFF_PERCENT) / 100U;
    if (pg_on_mv < K_POWER_GOOD_MIN_MV)
    {
        pg_on_mv = K_POWER_GOOD_MIN_MV;
    }
    if (pg_off_mv < K_POWER_GOOD_MIN_MV)
    {
        pg_off_mv = K_POWER_GOOD_MIN_MV;
    }

    esp_err_t err = writeRegister16(SiC450Reg::VOUT_OV_FAULT_LIMIT, mvToPmbus(ov_fault_mv));
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegister16(SiC450Reg::VOUT_OV_WARN_LIMIT, mvToPmbus(ov_warn_mv));
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegister16(SiC450Reg::VOUT_UV_WARN_LIMIT, mvToPmbus(uv_warn_mv));
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegister16(SiC450Reg::VOUT_UV_FAULT_LIMIT, mvToPmbus(uv_fault_mv));
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegister16(SiC450Reg::POWER_GOOD_ON, mvToPmbus(pg_on_mv));
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegister16(SiC450Reg::POWER_GOOD_OFF, mvToPmbus(pg_off_mv));
    if (err != ESP_OK)
    {
        return err;
    }

    ESP_LOGI(TAG,
             "VOUT effective=%lumV limits: OV_FAULT=%lumV OV_WARN=%lumV UV_WARN=%lumV "
             "UV_FAULT=%lumV PG_ON=%lumV PG_OFF=%lumV",
             static_cast<unsigned long>(effective_mv), static_cast<unsigned long>(ov_fault_mv),
             static_cast<unsigned long>(ov_warn_mv), static_cast<unsigned long>(uv_warn_mv),
             static_cast<unsigned long>(uv_fault_mv), static_cast<unsigned long>(pg_on_mv),
             static_cast<unsigned long>(pg_off_mv));

    return ESP_OK;
}

esp_err_t SiC450Driver::setVoltageTrimSteps(int32_t trim_steps)
{
    if (trim_steps < K_TRIM_STEPS_MIN || trim_steps > K_TRIM_STEPS_MAX)
    {
        ESP_LOGW(TAG, "Trim %ld steps out of range [%ld, %ld]", static_cast<long>(trim_steps),
                 static_cast<long>(K_TRIM_STEPS_MIN), static_cast<long>(K_TRIM_STEPS_MAX));
        return ESP_ERR_INVALID_ARG;
    }

    if (!trim_baseline_valid_)
    {
        ESP_LOGW(TAG, "VOUT_TRIM baseline unavailable; refusing to trim");
        return ESP_ERR_INVALID_STATE;
    }

    // One trim count is ~1.953 mV, so the full range spans about +/-123 mV.
    // That is a large fraction of a sub-400 mV core rail, so reject any trim
    // that would push VOUT outside the configured window rather than silently
    // clamping it.
    const uint32_t effective_mv = effectiveVoltageMv(target_voltage_mv_, trim_steps);
    if (effective_mv < config_.min_voltage || effective_mv > config_.max_voltage)
    {
        ESP_LOGW(TAG, "Trim %ld steps puts VOUT at %lumV, outside [%lumV, %lumV]",
                 static_cast<long>(trim_steps), static_cast<unsigned long>(effective_mv),
                 static_cast<unsigned long>(config_.min_voltage),
                 static_cast<unsigned long>(config_.max_voltage));
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = writeTrimStepsToDevice(trim_steps);
    if (err != ESP_OK)
    {
        return err;
    }
    trim_steps_ = trim_steps;

    err = applyVoutLimits(effective_mv);
    if (err != ESP_OK)
    {
        return err;
    }

    ESP_LOGI(TAG, "VOUT trim set to %ld steps (%ldmV offset), effective VOUT=%lumV",
             static_cast<long>(trim_steps_), static_cast<long>(trimStepsToMv(trim_steps_)),
             static_cast<unsigned long>(effective_mv));
    return ESP_OK;
}

int32_t SiC450Driver::getVoltageTrimSteps() const
{
    return trim_steps_;
}

esp_err_t SiC450Driver::getVoltageTrimStepsRange(int32_t *out_min_steps,
                                                 int32_t *out_max_steps) const
{
    if (out_min_steps == nullptr || out_max_steps == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    // Report what can actually be applied at the current target rather than the
    // raw protocol range, so callers do not offer a trim that
    // setVoltageTrimSteps would reject.
    const int64_t step_uv = static_cast<int64_t>(trimStepMicrovolts());
    const int64_t headroom_uv =
        (static_cast<int64_t>(config_.max_voltage) - static_cast<int64_t>(target_voltage_mv_)) *
        1000;
    const int64_t footroom_uv =
        (static_cast<int64_t>(target_voltage_mv_) - static_cast<int64_t>(config_.min_voltage)) *
        1000;

    int64_t max_steps = (headroom_uv > 0) ? (headroom_uv / step_uv) : 0;
    int64_t min_steps = (footroom_uv > 0) ? -(footroom_uv / step_uv) : 0;

    if (max_steps > K_TRIM_STEPS_MAX)
    {
        max_steps = K_TRIM_STEPS_MAX;
    }
    if (min_steps < K_TRIM_STEPS_MIN)
    {
        min_steps = K_TRIM_STEPS_MIN;
    }

    *out_min_steps = static_cast<int32_t>(min_steps);
    *out_max_steps = static_cast<int32_t>(max_steps);
    return ESP_OK;
}

esp_err_t SiC450Driver::setSwitchingFrequencyKHz(uint32_t frequency_khz)
{
    const uint32_t snapped_khz = snapFrequencyKHz(frequency_khz);
    if (dev_handle_ == nullptr)
    {
        switching_frequency_khz_ = snapped_khz;
        return ESP_OK;
    }

    const uint16_t raw_value = static_cast<uint16_t>(snapped_khz & 0xFFFFU);
    esp_err_t err = writeRegister16(SiC450Reg::FREQUENCY_SWITCH, raw_value);
    if (err != ESP_OK)
    {
        return err;
    }

    switching_frequency_khz_ = snapped_khz;
    return ESP_OK;
}

uint32_t SiC450Driver::getSwitchingFrequencyKHz() const
{
    return switching_frequency_khz_;
}

esp_err_t SiC450Driver::getSwitchingFrequencyRangeKHz(uint32_t *out_min_khz,
                                                      uint32_t *out_max_khz) const
{
    if (out_min_khz == nullptr || out_max_khz == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out_min_khz = K_MIN_FREQUENCY_KHZ;
    *out_max_khz = K_MAX_FREQUENCY_KHZ;
    return ESP_OK;
}

esp_err_t SiC450Driver::setCurrentLimit(uint32_t current_ma)
{
    if (current_ma == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t allowed_max_ma = K_MAX_CURRENT_LIMIT_MA;
    if (config_.max_current > 0U && config_.max_current < allowed_max_ma)
    {
        allowed_max_ma = config_.max_current;
    }

    if (current_ma > allowed_max_ma)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const uint32_t snapped_ma = snapCurrentLimitMa(current_ma);
    const float current_a = static_cast<float>(snapped_ma) / 1000.0f;
    const uint16_t raw_value = floatToLinear11(current_a, -1);

    esp_err_t err = writeRegister16(SiC450Reg::IOUT_OC_FAULT_LIMIT, raw_value);
    if (err != ESP_OK)
    {
        return err;
    }

    current_limit_ma_ = snapped_ma;
    writeOcWarnLimit(snapped_ma);
    return ESP_OK;
}

void SiC450Driver::writeOcWarnLimit(uint32_t fault_limit_ma) const
{
    // Best effort: the warning only feeds the governor's back-off. A part that
    // rejects the write keeps its NVM default and the fault limit still protects.
    const uint32_t warn_ma = (fault_limit_ma * K_OC_WARN_PERCENT_OF_FAULT) / 100U;
    const esp_err_t err = writeRegister16(
        SiC450Reg::IOUT_OC_WARN_LIMIT, floatToLinear11(static_cast<float>(warn_ma) / 1000.0F, -1));
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "%s: IOUT_OC_WARN_LIMIT=%lumA not accepted: %s", getName(),
                 static_cast<unsigned long>(warn_ma), esp_err_to_name(err));
    }
}

void SiC450Driver::reportVoutDeviationLocked(uint32_t measured_mv, uint32_t expected_mv) const
{
    uint16_t vout_command = 0U;
    uint16_t vout_trim = 0U;
    uint16_t scale_loop = 0U;
    uint8_t operation = 0U;
    uint8_t status_vout = 0U;
    const bool cmd_ok = readRegister16(SiC450Reg::VOUT_COMMAND, &vout_command) == ESP_OK;
    const bool trim_ok = readRegister16(SiC450Reg::VOUT_TRIM, &vout_trim) == ESP_OK;
    const bool loop_ok = readRegister16(SiC450Reg::VOUT_SCALE_LOOP, &scale_loop) == ESP_OK;
    const bool oper_ok = readRegister8(SiC450Reg::OPERATION, &operation) == ESP_OK;
    const bool sv_ok = readRegister8(SiC450Reg::STATUS_VOUT, &status_vout) == ESP_OK;

    // Expected raw is what the driver believes it wrote. If VOUT_COMMAND still
    // reads that back while VOUT is elsewhere, the part is misregulating rather
    // than losing its configuration.
    ESP_LOGW(TAG,
             "VOUT deviation: measured=%lumV expected=%lumV | VOUT_COMMAND=%s0x%04X "
             "(want 0x%04X) VOUT_TRIM=%s0x%04X (base 0x%04X + %ld) VOUT_SCALE_LOOP=%s0x%04X "
             "OPERATION=%s0x%02X STATUS_VOUT=%s0x%02X STATUS_WORD=0x%04X",
             static_cast<unsigned long>(measured_mv), static_cast<unsigned long>(expected_mv),
             cmd_ok ? "" : "ERR ", static_cast<unsigned int>(vout_command),
             static_cast<unsigned int>(mvToPmbus(target_voltage_mv_)),
             trim_ok ? "" : "ERR ", static_cast<unsigned int>(vout_trim),
             static_cast<unsigned int>(trim_baseline_), static_cast<long>(trim_steps_),
             loop_ok ? "" : "ERR ", static_cast<unsigned int>(scale_loop),
             oper_ok ? "" : "ERR ", static_cast<unsigned int>(operation),
             sv_ok ? "" : "ERR ", static_cast<unsigned int>(status_vout),
             static_cast<unsigned int>(telemetry_.status_word));
}

// Unlock writes, hold the output off and pick who may turn it on.
esp_err_t SiC450Driver::programControlRegisters()
{
    // WRITE_PROTECT reverts with everything else, so unlock first or the
    // writes below are silently discarded.
    esp_err_t err = writeRegister8(SiC450Reg::WRITE_PROTECT, K_WRITE_PROTECT_UNLOCK);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to clear WRITE_PROTECT: %s", esp_err_to_name(err));
        return err;
    }

    err = writeRegister8(SiC450Reg::OPERATION, K_OPERATION_DISABLE);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to write OPERATION=0x%02X: %s", K_OPERATION_DISABLE,
                 esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "OPERATION set to OFF");

    const bool has_enable_pin = (config_.enable_pin != GPIO_NUM_NC);
    const uint8_t on_off_config =
        has_enable_pin ? K_ON_OFF_CONFIG_PIN_AND_PMBUS : K_ON_OFF_CONFIG_PMBUS_ONLY;
    err = writeRegister8(SiC450Reg::ON_OFF_CONFIG, on_off_config);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to write ON_OFF_CONFIG=0x%02X: %s", on_off_config,
                 esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "ON_OFF_CONFIG set to 0x%02X (%s control)", on_off_config,
             has_enable_pin ? "EN+PMBus" : "PMBus-only");
    return ESP_OK;
}

// SiC450 NVM default VIN_ON/OFF is 10 V / 9 V. The SiC450 boards run from a
// 12 V USB-PD contract, but VBUS is the source's 5 V until that contract is
// negotiated (and stays 5 V when it fails), so these thresholds sit below
// 5 V: VIN_ON/OFF never hold the part off on any USB VBUS. Whether the rail
// may run on the supply present is decided by the boot gate and the
// READ_VIN/STATUS_INPUT checks against the contract, not by these limits.
esp_err_t SiC450Driver::programInputLimits()
{
    const uint16_t vin_on_raw = floatToLinear11(K_VIN_ON_V, -1);
    const uint16_t vin_off_raw = floatToLinear11(K_VIN_OFF_V, -1);
    if (config_.vin_ov_fault_limit_voltage == 0U)
    {
        ESP_LOGE(TAG, "VIN_OV_FAULT_LIMIT missing from board configuration");
        return ESP_ERR_INVALID_ARG;
    }
    const uint32_t vin_ov_fault_limit_mv = config_.vin_ov_fault_limit_voltage;
    const uint16_t vin_ov_fault_raw =
        floatToLinear11(static_cast<float>(vin_ov_fault_limit_mv) / 1000.0F, -1);
    const uint16_t vin_uv_warn_raw = floatToLinear11(K_VIN_UV_WARN_LIMIT_V, -1);
    const uint16_t ton_max_fault_raw =
        floatToLinear11(static_cast<float>(K_TON_MAX_FAULT_LIMIT_MS), 0);

    esp_err_t err = writeRegister16(SiC450Reg::VIN_ON, vin_on_raw);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to write VIN_ON=%.1fV: %s", static_cast<double>(K_VIN_ON_V),
                 esp_err_to_name(err));
        return err;
    }

    err = writeRegister16(SiC450Reg::VIN_OFF, vin_off_raw);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to write VIN_OFF=%.1fV: %s", static_cast<double>(K_VIN_OFF_V),
                 esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "VIN_ON/OFF set to %.1fV/%.1fV", static_cast<double>(K_VIN_ON_V),
             static_cast<double>(K_VIN_OFF_V));

    err = writeRegister16(SiC450Reg::VIN_OV_FAULT_LIMIT, vin_ov_fault_raw);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to write VIN_OV_FAULT_LIMIT=%lumV: %s",
                 static_cast<unsigned long>(vin_ov_fault_limit_mv), esp_err_to_name(err));
        return err;
    }

    err = writeRegister16(SiC450Reg::VIN_UV_WARN_LIMIT, vin_uv_warn_raw);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to write VIN_UV_WARN_LIMIT=%.1fV: %s",
                 static_cast<double>(K_VIN_UV_WARN_LIMIT_V), esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "VIN fault/warn limits set: OV_FAULT=%lumV UV_WARN=%.1fV",
             static_cast<unsigned long>(vin_ov_fault_limit_mv),
             static_cast<double>(K_VIN_UV_WARN_LIMIT_V));

    err = writeRegister16(SiC450Reg::TON_MAX_FAULT_LIMIT, ton_max_fault_raw);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to write TON_MAX_FAULT_LIMIT=%lums: %s",
                 static_cast<unsigned long>(K_TON_MAX_FAULT_LIMIT_MS), esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "TON_MAX_FAULT_LIMIT set to %lums",
             static_cast<unsigned long>(K_TON_MAX_FAULT_LIMIT_MS));
    return ESP_OK;
}

// Feedback scaling, setpoint, trim and the VOUT window, in that order.
esp_err_t SiC450Driver::programOutputSetpoint()
{
    // Feedback scaling decides what VOUT_COMMAND means, so it goes in before the
    // setpoint. Written unconditionally: this also runs on the enable path,
    // where reading it back first would only cost a transaction.
    esp_err_t err = writeRegister16(SiC450Reg::VOUT_SCALE_LOOP, K_VOUT_SCALE_LOOP_1P0);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set VOUT_SCALE_LOOP=0x%04X: %s",
                 static_cast<unsigned int>(K_VOUT_SCALE_LOOP_1P0), esp_err_to_name(err));
        return err;
    }

    // Output setpoint. Skipped until start() has chosen one; the rail is held
    // off by OPERATION until then anyway.
    if (voltage_programmed_)
    {
        err = writeRegister16(SiC450Reg::VOUT_COMMAND, mvToPmbus(target_voltage_mv_));
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to write VOUT_COMMAND=%lumV: %s",
                     static_cast<unsigned long>(target_voltage_mv_), esp_err_to_name(err));
            return err;
        }
    }

    if (trim_baseline_valid_)
    {
        err = writeTrimStepsToDevice(trim_steps_);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to write %ld trim steps: %s", static_cast<long>(trim_steps_),
                     esp_err_to_name(err));
            return err;
        }
    }

    if (voltage_programmed_)
    {
        err = applyVoutLimits(effectiveVoltageMv(target_voltage_mv_, trim_steps_));
        if (err != ESP_OK)
        {
            return err;
        }
    }
    return ESP_OK;
}

// Over-current limits, then the switching frequency.
esp_err_t SiC450Driver::programCurrentAndFrequency()
{
    if (current_limit_ma_ > 0U)
    {
        const esp_err_t err =
            writeRegister16(SiC450Reg::IOUT_OC_FAULT_LIMIT,
                            floatToLinear11(static_cast<float>(current_limit_ma_) / 1000.0F, -1));
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to write IOUT_OC_FAULT_LIMIT=%lumA: %s",
                     static_cast<unsigned long>(current_limit_ma_), esp_err_to_name(err));
            return err;
        }
        writeOcWarnLimit(current_limit_ma_);
    }

    // Without this the rail silently reverts to whatever the RT/SYNC resistor
    // straps, which is not necessarily the frequency the board asks for. The
    // right value depends on the board's inductor and load, so it belongs in
    // the board configuration, not here.
    if (switching_frequency_khz_ > 0U)
    {
        const esp_err_t err = writeRegister16(SiC450Reg::FREQUENCY_SWITCH,
                                              static_cast<uint16_t>(switching_frequency_khz_ & 0xFFFFU));
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to write FREQUENCY_SWITCH=%lukHz: %s",
                     static_cast<unsigned long>(switching_frequency_khz_), esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

// Program every register that does not survive an EN power cycle.
//
// Driving EN low reloads the whole volatile register set from NVM, so this has
// to run *after* EN goes high - anything written while EN is low is thrown away.
// initialize() and start() still write (this function, setVoltage(), the trim,
// current-limit and frequency setters all write as well as cache), which is what
// sticks on a board without an EN pin. With an EN pin they run while EN is held
// low, so only the cached values matter: enable() calls this after raising EN to
// put them in the hardware before the output is allowed on.
esp_err_t SiC450Driver::programVolatileConfig()
{
    esp_err_t err = programControlRegisters();
    if (err == ESP_OK)
    {
        err = programInputLimits();
    }
    if (err == ESP_OK)
    {
        err = programOutputSetpoint();
    }
    if (err == ESP_OK)
    {
        err = programCurrentAndFrequency();
    }
    return err;
}

esp_err_t SiC450Driver::enable()
{
    waitForMinimumOffTime();
    // Low until waitForPowerGood() sees the rail up: a pin that bounces on the ramp
    // is not a drop.
    pgood_expected_low_ = true;
    if (config_.enable_pin != GPIO_NUM_NC)
    {
        (void)gpio_set_level(config_.enable_pin, 1U);
        // The controller has just reloaded NVM over everything initialize()
        // and start() wrote. Give that reload time to finish, then put the
        // real configuration back. ON_OFF_CONFIG keeps the output off until
        // the OPERATION write below, so this happens before the rail comes up.
        vTaskDelay(pdMS_TO_TICKS(K_INIT_DELAY_MS));
    }

    esp_err_t err = programVolatileConfig();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to program VR configuration on enable: %s", esp_err_to_name(err));
        return err;
    }

    logPowerGoodPinLevel("off");
    err = writeRegister8(SiC450Reg::OPERATION, K_OPERATION_ENABLE);
    if (err != ESP_OK)
    {
        return err;
    }

    output_enabled_ = true;
    status_ = VRStatus::ENABLED;
    return ESP_OK;
}

esp_err_t SiC450Driver::disable()
{
    // Before OPERATION OFF, so the monitor does not report our own power-down.
    pgood_expected_low_ = true;
    esp_err_t result = writeRegister8(SiC450Reg::OPERATION, K_OPERATION_DISABLE);

    if (config_.enable_pin != GPIO_NUM_NC)
    {
        (void)gpio_set_level(config_.enable_pin, 0U);
    }
    if (output_enabled_)
    {
        rail_off_since_us_ = esp_timer_get_time();
    }

    output_enabled_ = false;
    if (status_ == VRStatus::ENABLED)
    {
        status_ = VRStatus::READY;
    }

    return result;
}

// Reads the shared cached snapshot like the PMBusVRDriver telemetry getters;
// -1.0f when no valid sample exists.
float SiC450Driver::getInputPower() const
{
    const PMBusTelemetry snapshot = sampleTelemetry();
    return snapshot.valid ? snapshot.pin_w : -1.0f;
}

esp_err_t SiC450Driver::clearFaults()
{
    esp_err_t err = sendCommand(SiC450Reg::CLEAR_FAULTS);
    if (err != ESP_OK)
    {
        return err;
    }

    if (!lock())
    {
        return ESP_ERR_TIMEOUT;
    }

    fault_flags_ = 0U;
    status_ = output_enabled_ ? VRStatus::ENABLED : VRStatus::READY;

    // Force the next read to resample rather than replay the pre-clear status.
    invalidateTelemetryLocked();

    unlock();
    return ESP_OK;
}

esp_err_t SiC450Driver::waitForPowerGood(uint32_t timeout_ms)
{
    // Wall-clock deadline. Counting only the poll interval ignored the time
    // spent in the STATUS_WORD read itself, so on a failing bus each iteration
    // could cost far more than K_POLL_INTERVAL_MS and the bound was unbounded
    // in practice.
    const TickType_t start_tick = xTaskGetTickCount();
    const TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    int last_gpio_level = -1;
    uint16_t last_status_word = 0U;
    bool status_word_valid = false;

    while ((xTaskGetTickCount() - start_tick) < timeout_ticks)
    {
        bool power_good = false;
        uint16_t status_word = 0U;

        // The pin is only logged: a floating input reading "good" would skip the STATUS_WORD check.
        last_gpio_level = readPowerGoodPinLevel();

        if (readRegister16(SiC450Reg::STATUS_WORD, &status_word) == ESP_OK)
        {
            status_word_valid = true;
            last_status_word = status_word;
            power_good = ((status_word & (K_STATUS_WORD_PG_NEGATED | K_STATUS_BYTE_OFF)) == 0U);
        }

        if (power_good)
        {
            if (config_.stabilization_delay_ms > 0U)
            {
                vTaskDelay(pdMS_TO_TICKS(config_.stabilization_delay_ms));
            }
            pgood_expected_low_ = false;
            return ESP_OK;
        }

        vTaskDelay(pdMS_TO_TICKS(K_POLL_INTERVAL_MS));
    }

    fault_flags_ |= static_cast<uint16_t>(VRFault::POWER_GOOD_LOST);
    status_ = VRStatus::FAULTED;
    if (config_.power_good_pin != GPIO_NUM_NC)
    {
        ESP_LOGW(TAG,
                 "Power-good timeout: pg_pin=%d pg_level=%d active_high=%d status_valid=%d "
                 "status_word=0x%04X",
                 static_cast<int>(config_.power_good_pin), last_gpio_level,
                 config_.power_good_active_high ? 1 : 0, status_word_valid ? 1 : 0,
                 static_cast<unsigned int>(last_status_word));
    }
    else
    {
        ESP_LOGW(TAG, "Power-good timeout: status_valid=%d status_word=0x%04X",
                 status_word_valid ? 1 : 0, static_cast<unsigned int>(last_status_word));
    }

    logStatusSnapshot("timeout");
    return ESP_ERR_TIMEOUT;
}

void SiC450Driver::logStatusSnapshot(const char *reason) const
{
    uint8_t status_vout = 0U;
    uint8_t status_iout = 0U;
    uint8_t status_input = 0U;
    uint8_t status_temp = 0U;
    uint8_t status_cml = 0U;
    uint16_t read_vout_raw = 0U;
    uint16_t read_vin_raw = 0U;
    (void)readRegister8(SiC450Reg::STATUS_VOUT, &status_vout);
    (void)readRegister8(SiC450Reg::STATUS_IOUT, &status_iout);
    (void)readRegister8(SiC450Reg::STATUS_INPUT, &status_input);
    (void)readRegister8(SiC450Reg::STATUS_TEMPERATURE, &status_temp);
    (void)readRegister8(SiC450Reg::STATUS_CML, &status_cml);
    (void)readRegister16(SiC450Reg::READ_VOUT, &read_vout_raw);
    (void)readRegister16(SiC450Reg::READ_VIN, &read_vin_raw);
    ESP_LOGW(TAG, "Fault detail at %s: STATUS_VOUT=0x%02X STATUS_IOUT=0x%02X "
                  "STATUS_INPUT=0x%02X STATUS_TEMP=0x%02X STATUS_CML=0x%02X",
             reason, status_vout, status_iout, status_input, status_temp, status_cml);
    ESP_LOGW(TAG, "Telemetry at %s: READ_VOUT=%.4fV READ_VIN=%.3fV", reason,
             static_cast<double>(static_cast<float>(pmbusToMv(read_vout_raw)) / 1000.0F),
             static_cast<double>(linear11ToFloat(read_vin_raw)));
}

float SiC450Driver::getInputOverVoltageLimitV() const
{
    // The limit this driver programs into VIN_OV_FAULT_LIMIT (55h) from board
    // config; programVolatileConfig() refuses to run without it.
    if (config_.vin_ov_fault_limit_voltage == 0U)
    {
        return -1.0f;
    }
    return static_cast<float>(config_.vin_ov_fault_limit_voltage) / 1000.0f;
}

uint32_t SiC450Driver::getSupplyStepBusGraceMs() const
{
    // The part drops off PMBus for several seconds when VBUS jumps (a USB-PD renegotiation); 30 s
    // covers the slowest recovery.
    return 30000U;
}

esp_err_t SiC450Driver::validateDevice()
{
    // A single NACK during boot must not fail initialization outright: the regulator may still be
    // settling, so give it a few chances before declaring the part absent.
    uint8_t revision = 0U;
    esp_err_t err = ESP_FAIL;
    for (uint32_t attempt = 0U; attempt < K_VALIDATE_ATTEMPTS; attempt++)
    {
        err = readRegister8(SiC450Reg::PMBUS_REVISION, &revision);
        if (err == ESP_OK)
        {
            break;
        }
        ESP_LOGW(TAG, "PMBUS_REVISION read failed (attempt %lu/%lu): %s",
                 static_cast<unsigned long>(attempt + 1U),
                 static_cast<unsigned long>(K_VALIDATE_ATTEMPTS), esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(K_VALIDATE_RETRY_DELAY_MS));
    }
    if (err != ESP_OK)
    {
        return err;
    }
    if (revision != K_EXPECTED_PMBUS_REVISION)
    {
        ESP_LOGE(TAG, "Unexpected PMBus revision 0x%02X", revision);
        return ESP_FAIL;
    }

    uint8_t capability = 0U;
    err = readRegister8(SiC450Reg::CAPABILITY, &capability);
    if (err != ESP_OK)
    {
        return err;
    }
    if ((capability & K_CAPABILITY_MASK) != K_EXPECTED_CAPABILITY)
    {
        ESP_LOGE(TAG, "Unexpected CAPABILITY 0x%02X", capability);
        return ESP_FAIL;
    }

    // Datasheet default is 0xD0: PEC supported, 1 MHz max bus speed, SMBALERT#
    // present. Logged for bring-up; nothing reads it yet.
    ESP_LOGI(TAG, "CAPABILITY 0x%02X: pec=%d smbalert=%d max_speed_code=%u", capability,
             ((capability & K_CAPABILITY_PEC) != 0U) ? 1 : 0,
             ((capability & K_CAPABILITY_SMBALERT) != 0U) ? 1 : 0,
             static_cast<unsigned>((capability & K_CAPABILITY_SPEED_MASK) >>
                                   K_CAPABILITY_SPEED_SHIFT));

    uint8_t vout_mode = 0U;
    err = readRegister8(SiC450Reg::VOUT_MODE, &vout_mode);
    if (err != ESP_OK)
    {
        return err;
    }

    const uint8_t mode = static_cast<uint8_t>((vout_mode >> 5) & 0x07U);
    if (mode != 0U)
    {
        ESP_LOGE(TAG, "Unsupported VOUT_MODE 0x%02X", vout_mode);
        return ESP_FAIL;
    }

    vout_exponent_ = static_cast<int8_t>(vout_mode & 0x1FU);
    if ((vout_exponent_ & 0x10) != 0)
    {
        vout_exponent_ |= static_cast<int8_t>(0xE0);
    }

    // IC_DEVICE_ID (0xAD) is deliberately not read here. Its datasheet default
    // is 0x0000 (typically unprogrammed), and reading it costs two transactions
    // on readBlock's non-atomic two-phase path. Identity is established by
    // PMBUS_REVISION and CAPABILITY above.

    return ESP_OK;
}

esp_err_t SiC450Driver::updateFaultStatusLocked() const
{
    // STATUS_WORD comes from the shared refresh pass, so repeated getStatus()
    // calls from the gateway, thermal loop and UI cost nothing extra.
    if (!telemetry_.status_word_valid)
    {
        fault_flags_ |= static_cast<uint16_t>(VRFault::COMMUNICATION);
        status_ = VRStatus::FAULTED;
        return ESP_ERR_INVALID_STATE;
    }

    const uint16_t status_word = telemetry_.status_word;

    fault_flags_ = 0U;

    if (output_enabled_ && ((status_word & (K_STATUS_WORD_PG_NEGATED | K_STATUS_BYTE_OFF)) != 0U))
    {
        fault_flags_ |= static_cast<uint16_t>(VRFault::POWER_GOOD_LOST);
        // An injected vr_pg_lost has no pin edge; hand it to the monitor so the injection runs the
        // drop -> recovery -> chip reset path a real loss would.
        TaskHandle_t monitor = power_good_monitor_task_;
        if ((monitor != nullptr) && !pgood_expected_low_ &&
            PMCore::faultInjected(PMCore::InjectedFault::VR_PG_LOST))
        {
            (void)xTaskNotify(monitor, K_PGOOD_NOTIFY_DROP, eSetBits);
        }
    }

    if ((status_word & (K_STATUS_WORD_VOUT | K_STATUS_BYTE_VOUT_OV)) != 0U)
    {
        uint8_t status_vout = 0U;
        if (readRegister8(SiC450Reg::STATUS_VOUT, &status_vout) == ESP_OK)
        {
            // Fault bit only (0x80). The OV *warning* (0x40) latches on a voltage
            // raise and stays until CLEAR_FAULTS; counted, a later power-good loss
            // was reported as an over-voltage that shut the rail off.
            if ((status_vout & 0x80U) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_VOLTAGE);
            }
            // A rail we switched off sits at 0 V: under-voltage is its normal state,
            // not a fault. Counting it left the driver FAULTED while the hash-power
            // gate held the rail off, and start() then refused to re-arm it.
            // Fault bit only (0x10). The UV *warning* (0x20) can latch when a
            // mode change lowers VOUT_COMMAND before the limits follow, the same
            // way the OV warning does on a raise, and under-voltage now holds.
            if (output_enabled_ && ((status_vout & 0x10U) != 0U))
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::UNDER_VOLTAGE);
            }
        }
    }

    if ((status_word & (K_STATUS_WORD_IOUT | K_STATUS_BYTE_IOUT_OC)) != 0U)
    {
        uint8_t status_iout = 0U;
        if (readRegister8(SiC450Reg::STATUS_IOUT, &status_iout) == ESP_OK)
        {
            // Bit 7 is the fault (the rail shut off), bit 5 only the warning
            // limit. Folding the warning into OVER_CURRENT made a rail that was
            // merely near its limit look tripped.
            if ((status_iout & K_STATUS_IOUT_OC_FAULT) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_CURRENT);
            }
            if ((status_iout & K_STATUS_IOUT_OC_WARN) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_CURRENT_WARN);
            }
        }
    }

    // Supply side. Latched like the rest; updatePowerHold() clears them once
    // seen and judges the input on the next sample.
    if ((status_word & (K_STATUS_WORD_INPUT | K_STATUS_BYTE_VIN_UV)) != 0U)
    {
        uint8_t status_input = 0U;
        if (readRegister8(SiC450Reg::STATUS_INPUT, &status_input) == ESP_OK)
        {
            if ((status_input & K_STATUS_INPUT_VIN_OV_FAULT) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::INPUT_OV);
            }
            if ((status_input & K_STATUS_INPUT_VIN_UV_WARN) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::INPUT_UV_WARN);
            }
            if ((status_input & (K_STATUS_INPUT_VIN_UV_FAULT | K_STATUS_INPUT_LOW_VIN_OFF)) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::INPUT_UV_FAULT);
            }
        }
    }

    if ((status_word & K_STATUS_BYTE_TEMPERATURE) != 0U)
    {
        uint8_t status_temperature = 0U;
        if (readRegister8(SiC450Reg::STATUS_TEMPERATURE, &status_temperature) == ESP_OK)
        {
            if ((status_temperature & 0xC0U) != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::OVER_TEMP);
            }
        }
    }

    // The CML bit latches until CLEAR_FAULTS, so on its own it would report a
    // communication fault forever after one historical glitch. Gate it on the
    // transport actually failing right now; nothing auto-clears it on the device.
    if (((status_word & K_STATUS_BYTE_CML) != 0U) && recentCommunicationFailure())
    {
        uint8_t status_cml = 0U;
        if (readRegister8(SiC450Reg::STATUS_CML, &status_cml) == ESP_OK)
        {
            if (status_cml != 0U)
            {
                fault_flags_ |= static_cast<uint16_t>(VRFault::COMMUNICATION);
            }
        }
    }

    if (vrFlagsHaveFault(fault_flags_))
    {
        status_ = VRStatus::FAULTED;
    }
    else if (status_ != VRStatus::ERROR)
    {
        status_ = output_enabled_ ? VRStatus::ENABLED : VRStatus::READY;
    }

    return ESP_OK;
}

uint32_t SiC450Driver::trimStepMicrovolts() const
{
    // offset_V = counts * 2^N / VOUT_SCALE_LOOP. VOUT_SCALE_LOOP is forced to
    // 1.0 V/V at init, so one VOUT_TRIM count is 2^N volts, where N is the
    // signed exponent in VOUT_MODE[4:0]. N is -9 on this part, giving 1953 uV.
    int8_t exponent = vout_exponent_;
    if (exponent >= 0 || exponent < -20)
    {
        exponent = -9;
    }
    return 1000000U >> static_cast<uint32_t>(-exponent);
}

int32_t SiC450Driver::trimStepsToMv(int32_t trim_steps) const
{
    const int64_t offset_uv =
        static_cast<int64_t>(trim_steps) * static_cast<int64_t>(trimStepMicrovolts());
    // Round to nearest millivolt, away from zero.
    const int64_t offset_mv = (offset_uv >= 0) ? ((offset_uv + 500) / 1000)
                                               : ((offset_uv - 500) / 1000);
    return static_cast<int32_t>(offset_mv);
}

uint32_t SiC450Driver::effectiveVoltageMv(uint32_t target_mv, int32_t trim_steps) const
{
    const int64_t effective_mv =
        static_cast<int64_t>(target_mv) + static_cast<int64_t>(trimStepsToMv(trim_steps));
    if (effective_mv < 0)
    {
        return 0U;
    }
    return static_cast<uint32_t>(effective_mv);
}

esp_err_t SiC450Driver::writeTrimStepsToDevice(int32_t trim_steps) const
{
    if (!trim_baseline_valid_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    // A trim step is one VOUT_TRIM count, so the step count adds straight onto
    // the cached factory baseline. Unsigned arithmetic then truncation to 16
    // bits yields the correct two-complement value for a negative trim.
    const uint16_t raw_value = static_cast<uint16_t>(static_cast<uint32_t>(trim_baseline_) +
                                                     static_cast<uint32_t>(trim_steps));
    return writeRegister16(SiC450Reg::VOUT_TRIM, raw_value);
}

uint16_t SiC450Driver::mvToPmbus(uint32_t voltage_mv) const
{
    const double scale = std::pow(2.0, static_cast<double>(-vout_exponent_));
    const double voltage_v = static_cast<double>(voltage_mv) / 1000.0;
    return static_cast<uint16_t>((voltage_v * scale) + 0.5);
}

uint32_t SiC450Driver::pmbusToMv(uint16_t raw_value) const
{
    const double scale = std::pow(2.0, static_cast<double>(vout_exponent_));
    const double voltage_v = static_cast<double>(raw_value) * scale;
    return static_cast<uint32_t>((voltage_v * 1000.0) + 0.5);
}

float SiC450Driver::ulinear11ToFloat(uint16_t raw_value)
{
    int16_t exponent = static_cast<int16_t>(raw_value >> 11);
    if ((exponent & 0x10) != 0)
    {
        exponent |= static_cast<int16_t>(0xFFE0);
    }

    const uint16_t mantissa = static_cast<uint16_t>(raw_value & 0x07FFU);
    return static_cast<float>(mantissa) * std::pow(2.0f, static_cast<float>(exponent));
}

uint32_t SiC450Driver::snapFrequencyKHz(uint32_t requested_khz)
{
    uint32_t clamped_khz = requested_khz;
    if (clamped_khz < K_MIN_FREQUENCY_KHZ)
    {
        clamped_khz = K_MIN_FREQUENCY_KHZ;
    }
    if (clamped_khz > K_MAX_FREQUENCY_KHZ)
    {
        clamped_khz = K_MAX_FREQUENCY_KHZ;
    }

    const uint32_t snapped_khz =
        ((clamped_khz + (K_FREQUENCY_STEP_KHZ / 2U)) / K_FREQUENCY_STEP_KHZ) *
        K_FREQUENCY_STEP_KHZ;

    return snapped_khz;
}

uint32_t SiC450Driver::snapCurrentLimitMa(uint32_t requested_ma)
{
    return ((requested_ma + K_CURRENT_LIMIT_STEP_MA - 1U) / K_CURRENT_LIMIT_STEP_MA) *
           K_CURRENT_LIMIT_STEP_MA;
}

} // namespace PMVoltageRegulator
