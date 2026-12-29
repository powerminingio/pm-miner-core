// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file connectivity_notifier.cpp
 * @brief Connectivity notifier implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "connectivity_notifier.h"
#include "esp_log.h"

static const char *TAG = "ConnectivityNotifier";

namespace PMCore
{

ConnectivityNotifier::ConnectivityNotifier()
    : mutex_(nullptr), next_listener_id_(1), pool_fallback_active_(false)
{
    network_.state = NetworkConnectivityState::DOWN;
    pool_.state = PoolConnectivityState::DISCONNECTED;
    mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
    if (mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create mutex");
    }
}

ConnectivityNotifier::~ConnectivityNotifier()
{
    if (mutex_ != nullptr)
    {
        mutex_ = nullptr;
    }
}

ConnectivityNotifier &ConnectivityNotifier::instance()
{
    static ConnectivityNotifier notifier;
    return notifier;
}

template <typename State, typename Callback, size_t N>
ConnectivityNotifier::ListenerId
ConnectivityNotifier::subscribe(Channel<State, Callback, N> &channel, Callback callback, void *ctx,
                                const char *channel_name, const char *capacity_name)
{
    if (callback == nullptr)
    {
        return 0U;
    }

    ListenerId id = 0U;
    if (mutex_ == nullptr)
    {
        return id;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        id = next_listener_id_++;
        if (!channel.listeners.pushBack(typename Channel<State, Callback, N>::Listener{id, callback, ctx}))
        {
            ESP_LOGE(TAG, "%s listener list full: %s=%zu", channel_name, capacity_name,
                     channel.listeners.capacity());
            id = 0U;
        }
        xSemaphoreGive(mutex_);
    }

    return id;
}

template <typename State, typename Callback, size_t N>
void ConnectivityNotifier::unsubscribe(Channel<State, Callback, N> &channel, ListenerId id)
{
    if (id == 0U || mutex_ == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        for (size_t i = 0U; i < channel.listeners.size(); i++)
        {
            if (channel.listeners[i].id == id)
            {
                channel.listeners.eraseAt(i);
                break;
            }
        }
        xSemaphoreGive(mutex_);
    }
}

template <typename State, typename Callback, size_t N>
void ConnectivityNotifier::publish(Channel<State, Callback, N> &channel, State state)
{
    // Callbacks run after the lock is released, on a copy of the list.
    FixedVector<typename Channel<State, Callback, N>::Listener, N> callbacks;
    if (mutex_ == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return;
    }

    if (channel.state == state)
    {
        xSemaphoreGive(mutex_);
        return;
    }

    channel.state = state;
    for (const auto &entry : channel.listeners)
    {
        if (entry.callback != nullptr)
        {
            (void)callbacks.pushBack(entry);
        }
    }
    xSemaphoreGive(mutex_);

    for (auto &callback : callbacks)
    {
        callback.callback(state, callback.ctx);
    }
}

template <typename State, typename Callback, size_t N>
State ConnectivityNotifier::read(const Channel<State, Callback, N> &channel, State fallback) const
{
    State state = fallback;
    if (mutex_ == nullptr)
    {
        return state;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        state = channel.state;
        xSemaphoreGive(mutex_);
    }

    return state;
}

ConnectivityNotifier::ListenerId
ConnectivityNotifier::subscribeNetwork(NetworkStateCallback callback, void *ctx)
{
    return subscribe(network_, callback, ctx, "Network", "kMaxNetworkListeners");
}

ConnectivityNotifier::ListenerId
ConnectivityNotifier::subscribePool(PoolStateCallback callback, void *ctx)
{
    return subscribe(pool_, callback, ctx, "Pool", "kMaxPoolListeners");
}

void ConnectivityNotifier::unsubscribeNetwork(ListenerId id)
{
    unsubscribe(network_, id);
}

void ConnectivityNotifier::publishNetworkState(NetworkConnectivityState state)
{
    publish(network_, state);
}

void ConnectivityNotifier::publishPoolState(PoolConnectivityState state)
{
    publish(pool_, state);
}

NetworkConnectivityState ConnectivityNotifier::getNetworkState() const
{
    return read(network_, NetworkConnectivityState::DOWN);
}

PoolConnectivityState ConnectivityNotifier::getPoolState() const
{
    return read(pool_, PoolConnectivityState::DISCONNECTED);
}

void ConnectivityNotifier::setPoolFallbackActive(bool active)
{
    if (mutex_ == nullptr)
    {
        return;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        pool_fallback_active_ = active;
        xSemaphoreGive(mutex_);
    }
}

bool ConnectivityNotifier::isPoolFallbackActive() const
{
    bool active = false;
    if (mutex_ == nullptr)
    {
        return active;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        active = pool_fallback_active_;
        xSemaphoreGive(mutex_);
    }

    return active;
}

} // namespace PMCore
