// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_fault_registry.cpp
 * @brief Host tests for the fault catalogue, registry, actions and boot record
 */

#include <cstdio>
#include <cstring>

#include "core/boot_record.h"
#include "core/config_manager.h"
#include "core/fault_actions.h"
#include "core/fault_codes.h"
#include "core/fault_registry.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "host_test.h"
#include "nvs_flash.h"

using namespace PMCore;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
namespace
{

FaultRegistry &reg()
{
    return FaultRegistry::instance();
}

void reset()
{
    reg().resetForTest();
    test_stubs::timer::setTimeUs(0);
}

void atSeconds(int64_t seconds)
{
    test_stubs::timer::setTimeUs(seconds * 1000000);
}

} // namespace

// ---------------------------------------------------------------------------
// Catalogue
// ---------------------------------------------------------------------------

TEST(catalog_ids_round_trip_and_are_unique)
{
    for (size_t i = 0U; i < kFaultCodeCount; i++)
    {
        const FaultCode code = static_cast<FaultCode>(i);
        const FaultInfo &info = getFaultInfo(code);
        ASSERT_EQ(static_cast<size_t>(info.code), i);
        FaultCode parsed = FaultCode::COUNT;
        ASSERT_TRUE(faultCodeFromId(info.id, &parsed));
        ASSERT_EQ(static_cast<size_t>(parsed), i);
        for (size_t j = i + 1U; j < kFaultCodeCount; j++)
        {
            ASSERT_TRUE(std::strcmp(info.id, getFaultInfo(static_cast<FaultCode>(j)).id) != 0);
        }
    }
    FaultCode parsed = FaultCode::COUNT;
    ASSERT_TRUE(!faultCodeFromId("no_such_fault", &parsed));
    ASSERT_TRUE(!faultCodeFromId(nullptr, &parsed));
}

TEST(catalog_unknown_code_is_safe)
{
    const FaultInfo &info = getFaultInfo(FaultCode::COUNT);
    ASSERT_TRUE(std::strcmp(info.id, "unknown") == 0);
    ASSERT_TRUE(info.title != nullptr);
}

TEST(catalog_halting_critical_faults_offer_a_remedy)
{
    for (size_t i = 0U; i < kFaultCodeCount; i++)
    {
        const FaultInfo &info = getFaultInfo(static_cast<FaultCode>(i));
        if (info.halts_mining && (info.policy == FaultPolicy::LATCHED))
        {
            ASSERT_TRUE(info.actions[0] != FaultAction::NONE);
        }
    }
}

TEST(catalog_action_ids_round_trip)
{
    for (size_t i = 1U; i < kFaultActionCount; i++)
    {
        const FaultAction action = static_cast<FaultAction>(i);
        FaultAction parsed = FaultAction::NONE;
        ASSERT_TRUE(faultActionFromId(faultActionId(action), &parsed));
        ASSERT_EQ(static_cast<size_t>(parsed), i);
    }
    FaultAction parsed = FaultAction::NONE;
    ASSERT_TRUE(!faultActionFromId("none", &parsed));
    ASSERT_TRUE(!faultActionFromId("explode", &parsed));
}

TEST(reset_reasons_map_to_boot_faults)
{
    FaultCode code = FaultCode::COUNT;
    ASSERT_TRUE(faultFromResetReason(ESP_RST_PANIC, &code));
    ASSERT_EQ(code, FaultCode::SYSTEM_CRASH_RESET);
    ASSERT_TRUE(faultFromResetReason(ESP_RST_TASK_WDT, &code));
    ASSERT_EQ(code, FaultCode::SYSTEM_CRASH_RESET);
    ASSERT_TRUE(faultFromResetReason(ESP_RST_INT_WDT, &code));
    ASSERT_TRUE(faultFromResetReason(ESP_RST_BROWNOUT, &code));
    ASSERT_EQ(code, FaultCode::SYSTEM_BROWNOUT_RESET);
    ASSERT_TRUE(!faultFromResetReason(ESP_RST_POWERON, &code));
    ASSERT_TRUE(!faultFromResetReason(ESP_RST_SW, &code));
    ASSERT_TRUE(!faultFromResetReason(ESP_RST_DEEPSLEEP, &code));
    ASSERT_TRUE(std::strcmp(resetReasonName(ESP_RST_BROWNOUT), "brownout") == 0);
    ASSERT_TRUE(std::strcmp(resetReasonName(99), "unknown") == 0);
}

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------

