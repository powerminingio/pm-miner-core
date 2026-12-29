// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file device_state.cpp
 * @brief Startup phase and wall clock (device_state.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/device_state.h"
#include "gateway/timezone_service_parse.h"
#include "core/fault_registry.h"
#include "helpers/format/bounded_copy.h"
#include "mining/mining_coordinator.h"
#include "wifi/wifi_manager.h"
#include <ctime>
#include <sys/time.h>

namespace PMGateway
{

StartupPhase resolveStartupPhase(PMWifi::WiFiManager *wifi,
                                 PMMining::MiningCoordinator *coordinator)
{
    if (wifi != nullptr && wifi->isProvisioningAPActive())
    {
        return StartupPhase::SETUP_QR;
    }

    // A fault that stops hashing is the real reason nothing is happening; without
    // this the UI would say "starting_mining" forever after a thermal shutdown.
    const PMCore::FaultSummary faults = PMCore::FaultRegistry::instance().getSummary();
    if (faults.mining_halted)
    {
        if (faults.halt_code == PMCore::FaultCode::SYSTEM_SAFE_MODE)
        {
            return StartupPhase::SAFE_MODE;
        }
        // Resumes on its own once the board has cooled.
        return (faults.halt_code == PMCore::FaultCode::THERMAL_SHUTDOWN)
                   ? StartupPhase::THERMAL_COOLDOWN
                   : StartupPhase::MINING_HALTED;
    }

    PMWifi::WiFiState wifi_state = PMWifi::WiFiState::NOT_INITIALIZED;
    if (wifi != nullptr)
    {
        wifi_state = wifi->getState();
    }

    if (wifi_state == PMWifi::WiFiState::CONNECTED)
    {
        return StartupPhase::WIFI_CONNECTED;
    }
    if (wifi_state != PMWifi::WiFiState::GOT_IP)
    {
        return StartupPhase::CONNECTING_WIFI;
    }

    // Below the provisioning check above on purpose: a no-credentials boot
    // should still show the setup QR, which is the more useful message. This
    // only surfaces on a runtime network drop.
    if (coordinator != nullptr && coordinator->isHashPowerGated())
    {
        return StartupPhase::HASH_PAUSED;
    }

    if (coordinator == nullptr || !coordinator->isRunning())
    {
        return StartupPhase::STARTING_MINING;
    }

    return StartupPhase::READY;
}

// noinline: keeps its two struct tm out of the callers' frames.
__attribute__((noinline)) void readClockState(ClockState *out)
{
    if (out == nullptr)
    {
        return;
    }

    struct timeval tv = {};
    if (gettimeofday(&tv, nullptr) != 0)
    {
        return;
    }

    const time_t now_s = tv.tv_sec;
    if (now_s <= 0)
    {
        return;
    }

    struct tm local_tm = {};
    struct tm utc_tm = {};
#if defined(_WIN32)
    if (localtime_s(&local_tm, &now_s) != 0)
    {
        return;
    }
    if (gmtime_s(&utc_tm, &now_s) != 0)
    {
        return;
    }
#else
    if (localtime_r(&now_s, &local_tm) == nullptr)
    {
        return;
    }
    if (gmtime_r(&now_s, &utc_tm) == nullptr)
    {
        return;
    }
#endif

    if ((local_tm.tm_year + 1900) < 2024)
    {
        return;
    }

    out->local_valid = true;
    out->epoch_s = static_cast<uint64_t>(now_s);
    out->subsecond_ms = static_cast<uint16_t>(tv.tv_usec / 1000);
    out->utc_offset_min = computeUtcOffsetMinutes(local_tm, utc_tm);
    char tz_buf[kTimeZoneLabelMaxChars] = {};
    if (std::strftime(tz_buf, sizeof(tz_buf), "%Z", &local_tm) > 0U)
    {
        PMHelpers::copyBounded(out->tz_label, sizeof(out->tz_label), tz_buf);
    }
}

} // namespace PMGateway
