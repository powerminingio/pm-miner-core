// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file bm1373_driver.cpp
 * @brief BM1373 ASIC Driver implementation
 *
 * Implements the BM13xx serial register protocol for the BM1373 ASIC.
 *
 * Protocol reference: ESP-Miner-NerdQAxePlus components/bm1397/bm1373.cpp and
 * ESP-Miner-NMAxe src/drivers/asic/bm1373/bm1373.cpp (both GPL-3.0). The code is
 * our own. The fast reset and the stronger drive on the last chip have the same
 * values as in ESP-Miner's components/asic/bm1373.c.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "bm1373_driver.h"
// Path is relative to the asic component's INCLUDE_DIRS ("..", i.e. components/),
// so it must carry the asic/ prefix to resolve in the firmware build.
#include "asic/bm1370/bm1370_algorithms.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <algorithm>
#include <cstring>

static const char *const TAG = "BM1373";

// Bring protocol constants into scope for readability
using namespace PMAsic::BM1373Proto;
using namespace PMAsic::BM1373Reg;

namespace PMAsic
{

bool BM1373Driver::isKnownCommandRegister(uint8_t reg_addr) const
{
    switch (reg_addr)
    {
    case CHIP_ID:
    // Read back to verify what was programmed: the PLL ramp is otherwise
    // completely unverified, and CORE_REGISTER is the documented "core enable".
    case PLL_PARAM:
    case CORE_REGISTER:
    case EXTERNAL_TEMP_SENSOR_READ:
    case ERROR_FLAG:
    case ERROR_COUNT:
    case NONCE_OVERFLOW_COUNT:
    case DOMAIN_0_COUNT:
    case DOMAIN_1_COUNT:
    case DOMAIN_2_COUNT:
    case DOMAIN_3_COUNT:
    case TOTAL_COUNT:
    case NONCE_TOTAL_COUNT:
        return true;
    default:
        return false;
    }
}

namespace
{
/// Encode the VERSION_MASK register with the version-rolling enable bit clear.
///
/// BM1373 primes the mask with 0x80 before and during enumeration and only
/// enables rolling (0x90) as the final step of init. BM1370 uses 0x90
/// throughout, which is what BM1370Algo::encodeVersionMaskRegister() emits.
constexpr uint32_t encodeVersionMaskPrime(uint32_t mask)
{
    return 0x80000000U | ((mask >> 13) & 0xFFFFU);
}
} // namespace

// ===================================================================
// Construction / Destruction
// ===================================================================

BM1373Driver::BM1373Driver(const BoardConfig::AsicConfig &config)
    : BM13xxDriverBase(config, BM13xxChipIdentity{"BM1373", DRIVER_VERSION, HARDWARE_REV,
                                                  EXPECTED_CHIP_ID, BAUD_SETTLE_MS}),
      ticket_filter_difficulty_(1)
{
    BM1373Driver::clearChipCounters();

    ESP_LOGI(TAG, "BM1373Driver created: %s (chips=%u, freq=%lu MHz)",
             config_.name != nullptr ? config_.name : "unknown", config_.chip_count,
             static_cast<unsigned long>(config_.default_frequency));
}

// ===================================================================
// Bring-up Hooks (called by BM13xxDriverBase)
// ===================================================================

esp_err_t BM1373Driver::configureAfterPll()
{
    // Version-rolling frequency register. BM1373 uses 0x15A4 (BM1370: 0x1EB5).
    const uint32_t version_roll_freq = ((init_mask_ & kInitVersionRoll1EB5) != 0U)
                                           ? 0x00001EB5U
                                           : kVersionRollFreqValue;
    // Both candidates must clear the duty knee, or the chip idles a proportional fraction of the
    // time (see kVersionRollDutyKnee).
    static_assert(kVersionRollFreqValue > kVersionRollDutyKnee,
                  "register 0x10 default is below the duty knee: the chip would run "
                  "at reg/2672 of nominal");
    static_assert(0x00001EB5U > kVersionRollDutyKnee,
                  "the kInitVersionRoll1EB5 variant is below the duty knee");
    esp_err_t err = writeRegisterAll(VERSION_ROLL_FREQ, version_roll_freq);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "VERSION_ROLL_FREQ setup failed: %s", esp_err_to_name(err));
        return err;
    }

    // Enable version rolling last (0x90 sets the enable bit). Every earlier
    // VERSION_MASK write in the BM1373 sequence primes with 0x80.
    err = setVersionMask(kDefaultVersionMask);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Version rolling enable failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

