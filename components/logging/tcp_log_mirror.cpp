// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file tcp_log_mirror.cpp
 * @brief Non-blocking TCP mirror of ESP log output
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "logging/tcp_log_mirror.h"
#include "helpers/memory/heap_caps_helper.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace PMLogging
{

static const char *TAG = "TcpLogMirror";
static TcpLogMirror *s_active_mirror = nullptr;
static vprintf_like_t s_previous_vprintf = nullptr;

union SocketAddressV4
{
    struct sockaddr addr;
    struct sockaddr_in addr_in;
};

TcpLogMirror::TcpLogMirror(uint16_t port) : port_(port)
{
}

TcpLogMirror::~TcpLogMirror()
{
    (void)stop();
    if (history_mutex_ != nullptr)
    {
        vSemaphoreDelete(history_mutex_);
        history_mutex_ = nullptr;
    }
}

esp_err_t TcpLogMirror::initialize()
{
    if (history_mutex_ == nullptr)
    {
        history_mutex_ = xSemaphoreCreateMutexStatic(&history_mutex_storage_);
        if (history_mutex_ == nullptr)
        {
            ESP_LOGE(TAG, "Failed to allocate log history mutex");
            return ESP_ERR_NO_MEM;
        }
    }

    if (xSemaphoreTake(history_mutex_, pdMS_TO_TICKS(20)) == pdTRUE)
    {
        history_head_ = 0U;
        history_count_ = 0U;
        (void)std::memset(history_storage_, 0, sizeof(history_storage_));
        xSemaphoreGive(history_mutex_);
    }

    ESP_LOGI(TAG, "TCP log mirror initialized (port %u)", static_cast<unsigned int>(port_));
    return ESP_OK;
}

esp_err_t TcpLogMirror::start()
{
    if (running_.load(std::memory_order_relaxed))
    {
        return ESP_OK;
    }

    log_queue_ = xQueueCreateStatic(kQueueDepth, sizeof(LogPacket), log_queue_buffer_,
                                    &log_queue_storage_);
    if (log_queue_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to allocate log queue");
        return ESP_ERR_NO_MEM;
    }

    stop_requested_.store(false, std::memory_order_relaxed);
    connected_clients_.store(0U, std::memory_order_relaxed);
    dropped_packets_.store(0U, std::memory_order_relaxed);
    for (size_t i = 0U; i < kMaxClients; i++)
    {
        client_sockets_[i] = -1;
    }

    esp_err_t task_err = ESP_OK;
    task_handle_ = PMHelpers::createTaskWithDomain(
        &TcpLogMirror::serverTaskEntry, GeneratedConfig::Logging::kTcpLogMirrorName,
        kTaskStackBytes, this, kTaskPriority, PMHelpers::TaskMemoryDomain::Ui, &task_err);
    if (task_handle_ == nullptr)
    {
        vQueueDelete(log_queue_);
        log_queue_ = nullptr;
        task_handle_ = nullptr;
        return task_err;
    }

    installLogHook();
    running_.store(true, std::memory_order_relaxed);
    ESP_LOGI(TAG, "TCP log mirror started (connect to TCP/%u)", static_cast<unsigned int>(port_));
    return ESP_OK;
}

esp_err_t TcpLogMirror::stop()
{
    if (!running_.load(std::memory_order_relaxed) && task_handle_ == nullptr && log_queue_ == nullptr)
    {
        return ESP_OK;
    }

    removeLogHook();
    stop_requested_.store(true, std::memory_order_relaxed);

    TaskHandle_t task_snapshot = task_handle_;
    for (int i = 0; i < 20; i++)
    {
        if (task_handle_ == nullptr)
        {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (task_handle_ != nullptr && task_snapshot != nullptr)
    {
        ESP_LOGW(TAG, "TCP log mirror task did not exit cleanly, deleting");
        task_handle_ = nullptr;
        PMHelpers::deleteTaskWithDomain(task_snapshot);
    }

    closeAllClientSockets();
    closeListenSocket();

    if (log_queue_ != nullptr)
    {
        vQueueDelete(log_queue_);
        log_queue_ = nullptr;
    }

    running_.store(false, std::memory_order_relaxed);
    return ESP_OK;
}

esp_err_t TcpLogMirror::getRecentLogs(LogEntry *out_entries, size_t max_entries,
                                      size_t *out_count) const
{
    if (out_count == nullptr || (max_entries > 0U && out_entries == nullptr))
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out_count = 0U;
    if (max_entries == 0U || history_mutex_ == nullptr)
    {
        return ESP_OK;
    }

    if (xSemaphoreTake(history_mutex_, pdMS_TO_TICKS(20)) != pdTRUE)
    {
        return ESP_OK;
    }

    size_t available = history_count_;
    size_t copy_count = (available < max_entries) ? available : max_entries;
    size_t skip_oldest = available - copy_count;
    size_t oldest_index = (history_head_ + kHistoryDepth - available) % kHistoryDepth;
    for (size_t i = 0U; i < copy_count; i++)
    {
        size_t src_index = (oldest_index + skip_oldest + i) % kHistoryDepth;
        const LogHistoryEntry &src = history_storage_[src_index];
        out_entries[i].timestamp_s = src.timestamp_s;
        std::snprintf(out_entries[i].message, sizeof(out_entries[i].message), "%s", src.data);
    }

    xSemaphoreGive(history_mutex_);
    *out_count = copy_count;
    return ESP_OK;
}

int TcpLogMirror::logVprintfHook(const char *format, va_list args)
{
    va_list uart_args;
    va_copy(uart_args, args);

    int uart_result = 0;
    if (s_previous_vprintf != nullptr)
    {
        uart_result = s_previous_vprintf(format, uart_args);
    }
    va_end(uart_args);

    TcpLogMirror *mirror = s_active_mirror;
    if (mirror == nullptr)
    {
        return uart_result;
    }

    va_list mirror_args;
    va_copy(mirror_args, args);
    mirror->enqueueLog(format, mirror_args);
    va_end(mirror_args);

    return uart_result;
}

void TcpLogMirror::serverTaskEntry(void *arg)
{
    auto *self = static_cast<TcpLogMirror *>(arg);
    if (self == nullptr)
    {
        PMHelpers::deleteTaskWithDomain(xTaskGetCurrentTaskHandle());
        return;
    }

    self->serverTask();
}

void TcpLogMirror::serverTask()
{
    listen_socket_ = createListenSocket();
    if (listen_socket_ < 0)
    {
        ESP_LOGE(TAG, "TCP log mirror failed to create listen socket");
        removeLogHook();
        if (log_queue_ != nullptr)
        {
            vQueueDelete(log_queue_);
            log_queue_ = nullptr;
        }
        running_.store(false, std::memory_order_relaxed);
        task_handle_ = nullptr;
        PMHelpers::deleteTaskWithDomain(xTaskGetCurrentTaskHandle());
        return;
    }

    ESP_LOGI(TAG, "TCP log mirror listening on TCP/%u", static_cast<unsigned int>(port_));

    while (!stop_requested_.load(std::memory_order_relaxed))
    {
        if (!hasConnectedClient())
        {
            (void)acceptClient(kNoClientPollMs);
            continue;
        }

        (void)acceptClient(0U);

        LogPacket packet = {};
        BaseType_t got_packet = xQueueReceive(log_queue_, &packet, pdMS_TO_TICKS(kQueuePollMs));
        if (got_packet != pdTRUE)
        {
            continue;
        }

        if (!sendPacket(packet))
        {
            uint32_t dropped = dropped_packets_.load(std::memory_order_relaxed);
            ESP_LOGW(TAG, "No active log clients (dropped=%lu)",
                     static_cast<unsigned long>(dropped));
            flushQueue();
        }
    }

    closeAllClientSockets();
    closeListenSocket();
    task_handle_ = nullptr;
    PMHelpers::deleteTaskWithDomain(xTaskGetCurrentTaskHandle());
}

int TcpLogMirror::createListenSocket() const
{
    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0)
    {
        return -1;
    }

    int reuse_addr = 1;
    (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse_addr, sizeof(reuse_addr));

    SocketAddressV4 bind_addr = {};
    bind_addr.addr_in.sin_family = AF_INET;
    bind_addr.addr_in.sin_port = htons(port_);
    bind_addr.addr_in.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, &bind_addr.addr, sizeof(bind_addr.addr_in)) < 0)
    {
        lwip_close(sock);
        return -1;
    }

    if (listen(sock, static_cast<int>(kMaxClients)) < 0)
    {
        lwip_close(sock);
        return -1;
    }

    return sock;
}

