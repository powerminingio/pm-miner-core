// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_transport.cpp
 * @brief Shared byte transport and receive task for all pool protocols
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool_transport.h"
#include "core/generated/component_manifest.h"
#include "helpers/memory/heap_caps_helper.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_system.h"

#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/dns.h"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>

static const char *TAG = "PoolTransport";
static constexpr BaseType_t kStratumTaskCore =
#if (portNUM_PROCESSORS > 1)
    0;
#else
    tskNO_AFFINITY;
#endif
static constexpr uint32_t kRecvWakeNotifyBit = 1U;
static constexpr uint32_t kParkPollMs = 10U;     ///< Poll step while waiting for the reader
static constexpr uint32_t kParkMarginMs = 1000U; ///< Slack on top of one socket timeout
static constexpr uint32_t kTlsPollMs = 1000U;    ///< select() bound per TLS read wait

/* Deliberately a static array, not a caps allocation: this is a 16 KB *contiguous*
 * CacheSafe stack, and CacheSafe has no PSRAM fallback. A runtime allocation that
 * loses the race with heap fragmentation would leave the miner silently not mining.
 * DEVELOPER.md section 12 (static stacks) records this; test_stratum_and_gateway_tasks_use_domain_memory_policy
 * enforces it. */
static INTERNAL_STACK_BSS_ATTR StackType_t
    s_recv_task_stack[GeneratedConfig::Pool::kStratumRecvStackSize] = {};
static StaticTask_t s_recv_task_storage = {};

/* The accumulation buffer lives in PSRAM: it is only ever touched from the receive
 * task and from protocol code running on it, never from an ISR or with the flash
 * cache disabled. */
EXT_RAM_BSS_ATTR static uint8_t s_rx_buffer[PMPool::kRecvBufferSize] = {};

/* Transmit staging, in PSRAM for the same reason: one protocol is attached at a time,
 * so every client composes its outgoing message here under tx_mutex_. */
EXT_RAM_BSS_ATTR static uint8_t s_tx_staging[PMPool::kTxStagingBufferSize] = {};

/* esp-tls keeps the pointer for the duration of the connect, so it must outlive the
 * call; the values never change. */
static tls_keep_alive_cfg_t s_tls_keep_alive = {true, PMPool::kKeepAliveIdleSec,
                                                PMPool::kKeepAliveIntervalSec,
                                                PMPool::kKeepAliveProbeCount};

namespace
{

/**
 * @brief Enable TCP keepalive so a half-open link is noticed within about a minute
 *
 * @param sock Socket descriptor
 */
void applyKeepAlive(int sock)
{
    int enable = 1;
    int idle = PMPool::kKeepAliveIdleSec;
    int interval = PMPool::kKeepAliveIntervalSec;
    int count = PMPool::kKeepAliveProbeCount;

    if ((setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &enable, sizeof(enable)) < 0) ||
        (setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) < 0) ||
        (setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval)) < 0) ||
        (setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count)) < 0))
    {
        ESP_LOGW(TAG, "Failed to enable TCP keepalive: errno=%d", errno);
    }
}

/**
 * @brief connect() with a deadline
 *
 * lwIP's blocking connect() is bounded only by its SYN retries, which can run
 * well past a minute. This connects non-blocking, waits in select() and restores
 * blocking mode for the receive path.
 *
 * @param sock Socket descriptor
 * @param addr Peer address
 * @param addr_len Peer address length
 * @param timeout_ms Deadline in milliseconds
 * @return 0 on success, otherwise the errno (ETIMEDOUT on deadline)
 */
int connectWithTimeout(int sock, const struct sockaddr *addr, socklen_t addr_len,
                       uint32_t timeout_ms)
{
    const int flags = fcntl(sock, F_GETFL, 0);
    if ((flags < 0) || (fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0))
    {
        return (errno != 0) ? errno : EIO;
    }

    int result = 0;
    if (::connect(sock, addr, addr_len) != 0)
    {
        if (errno != EINPROGRESS)
        {
            result = errno;
        }
        else
        {
            fd_set write_fds;
            FD_ZERO(&write_fds);
            FD_SET(sock, &write_fds);
            struct timeval timeout = {};
            timeout.tv_sec = static_cast<long>(timeout_ms / 1000U);
            timeout.tv_usec = static_cast<long>((timeout_ms % 1000U) * 1000U);

            const int ready = select(sock + 1, nullptr, &write_fds, nullptr, &timeout);
            if (ready == 0)
            {
                result = ETIMEDOUT;
            }
            else if (ready < 0)
            {
                result = errno;
            }
            else
            {
                int so_error = 0;
                socklen_t so_len = sizeof(so_error);
                result = (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_error, &so_len) == 0)
                             ? so_error
                             : errno;
            }
        }
    }

    if ((fcntl(sock, F_SETFL, flags) < 0) && (result == 0))
    {
        result = errno;
    }

    return result;
}

