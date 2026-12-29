// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_asic_health_monitor.cpp
 * @brief Host tests for AsicHealthMonitor
 *
 * Pins how the ASIC health ladder is run against the chain: the 5 s tick, 5 consecutive
 * command timeouts and 3 failed frequency changes each ask for one L1 re-init (only taken
 * while mining), dropped results clear after a quiet minute, hardware errors are summed over
 * the chain, "Restart mining" clears the recovery faults and the reboot count, and a failed
 * re-init raises asic_maintenance_failed.
 */

#include "mining/asic_health_monitor.h"

#include "core/boot_record.h"
#include "core/fault_registry.h"
#include "host_test.h"

#include <cstring>

using PMCore::AsicHealthAction;
using PMCore::FaultCode;
using PMMining::AsicHealthMonitor;

namespace
{

class FakeAsic : public PMAsic::IAsicDriver
{
  public:
    uint64_t hashrate = 500000000000ULL;
    uint64_t nominal = 500000000000ULL;
    uint32_t hw_errors = 0U;
    uint32_t consecutive_timeouts = 0U;
    bool stopped = false;
    bool hasStoppedHashing() const override
    {
        return stopped;
    }
    uint32_t results_dropped = 0U;
    bool soft_reset_recovers = true;

    const char *getName() const override
    {
        return "asic0";
    }
    esp_err_t initialize() override
    {
        return ESP_OK;
    }
    esp_err_t start() override
    {
        return ESP_OK;
    }
    esp_err_t stop() override
    {
        return ESP_OK;
    }
    bool isRunning() const override
    {
        return true;
    }
    esp_err_t setFrequency(uint32_t) override
    {
        return ESP_OK;
    }
    uint32_t getFrequency() const override
    {
        return 500U;
    }
    esp_err_t submitWork(const PMAsic::MiningWork *) override
    {
        return ESP_OK;
    }
    esp_err_t pollResults(PMAsic::MiningResult *, uint32_t) override
    {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t flushWork() override
    {
        return ESP_OK;
    }
    PMAsic::AsicStatus getStatus() const override
    {
        return PMAsic::AsicStatus::MINING;
    }
    uint64_t getHashrate() const override
    {
        return hashrate;
    }
    uint64_t getNominalHashrate() const override
    {
        return nominal;
    }
    bool getTransportHealth(TransportHealth *out) const override
    {
        out->command_timeouts = consecutive_timeouts;
        out->consecutive_timeouts = consecutive_timeouts;
        out->results_dropped = results_dropped;
        return true;
    }
    bool softResetRecoversDegradedState() const override
    {
        return soft_reset_recovers;
    }
    esp_err_t getStatistics(PMAsic::AsicStats *stats) const override
    {
        stats->hardware_errors = hw_errors;
        return ESP_OK;
    }
    float getChipTemperature(uint8_t) const override
    {
        return 55.0f;
    }
    uint8_t getChipCount() const override
    {
        return 1U;
    }
    const char *getChipModel() const override
    {
        return "FAKE";
    }
    const char *getDriverVersion() const override
    {
        return "1.0";
    }
    const char *getHardwareRevision() const override
    {
        return "A";
    }
    esp_err_t selfTest() override
    {
        return ESP_OK;
    }
    esp_err_t reset() override
    {
        return ESP_OK;
    }
};

PMCore::FaultRegistry &reg()
{
    return PMCore::FaultRegistry::instance();
}

PMCore::AsicHealthSample sampleAt(uint32_t now_s, bool mining, uint32_t valid_nonces)
{
    PMCore::AsicHealthSample sample = {};
    sample.now_s = now_s;
    sample.mining = mining;
    sample.valid_nonces = valid_nonces;
    return sample;
}

AsicHealthAction tick(AsicHealthMonitor *monitor, FakeAsic *asic, uint32_t now_s, bool mining,
                      bool restart = false)
{
    PMAsic::IAsicDriver *chain[1] = {asic};
    return monitor->evaluate(sampleAt(now_s, mining, now_s), restart, chain, 1U);
}

void fresh()
{
    reg().resetForTest();
    PMCore::bootRecordInvalidateForTest();
    PMCore::bootRecordBegin();
}

} // namespace

TEST(thresholds_are_the_coordinators)
{
    ASSERT_EQ(AsicHealthMonitor::kTickMs, 5000U);
    ASSERT_EQ(AsicHealthMonitor::kFreqFailuresBeforeReinit, 3U);
    ASSERT_EQ(AsicHealthMonitor::kCmdTimeoutsBeforeReinit, 5U);
    ASSERT_EQ(AsicHealthMonitor::kResultsDroppedClearS, 60U);
}

TEST(the_tick_comes_every_five_seconds)
{
    AsicHealthMonitor monitor;
    ASSERT_TRUE(!monitor.tickDue(4999U));
    ASSERT_TRUE(monitor.tickDue(5000U));
    ASSERT_TRUE(!monitor.tickDue(9999U));
    ASSERT_TRUE(monitor.tickDue(10000U));
    ASSERT_TRUE(!monitor.tickDue(10001U));
}

TEST(five_command_timeouts_in_a_row_ask_for_one_reinit)
{
    fresh();
    AsicHealthMonitor monitor;
    FakeAsic asic;
    asic.consecutive_timeouts = 4U;
    ASSERT_TRUE(tick(&monitor, &asic, 10U, true) == AsicHealthAction::NONE);
    ASSERT_TRUE(!reg().isActive(FaultCode::ASIC_COMMAND_TIMEOUTS));

    asic.consecutive_timeouts = 5U;
    // Raised this tick; the re-init request is taken on the next one.
    ASSERT_TRUE(tick(&monitor, &asic, 15U, true) == AsicHealthAction::NONE);
    ASSERT_TRUE(reg().isActive(FaultCode::ASIC_COMMAND_TIMEOUTS));
    PMCore::FaultRecord record = {};
    ASSERT_TRUE(reg().getRecord(FaultCode::ASIC_COMMAND_TIMEOUTS, &record));
    ASSERT_EQ(std::strcmp(record.detail, "5 in a row"), 0);

    ASSERT_TRUE(tick(&monitor, &asic, 20U, true) == AsicHealthAction::REINIT);
    // Still timing out but already reported: no second request.
    ASSERT_TRUE(tick(&monitor, &asic, 25U, true) == AsicHealthAction::NONE);

    asic.consecutive_timeouts = 0U;
    (void)tick(&monitor, &asic, 30U, true);
    ASSERT_TRUE(!reg().isActive(FaultCode::ASIC_COMMAND_TIMEOUTS));
}

// bitcube-3: a chip that stopped hashing was found only by the ladder's windows, 10-16 minutes
// later.
TEST(a_chip_that_stops_hashing_is_reinitialised_at_once)
{
    fresh();
    AsicHealthMonitor monitor;
    FakeAsic asic;
    ASSERT_TRUE(tick(&monitor, &asic, 100U, true) == AsicHealthAction::NONE);
    asic.stopped = true;
    ASSERT_TRUE(tick(&monitor, &asic, 105U, true) == AsicHealthAction::REINIT);
    ASSERT_TRUE(tick(&monitor, &asic, 110U, true) == AsicHealthAction::NONE); // once per stop
    asic.stopped = false;
    ASSERT_TRUE(tick(&monitor, &asic, 115U, true) == AsicHealthAction::NONE);
    asic.stopped = true; // it ran for five minutes: a new stop
    ASSERT_TRUE(tick(&monitor, &asic, 420U, true) == AsicHealthAction::REINIT);
    ASSERT_EQ(monitor.stoppedChipRestarts(), 2U);
}

TEST(a_chip_reinits_do_not_bring_back_is_left_to_the_ladder)
{
    fresh();
    AsicHealthMonitor monitor;
    FakeAsic asic;
    uint32_t reinits = 0U;
    for (uint32_t stop = 0U; stop < 6U; stop++)
    {
        asic.stopped = true;
        reinits += (tick(&monitor, &asic, 100U + (stop * 40U), true) == AsicHealthAction::REINIT) ? 1U : 0U;
        asic.stopped = false; // the re-init restarts the driver's clock
        (void)tick(&monitor, &asic, 105U + (stop * 40U), true);
    }
    ASSERT_EQ(reinits, AsicHealthMonitor::kStoppedReinits);

    asic.stopped = true;
    ASSERT_TRUE(tick(&monitor, &asic, 900U, false) == AsicHealthAction::NONE); // not mining
}

TEST(a_reinit_request_waits_for_mining)
{
    fresh();
    AsicHealthMonitor monitor;
    FakeAsic asic;
    for (uint32_t i = 0U; i < 3U; i++)
    {
        monitor.noteFrequencyChange(500U, ESP_FAIL);
    }
    ASSERT_TRUE(tick(&monitor, &asic, 10U, false) == AsicHealthAction::NONE);
    ASSERT_TRUE(tick(&monitor, &asic, 15U, true) == AsicHealthAction::REINIT);
    ASSERT_TRUE(tick(&monitor, &asic, 20U, true) == AsicHealthAction::NONE);
}

TEST(three_failed_frequency_changes_in_a_row_ask_for_a_reinit)
{
    fresh();
    AsicHealthMonitor monitor;
    FakeAsic asic;
    monitor.noteFrequencyChange(620U, ESP_FAIL);
    monitor.noteFrequencyChange(620U, ESP_FAIL);
    ASSERT_TRUE(reg().isActive(FaultCode::ASIC_FREQUENCY_SET_FAILED));
    PMCore::FaultRecord record = {};
    ASSERT_TRUE(reg().getRecord(FaultCode::ASIC_FREQUENCY_SET_FAILED, &record));
    ASSERT_TRUE(std::strncmp(record.detail, "620 MHz: ", 9U) == 0);
    ASSERT_TRUE(std::strstr(record.detail, ", try 2") != nullptr);
    // A success in between starts the count again.
    monitor.noteFrequencyChange(620U, ESP_OK);
    ASSERT_TRUE(!reg().isActive(FaultCode::ASIC_FREQUENCY_SET_FAILED));
    monitor.noteFrequencyChange(620U, ESP_FAIL);
    monitor.noteFrequencyChange(620U, ESP_FAIL);
    ASSERT_TRUE(tick(&monitor, &asic, 10U, true) == AsicHealthAction::NONE);
    monitor.noteFrequencyChange(620U, ESP_FAIL);
    ASSERT_TRUE(tick(&monitor, &asic, 15U, true) == AsicHealthAction::REINIT);
    // The count restarted after the request.
    monitor.noteFrequencyChange(620U, ESP_FAIL);
    ASSERT_TRUE(reg().getRecord(FaultCode::ASIC_FREQUENCY_SET_FAILED, &record));
    ASSERT_TRUE(std::strstr(record.detail, ", try 1") != nullptr);
}

TEST(dropped_results_clear_after_a_quiet_minute)
{
    fresh();
    AsicHealthMonitor monitor;
    FakeAsic asic;
    asic.results_dropped = 3U;
    (void)tick(&monitor, &asic, 100U, true);
    ASSERT_TRUE(reg().isActive(FaultCode::ASIC_RESULTS_DROPPED));
    PMCore::FaultRecord record = {};
    ASSERT_TRUE(reg().getRecord(FaultCode::ASIC_RESULTS_DROPPED, &record));
    ASSERT_EQ(std::strcmp(record.detail, "3 since boot"), 0);

    (void)tick(&monitor, &asic, 159U, true);
    ASSERT_TRUE(reg().isActive(FaultCode::ASIC_RESULTS_DROPPED));
    (void)tick(&monitor, &asic, 160U, true);
    ASSERT_TRUE(!reg().isActive(FaultCode::ASIC_RESULTS_DROPPED));

    // A new drop raises it again and restarts the minute.
    asic.results_dropped = 4U;
    (void)tick(&monitor, &asic, 200U, true);
    ASSERT_TRUE(reg().isActive(FaultCode::ASIC_RESULTS_DROPPED));
    (void)tick(&monitor, &asic, 259U, true);
    ASSERT_TRUE(reg().isActive(FaultCode::ASIC_RESULTS_DROPPED));
}

TEST(hardware_errors_are_summed_over_the_chain)
{
    fresh();
    AsicHealthMonitor monitor;
    ASSERT_EQ(monitor.hardwareErrorCount(), 0U);
    ASSERT_EQ(monitor.hardwareErrorPct(), -1);
    FakeAsic a;
    FakeAsic b;
    a.hw_errors = 7U;
    b.hw_errors = 5U;
    PMAsic::IAsicDriver *chain[3] = {&a, nullptr, &b};
    (void)monitor.evaluate(sampleAt(10U, true, 10U), false, chain, 3U);
    ASSERT_EQ(monitor.hardwareErrorCount(), 12U);
}

TEST(restart_mining_clears_the_recovery_faults_and_the_reboot_count)
{
    fresh();
    PMCore::bootRecordNoteRecoveryReboot();
    ASSERT_EQ(PMCore::bootRecordRecoveryReboots(), 1U);
    AsicHealthMonitor monitor;
    monitor.reportLatch();
    ASSERT_TRUE(reg().isActive(FaultCode::ASIC_RECOVERY_EXHAUSTED));
    monitor.noteReinitResult(ESP_FAIL, "maintenance", 30000U);
    ASSERT_TRUE(reg().isActive(FaultCode::ASIC_MAINTENANCE_FAILED));

    FakeAsic asic;
    (void)tick(&monitor, &asic, 40U, true, true);
    ASSERT_TRUE(!reg().isActive(FaultCode::ASIC_RECOVERY_EXHAUSTED));
    ASSERT_TRUE(!reg().isActive(FaultCode::ASIC_MAINTENANCE_FAILED));
    ASSERT_EQ(PMCore::bootRecordRecoveryReboots(), 0U);
}

TEST(a_failed_reinit_names_the_path)
{
    fresh();
    AsicHealthMonitor monitor;
    monitor.noteReinitResult(ESP_OK, "recovery", 10000U);
    ASSERT_TRUE(!reg().isActive(FaultCode::ASIC_MAINTENANCE_FAILED));
    monitor.noteReinitResult(ESP_FAIL, "PGOOD recovery", 20000U);
    PMCore::FaultRecord record = {};
    ASSERT_TRUE(reg().getRecord(FaultCode::ASIC_MAINTENANCE_FAILED, &record));
    ASSERT_TRUE(std::strncmp(record.detail, "PGOOD recovery: ", 16U) == 0);
}

TEST(a_reinit_outside_the_ladder_is_logged_as_l1_or_l2)
{
    const AsicHealthMonitor monitor;
    ASSERT_EQ(monitor.reinitLevel(false), 1U);
    ASSERT_EQ(monitor.reinitLevel(true), 2U);
}

PM_HOST_TEST_MAIN()
