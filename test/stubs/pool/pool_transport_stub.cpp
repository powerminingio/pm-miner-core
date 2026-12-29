// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_transport_stub.cpp
 * @brief Host stand-in for PoolTransport that records what a client does
 *
 * The pool clients talk to the network only through PoolTransport, so replacing
 * it with a recorder is enough to drive them on the host: `onLinkUp()`,
 * `onBytesReceived()` and `onLinkDown()` are public sink methods, everything a
 * client sends lands in a buffer the test can decode, and dropped links and
 * pool-requested redirects are counted.
 *
 * Only the methods the clients and PoolController actually call are defined;
 * anything else would be an unresolved symbol at link time, which is the
 * behaviour we want. The primary-pool probe result is settable.
 *
 * Test scaffolding only -- never compiled into firmware.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool/pool_transport_stub.h"

#include <cstdio>
#include <cstring>

namespace PMPool
{

namespace
{
uint8_t g_sent[8192];
uint8_t g_tx_staging[kTxStagingBufferSize];
size_t g_sent_len = 0U;
uint32_t g_drop_count = 0U;
char g_redirect_host[kMaxHostnameLength] = {};
uint16_t g_redirect_port = 0U;
esp_err_t g_open_result = ESP_OK;
PoolFailureInfo g_open_failure = {};
esp_err_t g_probe_result = ESP_FAIL;
uint32_t g_probe_count = 0U;
} // namespace

void pm_test_transport_reset()
{
    g_sent_len = 0U;
    g_drop_count = 0U;
    g_redirect_host[0] = '\0';
    g_redirect_port = 0U;
    g_open_result = ESP_OK;
    g_open_failure = PoolFailureInfo{};
    g_probe_result = ESP_FAIL;
    g_probe_count = 0U;
    std::memset(g_sent, 0, sizeof(g_sent));
}

const uint8_t *pm_test_transport_sent()
{
    return g_sent;
}

size_t pm_test_transport_sent_len()
{
    return g_sent_len;
}

uint32_t pm_test_transport_drop_count()
{
    return g_drop_count;
}

const char *pm_test_transport_redirect_host()
{
    return g_redirect_host;
}

uint16_t pm_test_transport_redirect_port()
{
    return g_redirect_port;
}

void pm_test_transport_fail_open(esp_err_t result, const PoolFailureInfo &failure)
{
    g_open_result = result;
    g_open_failure = failure;
}

void pm_test_transport_set_probe_result(esp_err_t result)
{
    g_probe_result = result;
}

uint32_t pm_test_transport_probe_count()
{
    return g_probe_count;
}

PoolTransport::PoolTransport() = default;

PoolTransport &PoolTransport::instance()
{
    static PoolTransport s_instance;
    return s_instance;
}

esp_err_t PoolTransport::prepareReceiveTask()
{
    return ESP_OK;
}

esp_err_t PoolTransport::attach(IPoolProtocolSink *sink, const PoolTransportConfig &config)
{
    (void)sink;
    (void)config;
    return ESP_OK;
}

void PoolTransport::detach(IPoolProtocolSink *sink)
{
    (void)sink;
}

esp_err_t PoolTransport::open()
{
    return g_open_result;
}

PoolFailureInfo PoolTransport::lastOpenFailure() const
{
    return (g_open_result == ESP_OK) ? PoolFailureInfo{} : g_open_failure;
}

esp_err_t PoolTransport::close(PoolLinkDownReason reason)
{
    (void)reason;
    return ESP_OK;
}

bool PoolTransport::isParked() const
{
    return false;
}

bool PoolTransport::isLinkUp() const
{
    return false;
}

void PoolTransport::setLinkDownHook(PoolLinkDownHook hook, void *ctx)
{
    (void)hook;
    (void)ctx;
}

bool PoolTransport::takeRedirect(char *out_hostname, size_t hostname_len, uint16_t *out_port)
{
    if ((out_hostname == nullptr) || (hostname_len == 0U) || (out_port == nullptr) ||
        (g_redirect_host[0] == '\0'))
    {
        return false;
    }
    (void)std::snprintf(out_hostname, hostname_len, "%s", g_redirect_host);
    *out_port = g_redirect_port;
    g_redirect_host[0] = '\0';
    return true;
}

esp_err_t PoolTransport::probeEndpoint(const char *hostname, uint16_t port, uint32_t timeout_ms,
                                       PoolFailureInfo *out_failure)
{
    (void)hostname;
    (void)port;
    (void)timeout_ms;
    g_probe_count++;
    if ((out_failure != nullptr) && (g_probe_result != ESP_OK))
    {
        *out_failure = makePoolFailure(PoolFailure::CONNECT, "probe refused");
    }
    return g_probe_result;
}

bool PoolTransport::txStagingReady() const
{
    return true;
}

void *PoolTransport::acquireTxStaging(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return g_tx_staging;
}

void PoolTransport::releaseTxStaging()
{
}

void PoolTransport::redirect(const char *hostname, uint16_t port)
{
    (void)std::snprintf(g_redirect_host, sizeof(g_redirect_host), "%s",
                        (hostname != nullptr) ? hostname : "");
    g_redirect_port = port;
}

void PoolTransport::dropLink()
{
    g_drop_count++;
}

esp_err_t PoolTransport::sendv(const PoolIoVec *vecs, size_t count)
{
    if (vecs == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0U; i < count; i++)
    {
        if ((g_sent_len + vecs[i].len) > sizeof(g_sent))
        {
            return ESP_ERR_NO_MEM;
        }
        std::memcpy(g_sent + g_sent_len, vecs[i].data, vecs[i].len);
        g_sent_len += vecs[i].len;
    }
    return ESP_OK;
}

esp_err_t PoolTransport::getStats(PoolTransportStats *out) const
{
    if (out == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    std::memset(out, 0, sizeof(*out));
    return ESP_OK;
}

} // namespace PMPool
