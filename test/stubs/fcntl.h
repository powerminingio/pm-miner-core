// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fcntl.h
 * @brief Host stub: the fcntl() subset pool_transport.cpp uses (non-blocking toggles)
 *
 * Shadows the platform header for host tests; only pool_transport.cpp includes it.
 * Test scaffolding only -- never compiled into firmware.
 */

#pragma once

#include "net_fake.h"

#define F_GETFL 3
#define F_SETFL 4
#define O_NONBLOCK 0x4000

inline int fcntl(int, int cmd, int flags = 0)
{
    return (cmd == F_GETFL) ? 0 : ((flags >= 0) ? 0 : -1);
}