void BM1373Driver::recordBootDiagnostics()
{
    // Boot diagnostics: record what the chip actually reports for the core
    // enable register. Done last so a failure here cannot affect bring-up.
    readCoreRegisters();
}

void BM1373Driver::onPllConfigured(float target_freq_mhz)
{
    pll_expected_value_ = BM1370Algo::computePllConfig(target_freq_mhz).register_value;
    verifyPllProgramming();
}

void BM1373Driver::clearChipCounters()
{
    std::memset(chip_pass_count_, 0, sizeof(chip_pass_count_));
    std::memset(chip_fail_count_, 0, sizeof(chip_fail_count_));
}

void BM1373Driver::clearChipResetState()
{
    ticket_filter_difficulty_ = 1;
}

// ===================================================================
// Power Sequencing
// ===================================================================

bool BM1373Driver::softResetRecoversDegradedState() const
{
    // The 350 MHz low-rate state needs a rail cycle; a soft re-init keeps it.
    return false;
}

uint32_t BM1373Driver::getWorkRotationIntervalMs() const
{
    return config_.work_rotation_interval_ms;
}

// ===================================================================
// Register Responses (pollResults() hands them over)
// ===================================================================

void BM1373Driver::handleRegisterResponse(uint8_t asic_nr, uint8_t reg, uint32_t value,
                                          uint64_t now_ms)
{
    if (reg >= DOMAIN_0_COUNT && reg <= DOMAIN_3_COUNT)
    {
        // Same baseline/window discipline as the nonce counter, but no
        // plausibility ceiling: these are not hashrates. A domain
        // counter legitimately advances at ~23 k/s where 0x90 runs at
        // ~250/s, so maxPlausibleChipHps() would reject every sample.
        const uint8_t domain = static_cast<uint8_t>(reg - DOMAIN_0_COUNT);
        uint64_t prev_ms = last_domain_time_ms_[asic_nr][domain];
        uint32_t prev_val = last_domain_count_[asic_nr][domain];
        if (prev_ms > 0U && now_ms > prev_ms &&
            (now_ms - prev_ms) >= kMinCounterWindowMs)
        {
            domain_delta_[asic_nr][domain] = value - prev_val;
            domain_window_ms_[asic_nr][domain] =
                static_cast<uint32_t>(now_ms - prev_ms);
            domain_valid_[asic_nr] = true;
            last_domain_count_[asic_nr][domain] = value;
            last_domain_time_ms_[asic_nr][domain] = now_ms;
        }
        else if (prev_ms == 0U)
        {
            last_domain_count_[asic_nr][domain] = value;
            last_domain_time_ms_[asic_nr][domain] = now_ms;
        }
    }
    else if (reg == NONCE_TOTAL_COUNT)
    {
        sampleTotalCounter(asic_nr, value, now_ms);
    }
}

void BM1373Driver::logImplausibleCounterSample(uint8_t asic_nr, uint32_t value, uint32_t prev_val,
                                               uint32_t delta_counter, uint64_t elapsed_ms,
                                               uint64_t chip_hps) const
{
    ESP_LOGW(TAG,
             "Implausible counter sample discarded: asic=%u "
             "val=%lu prev=%lu delta=%lu elapsed=%llu "
             "implied=%llu H/s ceiling=%llu H/s",
             asic_nr, static_cast<unsigned long>(value),
             static_cast<unsigned long>(prev_val),
             static_cast<unsigned long>(delta_counter),
             static_cast<unsigned long long>(elapsed_ms),
             static_cast<unsigned long long>(chip_hps),
             static_cast<unsigned long long>(maxPlausibleChipHps()));
}

// ===================================================================
// Difficulty & Version Rolling
// ===================================================================

