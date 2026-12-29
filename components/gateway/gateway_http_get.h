// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_http_get.h
 * @brief HTTPS GET into a fixed buffer, for the gateway's background fetchers
 *
 * The BTC market poller (mempool.space) and the timezone service (timeapi.io, ip-api)
 * share it: one client per fetch batch, every response body copied into one fixed
 * buffer, cut to fit and NUL-terminated.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_http_client.h"
#include <cstddef>
#include <cstdint>

namespace PMGateway
{

static constexpr size_t kHttpGetBodyCapacity = 4096U;

/// One response body; a longer one is cut to kHttpGetBodyCapacity - 1 bytes.
struct HttpGetBody
{
    char data[kHttpGetBodyCapacity] = {};
    size_t len = 0U;
};

struct HttpGetClientOptions
{
    const char *base_url;
    uint32_t timeout_ms;
    /// With mbedTLS dynamic buffers, keep the TLS receive buffer allocated for the
    /// connection's life (the BTC poller's choice); no effect otherwise.
    bool tls_rx_buffer_static;
};

/// A client whose response data lands in @p body; nullptr when @p body is null or init fails.
esp_http_client_handle_t createHttpGetClient(const HttpGetClientOptions &options,
                                             HttpGetBody *body);

/**
 * @brief GET @p url with @p client into @p body
 *
 * @return true on a 2xx answer (body NUL-terminated); false otherwise, logged under
 *         @p log_tag as a warning, or at debug level when @p quiet_on_failure
 */
bool httpGet(esp_http_client_handle_t client, const char *url, HttpGetBody *body,
             const char *log_tag, bool quiet_on_failure);

/** Receives a streamed body in chunks; false stops the transfer. */
using HttpChunkFn = bool (*)(void *ctx, const char *data, size_t length);

struct HttpStreamOptions
{
    uint32_t socket_timeout_ms = 10000U;  ///< per read
    uint32_t total_timeout_ms = 20000U;   ///< the whole transfer
    uint32_t max_body = 0U;               ///< a longer body fails the transfer
    /// Connecting to an IP in the URL: the host name for SNI, the certificate check and the
    /// Host header (nullptr: the URL's host).
    const char *server_name = nullptr;
    /// Read buffer of a caller on another task (nullptr: the shared one, for one stream at a time).
    uint8_t *chunk_buffer = nullptr;
    size_t chunk_buffer_size = 0U;
};

struct HttpStreamResult
{
    bool ok = false;             ///< a 2xx answer, delivered whole within the limits
    int status = 0;
    uint32_t retry_after_s = 0U; ///< a Retry-After in seconds, 0 when none
};

/**
 * @brief Stream a GET's body to @p fn in chunks, never holding it whole
 *
 * Redirects are not followed (a 3xx fails). Shares nothing with httpGet()'s buffer.
 */
HttpStreamResult httpGetStream(const char *url, const HttpStreamOptions &options, HttpChunkFn fn, void *ctx);

} // namespace PMGateway
