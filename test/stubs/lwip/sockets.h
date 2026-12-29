// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file lwip/sockets.h
 * @brief Host stub: the BSD socket subset pool_transport.cpp uses, backed by net_fake.h
 *
 * Test scaffolding only -- never compiled into firmware.
 */

#pragma once

#include "net_fake.h"

#include <cstring>

typedef uint32_t socklen_t;

struct sockaddr
{
    uint16_t sa_family;
    char sa_data[14];
};

#if defined(__unix__) || defined(__APPLE__)
// A POSIX host already declares timeval, fd_set, the FD_* macros and select() (glibc reaches
// <sys/select.h> through <cstdlib>). The fake uses the host's types and takes over only the
// call, under its own name: redefining the libc function is ill-formed.
#include <sys/select.h>
#define select pm_stub_select
#else
#if !defined(_WINSOCKAPI_) && !defined(_TIMEVAL_DEFINED)
#define _TIMEVAL_DEFINED
struct timeval
{
    long tv_sec;
    long tv_usec;
};
#endif

struct fd_set
{
    uint32_t bits;
};
#define FD_ZERO(set) ((set)->bits = 0U)
#define FD_SET(fd, set) ((set)->bits |= (1U << ((fd) & 31)))
#define FD_ISSET(fd, set) (((set)->bits & (1U << ((fd) & 31))) != 0U)
#endif

#define AF_INET 2
#define SOCK_STREAM 1
#define IPPROTO_TCP 6
#define SOL_SOCKET 0xFFF
#define SO_KEEPALIVE 0x0008
#define SO_RCVTIMEO 0x1006
#define SO_ERROR 0x1007
#define TCP_KEEPIDLE 0x03
#define TCP_KEEPINTVL 0x04
#define TCP_KEEPCNT 0x05
#define SHUT_RDWR 2

inline int socket(int, int, int)
{
    auto &s = test_stubs::net::state();
    if (s.socket_result != 0)
    {
        errno = s.socket_result;
        return -1;
    }
    const int fd = s.next_fd++;
    test_stubs::net::log("socket:" + std::to_string(fd));
    return fd;
}

inline int connect(int, const struct sockaddr *, socklen_t)
{
    auto &s = test_stubs::net::state();
    if (s.connect_errno != 0)
    {
        errno = s.connect_errno;
        return -1;
    }
    return 0;
}

inline int select(int, fd_set *, fd_set *, fd_set *, struct timeval *timeout)
{
    auto &s = test_stubs::net::state();
    test_stubs::net::log("select");
    if (s.on_select)
    {
        s.on_select();
    }
    uint32_t wait_ms = s.select_advance_ms;
    if (timeout != nullptr)
    {
        const uint32_t requested =
            static_cast<uint32_t>(timeout->tv_sec * 1000L + timeout->tv_usec / 1000L);
        wait_ms = (requested < wait_ms) ? requested : wait_ms;
    }
    hostTickCount() += wait_ms;
    return test_stubs::net::pop(s.select_results, 1);
}

inline int setsockopt(int, int, int, const void *, socklen_t)
{
    return 0;
}

inline int getsockopt(int, int, int, void *value, socklen_t *)
{
    if (value != nullptr)
    {
        *static_cast<int *>(value) = 0;
    }
    return 0;
}

inline int shutdown(int fd, int)
{
    test_stubs::net::log("shutdown:" + std::to_string(fd));
    return 0;
}

inline int close(int fd)
{
    test_stubs::net::log("close:" + std::to_string(fd));
    return 0;
}

inline ssize_t send(int, const void *, size_t len, int)
{
    return test_stubs::net::pop(test_stubs::net::state().send_results, static_cast<ssize_t>(len));
}

inline ssize_t recv(int, void *, size_t, int)
{
    auto &s = test_stubs::net::state();
    test_stubs::net::log("recv");
    const ssize_t result = test_stubs::net::pop(s.recv_results, static_cast<ssize_t>(-1));
    if (result < 0)
    {
        errno = s.recv_errno;
    }
    return result;
}
