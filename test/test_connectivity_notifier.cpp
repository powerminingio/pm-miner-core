// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_connectivity_notifier.cpp
 * @brief Host tests for the real ConnectivityNotifier: both channels, ids, dedup, capacity
 */

#include "core/connectivity_notifier.h"
#include "host_test.h"

using PMCore::ConnectivityNotifier;
using PMCore::NetworkConnectivityState;
using PMCore::PoolConnectivityState;

namespace
{

ConnectivityNotifier &notifier()
{
    return ConnectivityNotifier::instance();
}

struct Seen
{
    int calls = 0;
    int last = -1;
};

void onNetwork(NetworkConnectivityState state, void *ctx)
{
    Seen *seen = static_cast<Seen *>(ctx);
    seen->calls++;
    seen->last = static_cast<int>(state);
}

void onPool(PoolConnectivityState state, void *ctx)
{
    Seen *seen = static_cast<Seen *>(ctx);
    seen->calls++;
    seen->last = static_cast<int>(state);
}

} // namespace

// Registered first: the singleton starts with both channels down and no listeners.
TEST(initial_states_are_down_and_disconnected)
{
    ASSERT_TRUE(notifier().getNetworkState() == NetworkConnectivityState::DOWN);
    ASSERT_TRUE(notifier().getPoolState() == PoolConnectivityState::DISCONNECTED);
    ASSERT_FALSE(notifier().isPoolFallbackActive());
}

TEST(null_callback_is_refused)
{
    ASSERT_EQ(notifier().subscribeNetwork(nullptr, nullptr), 0U);
    ASSERT_EQ(notifier().subscribePool(nullptr, nullptr), 0U);
}

TEST(channels_publish_only_changes_and_only_to_their_own_listeners)
{
    Seen net;
    Seen pool;
    const ConnectivityNotifier::ListenerId net_id = notifier().subscribeNetwork(&onNetwork, &net);
    const ConnectivityNotifier::ListenerId pool_id = notifier().subscribePool(&onPool, &pool);
    ASSERT_TRUE(net_id != 0U);
    ASSERT_TRUE(pool_id != 0U);
    ASSERT_TRUE(pool_id != net_id);

    notifier().publishNetworkState(NetworkConnectivityState::UP);
    ASSERT_EQ(net.calls, 1);
    ASSERT_EQ(net.last, static_cast<int>(NetworkConnectivityState::UP));
    ASSERT_EQ(pool.calls, 0);
    ASSERT_TRUE(notifier().getNetworkState() == NetworkConnectivityState::UP);

    notifier().publishNetworkState(NetworkConnectivityState::UP);
    ASSERT_EQ(net.calls, 1);

    notifier().publishPoolState(PoolConnectivityState::CONNECTED);
    ASSERT_EQ(pool.calls, 1);
    ASSERT_EQ(pool.last, static_cast<int>(PoolConnectivityState::CONNECTED));
    ASSERT_EQ(net.calls, 1);
    ASSERT_TRUE(notifier().getPoolState() == PoolConnectivityState::CONNECTED);
    notifier().publishPoolState(PoolConnectivityState::CONNECTED);
    ASSERT_EQ(pool.calls, 1);

    notifier().unsubscribeNetwork(net_id);
    notifier().unsubscribeNetwork(0U);
    notifier().publishNetworkState(NetworkConnectivityState::DOWN);
    ASSERT_EQ(net.calls, 1);
    ASSERT_TRUE(notifier().getNetworkState() == NetworkConnectivityState::DOWN);

    notifier().publishPoolState(PoolConnectivityState::DISCONNECTED);
    ASSERT_EQ(pool.calls, 2);
    ASSERT_EQ(pool.last, static_cast<int>(PoolConnectivityState::DISCONNECTED));
}

TEST(listener_lists_are_bounded_and_ids_keep_counting)
{
    static Seen seen[ConnectivityNotifier::kMaxNetworkListeners + 1U];
    ConnectivityNotifier::ListenerId ids[ConnectivityNotifier::kMaxNetworkListeners] = {};
    for (size_t i = 0U; i < ConnectivityNotifier::kMaxNetworkListeners; i++)
    {
        ids[i] = notifier().subscribeNetwork(&onNetwork, &seen[i]);
        ASSERT_TRUE(ids[i] != 0U);
        if (i > 0U)
        {
            ASSERT_TRUE(ids[i] > ids[i - 1U]);
        }
    }
    ASSERT_EQ(notifier().subscribeNetwork(&onNetwork, &seen[ConnectivityNotifier::kMaxNetworkListeners]),
              0U);

    notifier().publishNetworkState(NetworkConnectivityState::UP);
    for (size_t i = 0U; i < ConnectivityNotifier::kMaxNetworkListeners; i++)
    {
        ASSERT_EQ(seen[i].calls, 1);
    }
    ASSERT_EQ(seen[ConnectivityNotifier::kMaxNetworkListeners].calls, 0);

    // Freeing one slot lets the next subscriber in, with a fresh id.
    notifier().unsubscribeNetwork(ids[3]);
    const ConnectivityNotifier::ListenerId again =
        notifier().subscribeNetwork(&onNetwork, &seen[ConnectivityNotifier::kMaxNetworkListeners]);
    ASSERT_TRUE(again > ids[ConnectivityNotifier::kMaxNetworkListeners - 1U]);
    notifier().publishNetworkState(NetworkConnectivityState::DOWN);
    ASSERT_EQ(seen[3].calls, 1);
    ASSERT_EQ(seen[ConnectivityNotifier::kMaxNetworkListeners].calls, 1);

    static Seen pool_seen[ConnectivityNotifier::kMaxPoolListeners + 1U];
    size_t accepted = 0U;
    for (size_t i = 0U; i <= ConnectivityNotifier::kMaxPoolListeners; i++)
    {
        if (notifier().subscribePool(&onPool, &pool_seen[i]) != 0U)
        {
            accepted++;
        }
    }
    // One pool listener is still registered from the previous test.
    ASSERT_EQ(accepted, ConnectivityNotifier::kMaxPoolListeners - 1U);
}

TEST(pool_fallback_flag_round_trips)
{
    notifier().setPoolFallbackActive(true);
    ASSERT_TRUE(notifier().isPoolFallbackActive());
    notifier().setPoolFallbackActive(false);
    ASSERT_FALSE(notifier().isPoolFallbackActive());
}

PM_HOST_TEST_MAIN()
