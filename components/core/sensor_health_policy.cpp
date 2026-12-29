// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sensor_health_policy.cpp
 * @brief Per-sensor health state machine (see sensor_health_policy.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "sensor_health_policy.h"

namespace PMCore
{

namespace
{

void enter(SensorHealth *health, SensorHealthState state, uint32_t now_s)
{
    health->state = state;
    health->since_s = now_s;
}

} // namespace

void updateSensorHealth(SensorHealth *health, bool has_reading, bool expected_offline,
                        uint32_t now_s)
{
    if (health == nullptr)
    {
        return;
    }
    if (!health->started)
    {
        health->started = true;
        enter(health, SensorHealthState::WARMUP, now_s);
    }

    if (expected_offline)
    {
        if (health->state != SensorHealthState::OFFLINE)
        {
            enter(health, SensorHealthState::OFFLINE, now_s);
        }
        return;
    }
    if (health->state == SensorHealthState::OFFLINE)
    {
        // Back from offline: the source needs its own warm-up again.
        enter(health, SensorHealthState::WARMUP, now_s);
    }

    if (has_reading)
    {
        if (health->state != SensorHealthState::OK)
        {
            enter(health, SensorHealthState::OK, now_s);
        }
        return;
    }

    switch (health->state)
    {
    case SensorHealthState::WARMUP:
        if ((now_s - health->since_s) >= kSensorWarmupS)
        {
            enter(health, SensorHealthState::FAILED, now_s);
        }
        break;
    case SensorHealthState::OK:
        enter(health, SensorHealthState::DEGRADED, now_s);
        break;
    case SensorHealthState::DEGRADED:
        if ((now_s - health->since_s) >= kSensorFailS)
        {
            enter(health, SensorHealthState::FAILED, now_s);
        }
        break;
    case SensorHealthState::FAILED:
    case SensorHealthState::OFFLINE:
    default:
        break;
    }
}

const char *sensorHealthName(SensorHealthState state)
{
    switch (state)
    {
    case SensorHealthState::WARMUP:
        return "warmup";
    case SensorHealthState::OK:
        return "ok";
    case SensorHealthState::DEGRADED:
        return "degraded";
    case SensorHealthState::FAILED:
        return "failed";
    case SensorHealthState::OFFLINE:
        return "offline";
    default:
        return "unknown";
    }
}

} // namespace PMCore
