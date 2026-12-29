// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_command_queue.cpp
 * @brief ASIC Command Queue implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "asic_command_queue.h"
#include "core/fault_injection.h"
#include "helpers/memory/heap_caps_helper.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <climits>
#include <cstddef>
#include <cstring>

static const char *TAG = "AsicCmdQueue";
static constexpr BaseType_t kAsicTaskCore =
#if (portNUM_PROCESSORS > 1)
    1;
#else
    tskNO_AFFINITY;
#endif
static constexpr size_t kAsicCmdTaskSlotCount =
    static_cast<size_t>(PMAsic::AsicCommandQueue::kMaxInstances);
static constexpr size_t kAsicCmdTaskStackBytes =
    static_cast<size_t>(PMAsic::AsicCommandQueue::kTaskStackBytes);
static INTERNAL_STACK_BSS_ATTR StackType_t
    s_asic_cmd_stacks[kAsicCmdTaskSlotCount][kAsicCmdTaskStackBytes] = {};
static StaticTask_t s_asic_cmd_task_storage[kAsicCmdTaskSlotCount] = {};
static bool s_asic_cmd_task_slot_used[kAsicCmdTaskSlotCount] = {};

static int32_t acquireAsicCmdTaskSlot()
{
    for (size_t index = 0U; index < kAsicCmdTaskSlotCount; index++)
    {
        if (!s_asic_cmd_task_slot_used[index])
        {
            s_asic_cmd_task_slot_used[index] = true;
            return static_cast<int32_t>(index);
        }
    }
    return -1;
}

static void releaseAsicCmdTaskSlot(int32_t slot_index)
{
    if (slot_index < 0)
    {
        return;
    }

    const size_t index = static_cast<size_t>(slot_index);
    if (index < kAsicCmdTaskSlotCount)
    {
        s_asic_cmd_task_slot_used[index] = false;
    }
}

