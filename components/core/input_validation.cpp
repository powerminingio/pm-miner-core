// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file input_validation.cpp
 * @brief Validation helpers for user-provided external-facing configuration
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "input_validation.h"
#include <cstring>

namespace PMCore
{

static bool startsWith(const char *text, const char *prefix)
{
    if (text == nullptr || prefix == nullptr)
    {
        return false;
    }

    const size_t prefix_len = std::strlen(prefix);
    if (std::strlen(text) < prefix_len)
    {
        return false;
    }

    return std::strncmp(text, prefix, prefix_len) == 0;
}

static bool isAsciiDigit(char ch)
{
    return ch >= '0' && ch <= '9';
}

static bool isAsciiLower(char ch)
{
    return ch >= 'a' && ch <= 'z';
}

static bool isAsciiUpper(char ch)
{
    return ch >= 'A' && ch <= 'Z';
}

static bool isAsciiAlpha(char ch)
{
    return isAsciiLower(ch) || isAsciiUpper(ch);
}

static bool isAsciiAlnum(char ch)
{
    return isAsciiAlpha(ch) || isAsciiDigit(ch);
}

/// A URL port: parsePortNumber() and not zero. A rejected zero is left in @p out_port (its
/// one caller drops the result on false).
static bool parsePort(const char *text, uint16_t *out_port)
{
    return parsePortNumber(text, out_port) && (*out_port != 0U);
}

static bool isValidHostCharacter(char ch)
{
    return isAsciiAlnum(ch) || ch == '-' || ch == '.' || ch == '_';
}

static bool isValidIpv6Character(char ch)
{
    return isAsciiDigit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F') || ch == ':' ||
           ch == '.';
}

static bool isBase58Character(char ch)
{
    if (ch >= '1' && ch <= '9')
    {
        return ch != '0';
    }
    if (ch >= 'A' && ch <= 'Z')
    {
        return ch != 'I' && ch != 'O';
    }
    if (ch >= 'a' && ch <= 'z')
    {
        return ch != 'l';
    }
    return false;
}

static bool isBech32Character(char ch)
{
    // Bech32 charset: qpzry9x8gf2tvdw0s3jn54khce6mua7l
    return ch == 'q' || ch == 'p' || ch == 'z' || ch == 'r' || ch == 'y' || ch == 'x' ||
           ch == 'g' || ch == 'f' || ch == 't' || ch == 'v' || ch == 'd' || ch == 'w' || ch == '0' ||
           ch == 's' || ch == 'j' || ch == 'n' || ch == 'k' || ch == 'h' || ch == 'c' ||
           ch == 'e' || ch == 'm' || ch == 'u' || ch == 'a' || ch == '7' || ch == 'l' ||
           ch == '8' || ch == '9' || ch == '2' || ch == '3' || ch == '4' || ch == '5' || ch == '6';
}

static size_t getBech32PrefixLength(const char *address)
{
    if (startsWith(address, "bc1") || startsWith(address, "tb1"))
    {
        return 3U;
    }

    if (startsWith(address, "bcrt1"))
    {
        return 5U;
    }

    return 0U;
}

static bool hostEndsWith(const char *host, const char *suffix)
{
    if (host == nullptr || suffix == nullptr)
    {
        return false;
    }

    const size_t host_len = std::strlen(host);
    const size_t suffix_len = std::strlen(suffix);
    if (host_len < suffix_len)
    {
        return false;
    }

    if (std::strcmp(host + (host_len - suffix_len), suffix) != 0)
    {
        return false;
    }

    if (host_len == suffix_len)
    {
        return true;
    }

    return host[host_len - suffix_len - 1U] == '.';
}

static bool isLikelyBitcoinAddress(const char *address)
{
    if (address == nullptr || address[0] == '\0')
    {
        return false;
    }

    const size_t len = std::strlen(address);
    if (len > 90U)
    {
        return false;
    }

    const size_t bech32_prefix_len = getBech32PrefixLength(address);
    if (bech32_prefix_len > 0U)
    {
        if (len < 14U)
        {
            return false;
        }

        // Bech32 payload is everything after the hrp+separator prefix (e.g. "bc1").
        if ((len - bech32_prefix_len) < 6U)
        {
            return false;
        }

        for (size_t i = 0U; i < len; i++)
        {
            const char ch = address[i];
            if (ch >= 'A' && ch <= 'Z')
            {
                return false;
            }
        }

        for (size_t i = bech32_prefix_len; i < len; i++)
        {
            const char ch = address[i];
            if (!isBech32Character(ch))
            {
                return false;
            }
        }
        return true;
    }

    if (len < 26U || len > 62U)
    {
        return false;
    }
    const char first = address[0];
    if (!(first == '1' || first == '3' || first == 'm' || first == 'n' || first == '2'))
    {
        return false;
    }
    for (size_t i = 0U; i < len; i++)
    {
        if (!isBase58Character(address[i]))
        {
            return false;
        }
    }

    return true;
}

static bool validatePoolHost(const char *host, size_t host_len, bool bracketed_ipv6)
{
    if (host == nullptr || host_len == 0U)
    {
        return false;
    }

    if (bracketed_ipv6)
    {
        for (size_t i = 0U; i < host_len; i++)
        {
            if (!isValidIpv6Character(host[i]))
            {
                return false;
            }
        }
        return true;
    }

    if (host[0] == '-' || host[0] == '.' || host[host_len - 1U] == '-' || host[host_len - 1U] == '.')
    {
        return false;
    }

    for (size_t i = 0U; i < host_len; i++)
    {
        if (!isValidHostCharacter(host[i]))
        {
            return false;
        }
    }

    return true;
}

/// strnlen(value, max_plus_one), with 0 for nullptr
static size_t boundedStringLength(const char *value, size_t max_plus_one)
{
    if (value == nullptr)
    {
        return 0U;
    }
    return strnlen(value, max_plus_one);
}

/// True when value holds an ASCII control character [0x00..0x1F] or 0x7F
static bool containsControlCharacters(const char *value, size_t value_len)
{
    if (value == nullptr)
    {
        return false;
    }

    for (size_t i = 0U; i < value_len; i++)
    {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        if (ch < 0x20U || ch == 0x7FU)
        {
            return true;
        }
    }

    return false;
}

/// True when value holds ASCII whitespace
static bool containsAsciiWhitespace(const char *value, size_t value_len)
{
    if (value == nullptr)
    {
        return false;
    }

    for (size_t i = 0U; i < value_len; i++)
    {
        const char ch = value[i];
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v')
        {
            return true;
        }
    }

    return false;
}

bool isValidPoolUsername(const char *username)
{
    const size_t len = boundedStringLength(username, kPoolUsernameMaxLength + 1U);
    if (len == 0U || len > kPoolUsernameMaxLength)
    {
        return false;
    }

    if (containsControlCharacters(username, len) || containsAsciiWhitespace(username, len))
    {
        return false;
    }

    for (size_t i = 0U; i < len; i++)
    {
        const unsigned char ch = static_cast<unsigned char>(username[i]);
        if (ch < 0x21U || ch > 0x7EU)
        {
            return false;
        }
    }

    return true;
}

bool isValidAddressWorkerUsername(const char *username)
{
    if (!isValidPoolUsername(username))
    {
        return false;
    }

    const char *separator = std::strchr(username, '.');
    if (separator == nullptr)
    {
        return false;
    }

    const size_t address_len = static_cast<size_t>(separator - username);
    const char *worker = separator + 1;
    if (address_len == 0U || worker[0] == '\0')
    {
        return false;
    }

    char address[96] = {};
    if (address_len >= sizeof(address))
    {
        return false;
    }
    std::memcpy(address, username, address_len);
    address[address_len] = '\0';

    return isLikelyBitcoinAddress(address);
}

bool isValidPoolPassword(const char *password)
{
    const size_t len = boundedStringLength(password, kPoolPasswordMaxLength + 1U);
    if (len > kPoolPasswordMaxLength)
    {
        return false;
    }

    if (containsControlCharacters(password, len))
    {
        return false;
    }

    return true;
}

bool isValidWiFiSsid(const char *ssid, bool allow_empty)
{
    const size_t len = boundedStringLength(ssid, kWifiSsidMaxLength + 1U);
    if (len == 0U)
    {
        return allow_empty;
    }
    if (len > kWifiSsidMaxLength)
    {
        return false;
    }

    if (containsControlCharacters(ssid, len))
    {
        return false;
    }

    return true;
}

bool isValidWiFiPassword(const char *password, bool allow_empty)
{
    const size_t len = boundedStringLength(password, kWifiPasswordMaxLength + 1U);
    if (len == 0U)
    {
        return allow_empty;
    }
    if (len > kWifiPasswordMaxLength)
    {
        return false;
    }

    if (containsControlCharacters(password, len))
    {
        return false;
    }

    return true;
}

bool isValidDhcpHostname(const char *hostname, bool allow_empty)
{
    const size_t len = boundedStringLength(hostname, kWifiHostnameMaxLength + 1U);
    if (len == 0U)
    {
        return allow_empty;
    }
    if (len > kWifiHostnameMaxLength)
    {
        return false;
    }

    if (hostname[0] == '-' || hostname[len - 1U] == '-')
    {
        return false;
    }

    for (size_t i = 0U; i < len; i++)
    {
        const char ch = hostname[i];
        if (!(isAsciiAlnum(ch) || ch == '-'))
        {
            return false;
        }
    }

    return true;
}

const char *effectiveDhcpHostname(const char *stored, const char *board_default)
{
    const char *result = "";
    if ((stored != nullptr) && (stored[0] != '\0') && isValidDhcpHostname(stored, false))
    {
        result = stored;
    }
    else if ((board_default != nullptr) && (board_default[0] != '\0') &&
             isValidDhcpHostname(board_default, false))
    {
        result = board_default;
    }
    else
    {
        // Neither is a name: the device runs without one.
    }
    return result;
}

uint16_t defaultPortForScheme(PoolUrlScheme scheme)
{
    switch (scheme)
    {
    case PoolUrlScheme::STRATUM_V1_TLS:
        return 3334U;
    case PoolUrlScheme::STRATUM_V2_TCP:
    case PoolUrlScheme::STRATUM_V2_NOISE:
        // The specification fixes no port; 34254 is what the reference
        // implementation's roles listen on.
        return 34254U;
    case PoolUrlScheme::STRATUM_V1_TCP:
    default:
        return 3333U;
    }
}

bool parseAndValidateStratumUrl(const char *url, char *hostname, size_t hostname_len,
                                uint16_t *port, bool *use_tls)
{
    return parseAndValidatePoolUrl(url, hostname, hostname_len, port, use_tls, nullptr, nullptr,
                                   0U);
}

struct PoolUrlSchemePrefix
{
    const char *prefix;
    PoolUrlScheme scheme;
    bool tls;
};

// Stratum V2 encrypts with Noise, not TLS, so use_tls stays false for stratum2+noise.
static constexpr PoolUrlSchemePrefix kPoolUrlSchemePrefixes[] = {
    {"stratum+ssl://", PoolUrlScheme::STRATUM_V1_TLS, true},
    {"stratum+tls://", PoolUrlScheme::STRATUM_V1_TLS, true},
    {"stratum+tcp://", PoolUrlScheme::STRATUM_V1_TCP, false},
    {"stratum2+noise://", PoolUrlScheme::STRATUM_V2_NOISE, false},
    {"stratum2+tcp://", PoolUrlScheme::STRATUM_V2_TCP, false},
};

/// The pieces of a pool URL between the scheme and the validated outputs.
struct PoolUrlParts
{
    bool tls;
    PoolUrlScheme scheme;
    const char *host;      ///< not terminated: host_len characters
    size_t host_len;
    const char *port_text; ///< nullptr when the URL names no port
    bool bracketed_ipv6;
};

/* Matches the scheme prefix and points host_start past it. A URL with no "://" is a
 * bare host[:port] (Stratum V1 over TCP); any other scheme is rejected. */
static bool parseScheme(const char *url, const char **host_start, PoolUrlParts *parts)
{
    *host_start = url;
    parts->tls = false;
    parts->scheme = PoolUrlScheme::STRATUM_V1_TCP;
    for (const PoolUrlSchemePrefix &entry : kPoolUrlSchemePrefixes)
    {
        if (startsWith(url, entry.prefix))
        {
            *host_start = url + std::strlen(entry.prefix);
            parts->tls = entry.tls;
            parts->scheme = entry.scheme;
            return true;
        }
    }
    return std::strstr(url, "://") == nullptr;
}

/* Stratum V2 URLs may carry the pool's base58-check authority public key as a
 * single trailing path segment. Split it off into authority_scratch and point
 * host_start at the host part, copied into host_scratch; every other scheme
 * still rejects a path outright (splitHostAndPort). */
static bool splitV2AuthorityKey(const char **host_start, PoolUrlScheme scheme,
                                char *host_scratch, size_t host_scratch_size,
                                char *authority_scratch, size_t authority_scratch_size)
{
    const bool v2_scheme = (scheme == PoolUrlScheme::STRATUM_V2_TCP) ||
                           (scheme == PoolUrlScheme::STRATUM_V2_NOISE);
    const char *slash = std::strchr(*host_start, '/');
    if (!v2_scheme || slash == nullptr)
    {
        return true;
    }

    const size_t authority_len = boundedStringLength(slash + 1, authority_scratch_size);
    if (authority_len >= authority_scratch_size)
    {
        return false;
    }
    for (size_t i = 0U; i < authority_len; i++)
    {
        if (!isAsciiAlnum(slash[1U + i]))
        {
            return false;
        }
    }
    std::memcpy(authority_scratch, slash + 1, authority_len);
    authority_scratch[authority_len] = '\0';

    const size_t host_part_len = static_cast<size_t>(slash - *host_start);
    if (host_part_len == 0U || host_part_len >= host_scratch_size)
    {
        return false;
    }
    std::memcpy(host_scratch, *host_start, host_part_len);
    host_scratch[host_part_len] = '\0';
    *host_start = host_scratch;
    return true;
}

/* Splits "host", "host:port", "[ipv6]" or "[ipv6]:port". A path, query, fragment or
 * user part is rejected, and so is an unbracketed host with more than one colon. */
static bool splitHostAndPort(const char *host_start, PoolUrlParts *parts)
{
    if (std::strchr(host_start, '/') != nullptr || std::strchr(host_start, '?') != nullptr ||
        std::strchr(host_start, '#') != nullptr || std::strchr(host_start, '@') != nullptr)
    {
        return false;
    }

    parts->host = host_start;
    parts->host_len = 0U;
    parts->port_text = nullptr;
    parts->bracketed_ipv6 = false;

    if (host_start[0] == '[')
    {
        parts->bracketed_ipv6 = true;
        const char *closing = std::strchr(host_start, ']');
        if (closing == nullptr || closing == (host_start + 1))
        {
            return false;
        }

        parts->host = host_start + 1;
        parts->host_len = static_cast<size_t>(closing - parts->host);

        if (closing[1] == '\0')
        {
            return true;
        }
        if (closing[1] != ':')
        {
            return false;
        }
        parts->port_text = closing + 2;
        return parts->port_text[0] != '\0';
    }

    const char *first_colon = std::strchr(host_start, ':');
    const char *last_colon = std::strrchr(host_start, ':');
    if (first_colon != nullptr && first_colon != last_colon)
    {
        return false;
    }
    if (first_colon == nullptr)
    {
        parts->host_len = std::strlen(host_start);
        return true;
    }

    parts->host_len = static_cast<size_t>(first_colon - host_start);
    parts->port_text = first_colon + 1;
    return parts->port_text[0] != '\0';
}

/* Writes the validated URL to the caller's outputs. The authority key is copied
 * last, and a key longer than the caller's buffer fails the parse after the
 * other outputs are written. */
static bool emitParsedUrl(const PoolUrlParts &parts, uint16_t parsed_port,
                          const char *authority_scratch, char *hostname, uint16_t *port,
                          bool *use_tls, PoolUrlScheme *scheme, char *authority_key,
                          size_t authority_key_len)
{
    std::memcpy(hostname, parts.host, parts.host_len);
    hostname[parts.host_len] = '\0';
    *port = parsed_port;
    *use_tls = parts.tls;
    if (scheme != nullptr)
    {
        *scheme = parts.scheme;
    }
    if (authority_key != nullptr && authority_key_len > 0U)
    {
        const size_t authority_len = boundedStringLength(authority_scratch, authority_key_len);
        if (authority_len >= authority_key_len)
        {
            return false;
        }
        std::memcpy(authority_key, authority_scratch, authority_len);
        authority_key[authority_len] = '\0';
    }

    return true;
}

bool parseAndValidatePoolUrl(const char *url, char *hostname, size_t hostname_len, uint16_t *port,
                             bool *use_tls, PoolUrlScheme *scheme, char *authority_key,
                             size_t authority_key_len)
{
    if (url == nullptr || hostname == nullptr || hostname_len == 0U || port == nullptr ||
        use_tls == nullptr)
    {
        return false;
    }

    hostname[0] = '\0';
    *port = 0U;
    *use_tls = false;
    if (scheme != nullptr)
    {
        *scheme = PoolUrlScheme::STRATUM_V1_TCP;
    }
    if (authority_key != nullptr && authority_key_len > 0U)
    {
        authority_key[0] = '\0';
    }

    const size_t url_len = boundedStringLength(url, kPoolUrlMaxLength + 1U);
    if (url_len == 0U || url_len > kPoolUrlMaxLength)
    {
        return false;
    }

    if (containsControlCharacters(url, url_len) || containsAsciiWhitespace(url, url_len))
    {
        return false;
    }

    const char *host_start = url;
    PoolUrlParts parts = {};
    if (!parseScheme(url, &host_start, &parts) || host_start[0] == '\0')
    {
        return false;
    }

    char authority_scratch[kPoolAuthorityKeyMaxLength + 1U] = {};
    char host_scratch[kPoolUrlMaxLength + 1U] = {};
    if (!splitV2AuthorityKey(&host_start, parts.scheme, host_scratch, sizeof(host_scratch),
                             authority_scratch, sizeof(authority_scratch)))
    {
        return false;
    }

    if (!splitHostAndPort(host_start, &parts))
    {
        return false;
    }

    if (parts.host_len == 0U || parts.host_len >= hostname_len)
    {
        return false;
    }

    if (!validatePoolHost(parts.host, parts.host_len, parts.bracketed_ipv6))
    {
        return false;
    }

    // An encrypted V2 session is only as good as the key it checks the pool against.
    if ((parts.scheme == PoolUrlScheme::STRATUM_V2_NOISE) && (authority_scratch[0] == '\0'))
    {
        return false;
    }

    uint16_t parsed_port = defaultPortForScheme(parts.scheme);
    const char *port_text = parts.port_text;
    if (port_text != nullptr)
    {
        if (!parsePort(port_text, &parsed_port))
        {
            return false;
        }
    }

    return emitParsedUrl(parts, parsed_port, authority_scratch, hostname, port, use_tls, scheme,
                         authority_key, authority_key_len);
}

static char asciiLower(char ch)
{
    return isAsciiUpper(ch) ? static_cast<char>(ch - 'A' + 'a') : ch;
}

static bool equalsIgnoreCase(const char *lhs, const char *rhs)
{
    size_t i = 0U;
    while ((lhs[i] != '\0') && (rhs[i] != '\0'))
    {
        if (asciiLower(lhs[i]) != asciiLower(rhs[i]))
        {
            return false;
        }
        i++;
    }
    return lhs[i] == rhs[i];
}

/// IPv4 dotted digits or any IPv6 form (it has a colon)
static bool isIpLiteral(const char *host)
{
    bool all_digits_and_dots = true;
    for (size_t i = 0U; host[i] != '\0'; i++)
    {
        if (host[i] == ':')
        {
            return true;
        }
        if (!isAsciiDigit(host[i]) && (host[i] != '.'))
        {
            all_digits_and_dots = false;
        }
    }
    return all_digits_and_dots;
}

/**
 * @brief The registrable part of a host name (see isRedirectAllowed())
 * @return Pointer into host, or nullptr when the host has fewer labels than that
 */
static const char *registrableDomain(const char *host)
{
    static const char *const kSecondLevels[] = {"co", "com", "net", "org", "gov", "edu", "ac"};
    const size_t len = std::strlen(host);
    // Starts of the last three labels, nearest last.
    size_t starts[3] = {0U, 0U, 0U};
    size_t found = 0U;
    for (size_t i = len; (i > 0U) && (found < 3U); i--)
    {
        if (host[i - 1U] == '.')
        {
            starts[found] = i;
            found++;
        }
    }
    if (found == 0U)
    {
        return nullptr; // a single label
    }
    const size_t tld_start = starts[0];
    const size_t tld_len = len - tld_start;
    size_t keep_labels = 2U;
    if (tld_len == 2U)
    {
        const size_t sld_start = (found >= 2U) ? starts[1] : 0U;
        const size_t sld_len = tld_start - 1U - sld_start;
        for (const char *second : kSecondLevels)
        {
            if ((std::strlen(second) == sld_len) &&
                (std::strncmp(&host[sld_start], second, sld_len) == 0))
            {
                keep_labels = 3U;
            }
        }
    }
    if (keep_labels == 2U)
    {
        return (found >= 2U) ? &host[starts[1]] : host;
    }
    if (found >= 3U)
    {
        return &host[starts[2]];
    }
    return (found == 2U) ? host : nullptr;
}

bool isRedirectAllowed(const char *configured_host, const char *target_host)
{
    if ((target_host == nullptr) || (target_host[0] == '\0'))
    {
        return true;
    }
    if ((configured_host == nullptr) || (configured_host[0] == '\0'))
    {
        return false;
    }
    if (equalsIgnoreCase(configured_host, target_host))
    {
        return true;
    }
    if (isIpLiteral(configured_host) || isIpLiteral(target_host))
    {
        return false;
    }
    const char *const configured_domain = registrableDomain(configured_host);
    const char *const target_domain = registrableDomain(target_host);
    return (configured_domain != nullptr) && (target_domain != nullptr) &&
           equalsIgnoreCase(configured_domain, target_domain);
}

bool doesPoolRequireAddressUsername(const char *url)
{
    char host[128] = {};
    uint16_t port = 0U;
    bool use_tls = false;
    if (!parseAndValidateStratumUrl(url, host, sizeof(host), &port, &use_tls))
    {
        return false;
    }

    // ckpool accepts a bare address as well as address.worker, so only our pool is listed.
    return hostEndsWith(host, "powermining.io");
}

} // namespace PMCore