/**
 * @brief Describe a socket errno for a fault detail
 *
 * @param err errno value
 * @param out Output buffer
 * @param out_len Output buffer size
 */
void describeErrno(int err, char *out, size_t out_len)
{
    if (err == ETIMEDOUT)
    {
        (void)std::snprintf(out, out_len, "no answer within %lu s",
                            static_cast<unsigned long>(PMPool::kConnectTimeoutMs / 1000U));
    }
    else
    {
        (void)std::snprintf(out, out_len, "%s (errno %d)", std::strerror(err), err);
    }
}

/**
 * @brief Resolve a host and open a TCP connection to it with a deadline
 *
 * @param hostname Host name or IP
 * @param port Port
 * @param timeout_ms Connect deadline
 * @param out_sock Connected socket on success, -1 otherwise
 * @param out_failure Why it failed (untouched on success)
 * @return ESP_OK, ESP_ERR_NOT_FOUND (DNS) or ESP_FAIL (socket or connect)
 */
esp_err_t openTcp(const char *hostname, uint16_t port, uint32_t timeout_ms, int *out_sock,
                  PMPool::PoolFailureInfo *out_failure)
{
    *out_sock = -1;

    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    char port_str[8];
    (void)std::snprintf(port_str, sizeof(port_str), "%u", static_cast<unsigned int>(port));

    struct addrinfo *addr_list = nullptr;
    const int dns_err = getaddrinfo(hostname, port_str, &hints, &addr_list);
    if ((dns_err != 0) || (addr_list == nullptr))
    {
        ESP_LOGE(TAG, "DNS resolution failed for %s: %d", hostname, dns_err);
        if (addr_list != nullptr)
        {
            freeaddrinfo(addr_list);
        }
        *out_failure = PMPool::makePoolFailure(PMPool::PoolFailure::DNS, hostname);
        return ESP_ERR_NOT_FOUND;
    }

    const int sock = socket(addr_list->ai_family, addr_list->ai_socktype, addr_list->ai_protocol);
    if (sock < 0)
    {
        const int err = errno;
        ESP_LOGE(TAG, "Failed to create socket: errno=%d", err);
        freeaddrinfo(addr_list);
        *out_failure = PMPool::makePoolFailure(PMPool::PoolFailure::CONNECT, nullptr);
        describeErrno(err, out_failure->detail, sizeof(out_failure->detail));
        return ESP_FAIL;
    }

    const int conn_err = connectWithTimeout(sock, addr_list->ai_addr, addr_list->ai_addrlen,
                                            timeout_ms);
    freeaddrinfo(addr_list);

    if (conn_err != 0)
    {
        ESP_LOGE(TAG, "Socket connect to %s:%u failed: errno=%d", hostname,
                 static_cast<unsigned int>(port), conn_err);
        ::close(sock);
        *out_failure = PMPool::makePoolFailure(PMPool::PoolFailure::CONNECT, nullptr);
        describeErrno(conn_err, out_failure->detail, sizeof(out_failure->detail));
        return ESP_FAIL;
    }

    *out_sock = sock;
    return ESP_OK;
}

/**
 * @brief Map an esp-tls connect error onto a pool failure kind
 *
 * @param last_error Value from esp_tls_get_and_clear_last_error()
 * @return DNS, CONNECT or TLS
 */
PMPool::PoolFailure classifyTlsError(esp_err_t last_error)
{
    switch (last_error)
    {
    case ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME:
        return PMPool::PoolFailure::DNS;

    case ESP_ERR_ESP_TLS_CANNOT_CREATE_SOCKET:
    case ESP_ERR_ESP_TLS_UNSUPPORTED_PROTOCOL_FAMILY:
    case ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST:
    case ESP_ERR_ESP_TLS_SOCKET_SETOPT_FAILED:
    case ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT:
    case ESP_ERR_ESP_TLS_TCP_CLOSED_FIN:
        return PMPool::PoolFailure::CONNECT;

    default:
        return PMPool::PoolFailure::TLS;
    }
}

/// Set by the shutdown handler: esp_restart() is under way.
std::atomic<bool> s_system_restarting{false};
bool s_shutdown_handler_registered = false;

void onSystemShutdown()
{
    s_system_restarting.store(true, std::memory_order_release);
}

