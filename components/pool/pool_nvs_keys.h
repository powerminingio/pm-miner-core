// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_nvs_keys.h
 * @brief NVS keys of the pool settings (primary and fallback)
 *
 * The one definition of each key. Boot resolves the pool target from them
 * (system_init), the gateway reports and writes them, and the BLE setup
 * service writes the primary URL, user and password.
 *
 * The key strings are stored on devices in use: they never change.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

namespace PMPool
{

inline constexpr const char *NVS_KEY_POOL_URL = "pool_url";
inline constexpr const char *NVS_KEY_POOL_USER = "pool_user";
inline constexpr const char *NVS_KEY_POOL_PASS = "pool_pass";
inline constexpr const char *NVS_KEY_POOL_SUGGEST_DIFFICULTY = "pool_sdiff";
inline constexpr const char *NVS_KEY_POOL_SKIP_CERT_VERIFY = "pool_skip_vrf";
inline constexpr const char *NVS_KEY_POOL_FALLBACK_URL = "pool_fb_url";
inline constexpr const char *NVS_KEY_POOL_FALLBACK_USER = "pool_fb_user";
inline constexpr const char *NVS_KEY_POOL_FALLBACK_PASS = "pool_fb_pass";
inline constexpr const char *NVS_KEY_POOL_FALLBACK_SUGGEST_DIFFICULTY = "pool_fb_sdf";
inline constexpr const char *NVS_KEY_POOL_FALLBACK_SKIP_CERT_VERIFY = "pool_fb_skip_v";

/// The keys of one pool endpoint, so code that reads or writes either pool is written once.
struct PoolEndpointKeys
{
    const char *url;
    const char *user;
    const char *pass;
    const char *suggest_difficulty;
    const char *skip_cert_verify;
};

inline constexpr PoolEndpointKeys POOL_PRIMARY_KEYS = {
    NVS_KEY_POOL_URL, NVS_KEY_POOL_USER, NVS_KEY_POOL_PASS, NVS_KEY_POOL_SUGGEST_DIFFICULTY,
    NVS_KEY_POOL_SKIP_CERT_VERIFY};
inline constexpr PoolEndpointKeys POOL_FALLBACK_KEYS = {
    NVS_KEY_POOL_FALLBACK_URL, NVS_KEY_POOL_FALLBACK_USER, NVS_KEY_POOL_FALLBACK_PASS,
    NVS_KEY_POOL_FALLBACK_SUGGEST_DIFFICULTY, NVS_KEY_POOL_FALLBACK_SKIP_CERT_VERIFY};

} // namespace PMPool
