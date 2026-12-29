// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file net_fake.h
 * @brief Scripted sockets + esp-tls fake shared by the lwIP and esp_tls stubs
 *
 * Every call that matters to link teardown is appended to State::events, so tests can assert
 * ordering ("shutdown" before "tls_destroy", no "tls_read" after a stop request, ...). Results
 * come from per-call queues with a default once a queue is empty. select() advances the host
 * tick count by its timeout (capped by select_advance_ms) so deadline loops terminate.
 *
 * Test scaffolding only -- never compiled into firmware.
 */

#pragma once

#include "esp_err.h"
#include "freertos/task.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#if defined(_WIN32) && !defined(_SSIZE_T_DEFINED)
typedef intptr_t ssize_t;
#define _SSIZE_T_DEFINED
#endif
#if !defined(PM_SUSECONDS_T_DEFINED)
typedef long suseconds_t;
#define PM_SUSECONDS_T_DEFINED
#endif

namespace test_stubs
{
namespace net
{

struct State
{
    std::vector<std::string> events;
    int next_fd = 5;

    // Sockets
    int getaddrinfo_result = 0;
    int socket_result = 0;   ///< 0: hand out next_fd; otherwise fail with this errno
    int connect_errno = 0;   ///< 0: immediate success
    std::deque<int> select_results; ///< default 1 (ready)
    uint32_t select_advance_ms = 100U;
    std::deque<ssize_t> recv_results; ///< default -1 with recv_errno
    int recv_errno = EAGAIN;
    std::deque<ssize_t> send_results; ///< default: everything written

    // esp-tls
    int conn_new_result = 1;
    esp_err_t last_error = ESP_OK;
    int tls_code = 0;
    int tls_flags = 0;
    std::deque<ssize_t> tls_read_results;  ///< default ESP_TLS_ERR_SSL_WANT_READ
    std::deque<ssize_t> tls_write_results; ///< default: everything written
    ssize_t tls_bytes_avail = 0;

    std::function<void()> on_select; ///< runs inside every select() call
};

inline State &state()
{
    static State s;
    return s;
}

inline void reset()
{
    state() = State{};
}

inline void log(const std::string &event)
{
    state().events.push_back(event);
}

inline size_t count(const std::string &event)
{
    size_t n = 0U;
    for (const auto &e : state().events)
    {
        if (e == event)
        {
            n++;
        }
    }
    return n;
}

/// Index of the first occurrence, or SIZE_MAX.
inline size_t indexOf(const std::string &event)
{
    for (size_t i = 0U; i < state().events.size(); i++)
    {
        if (state().events[i] == event)
        {
            return i;
        }
    }
    return SIZE_MAX;
}

template <typename T> T pop(std::deque<T> &queue, T fallback)
{
    if (queue.empty())
    {
        return fallback;
    }
    T value = queue.front();
    queue.pop_front();
    return value;
}

} // namespace net
} // namespace test_stubs