/**
 * @brief Note a restart before Wi-Fi goes down under the receive task
 *
 * esp_restart() runs its shutdown handlers last-registered first. Wi-Fi registers
 * esp_wifi_stop() when it initialises, so this is registered on the first
 * connection, which needs Wi-Fi, and therefore runs first. The receive error that
 * follows is then the restart, not a fault, and is not logged as an error.
 */
void registerShutdownHandlerOnce()
{
    if (s_shutdown_handler_registered)
    {
        return;
    }
    // One attempt: if all five slots are taken, the cost is one error line per restart.
    s_shutdown_handler_registered = true;
    const esp_err_t err = esp_register_shutdown_handler(&onSystemShutdown);
    if ((err != ESP_OK) && (err != ESP_ERR_INVALID_STATE))
    {
        ESP_LOGW(TAG, "Shutdown handler not registered: %s", esp_err_to_name(err));
    }
}

} // namespace

namespace PMPool
{

// ============================================================================
// Construction / Instance
// ============================================================================

PoolTransport::PoolTransport()
    : config_{}, sink_(nullptr), socket_fd_(-1), tls_handle_(nullptr), stop_requested_(false),
      recv_parked_(true), recv_stack_watch_(), rx_len_(0), stats_{}, open_failure_{},
      redirect_host_{}, redirect_port_(0U), redirect_pending_(false), link_down_hook_(nullptr),
      link_down_hook_ctx_(nullptr), io_mutex_(nullptr), tx_mutex_(nullptr),
      recv_task_(nullptr)
{
    io_mutex_ = xSemaphoreCreateMutexStatic(&io_mutex_storage_);
    if (io_mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create transport mutex");
    }
    tx_mutex_ = xSemaphoreCreateMutexStatic(&tx_mutex_storage_);
    if (tx_mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create transmit staging mutex");
    }
}

PoolTransport &PoolTransport::instance()
{
    static PoolTransport s_instance;
    return s_instance;
}

// ============================================================================
// Attach / Detach
// ============================================================================

esp_err_t PoolTransport::attach(IPoolProtocolSink *sink, const PoolTransportConfig &config)
{
    if (sink == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t needed = sink->maxFrameBytes();
    if (needed > sizeof(s_rx_buffer))
    {
        ESP_LOGE(TAG, "Protocol needs a %zu byte frame but the receive buffer is %zu", needed,
                 sizeof(s_rx_buffer));
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "attach: mutex timeout");
        return ESP_ERR_TIMEOUT;
    }

    IPoolProtocolSink *current = sink_.load(std::memory_order_acquire);
    if (current != nullptr && current != sink)
    {
        ESP_LOGE(TAG, "attach: another protocol is still attached");
        xSemaphoreGive(io_mutex_);
        return ESP_ERR_INVALID_STATE;
    }

    config_ = config;

    /* Reset the counters on every attach. The gateway derives its pool TCP error
     * metric from a delta and rebaselines on a client change; leaving a previous
     * protocol's totals in place would emit one bogus spike after a switch. */
    stats_ = PoolTransportStats{};
    rx_len_ = 0U;
    stop_requested_ = false;

    sink_.store(sink, std::memory_order_release);
    xSemaphoreGive(io_mutex_);

    return ESP_OK;
}

void PoolTransport::detach(IPoolProtocolSink *sink)
{
    if (sink == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGW(TAG, "detach: mutex timeout");
        return;
    }

    if (sink_.load(std::memory_order_acquire) == sink)
    {
        sink_.store(nullptr, std::memory_order_release);
    }

    xSemaphoreGive(io_mutex_);
}

// ============================================================================
// Receive task
// ============================================================================

esp_err_t PoolTransport::prepareReceiveTask()
{
    return ensureRecvTaskStarted();
}

esp_err_t PoolTransport::ensureRecvTaskStarted()
{
    if (recv_task_ != nullptr)
    {
        return ESP_OK;
    }

    recv_task_ = xTaskCreateStaticPinnedToCore(
        receiveTask, GeneratedConfig::Pool::kStratumRecvName,
        GeneratedConfig::Pool::kStratumRecvStackSize, this,
        GeneratedConfig::Pool::kStratumRecvPriority, s_recv_task_stack, &s_recv_task_storage,
        kStratumTaskCore);
    if (recv_task_ == nullptr)
    {
        PMHelpers::logTaskCreateFailure(GeneratedConfig::Pool::kStratumRecvName,
                                        PMHelpers::TaskMemoryDomain::CacheSafe);
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

bool PoolTransport::isParked() const
{
    return recv_parked_;
}

bool PoolTransport::txStagingReady() const
{
    return tx_mutex_ != nullptr;
}

void *PoolTransport::acquireTxStaging(uint32_t timeout_ms)
{
    if (tx_mutex_ == nullptr ||
        xSemaphoreTake(tx_mutex_, pdMS_TO_TICKS(timeout_ms)) != pdTRUE)
    {
        return nullptr;
    }
    return s_tx_staging;
}

void PoolTransport::releaseTxStaging()
{
    (void)xSemaphoreGive(tx_mutex_);
}

// ============================================================================
// Link lifecycle
// ============================================================================

esp_err_t PoolTransport::open()
{
    IPoolProtocolSink *sink = sink_.load(std::memory_order_acquire);
    if (sink == nullptr)
    {
        ESP_LOGE(TAG, "open: no protocol attached");
        return ESP_ERR_INVALID_STATE;
    }

    stop_requested_ = false;

    PoolFailureInfo failure = {};
    esp_err_t err = openLink(&failure);

    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        open_failure_ = failure;
        if (err == ESP_OK)
        {
            stats_.connection_count++;
            rx_len_ = 0U;
        }
        xSemaphoreGive(io_mutex_);
    }

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to connect socket: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Connected to %s:%u", config_.hostname, config_.port);

    const esp_err_t task_err = ensureRecvTaskStarted();
    if (task_err != ESP_OK)
    {
        closeLink();
        return task_err;
    }

    /* Wake the receive task BEFORE running the handshake. The protocol handshake is
     * asynchronous: onLinkUp() only sends the first message, and its reply is read by
     * this task. Waking afterwards would drop that reply. */
    stop_requested_ = false;
    recv_parked_ = false;
    (void)xTaskNotify(recv_task_, kRecvWakeNotifyBit, eSetBits);

    err = sink->onLinkUp();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Protocol handshake failed: %s", esp_err_to_name(err));
        // The receive task is already awake and may be inside a read.
        stopReceiverAndCloseLink();
        if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            open_failure_ = makePoolFailure(PoolFailure::PROTOCOL, "handshake could not be sent");
            xSemaphoreGive(io_mutex_);
        }
    }