bool TcpLogMirror::acceptClient(uint32_t timeout_ms)
{
    if (listen_socket_ < 0)
    {
        if (timeout_ms > 0U)
        {
            vTaskDelay(pdMS_TO_TICKS(timeout_ms));
        }
        return false;
    }

    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(listen_socket_, &read_fds);

    struct timeval timeout = {};
    timeout.tv_sec = 0;
    timeout.tv_usec = static_cast<suseconds_t>(timeout_ms * 1000U);

    int ready = select(listen_socket_ + 1, &read_fds, nullptr, nullptr, &timeout);
    if (ready <= 0 || !FD_ISSET(listen_socket_, &read_fds))
    {
        return false;
    }

    SocketAddressV4 client_addr = {};
    socklen_t client_len = static_cast<socklen_t>(sizeof(client_addr.addr_in));
    int client = accept(listen_socket_, &client_addr.addr, &client_len);
    if (client < 0)
    {
        return false;
    }

    int slot = findFreeClientSlot();
    if (slot < 0)
    {
        char ip_str[16] = {};
        const char *addr_str =
            inet_ntop(AF_INET, &client_addr.addr_in.sin_addr, ip_str, sizeof(ip_str));
        if (addr_str == nullptr)
        {
            addr_str = "unknown";
        }
        ESP_LOGW(TAG, "Rejecting log client %s:%u (max clients=%u)", addr_str,
                 static_cast<unsigned int>(ntohs(client_addr.addr_in.sin_port)),
                 static_cast<unsigned int>(kMaxClients));
        shutdown(client, SHUT_RDWR);
        lwip_close(client);
        return false;
    }

    if (!configureClientSocket(client))
    {
        shutdown(client, SHUT_RDWR);
        lwip_close(client);
        return false;
    }

    bool first_client = !hasConnectedClient();
    client_sockets_[static_cast<size_t>(slot)] = client;
    refreshClientCount();

    if (first_client)
    {
        dropped_packets_.store(0U, std::memory_order_relaxed);
        flushQueue();
    }

    char ip_str[16] = {};
    const char *addr_str = inet_ntop(AF_INET, &client_addr.addr_in.sin_addr, ip_str, sizeof(ip_str));
    if (addr_str == nullptr)
    {
        addr_str = "unknown";
    }

    ESP_LOGI(TAG, "Log client connected from %s:%u (slot=%d active=%lu/%u)", addr_str,
             static_cast<unsigned int>(ntohs(client_addr.addr_in.sin_port)), slot,
             static_cast<unsigned long>(connected_clients_.load(std::memory_order_relaxed)),
             static_cast<unsigned int>(kMaxClients));
    return true;
}

