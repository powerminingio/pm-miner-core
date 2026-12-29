// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_asic_command_queue.cpp
 * @brief Host tests for AsicCommandQueue lifecycle, timeout accounting and task slot
 *
 * A degraded boot gates the rail before the chain is ever initialised, and the coordinator still
 * flushes work on a connectivity change; calls on a never-initialised queue must return
 * ESP_ERR_INVALID_STATE instead of asserting in xQueueReceive.
 *
 * stop() must not force-delete a processor task that can still exit: a task killed holding the UART
 * bus or a driver lock leaves it taken and the restart hangs. The task exits itself between
 * commands, and a force delete leaves the driver alone.
 */

#include "asic_command_queue.h"
#include "host_test.h"
#include "fakes/fake_asic_driver.h"

#include <atomic>
#include <chrono>
#include <thread>

using namespace PMAsic;

namespace
{

/// The shared fake plus knobs for the dispatch queries the queue forwards.
class FakeAsic : public PMTestFakes::FakeAsicDriver
{
  public:
    FakeAsic()
    {
        frequency_mhz = 0U;
    }

    bool wantsHostWorkQueue() const override
    {
        return wants_host_work_queue;
    }
    bool wantsFlushOnJobChange() const override
    {
        return wants_flush_on_job_change;
    }
    bool wantsPeriodicVersionMaskRefresh() const override
    {
        return wants_mask_refresh;
    }
    bool supportsHitDifficultyAutotune() const override
    {
        return supports_autotune;
    }
    bool wantsHostWorkRotation() const override
    {
        return wants_rotation;
    }
    uint32_t getResultPollPeriodMs() const override
    {
        return result_poll_period_ms;
    }

    void bindStopRequest(const std::atomic<bool> *stop_requested) override
    {
        bound_stop_request = stop_requested;
        binds++;
    }
    bool hasHardwareReset() const override
    {
        return has_hardware_reset;
    }
    esp_err_t preparePinsBeforePower() override
    {
        pin_preparations++;
        return ESP_OK;
    }
    uint32_t getClockTuneStepMhz() const override
    {
        return 6U;
    }
    uint8_t getChipLaneCounts(uint8_t chip_index, uint8_t *groups_per_lane,
                              uint8_t max_lanes) const override
    {
        (void)chip_index;
        groups_per_lane[0] = 14U;
        return (max_lanes > 0U) ? 1U : 0U;
    }

    bool has_hardware_reset = true;
    int pin_preparations = 0;
    bool wants_host_work_queue = true;
    bool wants_flush_on_job_change = true;
    bool wants_mask_refresh = true;
    bool supports_autotune = true;
    bool wants_rotation = true;
    uint32_t result_poll_period_ms = 0U;
    const std::atomic<bool> *bound_stop_request = nullptr;
    int binds = 0;
};

/// A reset() that holds the processor task (a real thread here) until released.
class SlowResetAsic : public FakeAsic
{
  public:
    esp_err_t reset() override
    {
        in_reset.store(true);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!release.load() && (std::chrono::steady_clock::now() < deadline))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return FakeAsic::reset();
    }

    std::atomic<bool> in_reset{false};
    std::atomic<bool> release{false};
};

TickType_t totalDelayTicks()
{
    TickType_t total = 0U;
    for (TickType_t ticks : test_stubs::freertos::delayState().delays)
    {
        total += ticks;
    }
    return total;
}

void resetStubs()
{
    test_stubs::freertos::resetTasks();
    test_stubs::freertos::resetDelays();
}

IAsicDriver::TransportHealth health(const AsicCommandQueue &queue)
{
    IAsicDriver::TransportHealth out = {};
    if (!queue.getTransportHealth(&out))
    {
        throw 1;
    }
    return out;
}

} // namespace

