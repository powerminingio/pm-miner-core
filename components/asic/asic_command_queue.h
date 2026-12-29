// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_command_queue.h
 * @brief ASIC Command Queue — serializes all ASIC access through a single task
 *
 * Wraps any IAsicDriver and proxies all UART-touching methods through a
 * FreeRTOS command queue processed by a dedicated task.  Eliminates UART
 * bus contention between mining, thermal, and configuration callers.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic_interface.h"
#include "core/generated/component_manifest.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <atomic>

namespace PMAsic
{

/**
 * @brief Command sent to the ASIC processor task
 *
 * Queued by caller threads, dequeued and executed by the processor task.
 * The caller blocks on xTaskNotify until the processor completes the
 * command and writes the result through result_ptr.
 */
struct AsicCommand
{
    enum class Type : uint8_t
    {
        SUBMIT_WORK,
        FLUSH_WORK,
        SET_FREQUENCY,
        SET_DIFFICULTY_MASK,
        SET_VERSION_MASK,
        SELF_TEST,
        RESET,
        GET_STATISTICS,
        READ_TEMPERATURES,
        READ_VOLTAGES,
        LOG_DIAGNOSTICS,
    };

    Type type;
    TaskHandle_t caller; ///< Task to notify on completion (nullptr = direct call)

    union Params
    {
        MiningWork work; ///< SUBMIT_WORK
        uint32_t u32;    ///< SET_FREQUENCY, SET_DIFFICULTY_MASK, SET_VERSION_MASK
    } params;
};

/**
 * @brief ASIC Command Queue — IAsicDriver proxy with serialized UART access
 *
 * All UART-touching methods are dispatched to a dedicated processor task
 * via a FreeRTOS command queue.  Mining results are collected by the
 * processor task and delivered through an output queue.  Chip temperatures
 * are cached and refreshed periodically by the processor task.
 *
 * Callers use the standard IAsicDriver interface — no code changes needed.
 *
 * Method routing:
 *   Queued+block:   setFrequency, setVersionMask, setDifficultyMask,
 *                   submitWork, flushWork, selfTest, reset,
 *                   getStatistics
 *   Output queue:   pollResults (reads from result_queue_)
 *   Driver-cached:  getChipTemperature/getChipVoltage (cache refreshed by
 *                   processor task)
 *   Pass-through:   getChipQuality, getChipLaneCounts (driver-maintained caches),
 *                   recordNonceOutcome (updates that metric)
 *   Pass-through:   all read-only identification/status methods
 *
 * Stop: stop() raises a stop request. The processor task checks it between
 * commands (and the driver between the steps of its long loops, through
 * bindStopRequest()), answers any command still queued with
 * ESP_ERR_INVALID_STATE without touching the UART, and exits itself. Only a
 * task still running after kStopWaitMs is force-deleted; it may have died
 * holding the UART bus or a driver lock, so the driver is then not stopped
 * (stop() returns ESP_ERR_TIMEOUT) and the restart or rail cycle that follows
 * resets the chip.
 */
class AsicCommandQueue : public IAsicDriver
{
  public:
    /// Processor task stack in bytes; a static internal-DRAM block per slot. Declared in
    /// components/asic/manifest.yaml (task asic_cmd).
    static constexpr uint32_t kTaskStackBytes = GeneratedConfig::Asic::kAsicCmdStackSize;
    /// Queues that can run at once: one static task slot each, so this sizes the stacks.
    static constexpr uint32_t kMaxInstances = 1U;

    /**
     * @brief Construct command queue wrapping an ASIC driver
     *
     * Does not own the wrapped driver. The driver must outlive this queue.
     *
     * @param driver Real ASIC driver (not owned, must not be nullptr)
     */
    explicit AsicCommandQueue(IAsicDriver *driver);
    ~AsicCommandQueue() override;

    // ===== IComponent (lifecycle) =====
    const char *getName() const override;
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override;

    // ===== Configuration (queued + block) =====
    esp_err_t setFrequency(uint32_t freq_mhz) override;
    uint32_t getFrequency() const override;

    // ===== Work Management =====
    esp_err_t submitWork(const MiningWork *work) override;
    esp_err_t pollResults(MiningResult *result, uint32_t timeout_ms = 0) override;
    esp_err_t flushWork() override;

    // ===== Status & Monitoring (pass-through / cached) =====
    AsicStatus getStatus() const override;
    uint64_t getHashrate() const override;
    uint8_t getResultQueueOccupancyPercent() const override;
    bool getTransportHealth(TransportHealth *out) const override;
    esp_err_t getStatistics(AsicStats *stats) const override;
    float getChipTemperature(uint8_t chip_index) const override;
    bool hasOnDieTemperatureSensor() const override
    {
        return driver_->hasOnDieTemperatureSensor();
    }
    bool hasHardwareReset() const override
    {
        return driver_->hasHardwareReset();
    }
    /// Boot only, before the processor task exists: straight to the driver.
    esp_err_t preparePinsBeforePower() override
    {
        return driver_->preparePinsBeforePower();
    }
    esp_err_t readAndCacheTemperatures() override;
    float getChipVoltage(uint8_t chip_index) const override;
    esp_err_t readAndCacheVoltages() override;
    float getChipQuality(uint8_t chip_index) const override;
    uint8_t getChipLaneCounts(uint8_t chip_index, uint8_t *groups_per_lane,
                              uint8_t max_lanes) const override;
    bool getBootDiagnostics(uint8_t chip_index, BootDiagnostics *out) const override;
    esp_err_t setInitVariant(uint32_t mask) override;
    void recordNonceOutcome(uint8_t chip_index, uint32_t achieved_difficulty) override;
    uint8_t getChipCount() const override;
    uint8_t getDeclaredChipCount() const override;

