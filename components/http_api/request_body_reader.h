// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file request_body_reader.h
 * @brief Receive an HTTP request body with a bound on socket timeouts
 *
 * httpd runs one handler at a time, and every receive waits up to the socket timeout
 * (15 s). A client that stops sending without closing would hold the whole web server
 * if a handler retried timeouts forever, so every body read in the server goes through
 * here with a limit on consecutive timeouts.
 *
 * Pure logic, no ESP-IDF: the receive call is passed in. Host-tested in
 * test/test_request_body_reader.cpp.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMWebUI
{

/// How a bounded receive ended.
enum class BodyRecvStatus : uint8_t
{
    OK,        ///< the bytes asked for arrived
    TIMED_OUT, ///< max_timeouts socket timeouts in a row
    FAILED,    ///< the receive returned an error or the peer closed
};

struct BodyRecvResult
{
    BodyRecvStatus status;
    size_t received; ///< bytes stored in the buffer
    int last_error;  ///< the receive result that ended a TIMED_OUT or FAILED read, else 0
};

/// One receive: > 0 bytes stored; the source's timeout_code on a socket timeout; else an error.
using BodyRecvFn = int (*)(void *ctx, char *buf, size_t len);

struct BodyRecvSource
{
    BodyRecvFn recv;
    void *ctx;
    int timeout_code;      ///< what recv returns on a socket timeout (HTTPD_SOCK_ERR_TIMEOUT)
    uint32_t max_timeouts; ///< the timeout that ends the read, counted from the last data
};

/**
 * @brief Receive at least one and at most @p len bytes
 *
 * A socket timeout is retried; the max_timeouts-th one in a row ends the read.
 */
BodyRecvResult receiveSome(const BodyRecvSource &source, char *buf, size_t len);

/**
 * @brief Receive exactly @p len bytes
 *
 * The timeout count starts again whenever data arrives, so only a silent client is cut off.
 */
BodyRecvResult receiveExactly(const BodyRecvSource &source, char *buf, size_t len);

} // namespace PMWebUI
