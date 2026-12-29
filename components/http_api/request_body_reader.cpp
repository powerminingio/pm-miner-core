// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file request_body_reader.cpp
 * @brief Receive an HTTP request body with a bound on socket timeouts
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "request_body_reader.h"

namespace PMWebUI
{

BodyRecvResult receiveSome(const BodyRecvSource &source, char *buf, size_t len)
{
    uint32_t timeouts = 0U;
    while (true)
    {
        const int received = source.recv(source.ctx, buf, len);
        if (received > 0)
        {
            return {BodyRecvStatus::OK, static_cast<size_t>(received), 0};
        }
        if (received != source.timeout_code)
        {
            return {BodyRecvStatus::FAILED, 0U, received};
        }
        timeouts++;
        if (timeouts >= source.max_timeouts)
        {
            return {BodyRecvStatus::TIMED_OUT, 0U, received};
        }
    }
}

BodyRecvResult receiveExactly(const BodyRecvSource &source, char *buf, size_t len)
{
    size_t total = 0U;
    while (total < len)
    {
        const BodyRecvResult part = receiveSome(source, &buf[total], len - total);
        if (part.status != BodyRecvStatus::OK)
        {
            return {part.status, total, part.last_error};
        }
        total += part.received;
    }
    return {BodyRecvStatus::OK, total, 0};
}

} // namespace PMWebUI
