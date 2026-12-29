// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file hashrate_history.h
 * @brief Fixed-size per-minute hashrate history (24 h), host-testable
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMGateway
{

/// One closed bucket per minute; 1440 buckets cover 24 h.
static constexpr uint32_t HASHRATE_HISTORY_BUCKET_SECONDS = 60U;
static constexpr size_t HASHRATE_HISTORY_CAPACITY = 1440U;

struct HashrateHistoryPoint
{
    /// Device uptime at the start of the bucket, seconds.
    uint32_t bucket_start_s;
    /// Mean of the samples taken in the bucket, H/s.
    float hashrate_hs;
};

/**
 * @brief Ring of closed one-minute buckets plus the bucket being filled.
 *
 * A plain aggregate on purpose: the firmware instance lives in PSRAM
 * (EXT_RAM_BSS_ATTR), where there is no constructor run, so the all-zero state must
 * already be a valid empty history. Use only through the functions below.
 */
struct HashrateHistory
{
    HashrateHistoryPoint points[HASHRATE_HISTORY_CAPACITY];
    size_t head;
    size_t count;
    uint32_t open_bucket;
    uint32_t open_samples;
    double open_sum_hs;
};

/**
 * @brief Add one hashrate sample taken at @p uptime_s.
 *
 * When the sample falls in a later minute than the open bucket, the open bucket is
 * closed (its mean is appended) and a new one is started. Minutes in which no
 * sample was taken get no bucket: a gap stays a gap. A sample older than the open
 * bucket is ignored.
 */
void hashrateHistoryAddSample(HashrateHistory *history, uint32_t uptime_s, uint64_t hashrate_hs);

/**
 * @brief Copy the closed buckets, oldest first.
 *
 * The bucket still being filled is not included.
 *
 * @return Number of points written to @p out (at most @p max_points)
 */
size_t hashrateHistorySnapshot(const HashrateHistory &history, HashrateHistoryPoint *out,
                               size_t max_points);

/// Recent raw samples kept for the short trailing mean; 32 x 2 s covers 64 s.
static constexpr size_t TRAILING_AVERAGER_CAPACITY = 32U;

struct TrailingAveragerSample
{
    uint32_t t_s;
    uint64_t value;
};

/**
 * @brief Recent raw samples for a short trailing mean ("current hashrate", "current power").
 *
 * The A3197 publishes one value per ~5 s hash-counting window and those values carry ~4.4 %
 * counting noise; a 30 s mean brings that to ~1.7 %. Chip power is averaged the same way (in
 * mW) so that it, and the efficiency derived from it, settle together. The samples come from a fixed-cadence
 * sampler, so the plain mean of the samples in the window is the time-weighted mean.
 * Valid when all-zero (PSRAM BSS, no constructor run).
 */
struct TrailingAverager
{
    TrailingAveragerSample samples[TRAILING_AVERAGER_CAPACITY];
    size_t head;
    size_t count;
};

void trailingAveragerAdd(TrailingAverager *averager, uint32_t t_s, uint64_t value);

/**
 * @brief Mean of the samples taken in (now_s - window_s, now_s].
 *
 * @return false when no sample falls inside the window (@p out_value untouched)
 */
bool trailingAveragerMean(const TrailingAverager &averager, uint32_t now_s, uint32_t window_s,
                          uint64_t *out_value);

} // namespace PMGateway
