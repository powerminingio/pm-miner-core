// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file stratum_runtime.h
 * @brief The active pool client and the pool supervisor's published state
 *
 * One PoolRuntime instance lives in the composition root (system_init), which
 * owns the stratum control code that writes it, and is handed to the gateway
 * through GatewayDeps. Consumers see only the IPoolClient interface.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <mutex>

#include "pool/i_pool_client.h"
#include "pool/pool_supervisor.h"

namespace PMPool
{

/// URL and username buffer sizes in the published pool status
static constexpr size_t kPoolStatusUrlLength = 128U;

/**
 * @brief Which pool is in use and what the supervisor is doing
 *
 * Published by the stratum control task after every supervisor step, read by
 * the gateway and the displays.
 */
struct PoolRuntimeStatus
{
    bool published;                  ///< The supervisor has published at least once
    PoolSupervisorStatus supervisor; ///< Supervisor state
    char url[kPoolStatusUrlLength];  ///< Pool in use or being tried; empty when idle
    char username[kPoolStatusUrlLength]; ///< Worker login for that pool
};

/**
 * @brief The pool client currently driving the miner and the supervisor's state
 *
 * Written by the stratum control code, read by the gateway; each half has its
 * own lock so a reader never sees a torn status.
 */
class PoolRuntime
{
public:
    PoolRuntime() = default;
    PoolRuntime(const PoolRuntime &) = delete;
    PoolRuntime &operator=(const PoolRuntime &) = delete;

    /**
     * @brief Publish the supervisor's state (stratum control task only)
     *
     * @param status New state
     */
    void publishStatus(const PoolRuntimeStatus &status);

    /**
     * @brief Get the last published supervisor state
     *
     * @return Copy of the state; `published` is false before the first publish
     */
    PoolRuntimeStatus status() const;

    /**
     * @brief Store the currently active pool client
     *
     * @param client Active client, or nullptr when no pool session exists
     */
    void setActiveClient(IPoolClient *client);

    /**
     * @brief Get a snapshot of the active pool client
     *
     * @return Current active client pointer (may be nullptr)
     */
    IPoolClient *activeClient() const;

private:
    mutable std::mutex client_mutex_;
    IPoolClient *active_client_ = nullptr;

    mutable std::mutex status_mutex_;
    PoolRuntimeStatus status_ = {};
};

} // namespace PMPool