    return err;
}

PoolFailureInfo PoolTransport::lastOpenFailure() const
{
    PoolFailureInfo failure = {};
    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        failure = open_failure_;
        xSemaphoreGive(io_mutex_);
    }
    return failure;
}

esp_err_t PoolTransport::close(PoolLinkDownReason reason)
{
    IPoolProtocolSink *sink = sink_.load(std::memory_order_acquire);

    if (onReceiveTask())
    {
        // No caller does this; waiting for our own task to park would deadlock.
        stop_requested_ = true;
        closeLink();
    }
    else
    {
        stopReceiverAndCloseLink();
    }

    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        stop_requested_ = false;
        rx_len_ = 0U;
        stats_.disconnect_count++;
        xSemaphoreGive(io_mutex_);
    }

    if (sink != nullptr)
    {
        sink->onLinkDown(reason);
    }

    return ESP_OK;
}

bool PoolTransport::isLinkUp() const
{
    return (tls_handle_ != nullptr) || (socket_fd_ >= 0);
}

void PoolTransport::dropLink()
{
    if (onReceiveTask() || recv_parked_)
    {
        closeLink();
    }
    else
    {
        // The receive task may be inside a read: wake it, and let it free the
        // link on its error path.
        interruptLink();
    }
}

void PoolTransport::setLinkDownHook(PoolLinkDownHook hook, void *ctx)
{
    link_down_hook_ctx_.store(ctx, std::memory_order_relaxed);
    link_down_hook_.store(hook, std::memory_order_release);
}

void PoolTransport::redirect(const char *hostname, uint16_t port)
{
    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGW(TAG, "redirect: mutex timeout");
        return;
    }

    if (hostname != nullptr && hostname[0] != '\0')
    {
        std::snprintf(redirect_host_, sizeof(redirect_host_), "%s", hostname);
    }
    else
    {
        std::snprintf(redirect_host_, sizeof(redirect_host_), "%s", config_.hostname);
    }
    redirect_port_ = (port != 0U) ? port : config_.port;
    redirect_pending_ = true;

    xSemaphoreGive(io_mutex_);
}

bool PoolTransport::takeRedirect(char *out_hostname, size_t hostname_len, uint16_t *out_port)
{
    if (out_hostname == nullptr || hostname_len == 0U || out_port == nullptr)
    {
        return false;
    }

    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return false;
    }

    const bool pending = redirect_pending_;
    if (pending)
    {
        std::snprintf(out_hostname, hostname_len, "%s", redirect_host_);
        *out_port = redirect_port_;
        redirect_pending_ = false;
    }

    xSemaphoreGive(io_mutex_);

    return pending;
}

