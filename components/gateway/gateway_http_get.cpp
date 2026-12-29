// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_http_get.cpp
 * @brief HTTPS GET into a fixed buffer (see gateway_http_get.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/gateway_http_get.h"

#include "esp_crt_bundle.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include <cstdlib>
#include <cstring>
#include <strings.h>

namespace PMGateway
{

namespace
{

esp_err_t httpGetEventHandler(esp_http_client_event_t *evt)
{
    if (evt == nullptr || evt->user_data == nullptr)
    {
        return ESP_OK;
    }

    auto *body = static_cast<HttpGetBody *>(evt->user_data);
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0)
    {
        const size_t remaining = kHttpGetBodyCapacity - body->len;
        const size_t copy_len =
            (static_cast<size_t>(evt->data_len) < remaining) ? static_cast<size_t>(evt->data_len)
                                                             : remaining;
        if (copy_len > 0U)
        {
            std::memcpy(body->data + body->len, evt->data, copy_len);
            body->len += copy_len;
        }
    }

    return ESP_OK;
}

constexpr const char *kStreamTag = "HttpStream";
constexpr int kStreamChunkBytes = 1024;
/// Read buffer for streamed bodies without their own; one stream at a time.
EXT_RAM_BSS_ATTR uint8_t s_stream_chunk[kStreamChunkBytes];

esp_err_t streamEventHandler(esp_http_client_event_t *evt)
{
    if ((evt != nullptr) && (evt->event_id == HTTP_EVENT_ON_HEADER) && (evt->user_data != nullptr) &&
        (evt->header_key != nullptr) && (evt->header_value != nullptr) &&
        (strcasecmp(evt->header_key, "Retry-After") == 0))
    {
        // Seconds only; an HTTP-date reads as 0 and the back-off decides.
        const long seconds = std::strtol(evt->header_value, nullptr, 10);
        *static_cast<uint32_t *>(evt->user_data) = (seconds > 0) ? static_cast<uint32_t>(seconds) : 0U;
    }
    return ESP_OK;
}

} // namespace

esp_http_client_handle_t createHttpGetClient(const HttpGetClientOptions &options,
                                             HttpGetBody *body)
{
    if (body == nullptr)
    {
        return nullptr;
    }

    esp_http_client_config_t config = {};
    config.url = options.base_url;
    config.method = HTTP_METHOD_GET;
    config.timeout_ms = static_cast<int>(options.timeout_ms);
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = httpGetEventHandler;
    config.user_data = body;
    config.buffer_size = 1024;
    config.buffer_size_tx = 512;
#if CONFIG_MBEDTLS_DYNAMIC_BUFFER
    if (options.tls_rx_buffer_static)
    {
        config.tls_dyn_buf_strategy = HTTP_TLS_DYN_BUF_RX_STATIC;
    }
#endif

    return esp_http_client_init(&config);
}

bool httpGet(esp_http_client_handle_t client, const char *url, HttpGetBody *body,
             const char *log_tag, bool quiet_on_failure)
{
    if (client == nullptr || url == nullptr || body == nullptr)
    {
        return false;
    }

    body->len = 0U;
    body->data[0] = '\0';

    esp_http_client_set_url(client, url);
    esp_http_client_set_method(client, HTTP_METHOD_GET);

    const esp_err_t err = esp_http_client_perform(client);
    const int status_code = esp_http_client_get_status_code(client);
    if (err != ESP_OK || status_code < 200 || status_code >= 300)
    {
        if (quiet_on_failure)
        {
            ESP_LOGD(log_tag, "HTTP GET failed (%s): err=%s status=%d", url, esp_err_to_name(err),
                     status_code);
        }
        else
        {
            ESP_LOGW(log_tag, "HTTP GET failed (%s): err=%s status=%d", url, esp_err_to_name(err),
                     status_code);
        }
        return false;
    }

    if (body->len >= kHttpGetBodyCapacity)
    {
        body->len = kHttpGetBodyCapacity - 1U;
    }
    body->data[body->len] = '\0';
    return true;
}

HttpStreamResult httpGetStream(const char *url, const HttpStreamOptions &options, HttpChunkFn fn, void *ctx)
{
    HttpStreamResult result;
    if ((url == nullptr) || (fn == nullptr))
    {
        return result;
    }
    uint32_t retry_after_s = 0U;
    esp_http_client_config_t config = {};
    config.url = url;
    config.method = HTTP_METHOD_GET;
    config.timeout_ms = static_cast<int>(options.socket_timeout_ms);
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.disable_auto_redirect = true;
    config.buffer_size = 1024;
    config.buffer_size_tx = 512;
    config.common_name = options.server_name;
    config.event_handler = streamEventHandler;
    config.user_data = &retry_after_s;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr)
    {
        return result;
    }
    if (options.server_name != nullptr)
    {
        (void)esp_http_client_set_header(client, "Host", options.server_name);
    }
    // No compressed bodies: the extractor reads the bytes as they come.
    (void)esp_http_client_set_header(client, "Accept-Encoding", "identity");

    const int64_t deadline_us = esp_timer_get_time() + (static_cast<int64_t>(options.total_timeout_ms) * 1000LL);
    bool ok = (esp_http_client_open(client, 0) == ESP_OK);
    if (ok)
    {
        (void)esp_http_client_fetch_headers(client);
        result.status = esp_http_client_get_status_code(client);
        ok = (result.status >= 200) && (result.status < 300);
    }
    const bool own_buffer = (options.chunk_buffer != nullptr) && (options.chunk_buffer_size > 0U);
    uint8_t *const chunk = own_buffer ? options.chunk_buffer : s_stream_chunk;
    const int chunk_bytes = own_buffer ? static_cast<int>(options.chunk_buffer_size) : kStreamChunkBytes;
    uint32_t total = 0U;
    while (ok)
    {
        const int n = esp_http_client_read(client, static_cast<char *>(static_cast<void *>(chunk)), chunk_bytes);
        if (n < 0)
        {
            ok = false;
            break;
        }
        if (n == 0)
        {
            ok = esp_http_client_is_complete_data_received(client);
            break;
        }
        total += static_cast<uint32_t>(n);
        if (((options.max_body != 0U) && (total > options.max_body)) || (esp_timer_get_time() > deadline_us) ||
            !fn(ctx, static_cast<const char *>(static_cast<const void *>(chunk)), static_cast<size_t>(n)))
        {
            ok = false;
            break;
        }
    }
    if (!ok)
    {
        ESP_LOGD(kStreamTag, "GET %s failed: status %d after %u bytes", url, result.status, static_cast<unsigned>(total));
    }
    (void)esp_http_client_close(client);
    (void)esp_http_client_cleanup(client);
    result.ok = ok;
    result.retry_after_s = retry_after_s;
    return result;
}

} // namespace PMGateway
