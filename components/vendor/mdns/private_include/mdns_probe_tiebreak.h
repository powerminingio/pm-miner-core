/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * PM-Miner addition (2026-10-10), not part of upstream espressif/mdns. Kept in its own
 * header so the host tests can exercise it (test/test_mdns_probe_tiebreak.cpp).
 * See ../VENDORED.md.
 */
#pragma once

#include <stdbool.h>

/**
 * @brief  PM-Miner modification: apply the address tie-break only between probes
 *
 * check_a_collision() / check_aaaa_collision() compare addresses, which RFC 6762
 * section 8.2 prescribes only for two hosts probing for the same name at once.
 * Upstream applied it to an established owner's answer as well, so a newcomer
 * with the higher address kept a taken name and both hosts answered for it.
 * Section 8.1: a probing host that hears any answer for the name has lost.
 * An established host that hears another host's probe defends the name.
 *
 * @param col     result of the address comparison (-1 we win, 1 they win)
 * @param probing true while this interface is probing
 * @param their_probe true when the received packet is a probe
 * @return the corrected collision result
 */
static inline int resolve_probe_tiebreak(int col, bool probing, bool their_probe)
{
    if ((col != 1) && (col != -1)) {
        return col;
    }
    if (probing && !their_probe) {
        return 1;//established owner answered: we lose
    }
    if (!probing && their_probe) {
        return -1;//we own the name: defend it
    }
    return col;//both probing (8.2) or both established
}
