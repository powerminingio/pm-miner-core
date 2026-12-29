// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file power_sample_filter.h
 * @brief Running median of the last few input-power readings
 *
 * The frequency governor, stepped once a second by PowerSupervisor
 * (components/supervision), compares SiC450 READ_PIN against the USB-PD
 * contract. A single reading is not a measurement of the draw: one high sample
 * sized a large back-off, and one over the line was enough to throttle. The median of the last kPowerMedianWindow readings
 * ignores up to two outliers either way and still follows a real change
 * within three samples.
 *
 * Pure and fixed-size: no FreeRTOS, ESP-IDF or allocation, so the host tests
 * drive it directly. Not thread-safe: the caller serialises access.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMCore
{

/// Readings held. At 1 Hz, a sustained change shows after 3 s.
static constexpr uint8_t kPowerMedianWindow = 5U;
/// Readings needed before a median is reported.
static constexpr uint8_t kPowerMedianMinSamples = 3U;

/// Valid when zero-initialised.
struct PowerSampleMedian
{
    float samples[kPowerMedianWindow];
    uint8_t head;
    uint8_t count;
};

/**
 * @brief Add one reading in watts
 *
 * Zero, negative and NaN readings are ignored: the regulator drivers report -1
 * when they have no reading, and that is not a draw of nothing.
 */
void powerMedianAdd(PowerSampleMedian *filter, float watts);

/**
 * @brief Median of the readings held
 *
 * With an even count the lower middle is used.
 *
 * @return false while fewer than kPowerMedianMinSamples are held (@p out_watts untouched)
 */
bool powerMedianGet(const PowerSampleMedian &filter, float *out_watts);

/// Drop every reading, e.g. after the frequency moved and they no longer describe the draw.
void powerMedianReset(PowerSampleMedian *filter);

} // namespace PMCore
