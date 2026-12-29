// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file bm13xx_driver_base.cpp
 * @brief Shared BM13xx serial protocol and state (BM1370, BM1373)
 *
 * Protocol reference: ESP-Miner (GPL-3.0) components/asic/bm1370.c, crc.c, serial.c. The code is
 * our own.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "bm13xx_driver_base.h"
#include "asic/bm1370/bm1370_algorithms.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <algorithm>
#include <cmath>
#include <cstring>

// Bring protocol constants into scope for readability
using namespace PMAsic::BM13xxProto;
using namespace PMAsic::BM13xxReg;

namespace PMAsic
{

// ===================================================================
// Construction
// ===================================================================

BM13xxDriverBase::BM13xxDriverBase(const BoardConfig::AsicConfig &config,
                                   const BM13xxChipIdentity &chip)
    : chip_(chip), config_(config), status_(AsicStatus::UNINITIALIZED), running_(false),
      current_frequency_mhz_(config.default_frequency), detected_chip_count_(0),
      address_interval_(0), next_job_id_(0), start_time_ms_(0), ticket_difficulty_(1),
      pll_current_frequency_mhz_(50.0f), job_context_mutex_(nullptr), total_hashes_(0),
      valid_nonces_(0), hardware_errors_(0), estimated_hashrate_hps_(0), last_counter_sample_ms_(0),
      last_hashrate_band_warn_ms_(0U), has_counter_baseline_(false)
{
    std::memset(job_contexts_, 0, sizeof(job_contexts_));
    std::memset(last_total_count_, 0, sizeof(last_total_count_));
    std::memset(last_total_count_time_ms_, 0, sizeof(last_total_count_time_ms_));
    std::memset(chip_hashrate_hps_, 0, sizeof(chip_hashrate_hps_));
    job_context_mutex_ = xSemaphoreCreateMutexStatic(&job_context_mutex_storage_);
    if (job_context_mutex_ == nullptr)
    {
        ESP_LOGE(chip_.model, "Failed to create %s job-context mutex", chip_.model);
    }
}

BM13xxDriverBase::~BM13xxDriverBase()
{
    if (running_)
    {
        stop();
    }

    if (job_context_mutex_ != nullptr)
    {
        job_context_mutex_ = nullptr;
    }

    // uart_bus_ is owned by the UartBus registry, not this driver
    ESP_LOGI(chip_.model, "%sDriver destroyed", chip_.model);
}

// ===================================================================
// IComponent
// ===================================================================

const char *BM13xxDriverBase::getName() const
{
    return config_.name != nullptr ? config_.name : chip_.model;
}

esp_err_t BM13xxDriverBase::initialize()
{
    ESP_LOGI(chip_.model, "Initializing %s driver", chip_.model);

    if (status_ == AsicStatus::INITIALIZING)
    {
        ESP_LOGW(chip_.model, "Initialize already in progress");
        return ESP_ERR_INVALID_STATE;
    }

    if (status_ == AsicStatus::MINING || running_)
    {
        esp_err_t stop_err = stop();
        if (stop_err != ESP_OK)
        {
            ESP_LOGE(chip_.model, "Failed to stop before reinitialize: %s",
                     esp_err_to_name(stop_err));
            return stop_err;
        }
    }

    if (status_ != AsicStatus::UNINITIALIZED)
    {
        ESP_LOGW(chip_.model, "Reinitializing from status=%d", static_cast<int>(status_));
    }

    status_ = AsicStatus::INITIALIZING;

    uart_bus_ = PMHAL::UartBus::get(config_.uart_bus);
    if (uart_bus_ == nullptr)
    {
        ESP_LOGE(chip_.model, "UART bus '%s' not found", config_.uart_bus);
        status_ = AsicStatus::ERROR;
        return ESP_ERR_NOT_FOUND;
    }

    // Reinitialize at startup baud. After runtime mining sessions the UART
    // may still be at work baud while ASIC reset returns protocol comms to
    // startup baud.
    esp_err_t err = uart_bus_->setBaudRate(config_.startup_baud);
    if (err != ESP_OK)
    {
        ESP_LOGE(chip_.model, "Failed to set startup baud %lu: %s",
                 static_cast<unsigned long>(config_.startup_baud), esp_err_to_name(err));
        status_ = AsicStatus::ERROR;
        return err;
    }

    err = initResetPin();
    if (err != ESP_OK)
    {
        ESP_LOGE(chip_.model, "Failed to init reset pin: %s", esp_err_to_name(err));
        status_ = AsicStatus::ERROR;
        return err;
    }

    err = reset();
    if (err != ESP_OK)
    {
        ESP_LOGE(chip_.model, "Hardware reset failed: %s", esp_err_to_name(err));
        status_ = AsicStatus::ERROR;
        return err;
    }

    err = sendInitSequence();
    if (err != ESP_OK)
    {
        ESP_LOGE(chip_.model, "Init sequence failed: %s", esp_err_to_name(err));
        status_ = AsicStatus::ERROR;
        return err;
    }

    err = enumerateChips();
    if (err != ESP_OK)
    {
        ESP_LOGE(chip_.model, "Chip enumeration failed: %s", esp_err_to_name(err));
        status_ = AsicStatus::ERROR;
        return err;
    }

    ESP_LOGI(chip_.model, "Detected %u chip(s) on chain (expected %u)", detected_chip_count_,
             config_.chip_count);

    if (detected_chip_count_ == 0)
    {
        ESP_LOGE(chip_.model, "No chips detected");
        status_ = AsicStatus::ERROR;
        return ESP_ERR_NOT_FOUND;
    }

    err = configurePLL(config_.default_frequency);
    if (err != ESP_OK)
    {
        ESP_LOGE(chip_.model, "PLL configuration failed: %s", esp_err_to_name(err));
        status_ = AsicStatus::ERROR;
        return err;
    }

    err = configureAfterPll();
    if (err != ESP_OK)
    {
        status_ = AsicStatus::ERROR;
        return err;
    }

    // Upgrade UART baud rate for faster work submission/result reading
    err = upgradeBaudRate(config_.work_baud);
    if (err != ESP_OK)
    {
        // Non-fatal: continue at startup baud rate
        ESP_LOGW(chip_.model, "UART baud upgrade failed, continuing at %lu baud",
                 static_cast<unsigned long>(config_.startup_baud));
    }

    recordBootDiagnostics();

    status_ = AsicStatus::IDLE;
    ESP_LOGI(chip_.model, "%s initialized: %u chip(s) at %lu MHz", chip_.model,
             detected_chip_count_, static_cast<unsigned long>(current_frequency_mhz_));

    return ESP_OK;
}

esp_err_t BM13xxDriverBase::start()
{
    if (status_ != AsicStatus::IDLE)
    {
        ESP_LOGW(chip_.model, "Cannot start: not IDLE (status=%d)", static_cast<int>(status_));
        return ESP_ERR_INVALID_STATE;
    }

    running_ = true;
    start_time_ms_ = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    estimated_hashrate_hps_ = 0;
    last_counter_sample_ms_ = 0;
    has_counter_baseline_ = false;
    std::memset(chip_hashrate_hps_, 0, sizeof(chip_hashrate_hps_));
    std::memset(last_total_count_, 0, sizeof(last_total_count_));
    std::memset(last_total_count_time_ms_, 0, sizeof(last_total_count_time_ms_));
    clearChipCounters();
    last_hashrate_band_warn_ms_ = 0U;
    status_ = AsicStatus::MINING;

    ESP_LOGI(chip_.model, "%s driver started", chip_.model);
    return ESP_OK;
}

esp_err_t BM13xxDriverBase::stop()
{
    if (!running_)
    {
        return ESP_OK;
    }

    flushWork();
    running_ = false;
    status_ = AsicStatus::IDLE;

    ESP_LOGI(chip_.model, "%s driver stopped", chip_.model);
    return ESP_OK;
}

bool BM13xxDriverBase::isRunning() const
{
    return running_;
}

// ===================================================================
// Configuration
// ===================================================================

esp_err_t BM13xxDriverBase::setFrequency(uint32_t freq_mhz)
{
    if (freq_mhz < config_.min_frequency || freq_mhz > config_.max_frequency)
    {
        ESP_LOGE(chip_.model, "Frequency %lu MHz out of range [%lu, %lu]",
                 static_cast<unsigned long>(freq_mhz),
                 static_cast<unsigned long>(config_.min_frequency),
                 static_cast<unsigned long>(config_.max_frequency));
        return ESP_ERR_INVALID_ARG;
    }

    if (status_ == AsicStatus::UNINITIALIZED || status_ == AsicStatus::INITIALIZING)
    {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(chip_.model, "Setting frequency: %lu -> %lu MHz",
             static_cast<unsigned long>(current_frequency_mhz_),
             static_cast<unsigned long>(freq_mhz));

    esp_err_t err = configurePLL(freq_mhz);
    if (err != ESP_OK)
    {
        return err;
    }

    current_frequency_mhz_ = freq_mhz;
    return ESP_OK;
}

uint32_t BM13xxDriverBase::getFrequency() const
{
    return current_frequency_mhz_;
}

// ===== Power Sequencing =====

PowerSequence BM13xxDriverBase::getPowerSequence() const
{
    // BM13xx parts require stable core voltage before hardware reset
    return PowerSequence::VR_BEFORE_INIT;
}

bool BM13xxDriverBase::requiresPeriodicMaintenanceReset() const
{
    return config_.periodic_reset_required;
}

uint32_t BM13xxDriverBase::getPeriodicMaintenanceIntervalMs() const
{
    if (!config_.periodic_reset_required)
    {
        return 0U;
    }
    return config_.periodic_reset_interval_ms;
}

bool BM13xxDriverBase::allowsNoWorkHashGate() const
{
    return config_.no_work_hash_gate;
}

uint64_t BM13xxDriverBase::getNominalHashrate() const
{
    return static_cast<uint64_t>(config_.small_core_count) *
           static_cast<uint64_t>(current_frequency_mhz_) * 1000000ULL *
           static_cast<uint64_t>(getChipCount());
}

// ===================================================================
// Hashrate Guards
// ===================================================================

uint64_t BM13xxDriverBase::maxPlausibleChipHps() const
{
    // small_cores x max_frequency is the theoretical per-chip ceiling; the margin keeps this a
    // disaster catch rather than a scale correction. Boards are not required to declare
    // small_core_count. Without it there is nothing to bound against, so disable the ceiling rather
    // than rejecting every sample.
    if (config_.small_core_count == 0U || config_.max_frequency == 0U)
    {
        return UINT64_MAX;
    }
    const uint64_t theoretical = static_cast<uint64_t>(config_.small_core_count) *
                                 static_cast<uint64_t>(config_.max_frequency) * 1000000ULL;
    return theoretical * static_cast<uint64_t>(kPlausibleHashrateMargin);
}

void BM13xxDriverBase::warnIfHashrateOutOfBand(uint8_t chip_index, uint64_t chip_hps,
                                               uint64_t now_ms)
{
    static constexpr uint64_t K_WARN_INTERVAL_MS = 30000U;
    if (current_frequency_mhz_ == 0U || config_.small_core_count == 0U)
    {
        return;
    }
    // Use the live frequency, not the config default, so the band stays correct
    // across mining-mode preset changes.
    const uint64_t theoretical = static_cast<uint64_t>(config_.small_core_count) *
                                 static_cast<uint64_t>(current_frequency_mhz_) * 1000000ULL;
    if (chip_hps >= (theoretical / 2ULL) && chip_hps <= (theoretical * 2ULL))
    {
        return;
    }
    if (last_hashrate_band_warn_ms_ != 0U &&
        (now_ms - last_hashrate_band_warn_ms_) < K_WARN_INTERVAL_MS)
    {
        return;
    }
    last_hashrate_band_warn_ms_ = now_ms;
    ESP_LOGW(chip_.model,
             "Chip %u hashrate %llu H/s is outside 0.5x-2x of theoretical %llu H/s "
             "(%lu small cores at %lu MHz) - check kHashCounterLsb and the counter register",
             chip_index, static_cast<unsigned long long>(chip_hps),
             static_cast<unsigned long long>(theoretical),
             static_cast<unsigned long>(config_.small_core_count),
             static_cast<unsigned long>(current_frequency_mhz_));
}

// ===================================================================
// Work Management
// ===================================================================

/// Reverse the order of 4-byte words in a 32-byte buffer.
/// [W0 W1 W2 W3 W4 W5 W6 W7] → [W7 W6 W5 W4 W3 W2 W1 W0]
/// BM13xx parts expect prevhash and merkle_root with words in reversed order.
static void reverse32BitWords(const uint8_t *src, uint8_t *dst, size_t len)
{
    size_t word_count = len / 4;
    for (size_t i = 0; i < word_count; i++)
    {
        memcpy(dst + i * 4, src + (word_count - 1 - i) * 4, 4);
    }
}

esp_err_t BM13xxDriverBase::submitWork(const MiningWork *work)
{
    if (work == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (status_ != AsicStatus::MINING)
    {
        return ESP_ERR_INVALID_STATE;
    }

    // Build the job packet
    BM13xxJob job = {};
    job.job_id = next_job_id_;
    next_job_id_ = (next_job_id_ + 24) % 128;
    job.num_midstates = 0x01;

    // Starting nonce = 0
    memset(job.starting_nonce, 0, sizeof(job.starting_nonce));

    // nbits — native little-endian memcpy (the chip expects LE)
    memcpy(job.nbits, &work->nbits, 4);

    // ntime — native little-endian memcpy (the chip expects LE)
    memcpy(job.ntime, &work->ntime, 4);

    // Merkle root — the chip expects words in reversed order
    reverse32BitWords(work->merkle_root, job.merkle_root, 32);

    // Previous block hash — the chip expects words in reversed order
    reverse32BitWords(work->prevhash, job.prev_block_hash, 32);

    // Version — native little-endian memcpy
    memcpy(job.version, &work->version, 4);

    // Send as JOB frame — memcpy to byte buffer to avoid reinterpret_cast
    uint8_t job_bytes[sizeof(BM13xxJob)];
    std::memcpy(job_bytes, &job, sizeof(BM13xxJob));
    esp_err_t err = sendFrame(TYPE_JOB | GROUP_SINGLE | CMD_WRITE, job_bytes, sizeof(BM13xxJob));

    if (err != ESP_OK)
    {
        ESP_LOGE(chip_.model, "Failed to send work: %s", esp_err_to_name(err));
        hardware_errors_++;
        return err;
    }

    // Correlate the chip's internal job_id with full Stratum work context.
    if (job_context_mutex_ != nullptr &&
        xSemaphoreTake(job_context_mutex_, pdMS_TO_TICKS(50)) == pdTRUE)
    {
        JobContext &ctx = job_contexts_[job.job_id & 0x7FU];
        ctx.job_id = work->job_id;
        std::strncpy(ctx.job_id_str, work->job_id_str, sizeof(ctx.job_id_str) - 1);
        ctx.job_id_str[sizeof(ctx.job_id_str) - 1] = '\0';
        ctx.ntime = work->ntime;
        uint8_t en2_len = work->extranonce2_len;
        if (en2_len > sizeof(ctx.extranonce2))
        {
            en2_len = sizeof(ctx.extranonce2);
        }
        std::memcpy(ctx.extranonce2, work->extranonce2, en2_len);
        if (en2_len < sizeof(ctx.extranonce2))
        {
            std::memset(ctx.extranonce2 + en2_len, 0, sizeof(ctx.extranonce2) - en2_len);
        }
        ctx.extranonce2_len = en2_len;
        ctx.valid = true;
        xSemaphoreGive(job_context_mutex_);
    }
    else
    {
        ESP_LOGW(chip_.model, "submitWork: failed to lock job-context map");
    }

    ESP_LOGD(chip_.model, "Work submitted (job_id=%u)", job.job_id);
    return ESP_OK;
}

esp_err_t BM13xxDriverBase::pollResults(MiningResult *result, uint32_t timeout_ms)
{
    if (result == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (status_ != AsicStatus::MINING)
    {
        return ESP_ERR_INVALID_STATE;
    }

    BM13xxAsicResult resp = {};
    esp_err_t err = receiveFrame(&resp, timeout_ms);
    if (err != ESP_OK)
    {
        return err; // ESP_ERR_TIMEOUT or other
    }

    bool is_job = ((resp.flags & 0x80U) != 0U);
    if (!is_job)
    {
        return handleRegisterFrame(resp);
    }

    decodeJobResponse(resp, result);
    return ESP_OK;
}

esp_err_t BM13xxDriverBase::handleRegisterFrame(const BM13xxAsicResult &resp)
{
    uint8_t asic_nr = 0U;
    if (address_interval_ > 0U)
    {
        asic_nr = static_cast<uint8_t>(resp.cmd.asic_address / address_interval_);
    }

    uint32_t value = __builtin_bswap32(resp.cmd.value);
    uint8_t reg = resp.cmd.register_address;
    uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);

    if (asic_nr < kMaxChips)
    {
        handleRegisterResponse(asic_nr, reg, value, now_ms);
    }

    ESP_LOGD(chip_.model, "Register response: asic=%u reg=0x%02x value=0x%08lx", asic_nr,
             reg, static_cast<unsigned long>(value));
    return ESP_ERR_TIMEOUT;
}

void BM13xxDriverBase::decodeJobResponse(const BM13xxAsicResult &resp, MiningResult *result)
{
    // Keep nonce in ASIC wire byte order for share submit/build path.
    // Use byte-swapped view only for bitfield extraction.
    uint32_t nonce_wire = resp.job.nonce;
    uint32_t nonce_decoded = __builtin_bswap32(nonce_wire);

    // Extract fields from the response
    // BM13xx response ID layout (BM1370 and BM1373 alike):
    //   upper nibble: job-id bits (encoded by ASIC)
    //   lower nibble: small-core ID [0..15]
    // ESP-Miner decodes job_id as (id & 0xF0) >> 1.
    uint8_t job_id = static_cast<uint8_t>((resp.job.id & 0xF0U) >> 1);
    uint8_t small_core = static_cast<uint8_t>(resp.job.id & 0x0FU);

    // Determine which chip on the chain found this nonce.
    // The chip address is stamped into nonce bits [24:17]; dividing by the
    // address interval recovers the chip index, which is self-consistent with
    // SETADDRESS = i * address_interval_.
    //
    // For BM1373 the two reference drivers disagree here and both flag it as
    // unverified:
    //   - NerdQAxe+ hardcodes ((bswap32(nonce) >> 24) & 0x03) with a TODO
    //   - NMAxe divides by (256 / asic_count), which cannot decode chips 1..3
    //     when addresses are assigned at interval 16
    // This only affects per-chip attribution, never share validity. Verify on
    // real hardware with a multi-chip chain before trusting per-chip stats.
    uint8_t asic_nr = 0;
    if (address_interval_ > 0U)
    {
        asic_nr = static_cast<uint8_t>(((nonce_decoded >> 17) & 0xFFU) / address_interval_);
        if (asic_nr >= detected_chip_count_)
        {
            asic_nr = 0; // Clamp to valid range
        }
    }

    // Version bits (big-endian in response)
    uint16_t version_bits = __builtin_bswap16(resp.job.version);

    // Populate result
    result->nonce = nonce_wire;
    result->chip_id = asic_nr;
    result->version_bits = version_bits;
    // The response frame does not carry per-nonce achieved difficulty.
    // Use the active ASIC ticket filter as conservative lower bound.
    result->difficulty = (ticket_difficulty_ >= 1U) ? ticket_difficulty_ : 1U;
    result->timestamp_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);

    bool has_context = false;
    if (job_context_mutex_ != nullptr &&
        xSemaphoreTake(job_context_mutex_, pdMS_TO_TICKS(50)) == pdTRUE)
    {
        const JobContext &ctx = job_contexts_[job_id & 0x7FU];
        if (ctx.valid)
        {
            result->job_id = ctx.job_id;
            result->ntime = ctx.ntime;
            std::strncpy(result->job_id_str, ctx.job_id_str, sizeof(result->job_id_str) - 1);
            result->job_id_str[sizeof(result->job_id_str) - 1] = '\0';
            std::memcpy(result->extranonce2, ctx.extranonce2, sizeof(result->extranonce2));
            result->extranonce2_len = ctx.extranonce2_len;
            has_context = true;
        }
        xSemaphoreGive(job_context_mutex_);
    }

    if (!has_context)
    {
        // Preserve legacy behavior if context was unavailable.
        result->job_id = job_id;
        result->ntime = 0;
        std::memset(result->job_id_str, 0, sizeof(result->job_id_str));
        std::memset(result->extranonce2, 0, sizeof(result->extranonce2));
        result->extranonce2_len = 0;
    }

    valid_nonces_++;

    ESP_LOGI(chip_.model, "Nonce found: 0x%08lx (chip=%u, job=%u, core=%u, vbits=0x%04x)",
             static_cast<unsigned long>(nonce_wire), asic_nr, job_id, small_core, version_bits);
}

uint8_t BM13xxDriverBase::detectChipsToAddress(uint8_t *detected)
{
    *detected = autoDetectChipCount();
    if (*detected == 0U)
    {
        ESP_LOGE(chip_.model, "No chips detected");
        return 0U;
    }

    uint8_t addressed_chip_count = *detected;
    if (config_.chip_count > addressed_chip_count && config_.chip_count <= kMaxChips)
    {
        ESP_LOGW(chip_.model, "Auto-detect found %u chip(s); probing with board-configured count %u",
                 *detected, config_.chip_count);
        addressed_chip_count = config_.chip_count;
    }

    if (*detected != config_.chip_count)
    {
        ESP_LOGW(chip_.model, "Detected %u chip(s), board config expects %u", *detected,
                 config_.chip_count);
    }
    return addressed_chip_count;
}

esp_err_t BM13xxDriverBase::assignChipAddresses(uint8_t count)
{
    for (uint8_t i = 0; i < count; i++)
    {
        uint8_t addr = static_cast<uint8_t>(i * address_interval_);
        uint8_t addr_payload[2] = {addr, 0x00};
        esp_err_t err =
            sendFrame(TYPE_CMD | GROUP_SINGLE | CMD_SETADDRESS, addr_payload, sizeof(addr_payload));
        if (err != ESP_OK)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    ESP_LOGI(chip_.model, "Assigned addresses to %u chip slot(s) (interval=%u)", count,
             address_interval_);
    return ESP_OK;
}

void BM13xxDriverBase::verifyChipIds(uint8_t addressed_chip_count, uint8_t detected)
{
    uint8_t verified_chip_count = 0;
    for (uint8_t i = 0; i < addressed_chip_count; i++)
    {
        uint32_t chip_id = 0;
        uint8_t chip_addr = static_cast<uint8_t>(i * address_interval_);
        esp_err_t err = readRegister(chip_addr, CHIP_ID, &chip_id);
        if (err != ESP_OK)
        {
            continue;
        }

        uint16_t id_upper = static_cast<uint16_t>((chip_id >> 16) & 0xFFFFU);
        if (id_upper == chip_.expected_chip_id)
        {
            verified_chip_count++;
        }
    }

    if (verified_chip_count > 0U)
    {
        detected_chip_count_ = verified_chip_count;
    }
    else
    {
        detected_chip_count_ = detected;
    }

    if (detected_chip_count_ != addressed_chip_count)
    {
        ESP_LOGW(chip_.model,
                 "Address verification reports %u active chip(s) from %u addressed slot(s)",
                 detected_chip_count_, addressed_chip_count);
    }

    ESP_LOGI(chip_.model, "Enumeration complete: %u active chip(s), interval=%u",
             detected_chip_count_, address_interval_);
}

void BM13xxDriverBase::sampleTotalCounter(uint8_t asic_nr, uint32_t value, uint64_t now_ms)
{
    uint64_t prev_ms = last_total_count_time_ms_[asic_nr];
    uint32_t prev_val = last_total_count_[asic_nr];
    bool rebaseline = true;
    if (prev_ms > 0U && now_ms > prev_ms &&
        (now_ms - prev_ms) < kMinCounterWindowMs)
    {
        // Window too short to divide by. Hold the existing baseline
        // so the next sample spans a full interval instead of
        // restarting from a truncated one.
        rebaseline = false;
    }
    else if (prev_ms > 0U && now_ms > prev_ms)
    {
        uint64_t elapsed_ms = now_ms - prev_ms;
        uint32_t delta_counter = value - prev_val;
        uint64_t chip_hps =
            (static_cast<uint64_t>(delta_counter) * kHashCounterLsb * 1000ULL) /
            elapsed_ms;
        if (chip_hps > maxPlausibleChipHps())
        {
            // Counter garbage (wrap, corrupt frame, wrong register).
            // Discard the sample but DO re-baseline, so one bad read
            // does not poison the following interval too.
            logImplausibleCounterSample(asic_nr, value, prev_val, delta_counter, elapsed_ms,
                                        chip_hps);
        }
        else
        {
            chip_hashrate_hps_[asic_nr] = chip_hps;
            total_hashes_ += static_cast<uint64_t>(delta_counter) * kHashCounterLsb;
            has_counter_baseline_ = true;
            onCounterSampleAccepted(asic_nr, delta_counter);
            warnIfHashrateOutOfBand(asic_nr, chip_hps, now_ms);
        }
    }
    if (rebaseline)
    {
        last_total_count_[asic_nr] = value;
        last_total_count_time_ms_[asic_nr] = now_ms;
        last_counter_sample_ms_ = now_ms;
    }

    uint64_t total_hps = 0U;
    uint8_t chip_limit =
        static_cast<uint8_t>(std::min<uint8_t>(detected_chip_count_, kMaxChips));
    for (uint8_t i = 0; i < chip_limit; i++)
    {
        total_hps += chip_hashrate_hps_[i];
    }
    estimated_hashrate_hps_ = total_hps;
}

esp_err_t BM13xxDriverBase::flushWork()
{
    if (status_ == AsicStatus::UNINITIALIZED)
    {
        return ESP_ERR_INVALID_STATE;
    }

    // Flush UART RX buffer to discard pending nonce responses
    if (uart_bus_ != nullptr)
    {
        uart_bus_->flushInput();
    }

    if (job_context_mutex_ != nullptr &&
        xSemaphoreTake(job_context_mutex_, pdMS_TO_TICKS(50)) == pdTRUE)
    {
        std::memset(job_contexts_, 0, sizeof(job_contexts_));
        xSemaphoreGive(job_context_mutex_);
    }

    ESP_LOGD(chip_.model, "Work flushed");
    return ESP_OK;
}

// ===================================================================
// Version Rolling
// ===================================================================

esp_err_t BM13xxDriverBase::setVersionMask(uint32_t mask)
{
    // Reference: ESP-Miner bm1370.c BM1370_set_version_mask()
    //
    // The register payload is: {0x90, 0x00, version_byte0, version_byte1}
    // where version_bytes = (version_mask >> 13) as a 16-bit value.
    // The 0x90 control byte enables version rolling mode.
    // The ASIC internally left-shifts the 16-bit value by 13 when applying.
    //
    // Example: mask=0x1fffe000 → >>13 = 0xFFFF → reg=0x9000FFFF
    const uint32_t versions_to_roll = mask >> 13;
    const uint32_t reg_val = BM1370Algo::encodeVersionMaskRegister(mask);
    ESP_LOGI(chip_.model, "Setting version mask: 0x%08lx (versions_to_roll=0x%04lx, reg=0x%08lx)",
             static_cast<unsigned long>(mask), static_cast<unsigned long>(versions_to_roll),
             static_cast<unsigned long>(reg_val));
    return writeRegisterAll(VERSION_MASK, reg_val);
}

// ===================================================================
// Status & Monitoring
// ===================================================================

AsicStatus BM13xxDriverBase::getStatus() const
{
    return status_;
}

uint64_t BM13xxDriverBase::getHashrate() const
{
    if (!running_)
    {
        return 0;
    }

    // Hashrate tracks the counter deltas from diagnostic register polls, kept in
    // last_total_count_: TOTAL_COUNT (0x8C) on BM1370, NONCE_TOTAL_COUNT (0x90) on
    // BM1373, where 0x8C is not a hash counter.
    if (!has_counter_baseline_ || last_counter_sample_ms_ == 0U)
    {
        return 0;
    }

    return estimated_hashrate_hps_;
}

esp_err_t BM13xxDriverBase::getStatistics(AsicStats *stats) const
{
    if (stats == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    memset(stats, 0, sizeof(AsicStats));
    stats->hashrate = getHashrate();
    stats->total_hashes = total_hashes_;
    stats->valid_nonces = valid_nonces_;
    stats->hardware_errors = hardware_errors_;
    stats->avg_chip_temp = 0.0f; // On-die temperature is not implemented for BM13xx

    if (start_time_ms_ > 0)
    {
        uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        stats->uptime_sec = static_cast<uint32_t>((now_ms - start_time_ms_) / 1000);
    }

    return ESP_OK;
}

float BM13xxDriverBase::getChipTemperature(uint8_t chip_index) const
{
    if (chip_index >= detected_chip_count_ || status_ == AsicStatus::UNINITIALIZED)
    {
        return -1.0f;
    }
    // On-die temperature readout is not implemented for BM13xx in this firmware.
    return -1.0f;
}

uint8_t BM13xxDriverBase::getChipCount() const
{
    return detected_chip_count_;
}

uint8_t BM13xxDriverBase::getDeclaredChipCount() const
{
    return config_.chip_count;
}

// ===================================================================
// Identification
// ===================================================================

const char *BM13xxDriverBase::getChipModel() const
{
    return chip_.model;
}
const char *BM13xxDriverBase::getDriverVersion() const
{
    return chip_.driver_version;
}
const char *BM13xxDriverBase::getHardwareRevision() const
{
    return chip_.hardware_revision;
}

// ===================================================================
// Diagnostics
// ===================================================================

esp_err_t BM13xxDriverBase::selfTest()
{
    ESP_LOGI(chip_.model, "Running self-test...");

    if (status_ == AsicStatus::UNINITIALIZED)
    {
        return ESP_ERR_INVALID_STATE;
    }

    // Read chip ID register
    uint32_t chip_id = 0;
    esp_err_t err = readRegisterAll(CHIP_ID, &chip_id);
    if (err != ESP_OK)
    {
        ESP_LOGE(chip_.model, "Self-test: failed to read chip ID");
        return err;
    }

    uint16_t id_upper = static_cast<uint16_t>((chip_id >> 16) & 0xFFFF);
    if (id_upper != chip_.expected_chip_id)
    {
        ESP_LOGE(chip_.model, "Self-test: unexpected chip ID 0x%04x (expected 0x%04x)", id_upper,
                 chip_.expected_chip_id);
        return ESP_FAIL;
    }

    ESP_LOGI(chip_.model, "Self-test: chip ID = 0x%08lx", static_cast<unsigned long>(chip_id));

    // Verify each chip responds
    for (uint8_t i = 0; i < detected_chip_count_; i++)
    {
        uint32_t reg_val = 0;
        err = readRegister(i * address_interval_, CHIP_ID, &reg_val);
        if (err != ESP_OK)
        {
            ESP_LOGE(chip_.model, "Self-test: chip %u (addr 0x%02x) did not respond", i,
                     i * address_interval_);
            return ESP_FAIL;
        }
    }

    ESP_LOGI(chip_.model, "Self-test passed");
    return ESP_OK;
}

void BM13xxDriverBase::bindStopRequest(const std::atomic<bool> *stop_requested)
{
    stop_request_ = stop_requested;
}

bool BM13xxDriverBase::stopRequested() const
{
    return (stop_request_ != nullptr) && stop_request_->load(std::memory_order_acquire);
}

esp_err_t BM13xxDriverBase::reset()
{
    ESP_LOGI(chip_.model, "Performing hardware reset");

    assertReset();
    vTaskDelay(pdMS_TO_TICKS(RESET_PULSE_MS));

    deassertReset();
    vTaskDelay(pdMS_TO_TICKS(RESET_SETTLE_MS));

    if (uart_bus_ != nullptr)
    {
        uart_bus_->flushInput();
    }

    detected_chip_count_ = 0;
    address_interval_ = 0;
    next_job_id_ = 0;
    ticket_difficulty_ = 1;
    pll_current_frequency_mhz_ = 50.0f;
    total_hashes_ = 0;
    valid_nonces_ = 0;
    hardware_errors_ = 0;
    estimated_hashrate_hps_ = 0;
    last_counter_sample_ms_ = 0;
    has_counter_baseline_ = false;
    std::memset(last_total_count_, 0, sizeof(last_total_count_));
    std::memset(last_total_count_time_ms_, 0, sizeof(last_total_count_time_ms_));
    std::memset(chip_hashrate_hps_, 0, sizeof(chip_hashrate_hps_));
    clearChipResetState();
    clearChipCounters();
    last_hashrate_band_warn_ms_ = 0U;
    if (job_context_mutex_ != nullptr &&
        xSemaphoreTake(job_context_mutex_, pdMS_TO_TICKS(50)) == pdTRUE)
    {
        std::memset(job_contexts_, 0, sizeof(job_contexts_));
        xSemaphoreGive(job_context_mutex_);
    }

    ESP_LOGI(chip_.model, "Hardware reset complete");
    return ESP_OK;
}

// ===================================================================
// CRC Utilities
// ===================================================================

uint8_t BM13xxDriverBase::crc5(const uint8_t *data, size_t len)
{
    // x^5 + x^2 + 1, all ones at the start, highest bit first. The remainder sits in the top five
    // bits, so whole bytes can be folded in.
    static constexpr uint8_t K_POLY = 0x05U << 3U;
    uint8_t remainder = 0x1FU << 3U;
    for (size_t i = 0; i < len; i++)
    {
        remainder ^= data[i];
        for (uint8_t bit = 0; bit < 8U; bit++)
        {
            const bool carry = (remainder & 0x80U) != 0U;
            remainder = static_cast<uint8_t>(remainder << 1U);
            if (carry)
            {
                remainder ^= K_POLY;
            }
        }
    }
    return static_cast<uint8_t>(remainder >> 3U);
}

uint16_t BM13xxDriverBase::crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    static constexpr uint16_t K_POLY = 0x1021U;
    for (size_t i = 0; i < len; i++)
    {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (uint8_t bit = 0; bit < 8U; bit++)
        {
            if ((crc & 0x8000U) != 0U)
            {
                crc = static_cast<uint16_t>((crc << 1) ^ K_POLY);
            }
            else
            {
                crc = static_cast<uint16_t>(crc << 1);
            }
        }
    }
    return crc;
}

// ===================================================================
// Protocol Layer
// ===================================================================

esp_err_t BM13xxDriverBase::sendFrame(uint8_t header, const uint8_t *data, size_t data_len)
{
    bool is_job = (header & TYPE_JOB) != 0;
    size_t total_len = is_job ? (data_len + 6) : (data_len + 5);

    if (total_len > 256)
    {
        ESP_LOGE(chip_.model, "Frame too large: %zu bytes", total_len);
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t buf[256];
    buf[0] = PREAMBLE_HI;
    buf[1] = PREAMBLE_LO;
    buf[2] = header;
    buf[3] = static_cast<uint8_t>(is_job ? (data_len + 4) : (data_len + 3));

    if (data != nullptr && data_len > 0)
    {
        memcpy(buf + 4, data, data_len);
    }

    if (is_job)
    {
        // CRC16 over header + length + payload (buf[2..3+data_len])
        uint16_t crc = crc16(buf + 2, data_len + 2);
        buf[4 + data_len] = static_cast<uint8_t>((crc >> 8) & 0xFF);
        buf[5 + data_len] = static_cast<uint8_t>(crc & 0xFF);
    }
    else
    {
        // CRC5 over header + length + payload (buf[2..3+data_len])
        buf[4 + data_len] = crc5(buf + 2, data_len + 2);
    }

    return sendBytes(buf, total_len);
}

esp_err_t BM13xxDriverBase::receiveFrame(BM13xxAsicResult *result, uint32_t timeout_ms)
{
    uint8_t buf[RESPONSE_LENGTH];
    size_t bytes_received = 0;
    static constexpr uint32_t K_FRAGMENT_TIMEOUT_MS = 5U;

    while (bytes_received < RESPONSE_LENGTH)
    {
        uint32_t read_timeout_ms = timeout_ms;
        if (bytes_received > 0U)
        {
            read_timeout_ms = (timeout_ms == 0U) ? 0U : K_FRAGMENT_TIMEOUT_MS;
        }

        int rx =
            receiveBytes(buf + bytes_received, RESPONSE_LENGTH - bytes_received, read_timeout_ms);
        if (rx < 0)
        {
            ESP_LOGW(chip_.model, "UART read error while receiving response");
            hardware_errors_++;
            return ESP_FAIL;
        }
        if (rx == 0)
        {
            if (bytes_received == 0U)
            {
                return ESP_ERR_TIMEOUT;
            }

            ESP_LOGW(chip_.model, "Incomplete response length %u (expected %u)",
                     static_cast<unsigned>(bytes_received), static_cast<unsigned>(RESPONSE_LENGTH));
            hardware_errors_++;
            if (uart_bus_ != nullptr)
            {
                uart_bus_->flushInput();
            }
            return ESP_ERR_INVALID_RESPONSE;
        }

        bytes_received += static_cast<size_t>(rx);
    }

    // Validate preamble
    if (buf[0] != RESP_PREAMBLE_HI || buf[1] != RESP_PREAMBLE_LO)
    {
        ESP_LOGW(chip_.model, "Invalid response preamble: 0x%02x 0x%02x", buf[0], buf[1]);
        hardware_errors_++;
        if (uart_bus_ != nullptr)
        {
            uart_bus_->flushInput();
        }
        return ESP_ERR_INVALID_RESPONSE;
    }

    if (result == nullptr)
    {
        return ESP_ERR_INVALID_RESPONSE;
    }

    memcpy(result, buf, RESPONSE_LENGTH);
    return ESP_OK;
}

bool BM13xxDriverBase::isLikelyCommandResponse(const BM13xxAsicResult &resp) const
{
    if (!isKnownCommandRegister(resp.cmd.register_address))
    {
        return false;
    }

    // Command responses keep bytes [8:9] zero; job responses carry version bits there.
    return (resp.cmd.padding == 0U);
}

// ===================================================================
// Register Operations
// ===================================================================

esp_err_t BM13xxDriverBase::writeRegister(uint8_t chip_addr, uint8_t reg_addr, uint32_t value)
{
    uint8_t payload[6] = {
        chip_addr,
        reg_addr,
        static_cast<uint8_t>((value >> 24) & 0xFF),
        static_cast<uint8_t>((value >> 16) & 0xFF),
        static_cast<uint8_t>((value >> 8) & 0xFF),
        static_cast<uint8_t>(value & 0xFF),
    };

    return sendFrame(TYPE_CMD | GROUP_SINGLE | CMD_WRITE, payload, sizeof(payload));
}

esp_err_t BM13xxDriverBase::writeRegisterAll(uint8_t reg_addr, uint32_t value)
{
    uint8_t payload[6] = {
        0x00, // chip_addr = 0 for broadcast
        reg_addr,
        static_cast<uint8_t>((value >> 24) & 0xFF),
        static_cast<uint8_t>((value >> 16) & 0xFF),
        static_cast<uint8_t>((value >> 8) & 0xFF),
        static_cast<uint8_t>(value & 0xFF),
    };

    return sendFrame(TYPE_CMD | GROUP_ALL | CMD_WRITE, payload, sizeof(payload));
}

esp_err_t BM13xxDriverBase::readRegister(uint8_t chip_addr, uint8_t reg_addr, uint32_t *value)
{
    if (value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t payload[2] = {chip_addr, reg_addr};
    esp_err_t err = sendFrame(TYPE_CMD | GROUP_SINGLE | CMD_READ, payload, sizeof(payload));
    if (err != ESP_OK)
    {
        return err;
    }

    // Read response
    BM13xxAsicResult resp = {};
    err = receiveFrame(&resp, 100);
    if (err != ESP_OK)
    {
        return err;
    }

    if (!isLikelyCommandResponse(resp) || resp.cmd.register_address != reg_addr)
    {
        ESP_LOGW(chip_.model,
                 "Expected register 0x%02x response, got reg=0x%02x flags=0x%02x pad=0x%04x",
                 reg_addr, resp.cmd.register_address, resp.flags, resp.cmd.padding);
        return ESP_ERR_INVALID_RESPONSE;
    }

    *value = __builtin_bswap32(resp.cmd.value);
    return ESP_OK;
}

esp_err_t BM13xxDriverBase::readRegisterAll(uint8_t reg_addr, uint32_t *value)
{
    if (value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t payload[2] = {0x00, reg_addr};
    esp_err_t err = sendFrame(TYPE_CMD | GROUP_ALL | CMD_READ, payload, sizeof(payload));
    if (err != ESP_OK)
    {
        return err;
    }

    BM13xxAsicResult resp = {};
    err = receiveFrame(&resp, 100);
    if (err != ESP_OK)
    {
        return err;
    }

    if (!isLikelyCommandResponse(resp) || resp.cmd.register_address != reg_addr)
    {
        ESP_LOGW(chip_.model,
                 "Expected broadcast register 0x%02x response, got reg=0x%02x flags=0x%02x "
                 "pad=0x%04x",
                 reg_addr, resp.cmd.register_address, resp.flags, resp.cmd.padding);
        return ESP_ERR_INVALID_RESPONSE;
    }

    *value = __builtin_bswap32(resp.cmd.value);
    return ESP_OK;
}

// ===================================================================
// PLL Configuration
// ===================================================================

esp_err_t BM13xxDriverBase::applyPllFrequency(float target_freq_mhz, uint32_t *programmed_mhz)
{
    const BM1370Algo::PllConfig pll = BM1370Algo::computePllConfig(target_freq_mhz);

    ESP_LOGI(chip_.model,
             "PLL params: target=%.2f MHz fb=%u ref=%u pd1=%u pd2=%u "
             "vdo=0x%02x actual=%.3f MHz",
             target_freq_mhz, pll.fb_divider, pll.refdiv, pll.postdiv1, pll.postdiv2, pll.vdo_scale,
             pll.actual_frequency_mhz);

    esp_err_t err = writeRegisterAll(PLL_PARAM, pll.register_value);
    if (err != ESP_OK)
    {
        return err;
    }

    if (programmed_mhz != nullptr)
    {
        *programmed_mhz = static_cast<uint32_t>(roundf(pll.actual_frequency_mhz));
    }
    return ESP_OK;
}

esp_err_t BM13xxDriverBase::configurePLL(uint32_t freq_mhz)
{
    ESP_LOGI(chip_.model, "Configuring PLL for %lu MHz", static_cast<unsigned long>(freq_mhz));

    const float target_freq = static_cast<float>(freq_mhz);
    float reached_freq = pll_current_frequency_mhz_;
    uint32_t programmed_mhz = current_frequency_mhz_;

    if (fabsf(target_freq - reached_freq) < PLL_EPSILON_MHZ)
    {
        return applyPllFrequency(target_freq, &current_frequency_mhz_);
    }

    // Walk through the multiples of PLL_STEP_MHZ; what is left after them is less than a step.
    while (fabsf(target_freq - reached_freq) >= PLL_STEP_MHZ)
    {
        // A ramp is up to 120 steps of 100 ms; a queue stop must not wait it out.
        // The chip stays at the last step, which the restart or re-init after
        // the stop replaces.
        if (stopRequested())
        {
            pll_current_frequency_mhz_ = reached_freq;
            current_frequency_mhz_ = programmed_mhz;
            ESP_LOGW(chip_.model, "PLL ramp stopped at %.2f MHz: command queue stopping",
                     reached_freq);
            return ESP_ERR_INVALID_STATE;
        }
        const float steps = reached_freq / PLL_STEP_MHZ;
        reached_freq = PLL_STEP_MHZ * ((target_freq > reached_freq) ? (floorf(steps) + 1.0f)
                                                                    : (ceilf(steps) - 1.0f));
        const esp_err_t err = applyPllFrequency(reached_freq, &programmed_mhz);
        if (err != ESP_OK)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(PLL_STEP_DELAY_MS));
    }

    if (fabsf(target_freq - reached_freq) > PLL_EPSILON_MHZ)
    {
        const esp_err_t err = applyPllFrequency(target_freq, &programmed_mhz);
        if (err != ESP_OK)
        {
            return err;
        }
    }

    // Final lock settle.
    vTaskDelay(pdMS_TO_TICKS(20));

    pll_current_frequency_mhz_ = target_freq;
    current_frequency_mhz_ = programmed_mhz;
    ESP_LOGI(chip_.model, "PLL configured: target=%lu MHz, actual=%lu MHz",
             static_cast<unsigned long>(freq_mhz),
             static_cast<unsigned long>(current_frequency_mhz_));

    onPllConfigured(target_freq);
    return ESP_OK;
}

// ===================================================================
// Chip Detection and Baud Rate
// ===================================================================

uint8_t BM13xxDriverBase::autoDetectChipCount()
{
    // Send broadcast chip-ID read and count valid responses.
    // Retry and keep the highest count to tolerate UART frame jitter.
    static constexpr uint8_t K_DETECT_ATTEMPTS = 3U;
    uint8_t best_count = 0;
    const uint8_t expected_count =
        (config_.chip_count > 0U && config_.chip_count <= kMaxChips) ? config_.chip_count : 0U;

    for (uint8_t attempt = 0; attempt < K_DETECT_ATTEMPTS; attempt++)
    {
        uint8_t count = 0;
        if (uart_bus_ != nullptr)
        {
            uart_bus_->flushInput();
        }

        uint8_t payload[2] = {0x00, CHIP_ID};
        esp_err_t err = sendFrame(TYPE_CMD | GROUP_ALL | CMD_READ, payload, sizeof(payload));
        if (err != ESP_OK)
        {
            ESP_LOGW(chip_.model, "Auto-detect attempt %u: failed to send broadcast read",
                     static_cast<unsigned>(attempt + 1U));
            continue;
        }

        for (uint8_t i = 0; i < kMaxChips; i++)
        {
            BM13xxAsicResult resp = {};
            err = receiveFrame(&resp, 1000);
            if (err != ESP_OK)
            {
                if (err == ESP_ERR_TIMEOUT)
                {
                    break;
                }
                continue;
            }

            if (!isLikelyCommandResponse(resp))
            {
                ESP_LOGD(chip_.model, "Auto-detect: skipping non-command response frame");
                continue;
            }
            if (resp.cmd.register_address != CHIP_ID)
            {
                ESP_LOGW(chip_.model, "Auto-detect: unexpected register 0x%02x",
                         resp.cmd.register_address);
                continue;
            }

            uint16_t id_upper =
                static_cast<uint16_t>((__builtin_bswap32(resp.cmd.value) >> 16) & 0xFFFF);
            if (id_upper == chip_.expected_chip_id)
            {
                count++;
                if (expected_count > 0U && count >= expected_count)
                {
                    break;
                }
            }
            else
            {
                ESP_LOGW(chip_.model, "Unexpected chip ID: 0x%04x", id_upper);
            }
        }

        if (count > best_count)
        {
            best_count = count;
        }

        ESP_LOGI(chip_.model, "Auto-detect attempt %u/%u found %u chip(s)",
                 static_cast<unsigned>(attempt + 1U), static_cast<unsigned>(K_DETECT_ATTEMPTS),
                 static_cast<unsigned>(count));

        if (expected_count > 0U && best_count >= expected_count)
        {
            break;
        }

        if (attempt + 1U < K_DETECT_ATTEMPTS)
        {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }

    ESP_LOGI(chip_.model, "Auto-detected %u chip(s)", best_count);
    return best_count;
}

esp_err_t BM13xxDriverBase::upgradeBaudRate(uint32_t target_baud)
{
    if (target_baud <= config_.startup_baud)
    {
        return ESP_OK; // No upgrade needed
    }

    ESP_LOGI(chip_.model, "Upgrading UART baud rate: %lu -> %lu",
             static_cast<unsigned long>(config_.startup_baud),
             static_cast<unsigned long>(target_baud));

    // FAST_UART_CONFIG register (0x28) encoding, shared by BM1370 and BM1373
    // (reference: ESP-Miner bm1370.c BM1370_set_max_baud()): data bytes
    // {0x11, 0x30, 0x02, 0x00} for 1 Mbaud with 25 MHz reference.
    const uint32_t fast_uart_val = BM1370Algo::fastUartRegisterValue();

    esp_err_t err = writeRegisterAll(FAST_UART_CONFIG, fast_uart_val);
    if (err != ESP_OK)
    {
        ESP_LOGE(chip_.model, "Failed to write FAST_UART_CONFIG: %s", esp_err_to_name(err));
        return err;
    }

    // Wait for ASIC to switch baud rate: 10 ms on BM1370, 500 ms on BM1373
    // (the NMAxe reference settled on 500 ms for that part).
    vTaskDelay(pdMS_TO_TICKS(chip_.baud_settle_ms));

    // Flush any stale data from old baud rate
    uart_bus_->flush();

    // Reconfigure host UART to match
    err = uart_bus_->setBaudRate(target_baud);
    if (err != ESP_OK)
    {
        ESP_LOGE(chip_.model, "Failed to set host baud rate: %s", esp_err_to_name(err));
        // Attempt to restore ASIC to default baud
        uart_bus_->setBaudRate(config_.startup_baud);
        return err;
    }

    // Verify communication still works by reading chip ID
    vTaskDelay(pdMS_TO_TICKS(10));
    uint32_t chip_id = 0;
    err = readRegisterAll(CHIP_ID, &chip_id);
    if (err != ESP_OK)
    {
        ESP_LOGE(chip_.model, "Communication lost after baud upgrade, reverting");
        uart_bus_->setBaudRate(config_.startup_baud);
        return ESP_ERR_INVALID_RESPONSE;
    }

    ESP_LOGI(chip_.model, "UART baud rate upgraded to %lu",
             static_cast<unsigned long>(target_baud));
    return ESP_OK;
}

// ===================================================================
// UART Helpers
// ===================================================================

esp_err_t BM13xxDriverBase::sendBytes(const uint8_t *data, size_t len)
{
    if (uart_bus_ == nullptr)
        return ESP_ERR_INVALID_STATE;
    return uart_bus_->write(data, len);
}

int BM13xxDriverBase::receiveBytes(uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (uart_bus_ == nullptr)
        return -1;
    return uart_bus_->read(data, len, timeout_ms);
}

// ===================================================================
// GPIO Helpers
// ===================================================================

esp_err_t BM13xxDriverBase::initResetPin()
{
    if (config_.reset_pin == GPIO_NUM_NC)
    {
        ESP_LOGW(chip_.model, "No reset pin configured");
        return ESP_OK;
    }

    // Configured on the first init only (re-arms run initialize() again); deasserted.
    return reset_pin_.configureAndSet(config_.reset_pin, 1U);
}

void BM13xxDriverBase::assertReset()
{
    if (config_.reset_pin != GPIO_NUM_NC)
    {
        gpio_set_level(config_.reset_pin, 0);
    }
}

void BM13xxDriverBase::deassertReset()
{
    if (config_.reset_pin != GPIO_NUM_NC)
    {
        gpio_set_level(config_.reset_pin, 1);
    }
}

} // namespace PMAsic
