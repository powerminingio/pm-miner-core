// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file esp_tls.h
 * @brief Host stub for ESP-IDF's esp-tls, backed by the scripted fake in net_fake.h
 *
 * pool_transport.h holds an esp_tls_t* for the TLS path; test_pool_transport.cpp drives the
 * TLS teardown through these functions and asserts on the recorded call order.
 *
 * Test scaffolding only -- never compiled into firmware.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "net_fake.h"

#include <stddef.h>
#include <stdint.h>

#define ESP_TLS_ERR_SSL_WANT_READ (-0x6900)
#define ESP_TLS_ERR_SSL_WANT_WRITE (-0x6880)

#define ESP_ERR_ESP_TLS_BASE 0x8000
#define ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME (ESP_ERR_ESP_TLS_BASE + 0x01)
#define ESP_ERR_ESP_TLS_CANNOT_CREATE_SOCKET (ESP_ERR_ESP_TLS_BASE + 0x02)
#define ESP_ERR_ESP_TLS_UNSUPPORTED_PROTOCOL_FAMILY (ESP_ERR_ESP_TLS_BASE + 0x03)
#define ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST (ESP_ERR_ESP_TLS_BASE + 0x04)
#define ESP_ERR_ESP_TLS_SOCKET_SETOPT_FAILED (ESP_ERR_ESP_TLS_BASE + 0x05)
#define ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT (ESP_ERR_ESP_TLS_BASE + 0x06)
#define ESP_ERR_ESP_TLS_TCP_CLOSED_FIN (ESP_ERR_ESP_TLS_BASE + 0x08)
#define ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED (ESP_ERR_ESP_TLS_BASE + 0x1A)

struct esp_tls
{
    int sockfd;
};
typedef struct esp_tls esp_tls_t;

struct esp_tls_last_error
{
    int unused;
};
typedef struct esp_tls_last_error *esp_tls_error_handle_t;

typedef struct tls_keep_alive_cfg
{
    bool keep_alive_enable;
    int keep_alive_idle;
    int keep_alive_interval;
    int keep_alive_count;
} tls_keep_alive_cfg_t;

typedef struct esp_tls_cfg
{
    int timeout_ms;
    tls_keep_alive_cfg_t *keep_alive_cfg;
    esp_err_t (*crt_bundle_attach)(void *conf);
} esp_tls_cfg_t;

inline esp_tls_t *esp_tls_init(void)
{
    static esp_tls_t handles[4];
    static size_t next = 0U;
    esp_tls_t *handle = &handles[next % 4U];
    next++;
    handle->sockfd = -1;
    test_stubs::net::log("tls_init");
    return handle;
}

inline int esp_tls_conn_new_sync(const char *, int, int, const esp_tls_cfg_t *, esp_tls_t *tls)
{
    auto &s = test_stubs::net::state();
    if (s.conn_new_result == 1)
    {
        tls->sockfd = s.next_fd++;
    }
    return s.conn_new_result;
}

inline esp_err_t esp_tls_get_error_handle(esp_tls_t *, esp_tls_error_handle_t *out)
{
    static esp_tls_last_error error = {};
    *out = &error;
    return ESP_OK;
}

inline esp_err_t esp_tls_get_and_clear_last_error(esp_tls_error_handle_t, int *code, int *flags)
{
    auto &s = test_stubs::net::state();
    if (code != nullptr)
    {
        *code = s.tls_code;
    }
    if (flags != nullptr)
    {
        *flags = s.tls_flags;
    }
    return s.last_error;
}

inline int esp_tls_conn_destroy(esp_tls_t *tls)
{
    test_stubs::net::log("tls_destroy");
    if (tls != nullptr)
    {
        tls->sockfd = -1;
    }
    return 0;
}

inline esp_err_t esp_tls_get_conn_sockfd(esp_tls_t *tls, int *fd)
{
    *fd = tls->sockfd;
    return ESP_OK;
}

inline ssize_t esp_tls_get_bytes_avail(esp_tls_t *)
{
    return test_stubs::net::state().tls_bytes_avail;
}

inline ssize_t esp_tls_conn_read(esp_tls_t *, void *, size_t)
{
    test_stubs::net::log("tls_read");
    return test_stubs::net::pop(test_stubs::net::state().tls_read_results,
                                static_cast<ssize_t>(ESP_TLS_ERR_SSL_WANT_READ));
}

inline ssize_t esp_tls_conn_write(esp_tls_t *, const void *, size_t len)
{
    test_stubs::net::log("tls_write");
    return test_stubs::net::pop(test_stubs::net::state().tls_write_results,
                                static_cast<ssize_t>(len));
}
