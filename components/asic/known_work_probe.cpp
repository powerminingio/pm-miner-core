// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file known_work_probe.cpp
 * @brief A fixed block header at difficulty 1: does the chain return a hit for it?
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "asic/known_work_probe.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstring>

namespace PMAsic
{

namespace
{

uint32_t hashJobIdToken(const char *job_id)
{
    if (job_id == nullptr)
    {
        return 0U;
    }

    uint32_t hash = 0U;
    for (size_t i = 0U; job_id[i] != '\0'; i++)
    {
        hash = (hash * 31U) + static_cast<uint32_t>(job_id[i]);
    }
    return hash;
}

} // namespace

void buildKnownSampleWork(MiningWork *work)
{
    if (work == nullptr)
    {
        return;
    }

    static const uint8_t kKnownPrevhashHeaderOrder[32] = {
        0x73U, 0x83U, 0x49U, 0xA3U, 0x45U, 0x95U, 0x85U, 0x0CU, 0x11U, 0xB7U, 0x2EU, 0xC2U,
        0xFAU, 0x52U, 0x74U, 0xA5U, 0x65U, 0xA4U, 0xF2U, 0x3DU, 0x52U, 0x43U, 0x05U, 0x00U,
        0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
    };
    static const uint8_t kKnownMerkleRoot[32] = {
        0x5BU, 0xDCU, 0x19U, 0x68U, 0x49U, 0x9CU, 0x33U, 0x93U, 0x87U, 0x3EU, 0xDFU, 0x8EU,
        0x07U, 0xA1U, 0xC3U, 0xA5U, 0x0AU, 0x97U, 0xFCU, 0x3AU, 0x9DU, 0x1AU, 0x37U, 0x6BU,
        0xBFU, 0x77U, 0x08U, 0x7DU, 0xD6U, 0x37U, 0x78U, 0xEBU,
    };
    static const uint8_t kKnownExtranonce2[8] = {0x12U, 0x90U, 0x50U, 0x85U,
                                                 0x61U, 0x7EU, 0xFFU, 0x8EU};
    static const char *kKnownJobIdStr = "selftest-known-sample";

    std::memset(work, 0, sizeof(*work));
    std::memcpy(work->prevhash, kKnownPrevhashHeaderOrder, sizeof(work->prevhash));
    std::memcpy(work->merkle_root, kKnownMerkleRoot, sizeof(work->merkle_root));
    std::memset(work->target, 0xFF, sizeof(work->target));
    std::memcpy(work->extranonce2, kKnownExtranonce2, sizeof(kKnownExtranonce2));
    work->extranonce2_len = static_cast<uint8_t>(sizeof(kKnownExtranonce2));
    work->version = 0x20000004U;
    work->nbits = 0x1705AE3AU;
    work->ntime = 0x647025B5U;
    work->pool_difficulty = 1.0;
    work->version_mask = 0U;
    std::strncpy(work->job_id_str, kKnownJobIdStr, sizeof(work->job_id_str) - 1U);
    work->job_id_str[sizeof(work->job_id_str) - 1U] = '\0';
    work->job_id = hashJobIdToken(work->job_id_str);
}

esp_err_t runKnownWorkProbe(IAsicDriver *asic, uint32_t window_ms, bool run_full_window,
                            KnownWorkProbeResult *out)
{
    if ((asic == nullptr) || (out == nullptr))
    {
        return ESP_ERR_INVALID_ARG;
    }
    std::memset(out, 0, sizeof(*out));

    MiningWork known_work = {};
    buildKnownSampleWork(&known_work);
    out->submit_err = asic->submitWork(&known_work);
    if (out->submit_err != ESP_OK)
    {
        return out->submit_err;
    }

    // A hit maps back to the submitted job by its job id. Its extranonce2 need not match: a driver
    // that rolls extranonce2 itself (A3197) never returns the one submitted. At difficulty 1 hits
    // come within milliseconds, but the first dispatch takes a moment, so the window is bounded by
    // time, not by polls. The work is submitted again every kKnownWorkResubmitMs: the A3197 loses
    // the first submission while it enters work mode and relatches its PLL, and hashes the next
    // one. Each submit restarts the chip on the work, so they must come far apart, or no hit comes
    // at all. Duplicate hits are harmless.
    const TickType_t probe_start = xTaskGetTickCount();
    TickType_t last_submit = probe_start;
    while ((xTaskGetTickCount() - probe_start) < pdMS_TO_TICKS(window_ms))
    {
        if ((xTaskGetTickCount() - last_submit) >= pdMS_TO_TICKS(kKnownWorkResubmitMs))
        {
            (void)asic->submitWork(&known_work);
            last_submit = xTaskGetTickCount();
        }
        MiningResult result = {};
        const esp_err_t poll_err = asic->pollResults(&result, 2U);
        if (poll_err != ESP_OK)
        {
            vTaskDelay(1);
            continue;
        }
        out->hits++;

        if (result.job_id == known_work.job_id)
        {
            if (!out->mapped)
            {
                out->mapped = true;
                out->ms_to_first = static_cast<uint32_t>(
                    (xTaskGetTickCount() - probe_start) * portTICK_PERIOD_MS);
            }
            if (!run_full_window)
            {
                break;
            }
        }
        else if ((result.extranonce2_len == known_work.extranonce2_len) &&
                 (std::memcmp(result.extranonce2, known_work.extranonce2,
                              result.extranonce2_len) == 0))
        {
            out->extranonce2_seen = true;
        }
        else
        {
            // A hit for other work: counted, not mapped.
        }
    }
    // Nothing reads the chip's results after the probe: left running, every later hit meets
    // a full result queue and logs a warning, enough to crowd other output off the console.
    (void)asic->flushWork();
    return ESP_OK;
}

} // namespace PMAsic