esp_err_t PoolTransport::probeEndpoint(const char *hostname, uint16_t port, uint32_t timeout_ms,
                                       PoolFailureInfo *out_failure)
{
    if (hostname == nullptr || hostname[0] == '\0' || port == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    PoolFailureInfo failure = {};
    int sock = -1;
    const esp_err_t err = openTcp(hostname, port, timeout_ms, &sock, &failure);
    if (sock >= 0)
    {
        shutdown(sock, SHUT_RDWR);
        ::close(sock);
    }

    if (out_failure != nullptr)
    {
        *out_failure = failure;
    }

    return err;
}

esp_err_t PoolTransport::getStats(PoolTransportStats *out) const
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    *out = stats_;
    xSemaphoreGive(io_mutex_);

    return ESP_OK;
}

// ============================================================================
// Internal: Socket Operations
// ============================================================================

esp_err_t PoolTransport::openLink(PoolFailureInfo *out_failure)
{
    registerShutdownHandlerOnce();

    if (config_.use_tls)
    {
        // ===== TLS connection via ESP-TLS =====
        ESP_LOGI(TAG, "Connecting (TLS) to %s:%u...", config_.hostname, config_.port);

        esp_tls_cfg_t tls_cfg = {};
        // Bounds connect plus handshake; esp-tls also applies it as the socket timeout.
        tls_cfg.timeout_ms = static_cast<int>(kConnectTimeoutMs);
        tls_cfg.keep_alive_cfg = &s_tls_keep_alive;
        if (config_.skip_cert_verify)
        {
#if defined(CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY)
            ESP_LOGW(TAG, "TLS certificate verification DISABLED (insecure)");
#else
            ESP_LOGE(TAG,
                     "skip_cert_verify requested but ESP-TLS insecure verify bypass is not enabled");
            *out_failure = makePoolFailure(PoolFailure::CONFIG, "skip-verify not built in");
            return ESP_ERR_NOT_SUPPORTED;
#endif
        }
        else
        {
            // ESP-IDF v6 requires an explicit server verification source for TLS clients.
            tls_cfg.crt_bundle_attach = esp_crt_bundle_attach;
        }

        tls_handle_ = esp_tls_init();
        if (tls_handle_ == nullptr)
        {
            ESP_LOGE(TAG, "Failed to allocate ESP-TLS handle");
            *out_failure = makePoolFailure(PoolFailure::TLS, "out of memory");
            return ESP_ERR_NO_MEM;
        }

        int ret = esp_tls_conn_new_sync(config_.hostname, strlen(config_.hostname), config_.port,
                                        &tls_cfg, tls_handle_);
        if (ret != 1)
        {
            esp_err_t last_error = ESP_FAIL;
            int tls_code = 0;
            int tls_flags = 0;
            esp_tls_error_handle_t error_handle = nullptr;
            if (esp_tls_get_error_handle(tls_handle_, &error_handle) == ESP_OK)
            {
                last_error = esp_tls_get_and_clear_last_error(error_handle, &tls_code, &tls_flags);
            }

            ESP_LOGE(TAG, "TLS connection failed to %s:%u: %s (mbedtls %d, flags=0x%x)",
                     config_.hostname, config_.port, esp_err_to_name(last_error), tls_code,
                     static_cast<unsigned int>(tls_flags));

            const PoolFailure kind = classifyTlsError(last_error);
            if (kind == PoolFailure::DNS)
            {
                *out_failure = makePoolFailure(kind, config_.hostname);
            }
            else if (tls_flags != 0)
            {
                *out_failure = makePoolFailure(kind, nullptr);
                (void)std::snprintf(out_failure->detail, sizeof(out_failure->detail),
                                    "certificate rejected (flags 0x%x)",
                                    static_cast<unsigned int>(tls_flags));
            }
            else
            {
                *out_failure = makePoolFailure(kind, esp_err_to_name(last_error));
            }

            esp_tls_conn_destroy(tls_handle_);
            tls_handle_ = nullptr;
            recordTransportError();
            return ESP_FAIL;
        }

        // Get underlying socket fd for select/timeout operations
        int fd = -1;
        esp_tls_get_conn_sockfd(tls_handle_, &fd);

        /* From here every call on the TLS context runs under io_mutex_ (readTls,
         * sendAllLocked), so none may block inside mbedTLS: the socket goes
         * non-blocking and waits are select() calls. */
        const int flags = (fd >= 0) ? fcntl(fd, F_GETFL, 0) : -1;
        if ((flags < 0) || (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0))
        {
            ESP_LOGE(TAG, "TLS socket could not be made non-blocking (fd=%d, errno %d)", fd,
                     errno);
            *out_failure = makePoolFailure(PoolFailure::TLS, "socket setup failed");
            esp_tls_conn_destroy(tls_handle_);
            tls_handle_ = nullptr;
            recordTransportError();
            return ESP_FAIL;
        }
        socket_fd_ = fd;

        ESP_LOGI(TAG, "TLS connection established to %s:%u", config_.hostname, config_.port);
    }
    else
    {
        // ===== Plain TCP connection =====
        ESP_LOGI(TAG, "Connecting to %s:%u...", config_.hostname, config_.port);

        int sock = -1;
        const esp_err_t tcp_err =
            openTcp(config_.hostname, config_.port, kConnectTimeoutMs, &sock, out_failure);
        if (tcp_err != ESP_OK)
        {
            recordTransportError();
            return tcp_err;
        }

        struct timeval timeout;
        timeout.tv_sec = kSocketRecvTimeoutMs / 1000;
        timeout.tv_usec = (kSocketRecvTimeoutMs % 1000) * 1000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        applyKeepAlive(sock);

        socket_fd_ = sock;

        ESP_LOGI(TAG, "TCP connection established (fd=%d)", socket_fd_);
    }

    return ESP_OK;
}