esp_err_t BM1373Driver::setDifficultyMask(uint32_t difficulty)
{
    // Identical encoding to BM1370: floor difficulty to a power of two, minus
    // one, then bit-reverse each byte individually before writing TICKET_MASK.
    //
    // Examples (mask_val -> reversed register value):
    //   diff 1    → mask_val=0x00000000 → reg=0x00000000 (accept all)
    //   diff 256  → mask_val=0x000000FF → reg=0x000000FF
    //   diff 512  → mask_val=0x000001FF → reg=0x000080FF
    //   diff 1024 → mask_val=0x000003FF → reg=0x0000C0FF

    const uint32_t mask_val = BM1370Algo::computeTicketMaskValue(difficulty);
    const uint32_t reg_val = BM1370Algo::encodeTicketMaskRegister(difficulty);

    ESP_LOGI(TAG, "Setting ticket mask: difficulty=%lu -> mask_val=0x%08lx, reg=0x%08lx",
             static_cast<unsigned long>(difficulty), static_cast<unsigned long>(mask_val),
             static_cast<unsigned long>(reg_val));

    ticket_difficulty_ = (difficulty >= 1) ? difficulty : 1;
    ticket_filter_difficulty_ =
        (mask_val == UINT32_MAX) ? UINT32_MAX : (mask_val + 1U); // power-of-two floor

    return writeRegisterAll(TICKET_MASK, reg_val);
}

esp_err_t BM1373Driver::primeVersionMask()
{
    // Same payload as setVersionMask() but with the enable bit clear (0x80).
    // BM1373 keeps version rolling disabled until the final step of init.
    const uint32_t reg_val = encodeVersionMaskPrime(kDefaultVersionMask);
    return writeRegisterAll(VERSION_MASK, reg_val);
}

// ===================================================================
// Status & Monitoring
// ===================================================================

float BM1373Driver::getChipQuality(uint8_t chip_index) const
{
    if (chip_index >= detected_chip_count_ || chip_index >= kMaxChips ||
        status_ == AsicStatus::UNINITIALIZED)
    {
        return -1.0f;
    }

    const uint32_t pass = chip_pass_count_[chip_index];
    const uint32_t fail = chip_fail_count_[chip_index];
    const uint32_t total = pass + fail;
    if (total < QUALITY_MIN_SAMPLES)
    {
        // Too few nonces to divide by. "Unavailable" is the honest answer:
        // reporting 0.000 off one bad sample is what made this metric useless.
        return -1.0f;
    }

    return static_cast<float>(pass) / static_cast<float>(total);
}

void BM1373Driver::recordNonceOutcome(uint8_t chip_index, uint32_t achieved_difficulty)
{
    if ((chip_index >= kMaxChips) || (status_ == AsicStatus::UNINITIALIZED))
    {
        return;
    }

    // The chip reports a nonce only once it believes the hash cleared the ticket mask, so a host
    // re-hash below that threshold is the chip mis-reporting: a hardware error. Register-free by
    // design, so it does not depend on what ERROR_COUNT (0x4C) counts.
    const uint32_t ticket = (ticket_filter_difficulty_ >= 1U) ? ticket_filter_difficulty_ : 1U;
    if (achieved_difficulty >= ticket)
    {
        chip_pass_count_[chip_index]++;
    }
    else
    {
        chip_fail_count_[chip_index]++;
        hardware_errors_++;
        ESP_LOGW(TAG, "Chip %u nonce below ticket mask: achieved=%lu ticket=%lu", chip_index,
                 static_cast<unsigned long>(achieved_difficulty),
                 static_cast<unsigned long>(ticket));
    }

    if ((chip_pass_count_[chip_index] + chip_fail_count_[chip_index]) >= QUALITY_DECAY_SAMPLES)
    {
        chip_pass_count_[chip_index] /= 2U;
        chip_fail_count_[chip_index] /= 2U;
    }
}

// ===================================================================
// Diagnostics
// ===================================================================

