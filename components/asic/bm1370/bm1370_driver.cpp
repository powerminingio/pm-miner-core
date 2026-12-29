// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file bm1370_driver.cpp
 * @brief BM1370 ASIC Driver implementation
 *
 * Implements the BM13xx serial register protocol for the BM1370 ASIC.
 * Protocol reference: ESP-Miner (GPL-3.0) components/asic/bm1370.c, crc.c, serial.c. The code is
 * our own.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "bm1370_driver.h"
#include "bm1370_algorithms.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <algorithm>
#include <cstring>
#include <cmath>

static const char *const TAG = "BM1370";

// Bring protocol constants into scope for readability
using namespace PMAsic::BM1370Proto;
using namespace PMAsic::BM1370Reg;

namespace PMAsic
{

bool BM1370Driver::isKnownCommandRegister(uint8_t reg_addr) const
{
    switch (reg_addr)
    {
    case CHIP_ID:
    case ERROR_COUNT:
    case DOMAIN_0_COUNT:
    case DOMAIN_1_COUNT:
    case DOMAIN_2_COUNT:
    case DOMAIN_3_COUNT:
    case TOTAL_COUNT:
        return true;
    default:
        return false;
    }
}

// ===================================================================
// Construction / Destruction
// ===================================================================

BM1370Driver::BM1370Driver(const BoardConfig::AsicConfig &config)
    : BM13xxDriverBase(config, BM13xxChipIdentity{"BM1370", DRIVER_VERSION, HARDWARE_REV,
                                                  EXPECTED_CHIP_ID, kBaudSettleMs})
{
    BM1370Driver::clearChipCounters();

    ESP_LOGI(TAG, "BM1370Driver created: %s (chips=%u, freq=%lu MHz)",
             config_.name != nullptr ? config_.name : "unknown", config_.chip_count,
             static_cast<unsigned long>(config_.default_frequency));
}

// ===================================================================
// Bring-up Hooks (called by BM13xxDriverBase)
// ===================================================================

esp_err_t BM1370Driver::configureAfterPll()
{
    // Register 0x10 controls hash counting range (S21 Pro default).
    const esp_err_t err = writeRegisterAll(HASH_COUNTING, 0x00001EB5);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "HASH_COUNTING setup failed: %s", esp_err_to_name(err));
    }
    return err;
}

void BM1370Driver::clearChipCounters()
{
    std::memset(last_error_count_, 0, sizeof(last_error_count_));
    std::memset(has_error_baseline_, 0, sizeof(has_error_baseline_));
    std::memset(pending_total_delta_, 0, sizeof(pending_total_delta_));
    std::memset(pending_total_delta_valid_, 0, sizeof(pending_total_delta_valid_));
    std::memset(pending_error_delta_, 0, sizeof(pending_error_delta_));
    std::memset(pending_error_delta_valid_, 0, sizeof(pending_error_delta_valid_));
    for (uint8_t i = 0; i < kMaxChips; i++)
    {
        chip_quality_[i] = -1.0f;
    }
}

// ===================================================================
// Register Responses (pollResults() hands them over)
// ===================================================================

void BM1370Driver::handleRegisterResponse(uint8_t asic_nr, uint8_t reg, uint32_t value,
                                          uint64_t now_ms)
{
    if (reg == TOTAL_COUNT)
    {
        sampleTotalCounter(asic_nr, value, now_ms);
    }
    else if (reg == ERROR_COUNT)
    {
        if (has_error_baseline_[asic_nr])
        {
            uint32_t delta_errors = value - last_error_count_[asic_nr];
            hardware_errors_ += delta_errors;
            pending_error_delta_[asic_nr] = delta_errors;
            pending_error_delta_valid_[asic_nr] = true;
            updateChipQualityFromPendingDeltas(asic_nr);
        }
        last_error_count_[asic_nr] = value;
        has_error_baseline_[asic_nr] = true;
    }
}

void BM1370Driver::onCounterSampleAccepted(uint8_t asic_nr, uint32_t delta_counter)
{
    pending_total_delta_[asic_nr] = delta_counter;
    pending_total_delta_valid_[asic_nr] = true;
    updateChipQualityFromPendingDeltas(asic_nr);
}

