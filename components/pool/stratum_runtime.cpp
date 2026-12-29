// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file stratum_runtime.cpp
 * @brief The active pool client and the pool supervisor's published state
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool/stratum_runtime.h"

namespace PMPool
{

void PoolRuntime::setActiveClient(IPoolClient *client)
{
    std::lock_guard<std::mutex> lock(client_mutex_);
    active_client_ = client;
}

IPoolClient *PoolRuntime::activeClient() const
{
    std::lock_guard<std::mutex> lock(client_mutex_);
    return active_client_;
}

void PoolRuntime::publishStatus(const PoolRuntimeStatus &status)
{
    std::lock_guard<std::mutex> lock(status_mutex_);
    status_ = status;
    status_.published = true;
}

PoolRuntimeStatus PoolRuntime::status() const
{
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_;
}

} // namespace PMPool