void BM1373Driver::logDiagnostics()
{
    if (status_ == AsicStatus::UNINITIALIZED || detected_chip_count_ == 0U)
    {
        return;
    }

    // Queue monitor-register reads. Responses are processed in pollResults() so command traffic
    // never steals nonce responses from normal RX flow. NONCE_TOTAL_COUNT (0x90) is the hashrate
    // counter: nonces at a 2^32 LSB. TOTAL_COUNT (0x8C) is NOT a hash counter: it is a fixed ~93.6
    // k/s time base that ignores core frequency, and equals the sum of the four DOMAIN_n_COUNT
    // registers. ERROR_COUNT (0x4C) is exactly 0x8C - 0x90 and so carries nothing the other two do
    // not. Neither is polled; quality comes from recordNonceOutcome(). The DOMAIN_n registers
    // partition the fixed TOTAL_COUNT budget rather than counting work, so they are not a second
    // hashrate source, but the split between them moves a lot with the chip's operating state,
    // which makes them a far sharper discriminator than the nonce counter alone.
    static constexpr uint8_t K_REGS[] = {NONCE_TOTAL_COUNT, DOMAIN_0_COUNT, DOMAIN_1_COUNT,
                                         DOMAIN_2_COUNT, DOMAIN_3_COUNT};

    for (uint8_t reg : K_REGS)
    {
        uint8_t payload[2] = {0x00U, reg};
        esp_err_t err = sendFrame(TYPE_CMD | GROUP_ALL | CMD_READ, payload, sizeof(payload));
        if (err != ESP_OK)
        {
            // Continue rather than return: bailing here would silently drop
            // every later register in the set, leaving the domain data
            // intermittently incomplete and impossible to interpret.
            ESP_LOGW(TAG, "Diagnostics read request failed for reg 0x%02x: %s", reg,
                     esp_err_to_name(err));
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// ===================================================================
// Init Sequence
// ===================================================================

esp_err_t BM1373Driver::sendInitSequence()
{
    ESP_LOGI(TAG, "Sending BM1373 initialization sequence");

    // Prime the version-rolling mask four times with the enable bit CLEAR.
    // BM1373 must be enumerated with rolling disabled; BM1370 primes with the
    // enable bit already set.
    for (uint8_t i = 0; i < 4U; i++)
    {
        esp_err_t err = primeVersionMask();
        if (err != ESP_OK)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    ESP_LOGI(TAG, "BM1373 version-mask priming complete");
    return ESP_OK;
}

esp_err_t BM1373Driver::enumerateChips()
{
    ESP_LOGI(TAG, "Enumerating chips on chain");

    if (init_mask_ != 0U)
    {
        ESP_LOGW(TAG, "Init-sequence variant active: mask=0x%02lx",
                 static_cast<unsigned long>(init_mask_));
    }

    // BM1373 counts chips BEFORE the REG_A8/MISC_CONTROL/chain-inactive writes.
    // (BM1370 sends those first.) Both reference drivers enumerate here.
    uint8_t detected = 0U;
    const uint8_t addressed_chip_count = detectChipsToAddress(&detected);
    if (addressed_chip_count == 0U)
    {
        return ESP_ERR_NOT_FOUND;
    }

    detected_chip_count_ = addressed_chip_count;
    // BM1373 uses a fixed address interval of 16 regardless of chip count.
    address_interval_ = kAddressInterval;

    // One more primed version-mask write after detection.
    esp_err_t err = primeVersionMask();
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegisterAll(REG_A8, 0x00070000);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    // BM1373 uses 0xFF in the high byte; BM1370 uses 0xF0.
    err = writeRegisterAll(MISC_CONTROL, 0xFF00C100);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    // Chain inactive (deactivate all chips for addressing)
    uint8_t inactive_data[] = {0x00, 0x00};
    err = sendFrame(TYPE_CMD | GROUP_ALL | CMD_INACTIVE, inactive_data, sizeof(inactive_data));
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    // Assign addresses sequentially at the fixed interval
    err = assignChipAddresses(addressed_chip_count);
    if (err != ESP_OK)
    {
        return err;
    }

    // Global core setup. BM1370 also writes 0x80008B00 here; BM1373 does not.
    err = writeRegisterAll(CORE_REGISTER, 0x8000800C);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    err = setDifficultyMask(ticket_difficulty_);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    err = writeRegisterAll(IO_DRIVER_STRENGTH, 0x00011111);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    // Stronger drive on the last chip of each voltage domain . Without this write and
    // the fast-reset value below the chip sometimes boots into a stable state at a fraction of its
    // throughput.
    if (addressed_chip_count > 0U)
    {
        const uint8_t last_addr =
            static_cast<uint8_t>((addressed_chip_count - 1U) * address_interval_);
        err = writeRegister(last_addr, IO_DRIVER_STRENGTH, 0x0001F111);
        if (err != ESP_OK)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    // PLL3 parameter
    err = writeRegisterAll(REG_68, 0x5AA55AA5);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    // Auto-work configuration.
    if ((init_mask_ & kInitAutoWorkConfig) != 0U)
    {
        err = writeRegisterAll(AUTO_WORK_CONFIG, 0x00000000);
        if (err != ESP_OK)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    // Per-chip configuration. BM1370 writes CORE_REGISTER three times per chip
    // (0x80008B00, 0x8000800C, 0x800082AA); BM1373 drops the first.
    for (uint8_t i = 0; i < addressed_chip_count; i++)
    {
        uint8_t chip_addr = static_cast<uint8_t>(i * address_interval_);

        // Fast soft reset. The top byte matters: with 0x000701F0 the chip sometimes boots into the
        // degraded state described above.
        err = writeRegister(chip_addr, REG_A8, 0xF00701F0U);
        if (err != ESP_OK)
        {
            return err;
        }
        err = writeRegister(chip_addr, MISC_CONTROL, 0xFF00C100);
        if (err != ESP_OK)
        {
            return err;
        }

        // Disable CRR.
        if ((init_mask_ & kInitCrrDisable) != 0U)
        {
            err = writeRegister(chip_addr, MISC_CONTROL_ADD, 0x00000000);
            if (err != ESP_OK)
            {
                return err;
            }
        }

        // Three core commands in order: clock select (left out by default), clock delay, core
        // enable.
        if ((init_mask_ & kInitClockSelect) != 0U)
        {
            err = writeRegister(chip_addr, CORE_REGISTER, 0x80008B00);
            if (err != ESP_OK)
            {
                return err;
            }
        }

        const uint32_t clock_delay_value =
            ((init_mask_ & kInitClockDelay5A) != 0U) ? 0x8000805AU : 0x8000800CU;
        err = writeRegister(chip_addr, CORE_REGISTER, clock_delay_value);
        if (err != ESP_OK)
        {
            return err;
        }
        err = writeRegister(chip_addr, CORE_REGISTER, 0x800082AA);
        if (err != ESP_OK)
        {
            return err;
        }

        vTaskDelay(pdMS_TO_TICKS(5));
    }

    // Analog mux control. BM1370 brackets this with two REG_B9 writes and a
    // trailing CORE_REGISTER 0x80008DEE; BM1373 drops all three.
    err = writeRegisterAll(ANALOG_MUX, 0x00000002);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    verifyChipIds(addressed_chip_count, detected);
    return ESP_OK;
}

// ===================================================================
// Boot Diagnostics
// ===================================================================

void BM1373Driver::verifyPllProgramming()
{
    // Diagnostic only: this does not correct a mismatch, it records one. The
    // ramp writes PLL_PARAM up to 40 times with no lock check and no readback,
    // so a chip left on an intermediate step is otherwise invisible.
    const uint8_t chip_limit = static_cast<uint8_t>(std::min<uint8_t>(
        detected_chip_count_ > 0U ? detected_chip_count_ : 1U, kMaxChips));

    for (uint8_t i = 0U; i < chip_limit; i++)
    {
        uint32_t value = 0U;
        const uint8_t chip_addr = static_cast<uint8_t>(i * address_interval_);
        const esp_err_t err = readRegister(chip_addr, PLL_PARAM, &value);
        if (err != ESP_OK)
        {
            pll_readback_valid_[i] = false;
            ESP_LOGW(TAG, "PLL readback failed on chip %u: %s", i, esp_err_to_name(err));
            continue;
        }

        pll_readback_[i] = value;
        pll_readback_valid_[i] = true;
        const bool config_matches =
            (value & kPllConfigMask) == (pll_expected_value_ & kPllConfigMask);
        const bool status_bit = (value & kPllStatusBitMask) != 0U;
        if (!config_matches)
        {
            ESP_LOGE(TAG,
                     "PLL MISMATCH chip %u: programmed 0x%08lx, chip reports 0x%08lx "
                     "(status bit %u)",
                     i, static_cast<unsigned long>(pll_expected_value_),
                     static_cast<unsigned long>(value), static_cast<unsigned>(status_bit));
        }
        else
        {
            ESP_LOGI(TAG, "PLL verified chip %u: 0x%08lx (status bit %u)", i,
                     static_cast<unsigned long>(value), static_cast<unsigned>(status_bit));
        }
    }
}

void BM1373Driver::readCoreRegisters()
{
    // CORE_REGISTER is documented as "core enable" and the driver writes
    // 0x800082AA to it at init, but nothing has ever read it back, so whether
    // it is even readable is unknown. Record whatever comes out.
    const uint8_t chip_limit = static_cast<uint8_t>(std::min<uint8_t>(
        detected_chip_count_ > 0U ? detected_chip_count_ : 1U, kMaxChips));

    for (uint8_t i = 0U; i < chip_limit; i++)
    {
        uint32_t value = 0U;
        const uint8_t chip_addr = static_cast<uint8_t>(i * address_interval_);
        const esp_err_t err = readRegister(chip_addr, CORE_REGISTER, &value);
        if (err != ESP_OK)
        {
            core_register_valid_[i] = false;
            ESP_LOGW(TAG, "CORE_REGISTER readback failed on chip %u: %s", i,
                     esp_err_to_name(err));
            continue;
        }
        core_register_readback_[i] = value;
        core_register_valid_[i] = true;
        ESP_LOGI(TAG, "CORE_REGISTER chip %u: 0x%08lx", i,
                 static_cast<unsigned long>(value));
    }
}

esp_err_t BM1373Driver::setInitVariant(uint32_t mask)
{
    // Applied on the next initialize(); the sequence has already run by the
    // time anything could call this on a live chain.
    init_mask_ = mask & kInitMaskAll;
    return ESP_OK;
}

bool BM1373Driver::getBootDiagnostics(uint8_t chip_index, BootDiagnostics *out) const
{
    if (out == nullptr || chip_index >= kMaxChips)
    {
        return false;
    }

    out->init_mask = init_mask_;
    out->pll_expected = pll_expected_value_;
    out->pll_readback = pll_readback_[chip_index];
    out->pll_valid = pll_readback_valid_[chip_index];
    out->core_register = core_register_readback_[chip_index];
    out->core_valid = core_register_valid_[chip_index];
    out->domain_valid = domain_valid_[chip_index];
    uint32_t window = 0U;
    for (uint8_t d = 0U; d < kDomainCount; d++)
    {
        out->domain_delta[d] = domain_delta_[chip_index][d];
        if (domain_window_ms_[chip_index][d] > window)
        {
            window = domain_window_ms_[chip_index][d];
        }
    }
    out->domain_window_ms = window;
    return true;
}

} // namespace PMAsic

// ===================================================================
// Auto-registration with AsicRegistry
// ===================================================================

#include "asic/asic_registry.h"
#include <array>
#include <optional>

static struct BM1373Registrar
{
    BM1373Registrar()
    {
        PMAsic::AsicRegistry::instance().registerDriver(
            "bm1373", [](const BoardConfig::AsicConfig &cfg) -> PMAsic::IAsicDriver *
            {
                EXT_RAM_BSS_ATTR static std::array<std::optional<PMAsic::BM1373Driver>, 4U> s_pool;
                for (auto &slot : s_pool)
                {
                    if (!slot.has_value())
                    {
                        slot.emplace(cfg);
                        return &slot.value();
                    }
                }
                return nullptr;
            });
    }
} bm1373_registrar;
