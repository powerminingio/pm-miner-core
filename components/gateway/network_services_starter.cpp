// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file network_services_starter.cpp
 * @brief Starts the internet-only services after the network comes up (network_services_starter.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/network_services_starter.h"
#include "gateway/gateway_extension.h"
#include "gateway/timezone_service.h"
#include "core/connectivity_notifier.h"
#include "wifi/wifi_manager.h"
#include "esp_log.h"
#include <type_traits>

namespace PMGateway
{

namespace
{
const char *TAG = "DeviceGateway";
} // namespace

static_assert(std::is_same<PMCore::ConnectivityNotifier::ListenerId, uint32_t>::value,
              "network_services_listener_ holds a ConnectivityNotifier::ListenerId");

/**
 * @brief Start the network-dependent services, retrying if memory is tight.
 *
 * Deliberately idempotent: each service guards on its own task handle,
 * so repeated UP events (a flapping link, a reconnect) do not spawn duplicates.
 *
 * Runs on the FreeRTOS timer service task, whose stack is raised to 4096 in
 * sdkconfig.defaults for exactly this: timezoneServiceInit() reads NVS.
 */
void NetworkServicesStarter::networkServicesTimerCb(TimerHandle_t timer)
{
    NetworkServicesStarter &self = *static_cast<NetworkServicesStarter *>(pvTimerGetTimerID(timer));
    self.network_services_attempts_++;

    const esp_err_t tz_err = PMGateway::timezoneServiceInit();
    if (tz_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Timezone service init failed: %s", esp_err_to_name(tz_err));
    }

    const esp_err_t product_err = self.extension_->startNetworkServices();
    if (product_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Product network services failed to start: %s", esp_err_to_name(product_err));
    }

    if ((tz_err == ESP_OK) && (product_err == ESP_OK))
    {
        return;
    }

    if (self.network_services_attempts_ >= kNetworkServiceMaxAttempts)
    {
        ESP_LOGE(TAG, "Giving up starting network services after %u attempts",
                 static_cast<unsigned>(self.network_services_attempts_));
        return;
    }

    ESP_LOGW(TAG, "Retrying network service start in %u ms (attempt %u)",
             static_cast<unsigned>(kNetworkServiceRetryDelayMs),
             static_cast<unsigned>(self.network_services_attempts_ + 1U));
    (void)xTimerChangePeriod(timer, pdMS_TO_TICKS(kNetworkServiceRetryDelayMs), 0);
    (void)xTimerStart(timer, 0);
}

void NetworkServicesStarter::onNetworkUpStartServices(PMCore::NetworkConnectivityState state,
                                                      void *ctx)
{
    NetworkServicesStarter &self = *static_cast<NetworkServicesStarter *>(ctx);

    if (state != PMCore::NetworkConnectivityState::UP)
    {
        return;
    }

    /* Do not start them here. UP fires the instant the STA gets an IP, which
     * during a provisioning handover is *before* the SoftAP has been torn down:
     * AP and STA are both up, and with BLE also running the largest free
     * internal block dips below what these tasks need for their stacks.
     *
     * So arm a retry instead: the first attempt lands well after the handover,
     * and a failed attempt is retried rather than lost. Starting them is
     * idempotent, so a success is sticky and extra attempts are no-ops. */
    self.network_services_attempts_ = 0U;
    if (self.network_services_timer_ != nullptr)
    {
        (void)xTimerChangePeriod(self.network_services_timer_,
                                 pdMS_TO_TICKS(kNetworkServiceStartDelayMs), 0);
        (void)xTimerStart(self.network_services_timer_, 0);
    }
}

/**
 * @brief A setup hotspot opened (fallback or on request): stop the internet-only services.
 *
 * They can do nothing without internet, and their internal stacks are what BLE setup is short of
 * after a miner that was online falls back to the hotspot (`BLE_INIT: Malloc failed`). Both
 * shutdowns are non-blocking, which matters because this runs on the Wi-Fi timer task;
 * onNetworkUpStartServices() starts them again on the next connect.
 */
void NetworkServicesStarter::onSetupHotspotOpened(void *ctx)
{
    NetworkServicesStarter &self = *static_cast<NetworkServicesStarter *>(ctx);

    if (self.network_services_timer_ != nullptr)
    {
        (void)xTimerStop(self.network_services_timer_, 0);
    }
    (void)PMGateway::timezoneServiceShutdown();
    self.extension_->stopNetworkServices();
    ESP_LOGI(TAG, "Setup hotspot open: network services stopped until Wi-Fi is back");
}

esp_err_t NetworkServicesStarter::start(PMWifi::WiFiManager *wifi, GatewayExtension &extension)
{
    extension_ = &extension;

    /* Each service guards on its own task handle, so a flapping network
     * re-enters them harmlessly. */
    if (network_services_timer_ == nullptr)
    {
        network_services_timer_ =
            xTimerCreateStatic("gw_net_svc", pdMS_TO_TICKS(kNetworkServiceStartDelayMs), pdFALSE,
                               this, networkServicesTimerCb, &network_services_timer_storage_);
        if (network_services_timer_ == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create network service start timer");
            return ESP_FAIL;
        }
    }

    if (network_services_listener_ == 0U)
    {
        network_services_listener_ = PMCore::ConnectivityNotifier::instance().subscribeNetwork(
            onNetworkUpStartServices, this);
        if (network_services_listener_ == 0U)
        {
            ESP_LOGE(TAG, "Failed to subscribe network-dependent services to connectivity");
            return ESP_FAIL;
        }
    }

    if (wifi != nullptr)
    {
        wifi->setSetupHotspotListener(&onSetupHotspotOpened, this);
    }

    return ESP_OK;
}

void NetworkServicesStarter::stop()
{
    if (extension_ != nullptr)
    {
        extension_->stopNetworkServices();
    }
    (void)PMGateway::timezoneServiceShutdown();
}

} // namespace PMGateway