TEST(raise_counts_rising_edges_only)
{
    reset();
    atSeconds(10);
    ASSERT_TRUE(reg().raise(FaultCode::POOL_CONNECT_FAILED, "dns"));
    atSeconds(11);
    ASSERT_TRUE(!reg().raise(FaultCode::POOL_CONNECT_FAILED, "dns"));
    FaultRecord record;
    ASSERT_TRUE(reg().getRecord(FaultCode::POOL_CONNECT_FAILED, &record));
    ASSERT_EQ(record.count, 1U);
    ASSERT_EQ(record.first_raised_s, 10U);
    ASSERT_EQ(record.last_raised_s, 11U);
    ASSERT_TRUE(record.active);
    ASSERT_TRUE(!record.latched); // AUTO_CLEAR

    ASSERT_TRUE(reg().clear(FaultCode::POOL_CONNECT_FAILED));
    ASSERT_TRUE(!reg().clear(FaultCode::POOL_CONNECT_FAILED));
    ASSERT_TRUE(reg().raise(FaultCode::POOL_CONNECT_FAILED));
    ASSERT_TRUE(reg().getRecord(FaultCode::POOL_CONNECT_FAILED, &record));
    ASSERT_EQ(record.count, 2U);
    ASSERT_EQ(record.first_raised_s, 10U);
}

TEST(generation_moves_on_edges_and_detail_changes_only)
{
    reset();
    const uint32_t g0 = reg().generation();
    reg().raise(FaultCode::WIFI_DISCONNECTED, "a");
    const uint32_t g1 = reg().generation();
    ASSERT_TRUE(g1 != g0);
    reg().raise(FaultCode::WIFI_DISCONNECTED, "a");
    ASSERT_EQ(reg().generation(), g1);
    reg().raise(FaultCode::WIFI_DISCONNECTED, "b");
    ASSERT_TRUE(reg().generation() != g1);
}

TEST(detail_is_truncated_and_terminated)
{
    reset();
    char long_detail[128];
    std::memset(long_detail, 'x', sizeof(long_detail) - 1U);
    long_detail[sizeof(long_detail) - 1U] = '\0';
    reg().raise(FaultCode::POOL_AUTH_REJECTED, long_detail);
    FaultRecord record;
    reg().getRecord(FaultCode::POOL_AUTH_REJECTED, &record);
    ASSERT_EQ(std::strlen(record.detail), kFaultDetailMaxChars - 1U);

    reg().clear(FaultCode::POOL_AUTH_REJECTED);
    reg().raise(FaultCode::POOL_AUTH_REJECTED, nullptr);
    reg().getRecord(FaultCode::POOL_AUTH_REJECTED, &record);
    ASSERT_EQ(record.detail[0], '\0');
}

TEST(latched_fault_stays_outstanding_until_acknowledged)
{
    reset();
    reg().raise(FaultCode::ASIC_MAINTENANCE_FAILED);
    reg().clear(FaultCode::ASIC_MAINTENANCE_FAILED);
    ASSERT_TRUE(!reg().isActive(FaultCode::ASIC_MAINTENANCE_FAILED));
    ASSERT_TRUE(reg().isOutstanding(FaultCode::ASIC_MAINTENANCE_FAILED));
    ASSERT_EQ(reg().acknowledge(FaultCode::ASIC_MAINTENANCE_FAILED), ESP_OK);
    ASSERT_TRUE(!reg().isOutstanding(FaultCode::ASIC_MAINTENANCE_FAILED));
    ASSERT_EQ(reg().acknowledge(FaultCode::ASIC_MAINTENANCE_FAILED), ESP_ERR_NOT_FOUND);
}

TEST(acknowledged_active_fault_unlatches_when_it_clears)
{
    reset();
    reg().raise(FaultCode::VR_POWER_GOOD_LOST);
    ASSERT_EQ(reg().acknowledge(FaultCode::VR_POWER_GOOD_LOST), ESP_OK);
    ASSERT_TRUE(reg().isOutstanding(FaultCode::VR_POWER_GOOD_LOST));
    ASSERT_EQ(reg().getSummary().unacknowledged_count, 0U);
    reg().clear(FaultCode::VR_POWER_GOOD_LOST);
    ASSERT_TRUE(!reg().isOutstanding(FaultCode::VR_POWER_GOOD_LOST));
}

