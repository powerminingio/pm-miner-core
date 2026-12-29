// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file hashrate_history.cpp
 * @brief Fixed-size per-minute hashrate history (24 h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/hashrate_history.h"

namespace PMGateway
{

namespace
{

void closeOpenBucket(HashrateHistory *history)
{
    if (history->open_samples == 0U)
    {
        return;
    }

    HashrateHistoryPoint &slot = history->points[history->head];
    slot.bucket_start_s = history->open_bucket * HASHRATE_HISTORY_BUCKET_SECONDS;
    slot.hashrate_hs =
        static_cast<float>(history->open_sum_hs / static_cast<double>(history->open_samples));

    history->head = (history->head + 1U) % HASHRATE_HISTORY_CAPACITY;
    if (history->count < HASHRATE_HISTORY_CAPACITY)
    {
        history->count++;
    }
    history->open_samples = 0U;
    history->open_sum_hs = 0.0;
}

} // namespace

void hashrateHistoryAddSample(HashrateHistory *history, uint32_t uptime_s, uint64_t hashrate_hs)
{
    if (history == nullptr)
    {
        return;
    }

    const uint32_t bucket = uptime_s / HASHRATE_HISTORY_BUCKET_SECONDS;
    if (history->open_samples > 0U)
    {
        if (bucket < history->open_bucket)
        {
            return;
        }
        if (bucket > history->open_bucket)
        {
            closeOpenBucket(history);
        }
    }

    if (history->open_samples == 0U)
    {
        history->open_bucket = bucket;
    }
    history->open_sum_hs += static_cast<double>(hashrate_hs);
    history->open_samples++;
}

size_t hashrateHistorySnapshot(const HashrateHistory &history, HashrateHistoryPoint *out,
                               size_t max_points)
{
    if (out == nullptr || max_points == 0U)
    {
        return 0U;
    }

    const size_t count = (history.count < max_points) ? history.count : max_points;
    // Newest `count` points: when the caller asks for fewer, drop the oldest.
    const size_t first =
        (history.head + HASHRATE_HISTORY_CAPACITY - count) % HASHRATE_HISTORY_CAPACITY;
    for (size_t i = 0U; i < count; i++)
    {
        out[i] = history.points[(first + i) % HASHRATE_HISTORY_CAPACITY];
    }

    return count;
}

void trailingAveragerAdd(TrailingAverager *averager, uint32_t t_s, uint64_t value)
{
    if (averager == nullptr)
    {
        return;
    }

    averager->samples[averager->head].t_s = t_s;
    averager->samples[averager->head].value = value;
    averager->head = (averager->head + 1U) % TRAILING_AVERAGER_CAPACITY;
    if (averager->count < TRAILING_AVERAGER_CAPACITY)
    {
        averager->count++;
    }
}

bool trailingAveragerMean(const TrailingAverager &averager, uint32_t now_s, uint32_t window_s,
                          uint64_t *out_value)
{
    if (out_value == nullptr)
    {
        return false;
    }

    // Early in uptime the whole history is inside the window; checked first so the
    // subtraction below cannot wrap.
    const bool whole_history = (now_s <= window_s);

    uint64_t sum = 0U;
    uint32_t used = 0U;
    for (size_t i = 0U; i < averager.count; i++)
    {
        const size_t index =
            (averager.head + TRAILING_AVERAGER_CAPACITY - 1U - i) % TRAILING_AVERAGER_CAPACITY;
        const TrailingAveragerSample &sample = averager.samples[index];
        if (sample.t_s > now_s)
        {
            continue;
        }
        const bool inside = whole_history || (sample.t_s > (now_s - window_s));
        if (!inside)
        {
            // Samples are appended in time order, so everything older is outside too.
            break;
        }
        sum += sample.value;
        used++;
    }

    if (used == 0U)
    {
        return false;
    }

    *out_value = sum / used;
    return true;
}

} // namespace PMGateway
