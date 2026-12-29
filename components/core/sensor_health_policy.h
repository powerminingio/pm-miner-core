// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sensor_health_policy.h
 * @brief Per-sensor health: warming up, reading, degraded, failed, or expected offline
 *
 * A pure state machine with time passed in, so host tests drive it directly.
 * ThermalController ticks one per temperature sensor each poll.
 *
 * - WARMUP: no reading yet since the controller started or since the sensor's
 *   zone came back from being expected offline. The A3197 has no on-die reading
 *   until mining first polls it; a re-armed rail likewise. FAILED after
 *   kSensorWarmupS without a single reading.
 * - OK: a reading this poll.
 * - DEGRADED: was OK, no reading now. FAILED after kSensorFailS of that.
 * - FAILED: stays until a reading comes back (sensors are re-read every poll).
 * - OFFLINE: its zone is expected to have no reading (the ASIC zone while hash
 *   power is held or gated). Never counts as failed.
 *
 * kSensorWarmupS is 180 s, not 60: after a re-arm the A3197 idles until the
 * pool's next job before it reads at all.
 *
 * Not thread-safe: the caller serialises access.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMCore
{

enum class SensorHealthState : uint8_t
{
    WARMUP = 0U,
    OK,
    DEGRADED,
    FAILED,
    OFFLINE,
};

/// Long enough for the A3197 after a re-arm: it has no reading until mining polls it, and after an
/// arm the chip waits for the pool's next job, which can take a minute or more.
static constexpr uint32_t kSensorWarmupS = 180U;
static constexpr uint32_t kSensorFailS = 10U;

struct SensorHealth
{
    SensorHealthState state;
    uint32_t since_s; ///< Uptime second the current state began
    bool started;     ///< false until the first tick
};

/// One poll of one sensor.
void updateSensorHealth(SensorHealth *health, bool has_reading, bool expected_offline,
                        uint32_t now_s);

/// Lower-case name for logs and the API ("warmup", "ok", ...).
const char *sensorHealthName(SensorHealthState state);

} // namespace PMCore
