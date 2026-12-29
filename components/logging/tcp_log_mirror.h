// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tcp_log_mirror.h
 * @brief Non-blocking TCP mirror of ESP log output
 *
 * Streams the same formatted bytes produced for UART logs to a plain TCP
 * client socket. Log production paths never block on network I/O.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/component_registry.h"
#include "core/generated/component_manifest.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>

namespace PMLogging
{

class TcpLogMirror : public PMCore::IComponent
{
  public:
    static constexpr uint16_t kDefaultPort = 2323U;
    static constexpr size_t kLogMessageMaxBytes = 512U;

    struct LogEntry
    {
        uint32_t timestamp_s = 0U;
        char message[kLogMessageMaxBytes] = {};
    };

    explicit TcpLogMirror(uint16_t port = kDefaultPort);
    ~TcpLogMirror() override;

    const char *getName() const override
    {
        return "tcp_log_mirror";
    }
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override
    {
        return running_.load(std::memory_order_relaxed);
    }

    esp_err_t getRecentLogs(LogEntry *out_entries, size_t max_entries, size_t *out_count) const;

  private:
    /// Declared in components/logging/manifest.yaml (task tcp_log_mirror).
    static constexpr uint32_t kTaskStackBytes = GeneratedConfig::Logging::kTcpLogMirrorStackSize;
    static constexpr UBaseType_t kTaskPriority =
        static_cast<UBaseType_t>(GeneratedConfig::Logging::kTcpLogMirrorPriority);
    static constexpr uint32_t kQueueDepth = 12U;
    static constexpr size_t kMaxLogPacketBytes = kLogMessageMaxBytes;
    static constexpr size_t kHistoryDepth = 32U;
    static constexpr size_t kMaxClients = 3U;
    static constexpr uint32_t kNoClientPollMs = 100U;
    static constexpr uint32_t kQueuePollMs = 50U;
    static constexpr uint32_t kSocketSendTimeoutMs = 20U;
    static constexpr uint32_t kKeepAliveIdleSec = 30U;
    static constexpr uint32_t kKeepAliveIntervalSec = 10U;
    static constexpr uint32_t kKeepAliveProbeCount = 3U;

    struct LogPacket
    {
        uint16_t length = 0U;
        char data[kMaxLogPacketBytes] = {};
    };

    struct LogHistoryEntry
    {
        uint32_t timestamp_s = 0U;
        char data[kMaxLogPacketBytes] = {};
    };

    static int logVprintfHook(const char *format, va_list args);
    static void serverTaskEntry(void *arg);

    void serverTask();
    int createListenSocket() const;
    bool acceptClient(uint32_t timeout_ms);
    bool configureClientSocket(int client_socket) const;
    int findFreeClientSlot() const;
    void refreshClientCount();
    bool sendPacket(const LogPacket &packet);
    void closeClientSocket(size_t index);
    void closeAllClientSockets();
    void closeListenSocket();
    void flushQueue();
    void enqueueLog(const char *format, va_list args);
    void appendHistory(const LogPacket &packet);
    void installLogHook();
    void removeLogHook();

    bool hasConnectedClient() const
    {
        return connected_clients_.load(std::memory_order_relaxed) > 0U;
    }

    const uint16_t port_;
    StaticQueue_t log_queue_storage_ = {};
    uint8_t log_queue_buffer_[kQueueDepth * sizeof(LogPacket)] = {};
    QueueHandle_t log_queue_ = nullptr;
    TaskHandle_t task_handle_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<uint32_t> connected_clients_{0U};
    std::atomic<uint32_t> dropped_packets_{0U};
    int listen_socket_ = -1;
    int client_sockets_[kMaxClients] = {-1, -1, -1};
    StaticSemaphore_t history_mutex_storage_ = {};
    SemaphoreHandle_t history_mutex_ = nullptr;
    LogHistoryEntry history_storage_[kHistoryDepth] = {};
    size_t history_head_ = 0U;
    size_t history_count_ = 0U;
};

} // namespace PMLogging
