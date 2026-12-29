// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file network_services_starter.h
 * @brief Starts the internet-only services (timezone detection, the product's own) after the
 *        network comes up, and stops them while a setup hotspot is open
 *
 * They need internet, so they are started on a network-up event rather than at boot. Starting them at boot
 * would create tasks holding their internal stacks through SoftAP provisioning, where they can do nothing and
 * where that memory is the difference between the provisioning portal working and failing to receive a POST
 * body. DeviceGateway owns one and starts it from start().
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include <cstdint>

namespace PMCore
{
enum class NetworkConnectivityState;
}
namespace PMWifi
{
class WiFiManager;
}

namespace PMGateway
{

class GatewayExtension;

class NetworkServicesStarter
{
  public:
    NetworkServicesStarter() = default;
    NetworkServicesStarter(const NetworkServicesStarter &) = delete;
    NetworkServicesStarter &operator=(const NetworkServicesStarter &) = delete;

    /**
     * @brief Create the start timer, subscribe to network-up and, with @p wifi, to the
     *        setup hotspot opening (once; a second call re-registers only the hotspot hook)
     *
     * @p extension has services of its own; it must outlive this object.
     */
    esp_err_t start(PMWifi::WiFiManager *wifi, GatewayExtension &extension);

    /** Shut the services down (non-blocking). */
    void stop();

  private:
    /// First attempt is delayed past the provisioning AP->STA handover, where the
    /// largest free internal block briefly dips below what these tasks need.
    static constexpr uint32_t kNetworkServiceStartDelayMs = 15000U;
    /// Retry cadence if an attempt still cannot get its contiguous stack.
    static constexpr uint32_t kNetworkServiceRetryDelayMs = 30000U;
    /// Give up after this many attempts rather than retrying forever.
    static constexpr uint32_t kNetworkServiceMaxAttempts = 10U;

    static void networkServicesTimerCb(TimerHandle_t timer);
    static void onNetworkUpStartServices(PMCore::NetworkConnectivityState state, void *ctx);
    static void onSetupHotspotOpened(void *ctx);

    /// Listener id for the network-dependent service startup (ConnectivityNotifier::ListenerId).
    uint32_t network_services_listener_ = 0U;
    StaticTimer_t network_services_timer_storage_ = {};
    TimerHandle_t network_services_timer_ = nullptr;
    uint32_t network_services_attempts_ = 0U;
    GatewayExtension *extension_ = nullptr; ///< start()
};

} // namespace PMGateway