bool TcpLogMirror::sendPacket(const LogPacket &packet)
{
    if (packet.length == 0U)
    {
        return false;
    }

    bool any_connected = false;

    for (size_t i = 0U; i < kMaxClients; i++)
    {
        int socket_fd = client_sockets_[i];
        if (socket_fd < 0)
        {
            continue;
        }

        size_t offset = 0U;
        bool socket_ok = true;

        while (offset < packet.length)
        {
            int sent = send(socket_fd, packet.data + offset, packet.length - offset, 0);
            if (sent > 0)
            {
                offset += static_cast<size_t>(sent);
                continue;
            }

            if (sent < 0 && errno == EINTR)
            {
                continue;
            }

            socket_ok = false;
            break;
        }

        if (!socket_ok)
        {
            int send_errno = errno;
            ESP_LOGW(TAG, "Log client slot %u disconnected (errno=%d)",
                     static_cast<unsigned int>(i), send_errno);
            closeClientSocket(i);
            continue;
        }

        any_connected = true;
    }

    return any_connected;
}

bool TcpLogMirror::configureClientSocket(int client_socket) const
{
    struct timeval send_timeout = {};
    send_timeout.tv_sec = 0;
    send_timeout.tv_usec = static_cast<suseconds_t>(kSocketSendTimeoutMs * 1000U);
    if (setsockopt(client_socket, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout)) < 0)
    {
        ESP_LOGW(TAG, "Failed to set SO_SNDTIMEO on log client socket");
        return false;
    }

    int keepalive_enable = 1;
    int keepalive_idle_sec = static_cast<int>(kKeepAliveIdleSec);
    int keepalive_interval_sec = static_cast<int>(kKeepAliveIntervalSec);
    int keepalive_probe_count = static_cast<int>(kKeepAliveProbeCount);

    if (setsockopt(client_socket, SOL_SOCKET, SO_KEEPALIVE, &keepalive_enable,
                   sizeof(keepalive_enable)) < 0)
    {
        ESP_LOGW(TAG, "Failed to enable SO_KEEPALIVE on log client socket");
        return false;
    }
    if (setsockopt(client_socket, IPPROTO_TCP, TCP_KEEPIDLE, &keepalive_idle_sec,
                   sizeof(keepalive_idle_sec)) < 0)
    {
        ESP_LOGW(TAG, "Failed to set TCP_KEEPIDLE on log client socket");
        return false;
    }
    if (setsockopt(client_socket, IPPROTO_TCP, TCP_KEEPINTVL, &keepalive_interval_sec,
                   sizeof(keepalive_interval_sec)) < 0)
    {
        ESP_LOGW(TAG, "Failed to set TCP_KEEPINTVL on log client socket");
        return false;
    }
    if (setsockopt(client_socket, IPPROTO_TCP, TCP_KEEPCNT, &keepalive_probe_count,
                   sizeof(keepalive_probe_count)) < 0)
    {
        ESP_LOGW(TAG, "Failed to set TCP_KEEPCNT on log client socket");
        return false;
    }

    return true;
}