TEST(dispatch_capabilities_forward_to_the_wrapped_driver)
{
    resetStubs();
    FakeAsic asic;
    asic.wants_host_work_queue = false;
    asic.wants_flush_on_job_change = false;
    asic.wants_mask_refresh = false;
    asic.supports_autotune = false;
    asic.wants_rotation = false;
    asic.result_poll_period_ms = 1U;

    // The coordinator only ever sees the decorator, so a query swallowed here
    // would silently turn a direct-dispatch chip back into the default model.
    AsicCommandQueue queue(&asic);
    ASSERT_TRUE(!queue.wantsHostWorkQueue());
    ASSERT_TRUE(!queue.wantsFlushOnJobChange());
    ASSERT_TRUE(!queue.wantsPeriodicVersionMaskRefresh());
    ASSERT_TRUE(!queue.supportsHitDifficultyAutotune());
    ASSERT_TRUE(!queue.wantsHostWorkRotation());
    ASSERT_EQ(queue.getResultPollPeriodMs(), 1U);
}

// The registry holds the queue, so an unforwarded query would reach the interface's no-op default:
// the boot's MODE-pin parking would do nothing and trip the SiC450's OV fault.
TEST(power_sequencing_queries_forward_to_the_wrapped_driver)
{
    resetStubs();
    FakeAsic asic;
    asic.has_hardware_reset = false;
    AsicCommandQueue queue(&asic);
    ASSERT_TRUE(!queue.hasHardwareReset());
    ASSERT_EQ(queue.preparePinsBeforePower(), ESP_OK);
    ASSERT_EQ(asic.pin_preparations, 1);
}

// The gateway reads the A3197 lane histogram through the queue; the interface default
// would report no lanes at all.
TEST(lane_counts_forward_to_the_wrapped_driver)
{
    resetStubs();
    FakeAsic asic;
    AsicCommandQueue queue(&asic);
    uint8_t lanes[4] = {};
    ASSERT_EQ(queue.getChipLaneCounts(0U, lanes, 4U), 1U);
    ASSERT_EQ(lanes[0], 14U);
    ASSERT_EQ(queue.getChipLaneCounts(1U, lanes, 4U), 0U); // past the chip count
}

// Without the forward the coordinator sees the interface's 0 and the fan tune never runs.
TEST(the_clock_tune_step_forwards_to_the_wrapped_driver)
{
    resetStubs();
    FakeAsic asic;
    AsicCommandQueue queue(&asic);
    ASSERT_EQ(queue.getClockTuneStepMhz(), 6U);
}

