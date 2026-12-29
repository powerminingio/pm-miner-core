// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_pool_url.cpp
 * @brief Host-based tests for pool URL parsing and protocol scheme detection
 */

#include "core/input_validation.h"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "host_test.h"

using PMCore::PoolUrlScheme;

namespace
{

struct Parsed
{
    bool ok;
    char host[128];
    uint16_t port;
    bool use_tls;
    PoolUrlScheme scheme;
    char authority[64];
};

Parsed parse(const char *url)
{
    Parsed p = {};
    p.ok = PMCore::parseAndValidatePoolUrl(url, p.host, sizeof(p.host), &p.port, &p.use_tls,
                                           &p.scheme, p.authority, sizeof(p.authority));
    return p;
}

} // namespace

// ============================================================================
// Stratum V1 regression
// ============================================================================

TEST(stratum_v1_tcp_scheme_and_default_port)
{
    const Parsed p = parse("stratum+tcp://pool.example.com");
    ASSERT_TRUE(p.ok);
    ASSERT_EQ(std::strcmp(p.host, "pool.example.com"), 0);
    ASSERT_EQ(p.port, 3333U);
    ASSERT_TRUE(!p.use_tls);
    ASSERT_TRUE(p.scheme == PoolUrlScheme::STRATUM_V1_TCP);
    ASSERT_EQ(p.authority[0], '\0');
}

TEST(url_port_is_decimal_and_never_zero)
{
    // parsePortNumber() accepts 0 for the BLE setup service; a pool URL never does.
    ASSERT_EQ(parse("stratum+tcp://pool.example.com:65535").port, 65535U);
    ASSERT_TRUE(!parse("stratum+tcp://pool.example.com:0").ok);
    ASSERT_TRUE(!parse("stratum+tcp://pool.example.com:65536").ok);
    ASSERT_TRUE(!parse("stratum+tcp://pool.example.com:+1").ok);

    uint16_t port = 7U;
    ASSERT_TRUE(PMCore::parsePortNumber("0", &port));
    ASSERT_EQ(port, 0U);
    ASSERT_TRUE(!PMCore::parsePortNumber("", &port));
    ASSERT_TRUE(!PMCore::parsePortNumber("3333", nullptr));
}

TEST(stratum_v1_tls_schemes_default_to_3334)
{
    const Parsed ssl = parse("stratum+ssl://pool.example.com");
    ASSERT_TRUE(ssl.ok);
    ASSERT_EQ(ssl.port, 3334U);
    ASSERT_TRUE(ssl.use_tls);
    ASSERT_TRUE(ssl.scheme == PoolUrlScheme::STRATUM_V1_TLS);

    const Parsed tls = parse("stratum+tls://pool.example.com:4444");
    ASSERT_TRUE(tls.ok);
    ASSERT_EQ(tls.port, 4444U);
    ASSERT_TRUE(tls.use_tls);
    ASSERT_TRUE(tls.scheme == PoolUrlScheme::STRATUM_V1_TLS);
}

TEST(bare_host_is_stratum_v1)
{
    const Parsed p = parse("pool.example.com:3456");
    ASSERT_TRUE(p.ok);
    ASSERT_EQ(std::strcmp(p.host, "pool.example.com"), 0);
    ASSERT_EQ(p.port, 3456U);
    ASSERT_TRUE(p.scheme == PoolUrlScheme::STRATUM_V1_TCP);
}

TEST(legacy_entry_point_still_works)
{
    char host[128] = {};
    uint16_t port = 0U;
    bool use_tls = false;
    ASSERT_TRUE(PMCore::parseAndValidateStratumUrl("stratum+tls://pool.example.com", host,
                                                   sizeof(host), &port, &use_tls));
    ASSERT_EQ(port, 3334U);
    ASSERT_TRUE(use_tls);
}

// ============================================================================
// Stratum V2
// ============================================================================