int TcpLogMirror::findFreeClientSlot() const
{
    for (size_t i = 0U; i < kMaxClients; i++)
    {
        if (client_sockets_[i] < 0)
        {
            return static_cast<int>(i);
        }
    }

    return -1;
}

void TcpLogMirror::refreshClientCount()
{
    uint32_t count = 0U;
    for (size_t i = 0U; i < kMaxClients; i++)
    {
        if (client_sockets_[i] >= 0)
        {
            count++;
        }
    }
    connected_clients_.store(count, std::memory_order_relaxed);
}

void TcpLogMirror::closeClientSocket(size_t index)
{
    if (index >= kMaxClients)
    {
        return;
    }

    int socket_fd = client_sockets_[index];
    if (socket_fd >= 0)
    {
        shutdown(socket_fd, SHUT_RDWR);
        lwip_close(socket_fd);
        client_sockets_[index] = -1;
    }

    refreshClientCount();
}

void TcpLogMirror::closeAllClientSockets()
{
    for (size_t i = 0U; i < kMaxClients; i++)
    {
        closeClientSocket(i);
    }
}

void TcpLogMirror::closeListenSocket()
{
    if (listen_socket_ >= 0)
    {
        shutdown(listen_socket_, SHUT_RDWR);
        lwip_close(listen_socket_);
        listen_socket_ = -1;
    }
}

void TcpLogMirror::flushQueue()
{
    if (log_queue_ != nullptr)
    {
        (void)xQueueReset(log_queue_);
    }
}

void TcpLogMirror::enqueueLog(const char *format, va_list args)
{
    if (log_queue_ == nullptr)
    {
        return;
    }

    LogPacket packet = {};
    int written = std::vsnprintf(packet.data, sizeof(packet.data), format, args);
    if (written <= 0)
    {
        return;
    }

    size_t copy_len = static_cast<size_t>(written);
    if (copy_len >= sizeof(packet.data))
    {
        copy_len = sizeof(packet.data) - 1U;
    }
    packet.length = static_cast<uint16_t>(copy_len);

    if (packet.length == 0U)
    {
        return;
    }

    appendHistory(packet);

    BaseType_t queued = xQueueSend(log_queue_, &packet, 0U);
    if (queued == pdTRUE)
    {
        return;
    }

    dropped_packets_.fetch_add(1U, std::memory_order_relaxed);
    LogPacket stale = {};
    (void)xQueueReceive(log_queue_, &stale, 0U);
    if (xQueueSend(log_queue_, &packet, 0U) != pdTRUE)
    {
        dropped_packets_.fetch_add(1U, std::memory_order_relaxed);
    }
}

void TcpLogMirror::appendHistory(const LogPacket &packet)
{
    if (packet.length == 0U || history_mutex_ == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(history_mutex_, 0U) != pdTRUE)
    {
        return;
    }

    LogHistoryEntry &entry = history_storage_[history_head_];
    entry.timestamp_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000LL);

    size_t copy_len = static_cast<size_t>(packet.length);
    if (copy_len >= kMaxLogPacketBytes)
    {
        copy_len = kMaxLogPacketBytes - 1U;
    }
    if (copy_len > 0U)
    {
        (void)std::memcpy(entry.data, packet.data, copy_len);
    }
    entry.data[copy_len] = '\0';

    history_head_ = (history_head_ + 1U) % kHistoryDepth;
    if (history_count_ < kHistoryDepth)
    {
        history_count_++;
    }

    xSemaphoreGive(history_mutex_);
}

void TcpLogMirror::installLogHook()
{
    if (s_active_mirror != nullptr)
    {
        ESP_LOGW(TAG, "Log hook already active; skipping install");
        return;
    }

    s_active_mirror = this;
    s_previous_vprintf = esp_log_set_vprintf(&TcpLogMirror::logVprintfHook);
}

void TcpLogMirror::removeLogHook()
{
    if (s_active_mirror != this)
    {
        return;
    }

    if (s_previous_vprintf != nullptr)
    {
        (void)esp_log_set_vprintf(s_previous_vprintf);
    }
    s_previous_vprintf = nullptr;
    s_active_mirror = nullptr;
}

} // namespace PMLogging
