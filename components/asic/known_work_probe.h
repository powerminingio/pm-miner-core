// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file known_work_probe.h
 * @brief A fixed block header at difficulty 1: does the chain return a hit for it?
 *
 * The boot self-test's chip probe, shared with the production-test image. The work
 * carries no rebuild context, so a driver that rolls extranonce2 itself (A3197) sends
 * it once and drops it; the probe resubmits it every kKnownWorkResubmitMs inside the
 * window. A hit maps back to the work by job id; its extranonce2 need not match.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"
#include "esp_err.h"
#include <cstdint>

namespace PMAsic
{

/// How long the probe waits for a hit that maps back to its job, by default.
static constexpr uint32_t kKnownWorkProbeWindowMs = 2000U;
/// How often the probe submits the work again inside the window: a safety net for a driver
/// that drops work after one dispatch. Each submitWork() restarts the chip on the work (the
/// A3197 rewrites its target and dispatches at once), so it must leave the chip far longer
/// than the ~8 ms a difficulty-1 nonce takes at ~540 GH/s. At 20 ms, once the A3197's
/// register reads stopped waiting out their timeout, no hit came at all.
static constexpr uint32_t kKnownWorkResubmitMs = 500U;

struct KnownWorkProbeResult
{
    bool mapped;             ///< a hit carried the probe's job id
    bool extranonce2_seen;   ///< a hit carried the probe's extranonce2 but another job id
    uint32_t hits;           ///< every result the chain returned inside the window
    uint32_t ms_to_first;    ///< when the first mapped hit came (0 when none)
    esp_err_t submit_err;    ///< the first submitWork()'s result
};

/// The fixed sample header (block 851,232-era) with an all-ones target.
void buildKnownSampleWork(MiningWork *work);

/**
 * @brief Submit the known work and poll for its hit
 *
 * @param asic the chain (the AsicCommandQueue wrapper in the firmware)
 * @param window_ms how long to keep polling
 * @param run_full_window true: keep counting hits until the window ends; false: stop at the
 *                        first mapped hit
 * @param out the counts (zeroed first)
 * @return the first submitWork()'s error when it refused the work, else ESP_OK
 */
esp_err_t runKnownWorkProbe(IAsicDriver *asic, uint32_t window_ms, bool run_full_window,
                            KnownWorkProbeResult *out);

} // namespace PMAsic