TEST(stratum_v2_tcp_scheme_and_default_port)
{
    const Parsed p = parse("stratum2+tcp://proxy.lan");
    ASSERT_TRUE(p.ok);
    ASSERT_EQ(std::strcmp(p.host, "proxy.lan"), 0);
    ASSERT_EQ(p.port, 34254U);
    // Stratum V2 confidentiality is Noise, never TLS.
    ASSERT_TRUE(!p.use_tls);
    ASSERT_TRUE(p.scheme == PoolUrlScheme::STRATUM_V2_TCP);
}

TEST(stratum_v2_noise_scheme_is_not_tls)
{
    const Parsed p =
        parse("stratum2+noise://pool.example.com:3336/9auqWEzQDVyd2oe1JVGFLMLHZtCo2FFqZwtKA5gd9xbuEu7PH72");
    ASSERT_TRUE(p.ok);
    ASSERT_EQ(p.port, 3336U);
    ASSERT_TRUE(!p.use_tls);
    ASSERT_TRUE(p.scheme == PoolUrlScheme::STRATUM_V2_NOISE);
}

/* An encrypted session without the pool's key cannot tell the pool from anyone
 * in between, so the URL is refused when it is entered, not at connect. */
TEST(stratum_v2_noise_without_an_authority_key_is_refused)
{
    ASSERT_FALSE(parse("stratum2+noise://pool.example.com:3336").ok);
    // stratum2+tcp without a key stays a plain local-test URL.
    ASSERT_TRUE(parse("stratum2+tcp://192.168.1.10:34254").ok);
}

TEST(stratum_v2_url_carries_authority_key)
{
    const Parsed p =
        parse("stratum2+noise://pool.example.com:34254/9auqWEzQDVyd2oe1JVGFLMLHZtCo2FFqZwtKA5gd9xbuEu7PH72");
    ASSERT_TRUE(p.ok);
    ASSERT_EQ(std::strcmp(p.host, "pool.example.com"), 0);
    ASSERT_EQ(p.port, 34254U);
    ASSERT_TRUE(p.scheme == PoolUrlScheme::STRATUM_V2_NOISE);
    ASSERT_EQ(std::strcmp(p.authority, "9auqWEzQDVyd2oe1JVGFLMLHZtCo2FFqZwtKA5gd9xbuEu7PH72"), 0);
}

TEST(stratum_v2_authority_key_without_port_uses_default)
{
    const Parsed p = parse("stratum2+noise://pool.example.com/9auqWEzQDVyd2oe1JVGFLM");
    ASSERT_TRUE(p.ok);
    ASSERT_EQ(std::strcmp(p.host, "pool.example.com"), 0);
    ASSERT_EQ(p.port, 34254U);
    ASSERT_EQ(std::strcmp(p.authority, "9auqWEzQDVyd2oe1JVGFLM"), 0);
}

TEST(stratum_v2_rejects_non_base58_authority_characters)
{
    // A path segment is only accepted because it is a key; anything that is not
    // alphanumeric is a malformed URL, not a key.
    ASSERT_TRUE(!parse("stratum2+noise://pool.example.com/bad-key+here").ok);
    ASSERT_TRUE(!parse("stratum2+tcp://pool.example.com/key/with/slashes").ok);
}

TEST(stratum_v1_still_rejects_a_path)
{
    // Only the V2 schemes gained a path segment.
    ASSERT_TRUE(!parse("stratum+tcp://pool.example.com/somekey").ok);
    ASSERT_TRUE(!parse("pool.example.com/somekey").ok);
}

TEST(unknown_scheme_is_rejected)
{
    ASSERT_TRUE(!parse("http://pool.example.com").ok);
    ASSERT_TRUE(!parse("stratum3+tcp://pool.example.com").ok);
}

TEST(default_port_helper_matches_schemes)
{
    ASSERT_EQ(PMCore::defaultPortForScheme(PoolUrlScheme::STRATUM_V1_TCP), 3333U);
    ASSERT_EQ(PMCore::defaultPortForScheme(PoolUrlScheme::STRATUM_V1_TLS), 3334U);
    ASSERT_EQ(PMCore::defaultPortForScheme(PoolUrlScheme::STRATUM_V2_TCP), 34254U);
    ASSERT_EQ(PMCore::defaultPortForScheme(PoolUrlScheme::STRATUM_V2_NOISE), 34254U);
}