TEST(halting_fault_cannot_be_acknowledged_while_active)
{
    reset();
    reg().raise(FaultCode::THERMAL_SHUTDOWN, "asic 96C");
    ASSERT_EQ(reg().acknowledge(FaultCode::THERMAL_SHUTDOWN), ESP_ERR_INVALID_STATE);
    reg().clear(FaultCode::THERMAL_SHUTDOWN);
    ASSERT_TRUE(reg().isOutstanding(FaultCode::THERMAL_SHUTDOWN));
    ASSERT_EQ(reg().acknowledge(FaultCode::THERMAL_SHUTDOWN), ESP_OK);
    ASSERT_TRUE(!reg().isOutstanding(FaultCode::THERMAL_SHUTDOWN));
}

TEST(unacknowledgeable_fault_is_refused)
{
    reset();
    reg().raise(FaultCode::SYSTEM_BOOT_FAILED, "wifi:init:ESP_FAIL");
    ASSERT_EQ(reg().acknowledge(FaultCode::SYSTEM_BOOT_FAILED), ESP_ERR_NOT_SUPPORTED);
    ASSERT_EQ(reg().acknowledgeAll(), 0U);
    ASSERT_TRUE(reg().isOutstanding(FaultCode::SYSTEM_BOOT_FAILED));
}

TEST(boot_scoped_fault_ends_on_acknowledge)
{
    reset();
    reg().raise(FaultCode::SYSTEM_CRASH_RESET, "panic");
    ASSERT_TRUE(reg().isActive(FaultCode::SYSTEM_CRASH_RESET));
    ASSERT_EQ(reg().acknowledge(FaultCode::SYSTEM_CRASH_RESET), ESP_OK);
    ASSERT_TRUE(!reg().isActive(FaultCode::SYSTEM_CRASH_RESET));
    ASSERT_TRUE(!reg().isOutstanding(FaultCode::SYSTEM_CRASH_RESET));
}

TEST(new_episode_resets_acknowledgement)
{
    reset();
    reg().raise(FaultCode::FAN_STALLED);
    reg().acknowledge(FaultCode::FAN_STALLED);
    reg().clear(FaultCode::FAN_STALLED);
    reg().raise(FaultCode::FAN_STALLED);
    FaultRecord record;
    reg().getRecord(FaultCode::FAN_STALLED, &record);
    ASSERT_TRUE(!record.acknowledged);
    ASSERT_EQ(reg().getSummary().unacknowledged_count, 1U);
}

TEST(collect_orders_by_severity_then_active_then_recency)
{
    reset();
    atSeconds(1);
    reg().raise(FaultCode::POOL_ON_FALLBACK);     // warning
    atSeconds(2);
    reg().raise(FaultCode::WIFI_AUTH_FAILED);     // error
    atSeconds(3);
    reg().raise(FaultCode::THERMAL_WARNING);      // warning, newer
    atSeconds(4);
    reg().raise(FaultCode::ASIC_MAINTENANCE_FAILED); // error, latched
    reg().clear(FaultCode::ASIC_MAINTENANCE_FAILED);

    FaultRecord out[8];
    const size_t n = reg().collect(FaultCollectFilter::OUTSTANDING, out, 8U);
    ASSERT_EQ(n, 4U);
    ASSERT_EQ(out[0].code, FaultCode::WIFI_AUTH_FAILED);        // error, active
    ASSERT_EQ(out[1].code, FaultCode::ASIC_MAINTENANCE_FAILED); // error, latched
    ASSERT_EQ(out[2].code, FaultCode::THERMAL_WARNING);         // warning, newer
    ASSERT_EQ(out[3].code, FaultCode::POOL_ON_FALLBACK);

    FaultRecord top[2];
    ASSERT_EQ(reg().collect(FaultCollectFilter::OUTSTANDING, top, 2U), 2U);
    ASSERT_EQ(top[0].code, FaultCode::WIFI_AUTH_FAILED);
    ASSERT_EQ(top[1].code, FaultCode::ASIC_MAINTENANCE_FAILED);
}