void PoolTransport::recordTransportError()
{
    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGW(TAG, "Transport error counter mutex timeout");
        return;
    }

    stats_.transport_error_count++;
    xSemaphoreGive(io_mutex_);
}

void PoolTransport::closeLink()
{
    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "closeLink: mutex timeout");
        return;
    }

    if (tls_handle_ != nullptr)
    {
        esp_tls_conn_destroy(tls_handle_);
        tls_handle_ = nullptr;
        socket_fd_ = -1; // Owned by TLS handle, already closed
        ESP_LOGD(TAG, "TLS connection closed");
    }
    else if (socket_fd_ >= 0)
    {
        shutdown(socket_fd_, SHUT_RDWR);
        ::close(socket_fd_);
        socket_fd_ = -1;
        ESP_LOGD(TAG, "Socket closed");
    }

    xSemaphoreGive(io_mutex_);
}

void PoolTransport::interruptLink()
{
    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "interruptLink: mutex timeout");
        return;
    }

    // For TLS this is the socket esp-tls owns. Shutting it down wakes the
    // reader's select() (TLS) or recv() (TCP) while nothing is freed.
    if (socket_fd_ >= 0)
    {
        (void)shutdown(socket_fd_, SHUT_RDWR);
    }

    xSemaphoreGive(io_mutex_);
}

bool PoolTransport::waitForReceiverParked(uint32_t timeout_ms) const
{
    uint32_t waited_ms = 0U;
    while (!recv_parked_)
    {
        if (waited_ms >= timeout_ms)
        {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(kParkPollMs));
        waited_ms += kParkPollMs;
    }
    return true;
}

void PoolTransport::stopReceiverAndCloseLink()
{
    stop_requested_ = true;
    interruptLink();

    const TickType_t start = xTaskGetTickCount();
    // A read that began just before the shutdown ends within one socket timeout.
    if (waitForReceiverParked(kSocketRecvTimeoutMs + kParkMarginMs))
    {
        ESP_LOGI(TAG, "Receive task parked after %lu ms; closing link",
                 static_cast<unsigned long>(pdTICKS_TO_MS(xTaskGetTickCount() - start)));
        closeLink();
        return;
    }

    /* Freeing the TLS context under a reader corrupts the heap, so leak it
     * instead. The reader finds no link when it returns and parks. */
    ESP_LOGE(TAG, "Receive task did not park; abandoning the link instead of freeing it");
    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        tls_handle_ = nullptr;
        socket_fd_ = -1;
        xSemaphoreGive(io_mutex_);
    }
}

int PoolTransport::readTls(uint8_t *dst, size_t space)
{
    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_TLS_ERR_SSL_WANT_READ; // a send holds the link; try again
    }
    if (tls_handle_ == nullptr)
    {
        xSemaphoreGive(io_mutex_);
        return ESP_TLS_ERR_SSL_WANT_READ; // the loop notices the missing link
    }
    const int fd = socket_fd_;
    const bool decrypted_pending = (esp_tls_get_bytes_avail(tls_handle_) > 0);
    xSemaphoreGive(io_mutex_);

    if (!decrypted_pending)
    {
        // Wait for the socket outside the lock, so sends are never held up.
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(fd, &read_fds);
        struct timeval tv = {};
        tv.tv_sec = static_cast<time_t>(kTlsPollMs / 1000U);
        tv.tv_usec = static_cast<suseconds_t>((kTlsPollMs % 1000U) * 1000U);
        const int ready = select(fd + 1, &read_fds, nullptr, nullptr, &tv);
        if (ready == 0)
        {
            return ESP_TLS_ERR_SSL_WANT_READ;
        }
        if (ready < 0)
        {
            return (errno == EINTR) ? ESP_TLS_ERR_SSL_WANT_READ : -1;
        }
    }

    if (stop_requested_)
    {
        // close() shut the socket down to wake us: leave mbedTLS alone.
        return ESP_TLS_ERR_SSL_WANT_READ;
    }

    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_TLS_ERR_SSL_WANT_READ;
    }
    int received = ESP_TLS_ERR_SSL_WANT_READ;
    if (tls_handle_ != nullptr)
    {
        received = static_cast<int>(esp_tls_conn_read(tls_handle_, dst, space));
    }
    xSemaphoreGive(io_mutex_);
    return received;
}

