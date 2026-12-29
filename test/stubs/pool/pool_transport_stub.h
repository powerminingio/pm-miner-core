// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_transport_stub.h
 * @brief Control API of the recording PoolTransport stand-in (pool_transport_stub.cpp)
 *
 * The suites that link the stub include this header instead of re-declaring the calls, so a
 * signature change fails at compile time, not at link time.
 *
 * Test scaffolding only -- never compiled into firmware.
 */

#pragma once

#include "pool/pool_transport.h"

#include <cstddef>
#include <cstdint>

namespace PMPool
{

/** Clear what was sent, the counters, the redirect and the scripted results. */
void pm_test_transport_reset();

/** Everything the client sent since the last reset, concatenated. */
const uint8_t *pm_test_transport_sent();
size_t pm_test_transport_sent_len();

/** Links the client dropped. */
uint32_t pm_test_transport_drop_count();

/** The last pool-requested redirect (empty host and port 0 if none). */
const char *pm_test_transport_redirect_host();
uint16_t pm_test_transport_redirect_port();

/** Every open() from now on returns @p result and reports @p failure (until reset). */
void pm_test_transport_fail_open(esp_err_t result, const PoolFailureInfo &failure);

/** What the primary-pool probe returns, and how often it ran. */
void pm_test_transport_set_probe_result(esp_err_t result);
uint32_t pm_test_transport_probe_count();

} // namespace PMPool