TEST(collect_filters)
{
    reset();
    reg().raise(FaultCode::WIFI_DISCONNECTED);
    reg().clear(FaultCode::WIFI_DISCONNECTED);  // auto-clear: history only
    reg().raise(FaultCode::FAN_STALLED);
    reg().acknowledge(FaultCode::FAN_STALLED);  // outstanding, acknowledged
    reg().raise(FaultCode::POOL_STALE_JOB);     // outstanding, unacknowledged

    FaultRecord out[8];
    ASSERT_EQ(reg().collect(FaultCollectFilter::HISTORY, out, 8U), 3U);
    ASSERT_EQ(reg().collect(FaultCollectFilter::OUTSTANDING, out, 8U), 2U);
    ASSERT_EQ(reg().collect(FaultCollectFilter::OUTSTANDING_UNACKNOWLEDGED, out, 8U), 1U);
    ASSERT_EQ(out[0].code, FaultCode::POOL_STALE_JOB);
}

TEST(summary_reports_worst_and_halting_fault)
{
    reset();
    FaultSummary summary = reg().getSummary();
    ASSERT_TRUE(!summary.any_outstanding);
    ASSERT_EQ(summary.top_code, FaultCode::COUNT);

    reg().raise(FaultCode::POOL_ON_FALLBACK);
    reg().raise(FaultCode::THERMAL_SHUTDOWN);
    summary = reg().getSummary();
    ASSERT_TRUE(summary.any_outstanding);
    ASSERT_EQ(summary.worst_severity, FaultSeverity::CRITICAL);
    ASSERT_TRUE(summary.mining_halted);
    ASSERT_EQ(summary.halt_code, FaultCode::THERMAL_SHUTDOWN);
    ASSERT_EQ(summary.top_code, FaultCode::THERMAL_SHUTDOWN);
    ASSERT_EQ(summary.active_count, 2U);
    ASSERT_EQ(summary.outstanding_count, 2U);

    reg().clear(FaultCode::THERMAL_SHUTDOWN);
    summary = reg().getSummary();
    ASSERT_TRUE(!summary.mining_halted); // latched, but no longer stopping anything
    ASSERT_EQ(summary.top_code, FaultCode::THERMAL_SHUTDOWN);
    ASSERT_EQ(summary.active_count, 1U);
}

TEST(set_follows_condition)
{
    reset();
    reg().set(FaultCode::POWER_BUDGET_THROTTLED, true, "90% of 15W");
    ASSERT_TRUE(reg().isActive(FaultCode::POWER_BUDGET_THROTTLED));
    reg().set(FaultCode::POWER_BUDGET_THROTTLED, false);
    ASSERT_TRUE(!reg().isActive(FaultCode::POWER_BUDGET_THROTTLED));
}

TEST(only_critical_persist_faults_queue_a_persist)
{
    reset();
    FaultCode code = FaultCode::COUNT;
    char detail[kFaultDetailMaxChars];
    reg().raise(FaultCode::POOL_CONNECT_FAILED);
    ASSERT_TRUE(!reg().takePendingPersist(&code, detail, sizeof(detail)));
    reg().raise(FaultCode::THERMAL_SHUTDOWN, "asic 97C");
    ASSERT_TRUE(reg().takePendingPersist(&code, detail, sizeof(detail)));
    ASSERT_EQ(code, FaultCode::THERMAL_SHUTDOWN);
    ASSERT_TRUE(std::strcmp(detail, "asic 97C") == 0);
    ASSERT_TRUE(!reg().takePendingPersist(&code, detail, sizeof(detail)));
}