TEST(never_initialised_queue_refuses_every_call)
{
    resetStubs();
    FakeAsic asic;
    AsicCommandQueue queue(&asic);
    ASSERT_EQ(queue.flushWork(), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(queue.setFrequency(500U), ESP_ERR_INVALID_STATE);
    MiningWork work = {};
    ASSERT_EQ(queue.submitWork(&work), ESP_ERR_INVALID_STATE);
    MiningResult result = {};
    ASSERT_EQ(queue.pollResults(&result, 0U), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(queue.readAndCacheTemperatures(), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(asic.flushes, 0);
    ASSERT_EQ(asic.frequency_mhz, 0U);
    ASSERT_EQ(health(queue).command_timeouts, 0U);
}

TEST(initialised_but_not_started_runs_commands_directly)
{
    resetStubs();
    FakeAsic asic;
    AsicCommandQueue queue(&asic);
    ASSERT_EQ(queue.initialize(), ESP_OK);
    ASSERT_EQ(asic.initializes, 1);
    ASSERT_EQ(queue.setFrequency(525U), ESP_OK);
    ASSERT_EQ(asic.frequency_mhz, 525U);
    ASSERT_EQ(queue.flushWork(), ESP_OK);
    MiningResult result = {};
    ASSERT_EQ(queue.pollResults(&result, 0U), ESP_ERR_TIMEOUT);
}

TEST(timeouts_are_counted_and_a_success_resets_the_streak)
{
    resetStubs();
    FakeAsic asic;
    AsicCommandQueue queue(&asic);
    ASSERT_EQ(queue.initialize(), ESP_OK);
    ASSERT_EQ(queue.start(), ESP_OK);

    // The processor task never runs on the host, so every wait times out.
    for (int i = 0; i < 5; i++)
    {
        ASSERT_EQ(queue.setFrequency(500U), ESP_ERR_TIMEOUT);
    }
    ASSERT_EQ(health(queue).command_timeouts, 5U);
    ASSERT_EQ(health(queue).consecutive_timeouts, 5U);

    test_stubs::freertos::queueNotifyWaitResult(pdTRUE, static_cast<uint32_t>(ESP_OK));
    ASSERT_EQ(queue.setFrequency(500U), ESP_OK);
    ASSERT_EQ(health(queue).command_timeouts, 5U);
    ASSERT_EQ(health(queue).consecutive_timeouts, 0U);
    queue.stop();
}

TEST(full_command_queue_counts_as_a_timeout)
{
    resetStubs();
    FakeAsic asic;
    AsicCommandQueue queue(&asic);
    ASSERT_EQ(queue.initialize(), ESP_OK);
    ASSERT_EQ(queue.start(), ESP_OK);
    for (int i = 0; i < 9; i++) // depth 8: the ninth send finds the queue full
    {
        (void)queue.setFrequency(500U);
    }
    ASSERT_EQ(health(queue).command_timeouts, 9U);
    queue.stop();
}

TEST(stop_releases_the_task_slot)
{
    resetStubs();
    FakeAsic asic;
    AsicCommandQueue queue(&asic);
    ASSERT_EQ(queue.initialize(), ESP_OK);
    ASSERT_EQ(queue.start(), ESP_OK);

    FakeAsic other_asic;
    AsicCommandQueue other(&other_asic);
    ASSERT_EQ(other.initialize(), ESP_OK);
    ASSERT_EQ(other.start(), ESP_ERR_NO_MEM); // the single slot is taken
    ASSERT_EQ(other_asic.stops, 1);           // and the driver it started is stopped again

    // The task never runs on the host: forced delete path, driver left alone.
    ASSERT_EQ(queue.stop(), ESP_ERR_TIMEOUT);
    ASSERT_FALSE(test_stubs::freertos::taskState().deleted_tasks.empty());
    ASSERT_EQ(other.start(), ESP_OK);
    other.stop();
}

TEST(driver_start_failure_leaks_no_slot)
{
    resetStubs();
    FakeAsic failing;
    failing.start_result = ESP_FAIL;
    AsicCommandQueue queue(&failing);
    ASSERT_EQ(queue.initialize(), ESP_OK);
    ASSERT_EQ(queue.start(), ESP_FAIL);
    ASSERT_FALSE(queue.isRunning());

    FakeAsic asic;
    AsicCommandQueue next(&asic);
    ASSERT_EQ(next.initialize(), ESP_OK);
    ASSERT_EQ(next.start(), ESP_OK);
    next.stop();
}

TEST(task_creation_failure_releases_the_slot)
{
    resetStubs();
    FakeAsic asic;
    AsicCommandQueue queue(&asic);
    ASSERT_EQ(queue.initialize(), ESP_OK);
    test_stubs::freertos::taskState().create_result = pdFAIL;
    ASSERT_EQ(queue.start(), ESP_ERR_NO_MEM);
    ASSERT_EQ(asic.stops, 1);
    test_stubs::freertos::taskState().create_result = pdPASS;
    ASSERT_EQ(queue.start(), ESP_OK);
    queue.stop();
}

TEST(initialise_while_running_is_refused)
{
    resetStubs();
    FakeAsic asic;
    AsicCommandQueue queue(&asic);
    ASSERT_EQ(queue.initialize(), ESP_OK);
    ASSERT_EQ(queue.start(), ESP_OK);
    ASSERT_EQ(queue.initialize(), ESP_ERR_INVALID_STATE);
    queue.stop();
}

TEST(stop_during_a_long_command_lets_the_task_exit_itself)
{
    resetStubs();
    SlowResetAsic asic;
    AsicCommandQueue queue(&asic);
    ASSERT_EQ(queue.initialize(), ESP_OK);
    ASSERT_EQ(queue.start(), ESP_OK);
    // The host callers' waits time out; the commands stay queued for the task.
    ASSERT_EQ(queue.reset(), ESP_ERR_TIMEOUT);
    ASSERT_EQ(queue.setFrequency(600U), ESP_ERR_TIMEOUT);

    const test_stubs::freertos::CreatedTask task =
        test_stubs::freertos::taskState().created_tasks.back();
    std::thread worker([&task]() { task.entry(task.arg); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!asic.in_reset.load() && (std::chrono::steady_clock::now() < deadline))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // The reset in flight finishes once stop() has asked and is waiting.
    test_stubs::freertos::delayState().on_delay = [&asic](TickType_t) {
        asic.release.store(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    };
    const esp_err_t stop_err = queue.stop();
    worker.join();
    test_stubs::freertos::delayState().on_delay = nullptr;

    ASSERT_TRUE(asic.in_reset.load());
    ASSERT_EQ(stop_err, ESP_OK);
    ASSERT_EQ(asic.resets, 1);         // the command in flight finished
    ASSERT_EQ(asic.frequency_mhz, 0U); // the one queued behind the stop never reached the chip
    ASSERT_EQ(asic.stops, 1);          // the driver was stopped
    // Both callers were answered: the reset result and the refusal.
    ASSERT_EQ(test_stubs::freertos::taskState().notified_tasks.size(), 2U);
    // Only the task's own vTaskDelete(nullptr), no force delete.
    const auto &deleted = test_stubs::freertos::taskState().deleted_tasks;
    ASSERT_EQ(deleted.size(), 1U);
    ASSERT_TRUE(deleted[0] == nullptr);
    ASSERT_TRUE(asic.bound_stop_request == nullptr);
    ASSERT_FALSE(queue.isRunning());
}

TEST(force_delete_is_a_bounded_last_resort_and_skips_the_driver_stop)
{
    resetStubs();
    FakeAsic asic;
    AsicCommandQueue queue(&asic);
    ASSERT_EQ(queue.initialize(), ESP_OK);
    ASSERT_EQ(queue.start(), ESP_OK);
    const TaskHandle_t handle = test_stubs::freertos::taskState().created_tasks.back().handle;

    // The task never runs on the host, so it never exits by itself.
    ASSERT_EQ(queue.stop(), ESP_ERR_TIMEOUT);
    ASSERT_EQ(asic.stops, 0); // a lock the task died holding would block it forever
    const auto &deleted = test_stubs::freertos::taskState().deleted_tasks;
    ASSERT_EQ(deleted.size(), 1U);
    ASSERT_TRUE(deleted[0] == handle);
    // The whole window: kCmdTimeoutMs plus one 1 s register read.
    ASSERT_EQ(totalDelayTicks(), pdMS_TO_TICKS(6000U));
    ASSERT_TRUE(asic.bound_stop_request == nullptr);
    ASSERT_FALSE(queue.isRunning());
}

TEST(the_driver_holds_the_stop_request_only_while_the_task_runs)
{
    resetStubs();
    FakeAsic asic;
    AsicCommandQueue queue(&asic);
    ASSERT_EQ(queue.initialize(), ESP_OK);
    ASSERT_TRUE(asic.bound_stop_request == nullptr); // direct init path: nothing to stop
    ASSERT_EQ(queue.start(), ESP_OK);
    ASSERT_TRUE(asic.bound_stop_request != nullptr);
    ASSERT_FALSE(asic.bound_stop_request->load());
    (void)queue.stop();
    ASSERT_TRUE(asic.bound_stop_request == nullptr);

    // A restart after the stop binds a cleared request again.
    ASSERT_EQ(queue.initialize(), ESP_OK);
    ASSERT_EQ(queue.start(), ESP_OK);
    ASSERT_TRUE(asic.bound_stop_request != nullptr);
    ASSERT_FALSE(asic.bound_stop_request->load());
    (void)queue.stop();
}

PM_HOST_TEST_MAIN()