void BM1370Driver::logImplausibleCounterSample(uint8_t asic_nr, uint32_t value, uint32_t prev_val,
                                               uint32_t delta_counter, uint64_t elapsed_ms,
                                               uint64_t chip_hps) const
{
    (void)value;
    (void)prev_val;
    ESP_LOGW(TAG,
             "Implausible counter sample discarded: asic=%u "
             "delta=%lu elapsed=%llu implied=%llu H/s ceiling=%llu H/s",
             asic_nr, static_cast<unsigned long>(delta_counter),
             static_cast<unsigned long long>(elapsed_ms),
             static_cast<unsigned long long>(chip_hps),
             static_cast<unsigned long long>(maxPlausibleChipHps()));
}

// ===================================================================
// Difficulty & Version Rolling
// ===================================================================

esp_err_t BM1370Driver::setDifficultyMask(uint32_t difficulty)
{
    // Reference: ESP-Miner common.c get_difficulty_mask()
    //
    // Algorithm:
    //   1. Find largest power of 2 <= difficulty (floor)
    //   2. Subtract 1 to get the mask value
    //   3. Bit-reverse each byte individually
    //   4. Write to TICKET_MASK register (0x14)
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

    return writeRegisterAll(TICKET_MASK, reg_val);
}

// ===================================================================
// Status & Monitoring
// ===================================================================

float BM1370Driver::getChipQuality(uint8_t chip_index) const
{
    if (chip_index >= detected_chip_count_ || chip_index >= kMaxChips ||
        status_ == AsicStatus::UNINITIALIZED)
    {
        return -1.0f;
    }

    float quality = chip_quality_[chip_index];
    if (std::isnan(quality) || quality < 0.0f || quality > 1.0f)
    {
        return -1.0f;
    }
    return quality;
}

// ===================================================================
// Diagnostics
// ===================================================================