TEST(invalid_codes_are_ignored)
{
    reset();
    ASSERT_TRUE(!reg().raise(FaultCode::COUNT));
    ASSERT_TRUE(!reg().clear(FaultCode::COUNT));
    ASSERT_TRUE(!reg().isActive(FaultCode::COUNT));
    ASSERT_EQ(reg().acknowledge(FaultCode::COUNT), ESP_ERR_INVALID_ARG);
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

namespace
{
int g_reboot_calls = 0;
esp_err_t fakeReboot(void *ctx)
{
    g_reboot_calls += *static_cast<int *>(ctx);
    return ESP_OK;
}
} // namespace

TEST(actions_dispatch_only_when_registered)
{
    ASSERT_TRUE(!isFaultActionAvailable(FaultAction::RESTART_MINING));
    ASSERT_EQ(runFaultAction(FaultAction::RESTART_MINING), ESP_ERR_NOT_SUPPORTED);

    static int increment = 1;
    ASSERT_TRUE(registerFaultActionHandler(FaultAction::REBOOT, fakeReboot, &increment));
    ASSERT_TRUE(isFaultActionAvailable(FaultAction::REBOOT));
    ASSERT_EQ(runFaultAction(FaultAction::REBOOT), ESP_OK);
    ASSERT_EQ(g_reboot_calls, 1);

    // Web-only navigation is always "available" and never dispatched.
    ASSERT_TRUE(isFaultActionAvailable(FaultAction::OPEN_POOL_SETTINGS));
    ASSERT_TRUE(!registerFaultActionHandler(FaultAction::OPEN_POOL_SETTINGS, fakeReboot, nullptr));
    ASSERT_TRUE(!registerFaultActionHandler(FaultAction::NONE, fakeReboot, nullptr));
    ASSERT_EQ(runFaultAction(FaultAction::NONE), ESP_ERR_NOT_SUPPORTED);
}

// ---------------------------------------------------------------------------
// Boot record
// ---------------------------------------------------------------------------

TEST(boot_record_counts_consecutive_abnormal_resets)
{
    reset();
    bootRecordInvalidateForTest();
    test_stubs::system::resetReason() = ESP_RST_POWERON;
    bootRecordBegin();
    ASSERT_EQ(bootRecordGetInfo().boot_seq, 1U);
    ASSERT_EQ(bootRecordGetInfo().consecutive_abnormal, 0U);
    ASSERT_TRUE(!reg().isOutstanding(FaultCode::SYSTEM_CRASH_RESET));

    test_stubs::system::resetReason() = ESP_RST_PANIC;
    bootRecordBegin();
    test_stubs::system::resetReason() = ESP_RST_TASK_WDT;
    bootRecordBegin();
    ASSERT_EQ(bootRecordGetInfo().boot_seq, 3U);
    ASSERT_EQ(bootRecordGetInfo().consecutive_abnormal, 2U);
    ASSERT_TRUE(reg().isActive(FaultCode::SYSTEM_CRASH_RESET));

    bootRecordMarkStable();
    test_stubs::system::resetReason() = ESP_RST_PANIC;
    bootRecordBegin();
    ASSERT_EQ(bootRecordGetInfo().consecutive_abnormal, 1U);

    test_stubs::system::resetReason() = ESP_RST_SW;
    bootRecordBegin();
    ASSERT_EQ(bootRecordGetInfo().consecutive_abnormal, 0U);

    // A power-on wipes the record even if the RTC contents still look valid.
    test_stubs::system::resetReason() = ESP_RST_POWERON;
    bootRecordBegin();
    ASSERT_EQ(bootRecordGetInfo().boot_seq, 1U);
}

// Boot-loop guard: 3 abnormal resets in a row hold hashing, 5 go to safe mode.
TEST(boot_loop_action_holds_at_three_and_enters_safe_mode_at_five)
{
    ASSERT_TRUE(bootLoopAction(0U) == BootLoopAction::NONE);
    ASSERT_TRUE(bootLoopAction(2U) == BootLoopAction::NONE);
    ASSERT_TRUE(bootLoopAction(3U) == BootLoopAction::HOLD_HASHING);
    ASSERT_TRUE(bootLoopAction(4U) == BootLoopAction::HOLD_HASHING);
    ASSERT_TRUE(bootLoopAction(5U) == BootLoopAction::SAFE_MODE);
    ASSERT_TRUE(bootLoopAction(255U) == BootLoopAction::SAFE_MODE);
}

TEST(boot_record_brownout_raises_brownout_fault)
{
    reset();
    bootRecordInvalidateForTest();
    test_stubs::system::resetReason() = ESP_RST_BROWNOUT;
    bootRecordBegin();
    ASSERT_TRUE(reg().isActive(FaultCode::SYSTEM_BROWNOUT_RESET));
    ASSERT_TRUE(!reg().isActive(FaultCode::SYSTEM_CRASH_RESET));
}

TEST(boot_record_reports_a_failed_factory_reset_once)
{
    reset();
    bootRecordInvalidateForTest();
    test_stubs::system::resetReason() = ESP_RST_POWERON;
    bootRecordBegin();
    ASSERT_TRUE(!reg().isOutstanding(FaultCode::SYSTEM_FACTORY_RESET_FAILED));

    // The reset could not erase NVS and restarts anyway (esp_restart: ESP_RST_SW).
    bootRecordMarkFactoryResetFailed();
    reset();
    test_stubs::system::resetReason() = ESP_RST_SW;
    bootRecordBegin();
    ASSERT_TRUE(reg().isOutstanding(FaultCode::SYSTEM_FACTORY_RESET_FAILED));

    // Reported once: the boot after that is clean.
    reset();
    bootRecordBegin();
    ASSERT_TRUE(!reg().isOutstanding(FaultCode::SYSTEM_FACTORY_RESET_FAILED));

    // A power-on wipes the flag with the rest of the RTC record.
    bootRecordMarkFactoryResetFailed();
    reset();
    test_stubs::system::resetReason() = ESP_RST_POWERON;
    bootRecordBegin();
    ASSERT_TRUE(!reg().isOutstanding(FaultCode::SYSTEM_FACTORY_RESET_FAILED));
}

TEST(boot_record_persists_last_critical_across_boots)
{
    reset();
    // The real ConfigManager over the in-memory NVS stub (test/stubs/nvs.h).
    test_stubs::nvs::state().entries.clear();
    ASSERT_EQ(ConfigManager::instance().initialize("pm_miner"), ESP_OK);
    bootRecordInvalidateForTest();
    test_stubs::system::resetReason() = ESP_RST_POWERON;
    bootRecordBegin();
    bootRecordOnConfigReady(ConfigManager::instance());
    ASSERT_EQ(bootRecordGetInfo().boot_count, 1U);
    ASSERT_TRUE(!reg().isOutstanding(FaultCode::SYSTEM_PREVIOUS_CRITICAL));

    atSeconds(500);
    reg().raise(FaultCode::THERMAL_SHUTDOWN, "asic 97C");
    bootRecordServicePersist(ConfigManager::instance());
    ASSERT_TRUE(test_stubs::nvs::contains("flt_last"));

    // Next boot (after a power-cycle).
    reset();
    bootRecordBegin();
    bootRecordOnConfigReady(ConfigManager::instance());
    ASSERT_EQ(bootRecordGetInfo().boot_count, 2U);
    FaultRecord record;
    ASSERT_TRUE(reg().getRecord(FaultCode::SYSTEM_PREVIOUS_CRITICAL, &record));
    ASSERT_TRUE(std::strstr(record.detail, "thermal_shutdown") != nullptr);
    ASSERT_TRUE(std::strstr(record.detail, "500") != nullptr);
    ASSERT_TRUE(!test_stubs::nvs::contains("flt_last")); // reported once

    // And not again on the boot after that.
    reset();
    bootRecordBegin();
    bootRecordOnConfigReady(ConfigManager::instance());
    ASSERT_TRUE(!reg().isOutstanding(FaultCode::SYSTEM_PREVIOUS_CRITICAL));
}

// The record holds the catalog id, not the FaultCode number: removing a code would rename a fault
// saved by an older firmware. A record in the old 56-byte numeric layout is dropped unread instead
// of being reported under a wrong name.
TEST(boot_record_drops_a_last_critical_in_the_old_numeric_layout)
{
    reset();
    test_stubs::nvs::state().entries.clear();
    ASSERT_EQ(ConfigManager::instance().initialize("pm_miner"), ESP_OK);
    uint8_t old_layout[56] = {};
    old_layout[0] = 3U; // a FaultCode number
    ASSERT_EQ(ConfigManager::instance().setBlob("flt_last", old_layout, sizeof(old_layout)), ESP_OK);

    bootRecordInvalidateForTest();
    test_stubs::system::resetReason() = ESP_RST_POWERON;
    bootRecordBegin();
    bootRecordOnConfigReady(ConfigManager::instance());
    ASSERT_TRUE(!reg().isOutstanding(FaultCode::SYSTEM_PREVIOUS_CRITICAL));
    ASSERT_TRUE(!test_stubs::nvs::contains("flt_last"));
}

TEST(every_fault_id_fits_the_persisted_id_field)
{
    for (size_t i = 0U; i < kFaultCodeCount; i++)
    {
        const char *id = getFaultInfo(static_cast<FaultCode>(i)).id;
        ASSERT_TRUE(id != nullptr);
        ASSERT_TRUE(std::strlen(id) < kFaultIdMaxChars);
    }
}

PM_HOST_TEST_MAIN()
