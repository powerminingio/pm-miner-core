// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wall_clock_sync.cpp
 * @brief SNTP wall-clock sync for Wi-Fi boards
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/wall_clock_sync.h"
#include "gateway/gateway_context.h"
#include "core/connectivity_notifier.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include <sys/time.h>

namespace PMGateway
{

namespace
{

static const char *TAG = "WallClockSync";

static PMCore::ConnectivityNotifier::ListenerId network_listener_id_ = 0U;
static bool sntp_started_ = false;

static void onSntpSync(struct timeval *tv)
{
    if (tv == nullptr)
    {
        return;
    }

    ESP_LOGI(TAG, "SNTP time synchronized (epoch=%lld)", static_cast<long long>(tv->tv_sec));
}

static void startSntp()
{
    if (sntp_started_)
    {
        return;
    }

    esp_sntp_set_time_sync_notification_cb(onSntpSync);
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "0.pool.ntp.org");
    esp_sntp_setservername(1, "1.pool.ntp.org");
    esp_sntp_setservername(2, "2.pool.ntp.org");
    esp_sntp_setservername(3, "3.pool.ntp.org");
    esp_sntp_init();
    sntp_started_ = true;
    ESP_LOGI(TAG, "SNTP started (0-3.pool.ntp.org)");
}

static void stopSntp()
{
    if (!sntp_started_)
    {
        return;
    }

    esp_sntp_stop();
    sntp_started_ = false;
    ESP_LOGI(TAG, "SNTP stopped");
}

static void onNetworkState(PMCore::NetworkConnectivityState state, void *ctx)
{
    (void)ctx;

    if (state == PMCore::NetworkConnectivityState::UP)
    {
        startSntp();
    }
    else
    {
        stopSntp();
    }
}

} // namespace

esp_err_t wallClockSyncInit()
{
    if (!boardHasWifiSupport())
    {
        return ESP_OK;
    }

    if (network_listener_id_ != 0U)
    {
        return ESP_OK;
    }

    network_listener_id_ =
        PMCore::ConnectivityNotifier::instance().subscribeNetwork(onNetworkState, nullptr);

    if (PMCore::ConnectivityNotifier::instance().getNetworkState() ==
        PMCore::NetworkConnectivityState::UP)
    {
        startSntp();
    }

    return ESP_OK;
}

esp_err_t wallClockSyncShutdown()
{
    if (!boardHasWifiSupport())
    {
        return ESP_OK;
    }

    stopSntp();

    if (network_listener_id_ != 0U)
    {
        PMCore::ConnectivityNotifier::instance().unsubscribeNetwork(network_listener_id_);
        network_listener_id_ = 0U;
    }

    return ESP_OK;
}

} // namespace PMGateway