bool PoolTransport::waitTlsSocket(bool want_read, TickType_t deadline_ticks) const
{
    const TickType_t now = xTaskGetTickCount();
    if (static_cast<int32_t>(deadline_ticks - now) <= 0)
    {
        return false;
    }
    const uint32_t wait_ms = static_cast<uint32_t>(pdTICKS_TO_MS(deadline_ticks - now));

    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(socket_fd_, &fds);
    struct timeval tv = {};
    tv.tv_sec = static_cast<time_t>(wait_ms / 1000U);
    tv.tv_usec = static_cast<suseconds_t>((wait_ms % 1000U) * 1000U);
    const int ready = want_read ? select(socket_fd_ + 1, &fds, nullptr, nullptr, &tv)
                                : select(socket_fd_ + 1, nullptr, &fds, nullptr, &tv);
    return ready > 0;
}

bool PoolTransport::onReceiveTask() const
{
    return (recv_task_ != nullptr) && (xTaskGetCurrentTaskHandle() == recv_task_);
}

// ============================================================================
// Internal: Transmit
// ============================================================================

esp_err_t PoolTransport::sendAllLocked(const void *data, size_t len)
{
    const char *buf = static_cast<const char *>(data);
    size_t remaining = len;
    // The TLS socket is non-blocking; a stalled send gives up after kConnectTimeoutMs.
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(kConnectTimeoutMs);

    while (remaining > 0)
    {
        ssize_t written;
        if (tls_handle_ != nullptr)
        {
            written = esp_tls_conn_write(tls_handle_, buf, remaining);
            if ((written == ESP_TLS_ERR_SSL_WANT_WRITE) || (written == ESP_TLS_ERR_SSL_WANT_READ))
            {
                // mbedTLS needs the same buffer again once the socket can move.
                if (waitTlsSocket(written == ESP_TLS_ERR_SSL_WANT_READ, deadline))
                {
                    continue;
                }
                ESP_LOGE(TAG, "TLS send stalled (remaining=%zu)", remaining);
                stats_.transport_error_count++;
                return ESP_FAIL;
            }
        }
        else
        {
            written = ::send(socket_fd_, buf, remaining, 0);
        }

        if (written < 0)
        {
            ESP_LOGE(TAG, "Send failed (remaining=%zu): %zd", remaining, written);
            stats_.transport_error_count++;
            return ESP_FAIL;
        }
        if (written == 0)
        {
            ESP_LOGE(TAG, "Send returned 0 (connection closed?)");
            stats_.transport_error_count++;
            return ESP_FAIL;
        }

        buf += written;
        remaining -= static_cast<size_t>(written);
    }

    stats_.bytes_sent += len;

    return ESP_OK;
}

esp_err_t PoolTransport::send(const void *data, size_t len)
{
    const PoolIoVec vec = {data, len};
    return sendv(&vec, 1U);
}

esp_err_t PoolTransport::sendv(const PoolIoVec *vecs, size_t count)
{
    if (vecs == nullptr || count == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "sendv: mutex timeout");
        return ESP_ERR_TIMEOUT;
    }

    if (tls_handle_ == nullptr && socket_fd_ < 0)
    {
        ESP_LOGE(TAG, "Cannot send: not connected");
        xSemaphoreGive(io_mutex_);
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ESP_OK;
    for (size_t i = 0U; (i < count) && (err == ESP_OK); i++)
    {
        if (vecs[i].data == nullptr || vecs[i].len == 0U)
        {
            continue;
        }
        err = sendAllLocked(vecs[i].data, vecs[i].len);
    }

    xSemaphoreGive(io_mutex_);

    return err;
}

// ============================================================================
// Internal: Receive
// ============================================================================