TEST(malformed_urls_are_still_rejected)
{
    ASSERT_TRUE(!parse("").ok);
    ASSERT_TRUE(!parse("stratum2+tcp://").ok);
    ASSERT_TRUE(!parse("stratum2+tcp://host:notaport").ok);
    ASSERT_TRUE(!parse("stratum2+tcp://host:1:2").ok);
    ASSERT_TRUE(!parse("stratum2+tcp://user@host").ok);
    ASSERT_TRUE(!parse("stratum2+tcp://host with space").ok);
}

TEST(ipv6_host_still_parses)
{
    const Parsed p = parse("stratum2+tcp://[2001:db8::1]:34254");
    ASSERT_TRUE(p.ok);
    ASSERT_EQ(std::strcmp(p.host, "2001:db8::1"), 0);
    ASSERT_EQ(p.port, 34254U);
    ASSERT_TRUE(p.scheme == PoolUrlScheme::STRATUM_V2_TCP);
}

// ---------------------------------------------------------------------------
// Pool redirects stay within the configured pool
// ---------------------------------------------------------------------------

TEST(redirect_to_the_same_host_or_none_is_allowed)
{
    ASSERT_TRUE(PMCore::isRedirectAllowed("stratum.braiins.com", nullptr));
    ASSERT_TRUE(PMCore::isRedirectAllowed("stratum.braiins.com", ""));
    ASSERT_TRUE(PMCore::isRedirectAllowed("stratum.braiins.com", "Stratum.Braiins.COM"));
    ASSERT_TRUE(PMCore::isRedirectAllowed("192.168.1.20", "192.168.1.20"));
}

TEST(redirect_within_the_registrable_domain_is_allowed)
{
    ASSERT_TRUE(PMCore::isRedirectAllowed("stratum.braiins.com", "eu.stratum.braiins.com"));
    ASSERT_TRUE(PMCore::isRedirectAllowed("stratum.braiins.com", "braiins.com"));
    ASSERT_TRUE(PMCore::isRedirectAllowed("solo.ckpool.org", "eusolo.ckpool.org"));
    ASSERT_TRUE(PMCore::isRedirectAllowed("pool.example.co.uk", "eu.pool2.example.co.uk"));
}

TEST(redirect_outside_the_domain_is_refused)
{
    ASSERT_FALSE(PMCore::isRedirectAllowed("stratum.braiins.com", "stratum.evil.com"));
    ASSERT_FALSE(PMCore::isRedirectAllowed("stratum.braiins.com", "braiins.com.evil.net"));
    // Under co.uk the registrable domain has three labels: these are different owners.
    ASSERT_FALSE(PMCore::isRedirectAllowed("pool.example.co.uk", "pool.other.co.uk"));
    ASSERT_FALSE(PMCore::isRedirectAllowed("pool.example.com", "localhost"));
}

TEST(redirect_involving_an_ip_address_must_match_exactly)
{
    ASSERT_FALSE(PMCore::isRedirectAllowed("192.168.1.20", "192.168.1.21"));
    ASSERT_FALSE(PMCore::isRedirectAllowed("pool.example.com", "203.0.113.5"));
    ASSERT_FALSE(PMCore::isRedirectAllowed("10.0.0.1", "pool.example.com"));
    ASSERT_FALSE(PMCore::isRedirectAllowed("[2001:db8::1]", "[2001:db8::2]"));
}

TEST(only_our_pool_forces_address_worker_logins)
{
    ASSERT_TRUE(PMCore::doesPoolRequireAddressUsername("stratum+tcp://pool.powermining.io:3333"));
    // ckpool solo takes a bare address as well.
    ASSERT_FALSE(PMCore::doesPoolRequireAddressUsername("stratum+tcp://solo.ckpool.org:3333"));
    ASSERT_FALSE(PMCore::doesPoolRequireAddressUsername("stratum+tcp://mine.ocean.xyz:3334"));
}

PM_HOST_TEST_MAIN()
