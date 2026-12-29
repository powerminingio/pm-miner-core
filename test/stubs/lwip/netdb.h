// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file lwip/netdb.h
 * @brief Host stub: getaddrinfo() backed by net_fake.h
 *
 * Test scaffolding only -- never compiled into firmware.
 */

#pragma once

#include "lwip/sockets.h"

struct addrinfo
{
    int ai_flags;
    int ai_family;
    int ai_socktype;
    int ai_protocol;
    socklen_t ai_addrlen;
    struct sockaddr *ai_addr;
    char *ai_canonname;
    struct addrinfo *ai_next;
};

inline int getaddrinfo(const char *, const char *, const struct addrinfo *hints,
                       struct addrinfo **result)
{
    static struct sockaddr addr = {};
    static struct addrinfo info = {};
    auto &s = test_stubs::net::state();
    if (s.getaddrinfo_result != 0)
    {
        *result = nullptr;
        return s.getaddrinfo_result;
    }
    info = {};
    info.ai_family = (hints != nullptr) ? hints->ai_family : AF_INET;
    info.ai_socktype = (hints != nullptr) ? hints->ai_socktype : SOCK_STREAM;
    info.ai_protocol = (hints != nullptr) ? hints->ai_protocol : IPPROTO_TCP;
    info.ai_addrlen = sizeof(addr);
    info.ai_addr = &addr;
    *result = &info;
    return 0;
}

inline void freeaddrinfo(struct addrinfo *)
{
}