namespace PMAsic
{

// ===================================================================
// Construction / Destruction
// ===================================================================

AsicCommandQueue::AsicCommandQueue(IAsicDriver *driver)
    : driver_(driver),
      has_work_submitted_(false),
      last_temp_refresh_ms_(0),
      last_voltage_refresh_ms_(0)
{
    stats_mutex_ = xSemaphoreCreateMutexStatic(&stats_mutex_storage_);
    if (stats_mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create stats mutex");
    }

}

AsicCommandQueue::~AsicCommandQueue()
{
    stop();

    if (cmd_queue_ != nullptr)
    {
        vQueueDelete(cmd_queue_);
        cmd_queue_ = nullptr;
    }
    if (result_queue_ != nullptr)
    {
        vQueueDelete(result_queue_);
        result_queue_ = nullptr;
    }
    if (stats_mutex_ != nullptr)
    {
        vSemaphoreDelete(stats_mutex_);
        stats_mutex_ = nullptr;
    }
}

// ===================================================================
// IComponent Lifecycle
// ===================================================================

const char *AsicCommandQueue::getName() const
{
    return driver_->getName();
}

esp_err_t AsicCommandQueue::initialize()
{
    if (task_running_)
    {
        ESP_LOGW(TAG, "Cannot initialize while command queue is running");
        return ESP_ERR_INVALID_STATE;
    }

    bool created_cmd_queue = false;
    if (cmd_queue_ == nullptr)
    {
        cmd_queue_ = xQueueCreateStatic(kCmdQueueDepth, sizeof(AsicCommand), cmd_queue_buffer_,
                                        &cmd_queue_storage_);
        if (cmd_queue_ == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create command queue");
            return ESP_ERR_NO_MEM;
        }
        created_cmd_queue = true;
    }
    else
    {
        (void)xQueueReset(cmd_queue_);
    }

    if (result_queue_ == nullptr)
    {
        result_queue_ = xQueueCreateStatic(kResultQueueDepth, sizeof(MiningResult),
                                           result_queue_buffer_, &result_queue_storage_);
        if (result_queue_ == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create result queue");
            if (created_cmd_queue)
            {
                vQueueDelete(cmd_queue_);
                cmd_queue_ = nullptr;
            }
            return ESP_ERR_NO_MEM;
        }
    }
    else
    {
        (void)xQueueReset(result_queue_);
    }

    stop_requested_ = false;
    processor_task_ = nullptr;
    has_work_submitted_ = false;
    last_temp_refresh_ms_ = 0;
    last_voltage_refresh_ms_ = 0;

    // Delegate to wrapped driver (runs before processor task exists —
    // all UART I/O during init is single-threaded)
    return driver_->initialize();
}

esp_err_t AsicCommandQueue::start()
{
    if (task_running_)
    {
        return ESP_OK;
    }

    stop_requested_.store(false, std::memory_order_release);
    has_work_submitted_ = false;

    // Delegate to wrapped driver first (sets status to IDLE/MINING)
    esp_err_t err = driver_->start();
    if (err != ESP_OK)
    {
        return err;
    }
    driver_->bindStopRequest(&stop_requested_);

    // Start processor task (all subsequent UART access goes through it)
    task_slot_index_ = acquireAsicCmdTaskSlot();
    if (task_slot_index_ < 0)
    {
        ESP_LOGE(TAG, "No static task slot available for processor task");
        driver_->bindStopRequest(nullptr);
        driver_->stop();
        return ESP_ERR_NO_MEM;
    }

    const size_t slot_index = static_cast<size_t>(task_slot_index_);
    processor_task_ = xTaskCreateStaticPinnedToCore(
        processorTask, GeneratedConfig::Asic::kAsicCmdName, kTaskStackBytes, this, kTaskPriority,
        s_asic_cmd_stacks[slot_index], &s_asic_cmd_task_storage[slot_index], kAsicTaskCore);

    if (processor_task_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create processor task, stopping driver");
        releaseTaskSlot();
        driver_->bindStopRequest(nullptr);
        driver_->stop();
        return ESP_ERR_NO_MEM;
    }

    task_running_ = true;

    ESP_LOGI(TAG, "Command queue started for %s", driver_->getName());
    return ESP_OK;
}

esp_err_t AsicCommandQueue::stop()
{
    if (!task_running_)
    {
        driver_->bindStopRequest(nullptr);
        return driver_->stop();
    }

    // The processor task finishes the command in flight, answers the queued ones
    // without the UART and exits itself.
    stop_requested_.store(true, std::memory_order_release);

    TaskHandle_t processor_task_snapshot = processor_task_;
    bool force_deleted = false;

    // Wait for processor task to clear its handle on self-exit.
    if (processor_task_snapshot != nullptr)
    {
        for (uint32_t waited_ms = 0U; waited_ms < kStopWaitMs; waited_ms += kStopPollMs)
        {
            if (processor_task_ == nullptr)
            {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(kStopPollMs));
        }

        if (processor_task_ != nullptr)
        {
            // Last resort. The task may die holding the UART bus or a driver lock,
            // and driver_->stop() would then block on it forever, so the driver is
            // left as it is: the restart or rail cycle that follows resets the chip.
            ESP_LOGE(TAG,
                     "Processor task did not exit within %lu ms: force-deleting it, "
                     "driver %s not stopped",
                     static_cast<unsigned long>(kStopWaitMs), driver_->getName());
            // Prevent future reads from seeing a stale task handle.
            processor_task_ = nullptr;
            // Static task: vTaskDeleteWithCaps would hand the BSS stack and TCB to the heap.
            vTaskDelete(processor_task_snapshot);
            releaseTaskSlot();
            force_deleted = true;
        }
    }

    task_running_ = false;
    has_work_submitted_ = false;
    driver_->bindStopRequest(nullptr);

    if (force_deleted)
    {
        return ESP_ERR_TIMEOUT;
    }
    return driver_->stop();
}

bool AsicCommandQueue::isRunning() const
{
    return task_running_ && driver_->isRunning();
}

// ===================================================================
// Command Dispatch Helper
// ===================================================================

esp_err_t AsicCommandQueue::sendCommand(AsicCommand &cmd)
{
    // Never initialized: a degraded boot gates the rail before the chain comes
    // up, and the coordinator still flushes work on a connectivity change. The
    // FLUSH_WORK handler would read a queue that does not exist.
    if ((cmd_queue_ == nullptr) || (result_queue_ == nullptr))
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (!task_running_)
    {
        // Task not running — process directly (init/shutdown path)
        esp_err_t result = ESP_OK;
        cmd.caller = nullptr;
        processCommand(cmd, &result);
        return result;
    }

    cmd.caller = xTaskGetCurrentTaskHandle();

    // Bench only: a chain that stops answering, without touching the queue.
    if (PMCore::faultInjected(PMCore::InjectedFault::ASIC_CMD_TIMEOUT))
    {
        noteCommandResult(true);
        return ESP_ERR_TIMEOUT;
    }

    // Clear any stale notification from a prior timeout before enqueuing.
    ulTaskNotifyTake(pdTRUE, 0);

    if (xQueueSend(cmd_queue_, &cmd, pdMS_TO_TICKS(kCmdTimeoutMs)) != pdTRUE)
    {
        ESP_LOGE(TAG, "Command queue full (type=%u)", static_cast<unsigned>(cmd.type));
        noteCommandResult(true);
        return ESP_ERR_TIMEOUT;
    }

    // Block until processor task completes the command.
    // Result is delivered as the 32-bit notification value (esp_err_t).
    uint32_t notif_val = 0;
    if (xTaskNotifyWait(0, ULONG_MAX, &notif_val, pdMS_TO_TICKS(kCmdTimeoutMs)) != pdTRUE)
    {
        ESP_LOGE(TAG, "Command timeout (type=%u)", static_cast<unsigned>(cmd.type));
        noteCommandResult(true);
        return ESP_ERR_TIMEOUT;
    }

    noteCommandResult(false);
    return static_cast<esp_err_t>(notif_val);
}

void AsicCommandQueue::noteCommandResult(bool timed_out)
{
    if (!timed_out)
    {
        consecutive_timeouts_.store(0U, std::memory_order_relaxed);
        return;
    }
    (void)command_timeouts_.fetch_add(1U, std::memory_order_relaxed);
    (void)consecutive_timeouts_.fetch_add(1U, std::memory_order_relaxed);
}

bool AsicCommandQueue::getTransportHealth(TransportHealth *out) const
{
    if (out == nullptr)
    {
        return false;
    }
    out->command_timeouts = command_timeouts_.load(std::memory_order_relaxed);
    out->consecutive_timeouts = consecutive_timeouts_.load(std::memory_order_relaxed);
    out->results_dropped = results_dropped_.load(std::memory_order_relaxed);
    return true;
}

// ===================================================================
// Queued + Block Methods
// ===================================================================

esp_err_t AsicCommandQueue::setFrequency(uint32_t freq_mhz)
{
    AsicCommand cmd = {};
    cmd.type = AsicCommand::Type::SET_FREQUENCY;
    cmd.params.u32 = freq_mhz;
    return sendCommand(cmd);
}

esp_err_t AsicCommandQueue::submitWork(const MiningWork *work)
{
    if (work == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    AsicCommand cmd = {};
    cmd.type = AsicCommand::Type::SUBMIT_WORK;
    memcpy(&cmd.params.work, work, sizeof(MiningWork));
    return sendCommand(cmd);
}

esp_err_t AsicCommandQueue::flushWork()
{
    AsicCommand cmd = {};
    cmd.type = AsicCommand::Type::FLUSH_WORK;
    // FLUSH_WORK handler drains result_queue_ to prevent stale results
    // from being associated with the next job's metadata.
    return sendCommand(cmd);
}

esp_err_t AsicCommandQueue::setDifficultyMask(uint32_t difficulty)
{
    AsicCommand cmd = {};
    cmd.type = AsicCommand::Type::SET_DIFFICULTY_MASK;
    cmd.params.u32 = difficulty;
    return sendCommand(cmd);
}

esp_err_t AsicCommandQueue::setVersionMask(uint32_t mask)
{
    AsicCommand cmd = {};
    cmd.type = AsicCommand::Type::SET_VERSION_MASK;
    cmd.params.u32 = mask;
    return sendCommand(cmd);
}

esp_err_t AsicCommandQueue::selfTest()
{
    AsicCommand cmd = {};
    cmd.type = AsicCommand::Type::SELF_TEST;
    return sendCommand(cmd);
}

esp_err_t AsicCommandQueue::reset()
{
    AsicCommand cmd = {};
    cmd.type = AsicCommand::Type::RESET;
    return sendCommand(cmd);
}

// ===================================================================
// Output Queue (pollResults)
// ===================================================================

esp_err_t AsicCommandQueue::pollResults(MiningResult *result, uint32_t timeout_ms)
{
    if (result == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (result_queue_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (xQueueReceive(result_queue_, result, pdMS_TO_TICKS(timeout_ms)) == pdTRUE)
    {
        return ESP_OK;
    }

    return ESP_ERR_TIMEOUT;
}

// ===================================================================
// Cached Temperature
// ===================================================================

float AsicCommandQueue::getChipTemperature(uint8_t chip_index) const
{
    if (chip_index >= driver_->getChipCount())
    {
        return -1.0f;
    }

    return driver_->getChipTemperature(chip_index);
}

esp_err_t AsicCommandQueue::readAndCacheTemperatures()
{
    AsicCommand cmd = {};
    cmd.type = AsicCommand::Type::READ_TEMPERATURES;
    return sendCommand(cmd);
}

float AsicCommandQueue::getChipVoltage(uint8_t chip_index) const
{
    if (chip_index >= driver_->getChipCount())
    {
        return -1.0f;
    }

    return driver_->getChipVoltage(chip_index);
}

esp_err_t AsicCommandQueue::readAndCacheVoltages()
{
    AsicCommand cmd = {};
    cmd.type = AsicCommand::Type::READ_VOLTAGES;
    return sendCommand(cmd);
}

bool AsicCommandQueue::getBootDiagnostics(uint8_t chip_index, BootDiagnostics *out) const
{
    return driver_->getBootDiagnostics(chip_index, out);
}

esp_err_t AsicCommandQueue::setInitVariant(uint32_t mask)
{
    return driver_->setInitVariant(mask);
}

float AsicCommandQueue::getChipQuality(uint8_t chip_index) const
{
    if (chip_index >= driver_->getChipCount())
    {
        return -1.0f;
    }
    return driver_->getChipQuality(chip_index);
}

uint8_t AsicCommandQueue::getChipLaneCounts(uint8_t chip_index, uint8_t *groups_per_lane,
                                            uint8_t max_lanes) const
{
    if (chip_index >= driver_->getChipCount())
    {
        return 0U;
    }
    return driver_->getChipLaneCounts(chip_index, groups_per_lane, max_lanes);
}

void AsicCommandQueue::recordNonceOutcome(uint8_t chip_index, uint32_t achieved_difficulty)
{
    driver_->recordNonceOutcome(chip_index, achieved_difficulty);
}

// ===================================================================
// Pass-Through Methods (no UART I/O)
// ===================================================================

uint32_t AsicCommandQueue::getFrequency() const
{
    return driver_->getFrequency();
}

AsicStatus AsicCommandQueue::getStatus() const
{
    return driver_->getStatus();
}

uint64_t AsicCommandQueue::getHashrate() const
{
    return driver_->getHashrate();
}

uint8_t AsicCommandQueue::getResultQueueOccupancyPercent() const
{
    if (result_queue_ == nullptr)
    {
        return 0U;
    }

    constexpr UBaseType_t kDepth = static_cast<UBaseType_t>(kResultQueueDepth);
    if (kDepth == 0U)
    {
        return 0U;
    }

    const UBaseType_t waiting = uxQueueMessagesWaiting(result_queue_);
    UBaseType_t percent = static_cast<UBaseType_t>((waiting * 100U + (kDepth / 2U)) / kDepth);
    if (percent > 100U)
    {
        percent = 100U;
    }
    return static_cast<uint8_t>(percent);
}

esp_err_t AsicCommandQueue::getStatistics(AsicStats *stats) const
{
    if (stats == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    auto *self = const_cast<AsicCommandQueue *>(this);

    // Serialize concurrent callers — stats_buffer_ is shared and the
    // processor task could overwrite it between notify and copy if two
    // GET_STATISTICS commands are queued back-to-back.
    if (xSemaphoreTake(self->stats_mutex_, pdMS_TO_TICKS(kCmdTimeoutMs)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    AsicCommand cmd = {};
    cmd.type = AsicCommand::Type::GET_STATISTICS;
    esp_err_t err = self->sendCommand(cmd);
    if (err == ESP_OK)
    {
        *stats = self->stats_buffer_;
    }

    xSemaphoreGive(self->stats_mutex_);
    return err;
}

uint8_t AsicCommandQueue::getChipCount() const
{
    return driver_->getChipCount();
}

uint8_t AsicCommandQueue::getDeclaredChipCount() const
{
    return driver_->getDeclaredChipCount();
}

const char *AsicCommandQueue::getChipModel() const
{
    return driver_->getChipModel();
}

const char *AsicCommandQueue::getDriverVersion() const
{
    return driver_->getDriverVersion();
}

const char *AsicCommandQueue::getHardwareRevision() const
{
    return driver_->getHardwareRevision();
}

PowerSequence AsicCommandQueue::getPowerSequence() const
{
    return driver_->getPowerSequence();
}

bool AsicCommandQueue::requiresVrCycleOnFreqChange() const
{
    return driver_->requiresVrCycleOnFreqChange();
}

bool AsicCommandQueue::requiresPeriodicMaintenanceReset() const
{
    return driver_->requiresPeriodicMaintenanceReset();
}

uint32_t AsicCommandQueue::getPeriodicMaintenanceIntervalMs() const
{
    return driver_->getPeriodicMaintenanceIntervalMs();
}

bool AsicCommandQueue::allowsNoWorkHashGate() const
{
    return driver_->allowsNoWorkHashGate();
}

uint64_t AsicCommandQueue::getNominalHashrate() const
{
    return driver_->getNominalHashrate();
}

bool AsicCommandQueue::softResetRecoversDegradedState() const
{
    return driver_->softResetRecoversDegradedState();
}

uint32_t AsicCommandQueue::getWorkRotationIntervalMs() const
{
    return driver_->getWorkRotationIntervalMs();
}

bool AsicCommandQueue::wantsHostWorkQueue() const
{
    return driver_->wantsHostWorkQueue();
}

bool AsicCommandQueue::wantsFlushOnJobChange() const
{
    return driver_->wantsFlushOnJobChange();
}

bool AsicCommandQueue::wantsPeriodicVersionMaskRefresh() const
{
    return driver_->wantsPeriodicVersionMaskRefresh();
}

bool AsicCommandQueue::supportsHitDifficultyAutotune() const
{
    return driver_->supportsHitDifficultyAutotune();
}

bool AsicCommandQueue::wantsHostWorkRotation() const
{
    return driver_->wantsHostWorkRotation();
}

uint32_t AsicCommandQueue::getResultPollPeriodMs() const
{
    return driver_->getResultPollPeriodMs();
}

void AsicCommandQueue::logDiagnostics()
{
    AsicCommand cmd = {};
    cmd.type = AsicCommand::Type::LOG_DIAGNOSTICS;
    (void)sendCommand(cmd);
}

// ===================================================================
// Processor Task
// ===================================================================

void AsicCommandQueue::drainResultQueue()
{
    if (result_queue_ == nullptr)
    {
        return;
    }
    MiningResult discard;
    uint32_t count = 0;
    while (xQueueReceive(result_queue_, &discard, 0) == pdTRUE)
    {
        count++;
    }
    if (count > 0)
    {
        ESP_LOGD(TAG, "Drained %lu stale result(s) from queue", static_cast<unsigned long>(count));
    }
}

void AsicCommandQueue::releaseTaskSlot()
{
    const int32_t slot_index = task_slot_index_;
    task_slot_index_ = -1;
    releaseAsicCmdTaskSlot(slot_index);
}

void AsicCommandQueue::processorTask(void *arg)
{
    auto *self = static_cast<AsicCommandQueue *>(arg);
    PMHelpers::StackWatch stack_watch;

    ESP_LOGI(TAG, "Processor task started for %s", self->driver_->getName());

    // The stop request is checked between UART transactions: before each command,
    // before the result poll and before the cache refresh.
    while (!self->stopRequested())
    {
        // When no mining work is active, block briefly on command queue so
        // this task does not spin and starve IDLE0 (prevents task WDT trips).
        if (!self->has_work_submitted_)
        {
            AsicCommand wait_cmd;
            if (xQueueReceive(self->cmd_queue_, &wait_cmd, pdMS_TO_TICKS(kPollTimeoutMs)) == pdTRUE)
            {
                self->dispatchCommand(wait_cmd);
            }
        }

        // 1. Drain all pending commands (non-blocking)
        AsicCommand cmd;
        while ((!self->stopRequested()) && (xQueueReceive(self->cmd_queue_, &cmd, 0) == pdTRUE))
        {
            self->dispatchCommand(cmd);
        }
        if (self->stopRequested())
        {
            break;
        }

        // 2. Poll for mining results (blocking with short timeout —
        //    this is the main wait point of the loop)
        MiningResult result = {};
        esp_err_t err = ESP_ERR_TIMEOUT;
        if (self->has_work_submitted_)
        {
            err = self->driver_->pollResults(&result, kPollTimeoutMs);
            // Bench only: lose the result as a full queue would.
            const bool drop_injected =
                (err == ESP_OK) &&
                PMCore::faultInjected(PMCore::InjectedFault::ASIC_RESULTS_DROPPED);
            if ((err == ESP_OK) &&
                (drop_injected || (xQueueSend(self->result_queue_, &result, 0) != pdTRUE)))
            {
                (void)self->results_dropped_.fetch_add(1U, std::memory_order_relaxed);
                ESP_LOGW(TAG,
                         "Result queue full — share dropped "
                         "(nonce=0x%08lx chip=%u)",
                         static_cast<unsigned long>(result.nonce), result.chip_id);
            }
        }

        // 3. Periodic temperature/voltage cache refresh from the UART owner task.
        //    Only during an idle poll gap (no hit received this cycle).
        //    Drivers that do not implement readAndCacheTemperatures()
        //    return ESP_ERR_NOT_SUPPORTED. With no work out this is the only
        //    temperature refresh, so the driver sets its cadence.
        if (!self->stopRequested() && err == ESP_ERR_TIMEOUT &&
            self->driver_->getChipCount() > 0 &&
            self->driver_->getStatus() != AsicStatus::UNINITIALIZED)
        {
            uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
            if ((now_ms - self->last_temp_refresh_ms_) >=
                self->driver_->idleTemperatureRefreshIntervalMs())
            {
                (void)self->driver_->readAndCacheTemperatures();
                self->last_temp_refresh_ms_ = now_ms;
            }
            if ((now_ms - self->last_voltage_refresh_ms_) >= kVoltageRefreshIntervalMs)
            {
                (void)self->driver_->readAndCacheVoltages();
                self->last_voltage_refresh_ms_ = now_ms;
            }
        }

        PMHelpers::logCurrentTaskStackWatermark(TAG, GeneratedConfig::Asic::kAsicCmdName,
                                                kTaskStackBytes, &stack_watch);
    }

    // Commands queued behind the stop get an answer now instead of their caller's
    // 5 s timeout; dispatchCommand() refuses them without touching the UART.
    AsicCommand refused;
    while (xQueueReceive(self->cmd_queue_, &refused, 0) == pdTRUE)
    {
        self->dispatchCommand(refused);
    }

    self->processor_task_ = nullptr;
    self->task_running_ = false;
    self->releaseTaskSlot();
    ESP_LOGI(TAG, "Processor task exiting for %s", self->driver_->getName());
    vTaskDelete(nullptr);
}

bool AsicCommandQueue::stopRequested() const
{
    return stop_requested_.load(std::memory_order_acquire);
}

void AsicCommandQueue::dispatchCommand(const AsicCommand &cmd)
{
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (!stopRequested())
    {
        processCommand(cmd, &result);
    }
    if (cmd.caller != nullptr)
    {
        xTaskNotify(cmd.caller, static_cast<uint32_t>(result), eSetValueWithOverwrite);
    }
}

void AsicCommandQueue::processCommand(const AsicCommand &cmd, esp_err_t *result_out)
{
    esp_err_t result = ESP_OK;

    switch (cmd.type)
    {
    case AsicCommand::Type::SUBMIT_WORK:
        result = driver_->submitWork(&cmd.params.work);
        if (result == ESP_OK)
        {
            has_work_submitted_ = true;
        }
        break;

    case AsicCommand::Type::FLUSH_WORK:
        result = driver_->flushWork();
        has_work_submitted_ = false;
        // Drain buffered results to prevent stale shares from being
        // associated with the next job's metadata by the coordinator.
        drainResultQueue();
        break;

    case AsicCommand::Type::SET_FREQUENCY:
        result = driver_->setFrequency(cmd.params.u32);
        break;

    case AsicCommand::Type::SET_DIFFICULTY_MASK:
        result = driver_->setDifficultyMask(cmd.params.u32);
        break;

    case AsicCommand::Type::SET_VERSION_MASK:
        result = driver_->setVersionMask(cmd.params.u32);
        break;

    case AsicCommand::Type::SELF_TEST:
        result = driver_->selfTest();
        break;

    case AsicCommand::Type::RESET:
        result = driver_->reset();
        has_work_submitted_ = false;
        drainResultQueue();
        last_temp_refresh_ms_ = 0;
        last_voltage_refresh_ms_ = 0;
        break;

    case AsicCommand::Type::GET_STATISTICS:
        result = driver_->getStatistics(&stats_buffer_);
        break;

    case AsicCommand::Type::READ_TEMPERATURES:
        result = driver_->readAndCacheTemperatures();
        if (result == ESP_OK)
        {
            last_temp_refresh_ms_ = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        }
        break;

    case AsicCommand::Type::READ_VOLTAGES:
        result = driver_->readAndCacheVoltages();
        if (result == ESP_OK)
        {
            last_voltage_refresh_ms_ = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        }
        break;

    case AsicCommand::Type::LOG_DIAGNOSTICS:
        driver_->logDiagnostics();
        break;
    }

    *result_out = result;
}

} // namespace PMAsic
