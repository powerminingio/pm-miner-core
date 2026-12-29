// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file connectivity_notifier.h
 * @brief Global connectivity state notifier (network and pool)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>
#include "fixed_storage.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace PMCore
{

enum class NetworkConnectivityState
{
    DOWN,
    UP
};

enum class PoolConnectivityState
{
    DISCONNECTED,
    CONNECTED
};

using NetworkStateCallback = void (*)(NetworkConnectivityState state, void *ctx);
using PoolStateCallback = void (*)(PoolConnectivityState state, void *ctx);

/**
 * @brief Pub/sub notifier for connectivity state changes.
 *
 * Producers:
 * - WiFi manager publishes NetworkConnectivityState
 * - Stratum client publishes PoolConnectivityState
 *
 * Consumers may subscribe to one or both channels to pause/resume/reset logic.
 */
class ConnectivityNotifier
{
  public:
    using ListenerId = uint32_t;
    static constexpr size_t kMaxNetworkListeners = 8U;
    static constexpr size_t kMaxPoolListeners = 8U;

    static ConnectivityNotifier &instance();

    ListenerId subscribeNetwork(NetworkStateCallback callback, void *ctx);
    ListenerId subscribePool(PoolStateCallback callback, void *ctx);
    void unsubscribeNetwork(ListenerId id);

    void publishNetworkState(NetworkConnectivityState state);
    void publishPoolState(PoolConnectivityState state);

    NetworkConnectivityState getNetworkState() const;
    PoolConnectivityState getPoolState() const;
    void setPoolFallbackActive(bool active);
    bool isPoolFallbackActive() const;

  private:
    ConnectivityNotifier();
    ~ConnectivityNotifier();

    ConnectivityNotifier(const ConnectivityNotifier &) = delete;
    ConnectivityNotifier &operator=(const ConnectivityNotifier &) = delete;
    ConnectivityNotifier(ConnectivityNotifier &&) = delete;
    ConnectivityNotifier &operator=(ConnectivityNotifier &&) = delete;

    /// One channel: its listeners and its last published state, guarded by mutex_.
    template <typename State, typename Callback, size_t N> struct Channel
    {
        struct Listener
        {
            ListenerId id = 0U;
            Callback callback = nullptr;
            void *ctx = nullptr;
        };

        FixedVector<Listener, N> listeners;
        State state{};
    };

    // The channel operations; both channels share the lock and the id counter.
    template <typename State, typename Callback, size_t N>
    ListenerId subscribe(Channel<State, Callback, N> &channel, Callback callback, void *ctx,
                         const char *channel_name, const char *capacity_name);
    template <typename State, typename Callback, size_t N>
    void unsubscribe(Channel<State, Callback, N> &channel, ListenerId id);
    template <typename State, typename Callback, size_t N>
    void publish(Channel<State, Callback, N> &channel, State state);
    template <typename State, typename Callback, size_t N>
    State read(const Channel<State, Callback, N> &channel, State fallback) const;

    mutable SemaphoreHandle_t mutex_;
    StaticSemaphore_t mutex_storage_;
    Channel<NetworkConnectivityState, NetworkStateCallback, kMaxNetworkListeners> network_;
    Channel<PoolConnectivityState, PoolStateCallback, kMaxPoolListeners> pool_;
    ListenerId next_listener_id_;
    bool pool_fallback_active_;
};

} // namespace PMCore
