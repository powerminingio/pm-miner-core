// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file recent_work_ring.cpp
 * @brief Result-to-work matching
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/recent_work_ring.h"
#include "esp_attr.h"
#include <cstring>

static uint32_t readLe32Bytes(const uint8_t *bytes)
{
    if (bytes == nullptr)
    {
        return 0U;
    }

    return static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8U) |
           (static_cast<uint32_t>(bytes[2]) << 16U) | (static_cast<uint32_t>(bytes[3]) << 24U);
}

static void applyDispatchHeaderToWork(PMAsic::MiningWork *work, const uint8_t header80[80])
{
    if ((work == nullptr) || (header80 == nullptr))
    {
        return;
    }

    work->version = readLe32Bytes(header80 + 0U);
    std::memcpy(work->prevhash, header80 + 4U, sizeof(work->prevhash));
    std::memcpy(work->merkle_root, header80 + 36U, sizeof(work->merkle_root));
    work->ntime = readLe32Bytes(header80 + 68U);
    work->nbits = readLe32Bytes(header80 + 72U);
}

static bool applyResultExtranonceToWork(PMAsic::MiningWork *work, const PMAsic::MiningResult &result)
{
    if (work == nullptr)
    {
        return false;
    }
    if (result.extranonce2_len > sizeof(work->extranonce2))
    {
        return false;
    }

    if (result.extranonce2_len > 0U)
    {
        std::memcpy(work->extranonce2, result.extranonce2, result.extranonce2_len);
    }
    if (result.extranonce2_len < sizeof(work->extranonce2))
    {
        std::memset(work->extranonce2 + result.extranonce2_len, 0,
                    sizeof(work->extranonce2) - result.extranonce2_len);
    }
    work->extranonce2_len = result.extranonce2_len;

    if (result.job_id_str[0] != '\0')
    {
        std::strncpy(work->job_id_str, result.job_id_str, sizeof(work->job_id_str) - 1U);
        work->job_id_str[sizeof(work->job_id_str) - 1U] = '\0';
    }

    return true;
}

namespace PMMining
{

/* Placed in PSRAM: at about 45 KB (32 x sizeof(MiningWork)) this is the largest static object in
 * the firmware, and internal RAM is scarce while the setup hotspot runs.
 *
 * Safe there because the array is touched only from task context under the
 * coordinator's mutex, no interrupt in this firmware is registered
 * ESP_INTR_FLAG_IRAM (so nothing runs with the flash cache disabled), and it is
 * never a DMA target — the ASIC path goes through uart_write_bytes(), which copies
 * into the driver's own buffer. test_system_integration.py::PsramStackInvariantTests
 * guards the interrupt half of that. */
EXT_RAM_BSS_ATTR PMAsic::MiningWork RecentWorkRing::recent_works_[kRecentWorksSize] = {};

void RecentWorkRing::recordDispatchLocked(const PMAsic::MiningWork &work)
{
    recent_works_[recent_works_idx_] = work;
    // Monotonic id for this dispatch. Duplicate detection keys on it
    // rather than the ring slot, which wraps and would alias.
    recent_work_seq_[recent_works_idx_] = ++work_dispatch_seq_;
    recent_works_idx_ = (recent_works_idx_ + 1) % kRecentWorksSize;
    if (recent_works_count_ < kRecentWorksSize)
    {
        recent_works_count_++;
    }
}

bool RecentWorkRing::findRecentWorkLocked(const PMAsic::MiningResult &result,
                                          PMAsic::MiningWork *out_work,
                                          uint32_t *out_dispatch_seq) const
{
    // Normal ASIC path: match by job_id + extranonce2.
    // Driver-header path (result.dispatch_header_valid): the driver supplies
    // the dispatch header and its own extranonce2 encoding, so match by
    // job_id and trust that driver snapshot instead of comparing
    // host-generated extranonce2 bytes.
    for (uint8_t off = 0; off < recent_works_count_; off++)
    {
        uint8_t idx = static_cast<uint8_t>((recent_works_idx_ + kRecentWorksSize - 1U - off) %
                                           kRecentWorksSize);
        const PMAsic::MiningWork &candidate = recent_works_[idx];

        if (candidate.job_id != result.job_id)
        {
            continue;
        }
        if (result.dispatch_header_valid)
        {
            *out_work = candidate;
            applyDispatchHeaderToWork(out_work, result.dispatch_header80);
            const bool found_work = applyResultExtranonceToWork(out_work, result);
            *out_dispatch_seq = recent_work_seq_[idx];
            return found_work;
        }
        if (candidate.extranonce2_len != result.extranonce2_len)
        {
            continue;
        }
        if (result.extranonce2_len > sizeof(candidate.extranonce2))
        {
            continue;
        }
        if (result.extranonce2_len > 0U &&
            std::memcmp(candidate.extranonce2, result.extranonce2, result.extranonce2_len) != 0)
        {
            continue;
        }
        *out_work = candidate;
        *out_dispatch_seq = recent_work_seq_[idx];
        return true;
    }
    return false;
}

void RecentWorkRing::clearLocked()
{
    std::memset(recent_works_, 0, sizeof(recent_works_));
    recent_works_idx_ = 0U;
    recent_works_count_ = 0U;
}

} // namespace PMMining