void BM1370Driver::logDiagnostics()
{
    if (status_ == AsicStatus::UNINITIALIZED || detected_chip_count_ == 0U)
    {
        return;
    }

    // Queue monitor-register reads. Responses are processed in pollResults() so command traffic
    // never steals nonce responses from normal RX flow. NOTE: on the BM1373, TOTAL_COUNT (0x8C) is
    // the SUM of the four DOMAIN_n_COUNT registers, not a nonce counter, and 0x90 is the real one.
    // All three reference firmwares poll 0x90 for BM1366/1368/1370 too, so this is very likely
    // wrong here as well, but the BM1370 is different silicon and must be checked on bitaxe_gamma
    // hardware before the switch. Until then the guards above keep a bad reading from being
    // reported silently.
    static constexpr uint8_t K_REGS[] = {ERROR_COUNT,    DOMAIN_0_COUNT, DOMAIN_1_COUNT,
                                         DOMAIN_2_COUNT, DOMAIN_3_COUNT, TOTAL_COUNT};

    for (uint8_t reg : K_REGS)
    {
        uint8_t payload[2] = {0x00U, reg};
        esp_err_t err = sendFrame(TYPE_CMD | GROUP_ALL | CMD_READ, payload, sizeof(payload));
        if (err != ESP_OK)
        {
            // Continue rather than return, as BM1373 does: one failed request
            // must not drop every later register in the set.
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

esp_err_t BM1370Driver::sendInitSequence()
{
    ESP_LOGI(TAG, "Sending BM1370 initialization sequence");

    // Prime version mask as done by ESP-Miner BM13xx init sequence.
    for (uint8_t i = 0; i < 3U; i++)
    {
        esp_err_t err = setVersionMask(kDefaultVersionMask);
        if (err != ESP_OK)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    // Broadcast pre-address configuration.
    esp_err_t err = writeRegisterAll(REG_A8, 0x00070000);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    err = writeRegisterAll(MISC_CONTROL, 0xF000C100);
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

    ESP_LOGI(TAG, "BM1370 pre-address init complete");
    return ESP_OK;
}

esp_err_t BM1370Driver::enumerateChips()
{
    ESP_LOGI(TAG, "Enumerating chips on chain");

    // Auto-detect chip count via broadcast chip ID read
    uint8_t detected = 0U;
    const uint8_t addressed_chip_count = detectChipsToAddress(&detected);
    if (addressed_chip_count == 0U)
    {
        return ESP_ERR_NOT_FOUND;
    }

    detected_chip_count_ = addressed_chip_count;
    address_interval_ = static_cast<uint8_t>(256U / addressed_chip_count);

    // Reassert default version mask once after chip detection.
    esp_err_t err = setVersionMask(kDefaultVersionMask);
    if (err != ESP_OK)
    {
        return err;
    }

    // Assign addresses sequentially
    err = assignChipAddresses(addressed_chip_count);
    if (err != ESP_OK)
    {
        return err;
    }

    // Global core setup and ticket mask before per-chip writes.
    err = writeRegisterAll(CORE_REGISTER, 0x80008B00);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));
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

    // Board-proven BM1370 chain tuning write used on NerdQAxe++ variants.
    err = writeRegisterAll(REG_68, 0x5AA55AA5);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    // Per-chip configuration (ESP-Miner sequence).
    for (uint8_t i = 0; i < addressed_chip_count; i++)
    {
        uint8_t chip_addr = i * address_interval_;

        err = writeRegister(chip_addr, REG_A8, 0x000701F0);
        if (err != ESP_OK)
        {
            return err;
        }
        err = writeRegister(chip_addr, MISC_CONTROL, 0xF000C100);
        if (err != ESP_OK)
        {
            return err;
        }
        err = writeRegister(chip_addr, CORE_REGISTER, 0x80008B00);
        if (err != ESP_OK)
        {
            return err;
        }
        err = writeRegister(chip_addr, CORE_REGISTER, 0x8000800C);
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

    // Global post-address tuning writes.
    err = writeRegisterAll(REG_B9, 0x00004480);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    err = writeRegisterAll(ANALOG_MUX, 0x00000002);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    // Duplicate B9 write is intentional (matches reference sequence).
    err = writeRegisterAll(REG_B9, 0x00004480);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    err = writeRegisterAll(CORE_REGISTER, 0x80008DEE);
    if (err != ESP_OK)
    {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    verifyChipIds(addressed_chip_count, detected);
    return ESP_OK;
}

// ===================================================================
// Chip Quality
// ===================================================================

void BM1370Driver::updateChipQualityFromPendingDeltas(uint8_t asic_nr)
{
    if (asic_nr >= kMaxChips)
    {
        return;
    }
    if (!pending_total_delta_valid_[asic_nr] || !pending_error_delta_valid_[asic_nr])
    {
        return;
    }

    const uint32_t total_delta = pending_total_delta_[asic_nr];
    uint32_t error_delta = pending_error_delta_[asic_nr];
    pending_total_delta_valid_[asic_nr] = false;
    pending_error_delta_valid_[asic_nr] = false;

    if (total_delta == 0U)
    {
        return;
    }
    if (error_delta > total_delta)
    {
        error_delta = total_delta;
    }

    float quality = 1.0f - (static_cast<float>(error_delta) / static_cast<float>(total_delta));
    if (quality < 0.0f)
    {
        quality = 0.0f;
    }
    else if (quality > 1.0f)
    {
        quality = 1.0f;
    }
    chip_quality_[asic_nr] = quality;
}

} // namespace PMAsic

// ===================================================================
// Auto-registration with AsicRegistry
// ===================================================================

#include "asic/asic_registry.h"
#include <array>
#include <optional>

static struct BM1370Registrar
{
    BM1370Registrar()
    {
        PMAsic::AsicRegistry::instance().registerDriver(
            "bm1370", [](const BoardConfig::AsicConfig &cfg) -> PMAsic::IAsicDriver *
            {
                EXT_RAM_BSS_ATTR static std::array<std::optional<PMAsic::BM1370Driver>, 4U> s_pool;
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
} bm1370_registrar;
