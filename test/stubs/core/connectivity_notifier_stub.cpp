// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file connectivity_notifier_stub.cpp
 * @brief Host stand-in for the connectivity notifier
 *
 * Sv2Client only publishes pool state through it; nothing under test observes
 * the notifications, so they are discarded.
 *
 * Test scaffolding only -- never compiled into firmware.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "core/connectivity_notifier.h"

namespace PMCore
{

ConnectivityNotifier::ConnectivityNotifier() = default;
ConnectivityNotifier::~ConnectivityNotifier() = default;

ConnectivityNotifier &ConnectivityNotifier::instance()
{
    static ConnectivityNotifier s_instance;
    return s_instance;
}

void ConnectivityNotifier::publishPoolState(PoolConnectivityState state)
{
    (void)state;
}

} // namespace PMCore