    // ===== Identification (pass-through) =====
    const char *getChipModel() const override;
    const char *getDriverVersion() const override;
    const char *getHardwareRevision() const override;

    // ===== Difficulty & Version Rolling (queued + block) =====
    esp_err_t setDifficultyMask(uint32_t difficulty) override;
    esp_err_t setVersionMask(uint32_t mask) override;

    // ===== Power Sequencing (pass-through) =====
    PowerSequence getPowerSequence() const override;
    bool requiresVrCycleOnFreqChange() const override;
    bool requiresPeriodicMaintenanceReset() const override;
    uint32_t getPeriodicMaintenanceIntervalMs() const override;
    bool allowsNoWorkHashGate() const override;
    uint64_t getNominalHashrate() const override;
    uint32_t getClockTuneStepMhz() const override
    {
        return driver_->getClockTuneStepMhz();
    }
    bool hasStoppedHashing() const override
    {
        return driver_->hasStoppedHashing();
    }
    bool softResetRecoversDegradedState() const override;
    uint32_t getWorkRotationIntervalMs() const override;
    bool wantsHostWorkQueue() const override;
    bool wantsFlushOnJobChange() const override;
    bool wantsPeriodicVersionMaskRefresh() const override;
    bool supportsHitDifficultyAutotune() const override;
    bool wantsHostWorkRotation() const override;
    uint32_t getResultPollPeriodMs() const override;

    // ===== Diagnostics (queued + block) =====
    void logDiagnostics() override;
    esp_err_t selfTest() override;
    esp_err_t reset() override;

  private:
    static void processorTask(void *arg);
    bool stopRequested() const;
    void dispatchCommand(const AsicCommand &cmd);
    void processCommand(const AsicCommand &cmd, esp_err_t *result_out);
    esp_err_t sendCommand(AsicCommand &cmd);
    void drainResultQueue();
    void releaseTaskSlot();

    // ===== Tuning Constants =====
    static constexpr uint32_t kCmdQueueDepth = 8;
    static constexpr uint32_t kResultQueueDepth = 32;
    static constexpr uint32_t kPollTimeoutMs = 10;
    static constexpr uint32_t kVoltageRefreshIntervalMs = 20000;
    static constexpr uint32_t kTaskPriority = GeneratedConfig::Asic::kAsicCmdPriority;
    static constexpr uint32_t kCmdTimeoutMs = 5000;
    /// How long stop() waits for the processor task to exit itself. The task checks the stop
    /// request between commands, so this covers one command in flight: the longest callers wait for
    /// (kCmdTimeoutMs; a command slower than that already counts as a transport timeout) plus one
    /// register read of the slowest driver (1,000 ms, the longest single UART transaction timeout).
    /// Multi-second loops (a PLL ramp, a self-test poll) stop between transactions.
    static constexpr uint32_t kStopWaitMs = kCmdTimeoutMs + 1000U;
    static constexpr uint32_t kStopPollMs = 50U;

    // ===== Wrapped Driver (not owned) =====
    IAsicDriver *driver_;

    // ===== FreeRTOS Primitives =====
    QueueHandle_t cmd_queue_ = nullptr;
    QueueHandle_t result_queue_ = nullptr;
    TaskHandle_t processor_task_ = nullptr;
    int32_t task_slot_index_ = -1;
    StaticQueue_t cmd_queue_storage_ = {};
    uint8_t cmd_queue_buffer_[kCmdQueueDepth * sizeof(AsicCommand)] = {};
    StaticQueue_t result_queue_storage_ = {};
    uint8_t result_queue_buffer_[kResultQueueDepth * sizeof(MiningResult)] = {};
    std::atomic<bool> stop_requested_{false};
    volatile bool task_running_ = false;
    volatile bool has_work_submitted_ = false;

    // ===== Statistics Buffer =====
    // Written by processor task (GET_STATISTICS command), read by caller
    // after notification.  Serialized by stats_mutex_ to prevent cross-talk
    // between concurrent getStatistics() callers.
    StaticSemaphore_t stats_mutex_storage_ = {};
    SemaphoreHandle_t stats_mutex_ = nullptr;
    AsicStats stats_buffer_ = {};

    // ===== Temperature Refresh =====
    // Driver-owned caches are refreshed periodically by processor task.
    uint64_t last_temp_refresh_ms_ = 0;
    uint64_t last_voltage_refresh_ms_ = 0;

    // ===== Transport health =====
    // Written by callers and the processor task, read by the coordinator's
    // health tick: atomics, no lock.
    std::atomic<uint32_t> command_timeouts_{0U};
    std::atomic<uint32_t> consecutive_timeouts_{0U};
    std::atomic<uint32_t> results_dropped_{0U};
    void noteCommandResult(bool timed_out);
};

} // namespace PMAsic