void PoolTransport::receiveTask(void *arg)
{
    auto *self = static_cast<PoolTransport *>(arg);

    ESP_LOGI(TAG, "Receive task started (static)");

    while (true)
    {
        self->recv_parked_ = true;
        uint32_t notify_bits = 0U;
        (void)xTaskNotifyWait(0U, ULONG_MAX, &notify_bits, portMAX_DELAY);

        self->recv_parked_ = false;
        self->receiveLoop();
        PMHelpers::logCurrentTaskStackWatermark(TAG, "stratum_recv",
                                                GeneratedConfig::Pool::kStratumRecvStackSize,
                                                &self->recv_stack_watch_);
    }
}

void PoolTransport::fireLinkDownHook()
{
    const PoolLinkDownHook hook = link_down_hook_.load(std::memory_order_acquire);
    if (hook != nullptr)
    {
        hook(link_down_hook_ctx_.load(std::memory_order_relaxed));
    }
}

void PoolTransport::reportLinkLost(PoolLinkDownReason reason)
{
    IPoolProtocolSink *down_sink = sink_.load(std::memory_order_acquire);
    if (down_sink != nullptr)
    {
        down_sink->onLinkDown(reason);
    }
    fireLinkDownHook();
}

void PoolTransport::receiveLoop()
{
    while (!stop_requested_)
    {
        if (tls_handle_ == nullptr && socket_fd_ < 0)
        {
            /* The protocol ended the session from inside onBytesReceived() (a
             * pool-requested reconnect, a failed Noise handshake, a refused login)
             * and recorded why. Park; the supervisor decides what comes next. */
            fireLinkDownHook();
            return;
        }

        // Read data into buffer
        size_t space = sizeof(s_rx_buffer) - rx_len_;
        if (space == 0)
        {
            ESP_LOGW(TAG, "Receive buffer full without a complete frame, discarding");
            IPoolProtocolSink *overflow_sink = sink_.load(std::memory_order_acquire);
            if (overflow_sink != nullptr)
            {
                overflow_sink->onFramingOverflow();
            }
            rx_len_ = 0;
            continue;
        }

        int received;
        if (tls_handle_ != nullptr)
        {
            // TLS read: serialised with sends, never blocks inside mbedTLS
            received = readTls(s_rx_buffer + rx_len_, space);
        }
        else
        {
            // Plain TCP read
            received = ::recv(socket_fd_, s_rx_buffer + rx_len_, static_cast<int>(space), 0);
        }

        if (received < 0)
        {
            // For TLS: ESP_TLS_ERR_SSL_WANT_READ/WRITE = transient
            // For TCP: EAGAIN/EWOULDBLOCK = timeout (normal)
            if (tls_handle_ != nullptr)
            {
                if (received == ESP_TLS_ERR_SSL_WANT_READ || received == ESP_TLS_ERR_SSL_WANT_WRITE)
                {
                    continue;
                }
            }
            else
            {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    continue;
                }
            }

            if (stop_requested_)
            {
                // close() tore the link down under us; it reports the reason itself.
                return;
            }

            if (s_system_restarting.load(std::memory_order_acquire))
            {
                ESP_LOGI(TAG, "Receive ended: restarting");
            }
            else
            {
                ESP_LOGE(TAG, "Receive error: %d", received);
            }
            closeLink();

            if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
            {
                stats_.transport_error_count++;
                xSemaphoreGive(io_mutex_);
            }

            reportLinkLost(PoolLinkDownReason::TRANSPORT_ERROR);
            return;
        }

        if (received == 0)
        {
            if (stop_requested_)
            {
                return;
            }

            ESP_LOGW(TAG, "Connection closed by pool");
            closeLink();

            if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
            {
                stats_.disconnect_count++;
                stats_.transport_error_count++;
                xSemaphoreGive(io_mutex_);
            }

            reportLinkLost(PoolLinkDownReason::PEER_CLOSED);
            return;
        }

        if (xSemaphoreTake(io_mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            stats_.bytes_received += static_cast<uint64_t>(received);
            xSemaphoreGive(io_mutex_);
        }

        rx_len_ += static_cast<size_t>(received);

        /* Hand the accumulated bytes to the protocol and compact by whatever it
         * framed off. The transport deliberately knows nothing about newlines or
         * length prefixes. */
        IPoolProtocolSink *sink = sink_.load(std::memory_order_acquire);
        size_t consumed = 0U;
        if (sink != nullptr)
        {
            consumed = sink->onBytesReceived(s_rx_buffer, rx_len_);
        }
        else
        {
            consumed = rx_len_;
        }

        if (consumed > rx_len_)
        {
            consumed = rx_len_;
        }

        if (consumed > 0U)
        {
            const size_t remaining = rx_len_ - consumed;
            if (remaining > 0U)
            {
                memmove(s_rx_buffer, s_rx_buffer + consumed, remaining);
            }
            rx_len_ = remaining;
        }
    }
}

} // namespace PMPool
