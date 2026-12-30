// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_recovery_policy.h
 * @brief Decides how the station recovers from a lost or failed Wi-Fi link
 *
 * A pure state machine: no FreeRTOS, ESP-IDF or NVS calls, and time is passed
 * in, so the host tests drive it directly. WiFiManager feeds it events,
 * executes the action it returns, and publishes the fault state it keeps.
 *
 * Policy (docs/ERROR_HANDLING.md, Wi-Fi and provisioning):
 * - Credentials that have connected before (verified) are retried forever when
 *   the network is missing: an outage must never open the open hotspot.
 * - Credentials never seen working (unverified) revert to the previous set on
 *   the 4th failure of any kind, or open the setup hotspot when there is none.
 * - A refused password: 3 attempts, then the setup hotspot. A security
 *   mismatch: one full reconfigure, then the hotspot. From that hotspot the
 *   stored credentials are retried every 120 s while nobody is using it.
 * - 3 unexplained disconnects restart the Wi-Fi stack; a stack that will not
 *   restart is retried 3 times 10 s apart, then the device reboots.
 * - Associated without an address for 30 s is a DHCP failure.
 * - Station retries back off: 1 s, doubling per attempt to 30 s.
 * - A setup-portal test join retries a refused password up to 3 attempts in
 *   all, 1 s apart; any other failure, or 20 s without an address, fails it.
 * - A hotspot the user opened closes after 10 min with no phone on it, or 30
 *   min in total.
 * - A roam (our own, or an 802.11v BSS transition the supplicant makes) is not an
 *   outage and not a failure. It has failed, and is an outage, when its join fails,
 *   when it has not associated after 15 s, or when the new access point has not
 *   confirmed the address after 10 s; an ordinary join follows.
 *
 * Not thread-safe: the caller serialises access.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMWifi
{

/// Refused-password attempts before the setup hotspot opens.
static constexpr uint8_t kPolicyAuthAttempts = 3U;
/// Full reconfigures after a security mismatch before the setup hotspot opens.
static constexpr uint8_t kPolicySecurityAttempts = 1U;
/// Unexplained disconnects that restart the Wi-Fi stack.
static constexpr uint8_t kPolicyUnknownBeforeStackRestart = 3U;
/// Failures of never-verified credentials before they are given up.
static constexpr uint8_t kPolicyUnverifiedAttempts = 4U;
/// Consecutive "network missing" failures before it is reported.
static constexpr uint8_t kPolicyNotFoundReportAfter = 2U;
/// Stack restart retries after a failed restart, before rebooting.
static constexpr uint8_t kPolicyStackRestartRetries = 3U;

static constexpr uint32_t kPolicyStackRestartDelayMs = 2000U;
static constexpr uint32_t kPolicyStackRetryDelayMs = 10000U;
static constexpr uint32_t kPolicyDhcpDeadlineMs = 30000U;
static constexpr uint32_t kPolicyDisconnectedGraceMs = 60000U;
static constexpr uint32_t kPolicyApRetryIntervalMs = 120000U;
static constexpr uint32_t kPolicyOnRequestIdleMs = 10U * 60U * 1000U;
static constexpr uint32_t kPolicyOnRequestMaxMs = 30U * 60U * 1000U;
static constexpr uint32_t kPolicyFallbackApDelayMs = 300U;
/// First station retry delay; it doubles per attempt up to kPolicyReconnectMaxDelayMs.
static constexpr uint32_t kPolicyReconnectBaseDelayMs = 1000U;
static constexpr uint32_t kPolicyReconnectMaxDelayMs = 30000U;
/// Setup-portal test join: how long one join may take before it has failed.
static constexpr uint32_t kPolicyTestJoinTimeoutMs = 20000U;
/// Setup-portal test join: pause before retrying a refused password.
static constexpr uint32_t kPolicyTestJoinRetryDelayMs = 1000U;
/// A roam that has not associated within this long gets a plain connect.
static constexpr uint32_t kPolicyRoamJoinTimeoutMs = 15000U;
/// A roam's new access point has this long to confirm the address (kPolicyDhcpDeadlineMs
/// for an ordinary join): the link it left worked, so it is given up sooner.
static constexpr uint32_t kPolicyRoamDhcpDeadlineMs = 10000U;
/// Pause before leaving an access point that gave no address: a scan finds the next one.
static constexpr uint32_t kPolicyDhcpRescanMs = 5000U;

/**
 * @brief A disconnect reason, as far as recovery cares
 */
enum class DisconnectKind : uint8_t
{
    NETWORK_MISSING = 0U, ///< Not found, beacon lost, timed out
    AUTH_REFUSED,         ///< Wrong password, handshake timeout
    SECURITY_MISMATCH,    ///< No AP with a compatible security mode
    ROAMING,              ///< A BSS transition: the supplicant rejoins; no reconnect
    LOCAL_LEAVE,          ///< We left (ASSOC_LEAVE)
    OTHER                 ///< Anything else
};

/**
 * @brief Why the setup hotspot is up
 */
enum class ProvisioningReason : uint8_t
{
    NONE = 0U,         ///< Not provisioning
    NO_CREDENTIALS,    ///< Nothing saved (first setup, or after a factory reset)
    AUTH_FAILED,       ///< The saved network kept refusing the password
    SECURITY_MISMATCH, ///< The saved network's security did not match
    UNVERIFIED_FAILED, ///< New credentials never worked and nothing to go back to
    ON_REQUEST         ///< The user opened it
};

/**
 * @brief What WiFiManager has to do next
 */
enum class WifiPolicyAction : uint8_t
{
    NONE = 0U,         ///< Nothing
    CONNECT,           ///< Retry the station connect (backoff: scheduleRetry)
    FULL_RECONFIGURE,  ///< Re-apply the station config, then connect
    STACK_RESTART,     ///< esp_wifi_stop + esp_wifi_start, then connect
    DHCP_RETRY,        ///< Leave and rejoin to restart DHCP
    ROAM_JOIN,         ///< We left for a roam: join its target now
    ENTER_FALLBACK_AP, ///< Open the setup hotspot (not cancellable)
    REVERT_CREDENTIALS,///< Go back to the previous, verified credentials
    RETRY_FROM_AP,     ///< Try the stored credentials, keeping the hotspot up
    CLOSE_ON_REQUEST,  ///< Close the hotspot the user opened
    REBOOT             ///< Wi-Fi cannot be brought back without a restart
};

/**
 * @brief One decision
 */
struct WifiPolicyDecision
{
    WifiPolicyAction action;
    uint32_t min_delay_ms;
    ProvisioningReason reason; ///< ENTER_FALLBACK_AP only
    bool closed_on_cap;        ///< CLOSE_ON_REQUEST only: the 30 min cap, not idle
    bool no_address;           ///< The access point joined gave no address in time
};

/**
 * @brief Wi-Fi fault state WiFiManager publishes to the fault registry
 *
 * wifi_credentials_reverted is latched and raised by WiFiManager when it
 * performs REVERT_CREDENTIALS; it is not part of this state.
 */
struct WifiPolicyFaults
{
    bool ssid_not_found;
    bool auth_failed;
    bool security_mismatch;
    bool dhcp_timeout;
    bool disconnected;
    bool stack_failed;
};

class WifiRecoveryPolicy
{
  public:
    WifiRecoveryPolicy();

    /// Fresh start (Wi-Fi started). Clears counters and faults.
    void reset(uint32_t now_ms);

    /// What is stored now: credentials verified or not, a previous set or not.
    void setCredentialState(bool verified, bool has_previous);

    /// A deliberate fresh attempt (user reconnect, new credentials, revert):
    /// clears the counters but keeps the faults until the link comes up.
    void restartAttempts();

    /// The next disconnect is one we caused; it is not a failure.
    void expectOwnLeave();

    /// The same, to join another access point of the network: a roam starts.
    void expectRoamLeave();

    WifiPolicyDecision onDisconnect(DisconnectKind kind, uint32_t now_ms);

    /// Starting a connect failed (esp_wifi_connect or the config refused).
    WifiPolicyDecision onConnectStartFailed(uint32_t now_ms);

    void onAssociated(uint32_t now_ms);
    void onGotIp();
    void onLostIp(uint32_t now_ms);

    /// The setup hotspot opened (@p reason) or closed (NONE).
    void onApState(ProvisioningReason reason, uint32_t now_ms);

    WifiPolicyDecision onStackRestartResult(bool ok);

    /**
     * @brief Periodic deadlines (DHCP, hotspot retries and timers, grace)
     *
     * @param setup_peer_connected a phone is on the hotspot or a BLE central
     *        is connected; retries and the idle timer wait for it
     */
    WifiPolicyDecision tick(uint32_t now_ms, bool setup_peer_connected);

    const WifiPolicyFaults &faults() const
    {
        return faults_;
    }

    ProvisioningReason apReason() const
    {
        return ap_reason_;
    }

    bool credentialsVerified() const
    {
        return verified_;
    }

    /// On-request hotspot: ms until it closes by itself, 0 when not open.
    uint32_t onRequestClosesInMs(uint32_t now_ms) const;

    /**
     * @brief A retry that backs off (connect, full reconfigure, stack restart) is
     *        being scheduled
     *
     * Counts the attempt (saturating at 255, so hours offline never wrap back to
     * a first attempt) and returns its delay: kPolicyReconnectBaseDelayMs doubling
     * per attempt to kPolicyReconnectMaxDelayMs, and never less than @p min_delay_ms.
     */
    uint32_t scheduleRetry(uint32_t min_delay_ms);

    /// Associated, online, or a deliberate fresh attempt: the next retry is the first.
    void clearRetryBackoff();

    /// A roam is under way: left one access point, address not yet confirmed on the next.
    bool roaming() const
    {
        return roaming_;
    }

    /// Times the device went from online to offline since boot (a disconnect, a lost lease
    /// or a roam that failed; never our own leave). Unlike retryAttempts(), a rejoin does not clear it.
    uint32_t outages() const
    {
        return outages_;
    }

    /// Retries scheduled since the backoff was last cleared.
    uint8_t retryAttempts() const
    {
        return retry_attempts_;
    }

    /// A setup-portal test join starts, succeeded or was given up.
    void clearTestJoinAttempts();

    /**
     * @brief The setup-portal test join was disconnected
     *
     * @param auth_refused the network refused the password (or the handshake)
     * @return CONNECT after kPolicyTestJoinRetryDelayMs while a refused password
     *         has attempts left (kPolicyAuthAttempts in all), else NONE: the join
     *         has failed
     */
    WifiPolicyDecision onTestJoinDisconnect(bool auth_refused);

    /// Test-join attempts that have failed so far (for the log).
    uint8_t testJoinAttempts() const
    {
        return test_join_attempts_;
    }

  private:
    WifiPolicyDecision decide(WifiPolicyAction action, uint32_t min_delay_ms) const;
    WifiPolicyDecision enterFallback(ProvisioningReason reason, DisconnectKind kind);
    WifiPolicyDecision countUnknown();
    bool unverifiedExhausted(DisconnectKind kind, WifiPolicyDecision *out);
    void raiseKindFault(DisconnectKind kind);
    void clearCounters();
    void failRoam();
    static uint32_t elapsed(uint32_t now_ms, uint32_t since_ms);

    WifiPolicyFaults faults_;
    ProvisioningReason ap_reason_;
    bool verified_;
    bool has_previous_;
    bool own_leave_expected_;
    bool roam_leave_expected_;
    bool roaming_;
    uint8_t auth_count_;
    uint8_t security_count_;
    uint8_t unknown_count_;
    uint8_t not_found_streak_;
    uint8_t unverified_failures_;
    uint8_t stack_failures_;
    bool online_;
    bool dhcp_armed_;
    bool roam_join_armed_;
    uint32_t roam_join_since_ms_;
    uint32_t dhcp_since_ms_;
    uint32_t offline_since_ms_;
    uint32_t ap_since_ms_;
    uint32_t ap_idle_since_ms_;
    uint32_t ap_retry_since_ms_;
    uint8_t retry_attempts_;
    uint8_t test_join_attempts_;
    uint32_t outages_;
};

} // namespace PMWifi
