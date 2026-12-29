// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file esp_random.h
 * @brief Host stub for ESP-IDF's RNG, with a deterministic mode for tests
 *
 * `writeAct1()` draws its ephemeral secret and auxiliary randomness from
 * `esp_fill_random`, so a handshake can only be pinned to a known-answer vector
 * if the test controls that stream. Call `pm_test_set_random_stream()` with the
 * bytes the vector was generated from; once the stream is exhausted the stub
 * falls back to a counter, and `pm_test_random_stream_consumed()` reports how
 * much was taken so a test can assert the draw order.
 *
 * The state lives in esp_random_stub.cpp rather than here: as `static` inline
 * data every translation unit would get its own copy, and seeding from the test
 * would not be visible to the code under test.
 *
 * Test scaffolding only -- never compiled into firmware.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Feed a fixed byte stream to every subsequent esp_fill_random() call.
void pm_test_set_random_stream(const uint8_t *data, size_t len);

/// Bytes drawn from the fixed stream so far.
size_t pm_test_random_stream_consumed(void);

void esp_fill_random(void *buf, size_t len);

uint32_t esp_random(void);

#ifdef __cplusplus
}
#endif
