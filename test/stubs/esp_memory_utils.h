// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// The host has no PSRAM: no pointer is ever in external RAM.
static inline bool esp_ptr_external_ram(const void *ptr)
{
    (void)ptr;
    return false;
}
