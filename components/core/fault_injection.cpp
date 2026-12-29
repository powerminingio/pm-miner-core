// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fault_injection.cpp
 * @brief Fault injection registry for tests (see fault_injection.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "fault_injection.h"

#include "esp_timer.h"
#include <atomic>
#include <cstring>

namespace PMCore
{

namespace
{

constexpr size_t kFaultCount = static_cast<size_t>(InjectedFault::COUNT);

constexpr const char *kNames[kFaultCount] = {
    "vr_comm_lost",     "vr_pg_lost",          "vr_under_voltage", "vr_oc_warn",
    "vr_oc_fault",      "vr_input_uv_warn",    "vr_input_uv_fault", "vr_input_ov",
    "vr_enable_fail",   "asic_temp_invalid",   "asic_freq_fail",    "asic_cmd_timeout",
    "asic_results_dropped", "thermal_stall",    "pd_soft_reset",
};

/// esp_timer microseconds at which each fault disarms; 0 = not armed.
std::atomic<int64_t> s_expiry_us[kFaultCount] = {};
/// Bit per fault ever armed since the last clear: the release-image fast path
/// is this one load. A stale bit after expiry only costs the per-fault check.
std::atomic<uint32_t> s_armed_mask{0U};

} // namespace

const char *injectedFaultName(InjectedFault fault)
{
    const size_t index = static_cast<size_t>(fault);
    return (index < kFaultCount) ? kNames[index] : nullptr;
}

bool injectedFaultFromName(const char *name, InjectedFault *out)
{
    if ((name == nullptr) || (out == nullptr))
    {
        return false;
    }
    for (size_t i = 0U; i < kFaultCount; i++)
    {
        if (std::strcmp(name, kNames[i]) == 0)
        {
            *out = static_cast<InjectedFault>(i);
            return true;
        }
    }
    return false;
}

void injectFault(InjectedFault fault, uint32_t duration_ms)
{
    const size_t index = static_cast<size_t>(fault);
    if (index >= kFaultCount)
    {
        return;
    }
    if (duration_ms == 0U)
    {
        s_expiry_us[index].store(0, std::memory_order_relaxed);
        return;
    }
    const uint32_t clamped =
        (duration_ms > kInjectedFaultMaxDurationMs) ? kInjectedFaultMaxDurationMs : duration_ms;
    s_expiry_us[index].store(esp_timer_get_time() + (static_cast<int64_t>(clamped) * 1000),
                             std::memory_order_relaxed);
    (void)s_armed_mask.fetch_or(1UL << index, std::memory_order_relaxed);
}

void clearInjectedFaults()
{
    for (size_t i = 0U; i < kFaultCount; i++)
    {
        s_expiry_us[i].store(0, std::memory_order_relaxed);
    }
    s_armed_mask.store(0U, std::memory_order_relaxed);
}

bool faultInjected(InjectedFault fault)
{
    const size_t index = static_cast<size_t>(fault);
    if ((index >= kFaultCount) ||
        ((s_armed_mask.load(std::memory_order_relaxed) & (1UL << index)) == 0U))
    {
        return false;
    }
    const int64_t expiry = s_expiry_us[index].load(std::memory_order_relaxed);
    return (expiry != 0) && (esp_timer_get_time() < expiry);
}

namespace
{
/// Pending current-limit request; -1 = none.
std::atomic<int64_t> s_current_limit_request_ma{-1};
} // namespace

void requestInjectedCurrentLimit(uint32_t current_ma)
{
    s_current_limit_request_ma.store(static_cast<int64_t>(current_ma), std::memory_order_relaxed);
}

bool takeInjectedCurrentLimit(uint32_t *out_ma)
{
    if (out_ma == nullptr)
    {
        return false;
    }
    const int64_t pending = s_current_limit_request_ma.exchange(-1, std::memory_order_relaxed);
    if (pending < 0)
    {
        return false;
    }
    *out_ma = static_cast<uint32_t>(pending);
    return true;
}

bool anyFaultInjected()
{
    if (s_armed_mask.load(std::memory_order_relaxed) == 0U)
    {
        return false;
    }
    for (size_t i = 0U; i < kFaultCount; i++)
    {
        if (faultInjected(static_cast<InjectedFault>(i)))
        {
            return true;
        }
    }
    return false;
}

} // namespace PMCore
