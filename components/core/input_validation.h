// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file input_validation.h
 * @brief Validation helpers for user-provided external-facing configuration
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMCore
{

static constexpr size_t kPoolUrlMaxLength = 127U;
static constexpr size_t kPoolUsernameMaxLength = 127U;
static constexpr size_t kPoolPasswordMaxLength = 63U;
static constexpr size_t kWifiSsidMaxLength = 32U;
static constexpr size_t kWifiPasswordMaxLength = 63U;
static constexpr size_t kWifiHostnameMaxLength = 31U;

/**
 * @brief Pool URL scheme classification
 *
 * Kept in core rather than the pool component so input validation stays free of
 * a dependency on protocol code.
 */
enum class PoolUrlScheme : uint8_t
{
    STRATUM_V1_TCP = 0,  ///< stratum+tcp:// or a bare host[:port]
    STRATUM_V1_TLS = 1,  ///< stratum+ssl:// or stratum+tls://
    STRATUM_V2_TCP = 2,  ///< stratum2+tcp://, plaintext Stratum V2
    STRATUM_V2_NOISE = 3 ///< stratum2+noise://, Stratum V2 with Noise encryption
};

/// Maximum base58-check authority public key length carried in a V2 URL
static constexpr size_t kPoolAuthorityKeyMaxLength = 63U;

/**
 * @brief Default port for a scheme when the URL omits one
 *
 * @param scheme Scheme to look up
 * @return Default TCP port
 */
uint16_t defaultPortForScheme(PoolUrlScheme scheme);

/**
 * @brief Parse a decimal port: digits only (no sign, no whitespace), at most 65535
 *
 * Zero is accepted; whether a zero port is an error is the caller's to say (the pool URL
 * validator rejects it, the BLE setup service reports it as a port error).
 *
 * @param text Candidate string
 * @param out_port Parsed port, written only on success
 * @return true when the whole non-empty string is a decimal number in [0, 65535]
 *
 * Inline: out of line, the pool URL validator kept its port in a stack slot (+16 B,
 * -fstack-usage).
 */
inline bool parsePortNumber(const char *text, uint16_t *out_port)
{
    if ((text == nullptr) || (out_port == nullptr) || (text[0] == '\0'))
    {
        return false;
    }

    uint32_t value = 0U;
    for (size_t i = 0U; text[i] != '\0'; i++)
    {
        if ((text[i] < '0') || (text[i] > '9'))
        {
            return false;
        }

        value = (value * 10U) + static_cast<uint32_t>(text[i] - '0');
        if (value > 65535U)
        {
            return false;
        }
    }

    *out_port = static_cast<uint16_t>(value);
    return true;
}

/**
 * @brief Validate Stratum username / worker field for transport safety.
 *
 * Rules:
 * - 1..kPoolUsernameMaxLength bytes
 * - no control or whitespace characters
 * - printable ASCII only
 */
bool isValidPoolUsername(const char *username);

/**
 * @brief Validate "<bitcoin_address>.<worker>" username form.
 *
 * Intended for pools that require address-based authorization.
 */
bool isValidAddressWorkerUsername(const char *username);

/**
 * @brief Validate Stratum password field for transport safety.
 *
 * Rules:
 * - 0..kPoolPasswordMaxLength bytes
 * - no control characters
 */
bool isValidPoolPassword(const char *password);

/**
 * @brief Validate Wi-Fi SSID.
 *
 * Rules:
 * - 1..kWifiSsidMaxLength bytes unless allow_empty=true
 * - no control characters
 */
bool isValidWiFiSsid(const char *ssid, bool allow_empty);

/**
 * @brief Validate Wi-Fi password.
 *
 * Rules:
 * - 0..kWifiPasswordMaxLength bytes unless allow_empty=false
 * - no control characters
 */
bool isValidWiFiPassword(const char *password, bool allow_empty);

/**
 * @brief Validate DHCP/mDNS hostname.
 *
 * Rules:
 * - 1..kWifiHostnameMaxLength bytes unless allow_empty=true
 * - only [A-Za-z0-9-]
 * - cannot start/end with '-'
 */
bool isValidDhcpHostname(const char *hostname, bool allow_empty);

/**
 * @brief The hostname the device uses: the stored one, or the board's when none is stored.
 *
 * An empty stored name is not a name: the setup wizard sends its hostname field even when it
 * was left blank. The board default then applies, as it does for an invalid stored name.
 *
 * @param stored The saved or requested hostname (may be nullptr or empty)
 * @param board_default The board's hostname (may be nullptr or empty)
 * @return `stored` or `board_default`, whichever applies; "" when neither is a valid name
 */
const char *effectiveDhcpHostname(const char *stored, const char *board_default);

/**
 * @brief Parse and validate a pool URL, Stratum V1 or V2.
 *
 * Accepts every form parseAndValidatePoolUrl() does, Stratum V2 included
 * (stratum2+tcp://, stratum2+noise://host[:port][/authkey]); it forwards to it
 * and drops the scheme and authority key.
 *
 * On success writes hostname, port, TLS flag (always false for V2).
 */
bool parseAndValidateStratumUrl(const char *url, char *hostname, size_t hostname_len,
                                uint16_t *port, bool *use_tls);

/**
 * @brief Parse and validate a pool URL, reporting the wire protocol scheme
 *
 * Accepted forms:
 * - stratum+tcp://host[:port]              -> STRATUM_V1_TCP  (default port 3333)
 * - stratum+ssl://host[:port]              -> STRATUM_V1_TLS  (default port 3334)
 * - stratum+tls://host[:port]              -> STRATUM_V1_TLS  (default port 3334)
 * - stratum2+tcp://host[:port]             -> STRATUM_V2_TCP  (default port 34254)
 * - stratum2+noise://host[:port][/authkey] -> STRATUM_V2_NOISE (default port 34254)
 * - host[:port] or [ipv6][:port]           -> STRATUM_V1_TCP
 *
 * Only the Stratum V2 schemes accept a trailing path segment, which carries the
 * pool's base58-check authority public key used to verify the Noise handshake.
 *
 * @param url Full URL string
 * @param hostname Output buffer for the hostname
 * @param hostname_len Size of the hostname buffer
 * @param port Output port number
 * @param use_tls Output TLS flag; always false for Stratum V2, whose
 *        confidentiality comes from Noise rather than TLS
 * @param scheme Optional output for the detected scheme
 * @param authority_key Optional output buffer for the authority key, set to an
 *        empty string when the URL carries none
 * @param authority_key_len Size of the authority_key buffer
 * @return true if parsed successfully
 */
bool parseAndValidatePoolUrl(const char *url, char *hostname, size_t hostname_len, uint16_t *port,
                             bool *use_tls, PoolUrlScheme *scheme, char *authority_key,
                             size_t authority_key_len);

/**
 * @brief Whether a pool URL host requires address-based usernames.
 */
bool doesPoolRequireAddressUsername(const char *url);

/**
 * @brief Whether a pool may move the miner to target_host (client.reconnect, SV2 Reconnect)
 *
 * A redirect is an unauthenticated order to send the hashrate elsewhere, so it is
 * followed only within the configured pool: an empty target (same host), the same
 * host, or a host under the same registrable domain (eu.stratum.braiins.com for
 * stratum.braiins.com). The registrable domain is the last two labels, or three
 * under a two-letter TLD whose second level is co/com/net/org/gov/edu/ac (co.uk,
 * com.au); there is no public-suffix list on the device. IP addresses must match
 * exactly. Case-insensitive.
 *
 * @param configured_host Host of the pool the miner is connected to
 * @param target_host Host the pool asks for (nullptr or empty: the same host)
 */
bool isRedirectAllowed(const char *configured_host, const char *target_host);

} // namespace PMCore
