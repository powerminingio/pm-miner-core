// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file esp_random_stub.cpp
 * @brief Deterministic esp_fill_random() for host tests
 *
 * Single definition shared by every translation unit, so a test can seed the
 * stream and have the code under test draw from it.
 *
 * Test scaffolding only -- never compiled into firmware.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "esp_random.h"

#include <cstring>

namespace
{
const uint8_t *g_stream = nullptr;
size_t g_stream_len = 0U;
size_t g_stream_pos = 0U;
} // namespace

extern "C" {

void pm_test_set_random_stream(const uint8_t *data, size_t len)
{
    g_stream = data;
    g_stream_len = len;
    g_stream_pos = 0U;
}

size_t pm_test_random_stream_consumed(void)
{
    return g_stream_pos;
}

void esp_fill_random(void *buf, size_t len)
{
    uint8_t *out = static_cast<uint8_t *>(buf);
    for (size_t i = 0U; i < len; i++)
    {
        if ((g_stream != nullptr) && (g_stream_pos < g_stream_len))
        {
            out[i] = g_stream[g_stream_pos];
            g_stream_pos++;
        }
        else
        {
            /* Deterministic filler. Used for context randomization and any
             * draw beyond the seeded stream; never for vector material. */
            out[i] = static_cast<uint8_t>(0x5AU + static_cast<uint8_t>(i));
        }
    }
}

uint32_t esp_random(void)
{
    uint32_t value = 0U;
    esp_fill_random(&value, sizeof(value));
    return value;
}

} // extern "C"
