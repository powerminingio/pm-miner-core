// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_wifi_recovery_policy.cpp
 * @brief Host tests for the Wi-Fi recovery policy
 *
 * The policy is a pure state machine with time passed in, so these tests play
 * WiFiManager: they feed disconnects, IP events and hotspot changes, check the
 * action that comes back, and step a fake clock. Every rule in
 * docs/ERROR_HANDLING.md "Wi-Fi and provisioning" has a test here.
 */

#include "wifi/wifi_recovery_policy.h"

#include <cstdio>
#include "host_test.h"

using namespace PMWifi;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
namespace
{

constexpr uint32_t kStart = 1000U;

WifiPolicyAction act(const WifiPolicyDecision &d)
{
    return d.action;
}

/// A verified miner that was online, as after a normal boot.
WifiRecoveryPolicy onlinePolicy(uint32_t now)
{
    WifiRecoveryPolicy policy;
    policy.reset(now);
    policy.setCredentialState(true, false);
    policy.onAssociated(now);
    policy.onGotIp();
    return policy;
}

/// Ticks the policy every second from @p from to @p to (inclusive) and returns
/// the first action other than NONE, leaving @p at on the tick it came.
WifiPolicyDecision tickUntilAction(WifiRecoveryPolicy &policy, uint32_t from, uint32_t to,
                                   bool peer, uint32_t *at)
{
    for (uint32_t now = from; now <= to; now += 1000U)
    {
        const WifiPolicyDecision d = policy.tick(now, peer);
        if (d.action != WifiPolicyAction::NONE)
        {
            if (at != nullptr)
            {
                *at = now;
            }
            return d;
        }
    }
    if (at != nullptr)
    {
        *at = 0U;
    }
    WifiPolicyDecision none = {};
    return none;
}

} // namespace

// ---------------------------------------------------------------------------
// Network missing: verified credentials never give up
// ---------------------------------------------------------------------------

TEST(router_outage_retries_forever_and_reports_from_the_second_failure)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);

    WifiPolicyDecision d = policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart + 10U);
    ASSERT_EQ(act(d), WifiPolicyAction::CONNECT);
    ASSERT_TRUE(!policy.faults().ssid_not_found); // one blip is not reported

    d = policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart + 2000U);
    ASSERT_EQ(act(d), WifiPolicyAction::CONNECT);
    ASSERT_TRUE(policy.faults().ssid_not_found);

    for (int i = 0; i < 500; i++)
    {
        d = policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart + 3000U);
        ASSERT_EQ(act(d), WifiPolicyAction::CONNECT); // never the hotspot
    }

    policy.onAssociated(kStart + 4000U);
    policy.onGotIp();
    ASSERT_TRUE(!policy.faults().ssid_not_found);
}

TEST(roaming_does_not_reconnect)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::ROAMING, kStart)), WifiPolicyAction::NONE);
}

// ---------------------------------------------------------------------------
// Refused password and security mismatch (verified credentials)
// ---------------------------------------------------------------------------

TEST(refused_password_opens_the_hotspot_after_three_retries)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    for (int i = 0; i < 3; i++)
    {
        ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::AUTH_REFUSED, kStart)),
                  WifiPolicyAction::CONNECT);
    }
    ASSERT_TRUE(!policy.faults().auth_failed);

    const WifiPolicyDecision d = policy.onDisconnect(DisconnectKind::AUTH_REFUSED, kStart);
    ASSERT_EQ(act(d), WifiPolicyAction::ENTER_FALLBACK_AP);
    ASSERT_EQ(d.reason, ProvisioningReason::AUTH_FAILED);
    ASSERT_TRUE(policy.faults().auth_failed);
}

TEST(security_mismatch_reconfigures_once_then_opens_the_hotspot)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::SECURITY_MISMATCH, kStart)),
              WifiPolicyAction::FULL_RECONFIGURE);
    const WifiPolicyDecision d = policy.onDisconnect(DisconnectKind::SECURITY_MISMATCH, kStart);
    ASSERT_EQ(act(d), WifiPolicyAction::ENTER_FALLBACK_AP);
    ASSERT_EQ(d.reason, ProvisioningReason::SECURITY_MISMATCH);
    ASSERT_TRUE(policy.faults().security_mismatch);
}

TEST(fallback_hotspot_retries_the_saved_network_every_two_minutes_when_unused)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.onApState(ProvisioningReason::AUTH_FAILED, kStart);

    uint32_t at = 0U;
    WifiPolicyDecision d = tickUntilAction(policy, kStart + 1000U, kStart + 200000U, false, &at);
    ASSERT_EQ(act(d), WifiPolicyAction::RETRY_FROM_AP);
    ASSERT_EQ(at, kStart + kPolicyApRetryIntervalMs);

    d = tickUntilAction(policy, at + 1000U, at + 200000U, false, &at);
    ASSERT_EQ(act(d), WifiPolicyAction::RETRY_FROM_AP);
    ASSERT_EQ(at, kStart + (2U * kPolicyApRetryIntervalMs));
}

TEST(fallback_hotspot_does_not_retry_while_someone_is_setting_up)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.onApState(ProvisioningReason::AUTH_FAILED, kStart);

    // A phone (or a BLE central) stays on for 5 minutes: no retry hops the radio.
    WifiPolicyDecision d = tickUntilAction(policy, kStart + 1000U, kStart + 300000U, true, nullptr);
    ASSERT_EQ(act(d), WifiPolicyAction::NONE);

    // It leaves: the retry comes 120 s later, not at once.
    uint32_t at = 0U;
    d = tickUntilAction(policy, kStart + 301000U, kStart + 600000U, false, &at);
    ASSERT_EQ(act(d), WifiPolicyAction::RETRY_FROM_AP);
    ASSERT_EQ(at, kStart + 300000U + kPolicyApRetryIntervalMs);
}

TEST(first_setup_hotspot_has_nothing_to_retry)
{
    WifiRecoveryPolicy policy;
    policy.reset(kStart);
    policy.onApState(ProvisioningReason::NO_CREDENTIALS, kStart);
    const WifiPolicyDecision d =
        tickUntilAction(policy, kStart + 1000U, kStart + 1000000U, false, nullptr);
    ASSERT_EQ(act(d), WifiPolicyAction::NONE);
}

// ---------------------------------------------------------------------------
// Unverified credentials
// ---------------------------------------------------------------------------

TEST(unverified_typo_reverts_to_the_previous_network_on_the_fourth_failure)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.setCredentialState(false, true);
    policy.restartAttempts();

    for (int i = 0; i < 3; i++)
    {
        ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart)),
                  WifiPolicyAction::CONNECT);
    }
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart)),
              WifiPolicyAction::REVERT_CREDENTIALS);
}

TEST(unverified_wrong_password_reverts_instead_of_opening_the_hotspot)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.setCredentialState(false, true);
    for (int i = 0; i < 3; i++)
    {
        ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::AUTH_REFUSED, kStart)),
                  WifiPolicyAction::CONNECT);
    }
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::AUTH_REFUSED, kStart)),
              WifiPolicyAction::REVERT_CREDENTIALS);
}

TEST(unverified_security_mismatch_waits_for_the_fourth_failure)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.setCredentialState(false, true);
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::SECURITY_MISMATCH, kStart)),
              WifiPolicyAction::FULL_RECONFIGURE);
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::SECURITY_MISMATCH, kStart)),
              WifiPolicyAction::CONNECT);
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::SECURITY_MISMATCH, kStart)),
              WifiPolicyAction::CONNECT);
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::SECURITY_MISMATCH, kStart)),
              WifiPolicyAction::REVERT_CREDENTIALS);
}

TEST(unverified_without_a_previous_set_opens_the_hotspot)
{
    WifiRecoveryPolicy policy;
    policy.reset(kStart);
    policy.setCredentialState(false, false);
    for (int i = 0; i < 3; i++)
    {
        (void)policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart);
    }
    const WifiPolicyDecision d = policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart);
    ASSERT_EQ(act(d), WifiPolicyAction::ENTER_FALLBACK_AP);
    ASSERT_EQ(d.reason, ProvisioningReason::UNVERIFIED_FAILED);

    // That hotspot retries the stored credentials too (the router may come back).
    policy.onApState(ProvisioningReason::UNVERIFIED_FAILED, kStart);
    uint32_t at = 0U;
    ASSERT_EQ(act(tickUntilAction(policy, kStart + 1000U, kStart + 200000U, false, &at)),
              WifiPolicyAction::RETRY_FROM_AP);
}

TEST(verified_credentials_never_revert)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.setCredentialState(true, true);
    for (int i = 0; i < 50; i++)
    {
        ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart)),
                  WifiPolicyAction::CONNECT);
    }
}

// ---------------------------------------------------------------------------
// Unknown reasons, our own leave, stack restart
// ---------------------------------------------------------------------------

TEST(three_unknown_disconnects_restart_the_stack)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::OTHER, kStart)), WifiPolicyAction::CONNECT);
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::OTHER, kStart)), WifiPolicyAction::CONNECT);
    const WifiPolicyDecision d = policy.onDisconnect(DisconnectKind::OTHER, kStart);
    ASSERT_EQ(act(d), WifiPolicyAction::STACK_RESTART);
    ASSERT_EQ(d.min_delay_ms, kPolicyStackRestartDelayMs);
}

TEST(our_own_leave_is_not_counted)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    for (int i = 0; i < 10; i++)
    {
        policy.expectOwnLeave();
        ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart)),
                  WifiPolicyAction::CONNECT);
    }
    // Still two to go before a stack restart.
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::OTHER, kStart)), WifiPolicyAction::CONNECT);
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::OTHER, kStart)), WifiPolicyAction::CONNECT);
}

TEST(an_expected_leave_is_consumed_by_the_next_disconnect)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.expectOwnLeave();
    (void)policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart);
    // The expectation is gone: an unexplained leave now counts.
    (void)policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart);
    (void)policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart);
    ASSERT_EQ(act(policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart)),
              WifiPolicyAction::STACK_RESTART);
}

TEST(a_stack_that_will_not_restart_is_retried_three_times_then_reboots)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    for (int i = 0; i < 3; i++)
    {
        const WifiPolicyDecision d = policy.onStackRestartResult(false);
        ASSERT_EQ(act(d), WifiPolicyAction::STACK_RESTART);
        ASSERT_EQ(d.min_delay_ms, kPolicyStackRetryDelayMs);
        ASSERT_TRUE(policy.faults().stack_failed);
    }
    ASSERT_EQ(act(policy.onStackRestartResult(false)), WifiPolicyAction::REBOOT);
}

TEST(a_stack_restart_that_works_clears_the_fault)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    (void)policy.onStackRestartResult(false);
    ASSERT_EQ(act(policy.onStackRestartResult(true)), WifiPolicyAction::NONE);
    ASSERT_TRUE(!policy.faults().stack_failed);
}

TEST(a_failed_connect_start_is_rearmed)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    ASSERT_EQ(act(policy.onConnectStartFailed(kStart)), WifiPolicyAction::CONNECT);
}

// ---------------------------------------------------------------------------
// DHCP
// ---------------------------------------------------------------------------

TEST(associated_without_an_address_for_30_s_is_a_dhcp_timeout)
{
    WifiRecoveryPolicy policy;
    policy.reset(kStart);
    policy.onAssociated(kStart);

    uint32_t at = 0U;
    const WifiPolicyDecision d = tickUntilAction(policy, kStart + 1000U, kStart + 60000U, false, &at);
    ASSERT_EQ(act(d), WifiPolicyAction::DHCP_RETRY);
    ASSERT_EQ(at, kStart + kPolicyDhcpDeadlineMs);
    ASSERT_TRUE(policy.faults().dhcp_timeout);
    // The access point is to blame, and a scan has time to find another before the leave.
    ASSERT_TRUE(d.no_address);
    ASSERT_EQ(d.min_delay_ms, kPolicyDhcpRescanMs);

    policy.onAssociated(at);
    policy.onGotIp();
    ASSERT_TRUE(!policy.faults().dhcp_timeout);
}

TEST(repeated_dhcp_timeouts_count_towards_a_stack_restart)
{
    WifiRecoveryPolicy policy;
    policy.reset(kStart);
    uint32_t now = kStart;
    WifiPolicyDecision d = {};
    for (int i = 0; i < 3; i++)
    {
        policy.onAssociated(now);
        uint32_t at = 0U;
        d = tickUntilAction(policy, now + 1000U, now + 60000U, false, &at);
        now = at;
        // The rejoin we ask for leaves the network ourselves.
        policy.expectOwnLeave();
        (void)policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, now);
    }
    ASSERT_EQ(act(d), WifiPolicyAction::STACK_RESTART);
}

TEST(lost_ip_starts_the_dhcp_deadline)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.onLostIp(kStart + 5000U);
    uint32_t at = 0U;
    const WifiPolicyDecision d =
        tickUntilAction(policy, kStart + 6000U, kStart + 60000U, false, &at);
    ASSERT_EQ(act(d), WifiPolicyAction::DHCP_RETRY);
    ASSERT_EQ(at, kStart + 5000U + kPolicyDhcpDeadlineMs);
}

TEST(a_disconnect_cancels_the_dhcp_deadline)
{
    WifiRecoveryPolicy policy;
    policy.reset(kStart);
    policy.onAssociated(kStart);
    (void)policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart + 5000U);
    const WifiPolicyDecision d =
        tickUntilAction(policy, kStart + 6000U, kStart + 59000U, false, nullptr);
    ASSERT_EQ(act(d), WifiPolicyAction::NONE);
    ASSERT_TRUE(!policy.faults().dhcp_timeout);
}

TEST(an_unverified_network_without_dhcp_is_given_up_too)
{
    WifiRecoveryPolicy policy;
    policy.reset(kStart);
    policy.setCredentialState(false, true);
    uint32_t now = kStart;
    WifiPolicyDecision d = {};
    for (int i = 0; i < 4; i++)
    {
        policy.onAssociated(now);
        uint32_t at = 0U;
        d = tickUntilAction(policy, now + 1000U, now + 60000U, false, &at);
        now = at;
        if (d.action == WifiPolicyAction::REVERT_CREDENTIALS)
        {
            break;
        }
        policy.expectOwnLeave();
        (void)policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, now);
    }
    ASSERT_EQ(act(d), WifiPolicyAction::REVERT_CREDENTIALS);
}

// ---------------------------------------------------------------------------
// Grace period and fault clearing
// ---------------------------------------------------------------------------

TEST(no_ip_for_a_minute_without_a_better_reason_is_disconnected)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    (void)policy.onDisconnect(DisconnectKind::OTHER, kStart);
    (void)policy.tick(kStart + 59000U, false);
    ASSERT_TRUE(!policy.faults().disconnected);
    (void)policy.tick(kStart + 60000U, false);
    ASSERT_TRUE(policy.faults().disconnected);
    policy.onGotIp();
    ASSERT_TRUE(!policy.faults().disconnected);
}

TEST(a_specific_wifi_fault_replaces_disconnected)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    (void)policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart);
    (void)policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart + 1000U);
    (void)policy.tick(kStart + 120000U, false);
    ASSERT_TRUE(policy.faults().ssid_not_found);
    ASSERT_TRUE(!policy.faults().disconnected);
}

TEST(got_ip_clears_every_wifi_fault)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    for (int i = 0; i < 4; i++)
    {
        (void)policy.onDisconnect(DisconnectKind::AUTH_REFUSED, kStart);
    }
    (void)policy.onStackRestartResult(false);
    ASSERT_TRUE(policy.faults().auth_failed);
    policy.onApState(ProvisioningReason::NONE, kStart);
    policy.onGotIp();
    const WifiPolicyFaults &f = policy.faults();
    ASSERT_TRUE(!f.auth_failed && !f.ssid_not_found && !f.security_mismatch && !f.dhcp_timeout &&
                !f.disconnected && !f.stack_failed);
}

// ---------------------------------------------------------------------------
// On-request hotspot
// ---------------------------------------------------------------------------

TEST(on_request_hotspot_closes_after_ten_idle_minutes)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.onApState(ProvisioningReason::ON_REQUEST, kStart);
    ASSERT_EQ(policy.onRequestClosesInMs(kStart), kPolicyOnRequestIdleMs);

    uint32_t at = 0U;
    const WifiPolicyDecision d =
        tickUntilAction(policy, kStart + 1000U, kStart + kPolicyOnRequestMaxMs, false, &at);
    ASSERT_EQ(act(d), WifiPolicyAction::CLOSE_ON_REQUEST);
    ASSERT_TRUE(!d.closed_on_cap);
    ASSERT_EQ(at, kStart + kPolicyOnRequestIdleMs);
}

TEST(on_request_hotspot_in_use_closes_at_the_thirty_minute_cap)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.onApState(ProvisioningReason::ON_REQUEST, kStart);

    uint32_t at = 0U;
    const WifiPolicyDecision d =
        tickUntilAction(policy, kStart + 1000U, kStart + kPolicyOnRequestMaxMs + 5000U, true, &at);
    ASSERT_EQ(act(d), WifiPolicyAction::CLOSE_ON_REQUEST);
    ASSERT_TRUE(d.closed_on_cap);
    ASSERT_EQ(at, kStart + kPolicyOnRequestMaxMs);
}

TEST(on_request_hotspot_never_retries_the_saved_network_itself)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.onApState(ProvisioningReason::ON_REQUEST, kStart);
    const WifiPolicyDecision d =
        tickUntilAction(policy, kStart + 1000U, kStart + 500000U, true, nullptr);
    ASSERT_EQ(act(d), WifiPolicyAction::NONE);
}

TEST(closes_in_is_zero_when_no_on_request_hotspot_is_open)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    ASSERT_EQ(policy.onRequestClosesInMs(kStart), 0U);
    policy.onApState(ProvisioningReason::AUTH_FAILED, kStart);
    ASSERT_EQ(policy.onRequestClosesInMs(kStart), 0U);
}

TEST(the_hotspot_suppresses_disconnected)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    (void)policy.onDisconnect(DisconnectKind::OTHER, kStart);
    policy.onApState(ProvisioningReason::ON_REQUEST, kStart + 1000U);
    (void)policy.tick(kStart + 200000U, true);
    ASSERT_TRUE(!policy.faults().disconnected);
}

// ---------------------------------------------------------------------------
// WiFiManager serves its hotspot reason and the verified flag from these accessors.
// ---------------------------------------------------------------------------

TEST(ap_reason_follows_the_hotspot_and_a_fresh_start)
{
    WifiRecoveryPolicy policy;
    ASSERT_TRUE(policy.apReason() == ProvisioningReason::NONE);
    policy.reset(kStart);
    policy.onApState(ProvisioningReason::ON_REQUEST, kStart);
    ASSERT_TRUE(policy.apReason() == ProvisioningReason::ON_REQUEST);
    policy.onApState(ProvisioningReason::NONE, kStart + 1000U);
    ASSERT_TRUE(policy.apReason() == ProvisioningReason::NONE);
    policy.onApState(ProvisioningReason::AUTH_FAILED, kStart + 2000U);
    policy.reset(kStart + 3000U);
    ASSERT_TRUE(policy.apReason() == ProvisioningReason::NONE);
}

TEST(credentials_verified_follows_the_stored_state_only)
{
    WifiRecoveryPolicy policy;
    ASSERT_TRUE(policy.credentialsVerified()); // before the stored state is loaded
    policy.setCredentialState(false, true);
    ASSERT_TRUE(!policy.credentialsVerified());
    // Joining does not verify them: WiFiManager records that (NVS) and then says so.
    policy.onAssociated(kStart);
    policy.onGotIp();
    policy.reset(kStart + 1000U);
    ASSERT_TRUE(!policy.credentialsVerified());
    policy.setCredentialState(true, false);
    ASSERT_TRUE(policy.credentialsVerified());
}

// ---------------------------------------------------------------------------
// Retry backoff and the setup-portal test join
// ---------------------------------------------------------------------------

TEST(retries_back_off_from_one_second_doubling_to_thirty)
{
    WifiRecoveryPolicy policy;
    const uint32_t expected[] = {1000U, 2000U, 4000U, 8000U, 16000U, 30000U, 30000U};
    for (uint32_t index = 0U; index < (sizeof(expected) / sizeof(expected[0])); index++)
    {
        ASSERT_EQ(policy.scheduleRetry(0U), expected[index]);
        ASSERT_EQ(policy.retryAttempts(), index + 1U);
    }
}

TEST(a_longer_minimum_delay_wins_over_the_backoff)
{
    WifiRecoveryPolicy policy;
    ASSERT_EQ(policy.scheduleRetry(kPolicyStackRestartDelayMs), kPolicyStackRestartDelayMs);
    ASSERT_EQ(policy.scheduleRetry(500U), 2000U);
}

TEST(the_retry_count_saturates_and_clears_on_a_fresh_attempt)
{
    WifiRecoveryPolicy policy;
    for (uint32_t index = 0U; index < 300U; index++)
    {
        ASSERT_EQ(policy.scheduleRetry(0U), (index < 5U) ? (1000U << index) : 30000U);
    }
    ASSERT_EQ(policy.retryAttempts(), 255U); // hours offline never wrap to a first attempt
    // Counters the disconnect rules keep are separate: a restart leaves the backoff.
    policy.restartAttempts();
    ASSERT_EQ(policy.retryAttempts(), 255U);
    policy.clearRetryBackoff();
    ASSERT_EQ(policy.retryAttempts(), 0U);
    ASSERT_EQ(policy.scheduleRetry(0U), 1000U);
}

/* The reconnect count and the disconnect reason are the backoff state and reset on join, so they
 * cannot show a past outage; the outage count is history and does not reset. */
TEST(an_outage_is_counted_once_and_survives_the_rejoin)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    ASSERT_EQ(policy.outages(), 0U);
    (void)policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart);
    // Failed retries while offline are not new outages.
    (void)policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart + 1000U);
    (void)policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart + 3000U);
    ASSERT_EQ(policy.outages(), 1U);

    policy.onAssociated(kStart + 90000U);
    policy.onGotIp();
    policy.clearRetryBackoff();
    ASSERT_EQ(policy.retryAttempts(), 0U);
    ASSERT_EQ(policy.outages(), 1U);

    // A lost lease while associated is an outage too; the disconnect after it is not another.
    policy.onLostIp(kStart + 100000U);
    (void)policy.onDisconnect(DisconnectKind::OTHER, kStart + 101000U);
    ASSERT_EQ(policy.outages(), 2U);
    // A fresh start (Wi-Fi restarted) keeps it too.
    policy.reset(kStart + 102000U);
    ASSERT_EQ(policy.outages(), 2U);
}

TEST(our_own_leave_is_not_an_outage)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.expectOwnLeave();
    (void)policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart);
    ASSERT_EQ(policy.outages(), 0U);
}

TEST(a_roam_is_not_an_outage_and_waits_for_the_supplicant)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    ASSERT_TRUE(act(policy.onDisconnect(DisconnectKind::ROAMING, kStart)) == WifiPolicyAction::NONE);
    ASSERT_EQ(policy.outages(), 0U);
    // Nothing until the join deadline.
    uint32_t at = 0U;
    const WifiPolicyDecision d =
        tickUntilAction(policy, kStart + 1000U, kStart + kPolicyRoamJoinTimeoutMs - 1000U, false, &at);
    ASSERT_TRUE(act(d) == WifiPolicyAction::NONE);
}

TEST(roams_never_count_towards_a_stack_restart)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    for (uint32_t i = 0U; i < (kPolicyUnknownBeforeStackRestart + 2U); i++)
    {
        const uint32_t now = kStart + (i * 2000U);
        ASSERT_TRUE(act(policy.onDisconnect(DisconnectKind::ROAMING, now)) ==
                    WifiPolicyAction::NONE);
        policy.onAssociated(now + 500U);
        policy.onGotIp();
    }
    ASSERT_EQ(policy.outages(), 0U);
}

TEST(a_roam_that_never_associates_gets_a_plain_connect_after_15_s)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    (void)policy.onDisconnect(DisconnectKind::ROAMING, kStart);
    ASSERT_TRUE(act(policy.tick(kStart + kPolicyRoamJoinTimeoutMs - 1U, false)) ==
                WifiPolicyAction::NONE);
    ASSERT_TRUE(act(policy.tick(kStart + kPolicyRoamJoinTimeoutMs, false)) ==
                WifiPolicyAction::CONNECT);
    // Once.
    ASSERT_TRUE(act(policy.tick(kStart + kPolicyRoamJoinTimeoutMs + 1000U, false)) ==
                WifiPolicyAction::NONE);
}

TEST(association_disarms_the_roam_join_deadline)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    (void)policy.onDisconnect(DisconnectKind::ROAMING, kStart);
    policy.onAssociated(kStart + 2000U);
    policy.onGotIp();
    ASSERT_TRUE(act(policy.tick(kStart + kPolicyRoamJoinTimeoutMs + 1000U, false)) ==
                WifiPolicyAction::NONE);
}

TEST(a_failed_roam_join_is_handled_as_any_other_disconnect)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    (void)policy.onDisconnect(DisconnectKind::ROAMING, kStart);
    // The supplicant's join fails: the driver reports it, and that disarms the deadline.
    ASSERT_TRUE(act(policy.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart + 3000U)) ==
                WifiPolicyAction::CONNECT);
    ASSERT_TRUE(act(policy.tick(kStart + kPolicyRoamJoinTimeoutMs + 1000U, false)) ==
                WifiPolicyAction::NONE);
}

/* Our own roam: leave, join the target at once, and only a roam that fails is an outage. */
TEST(our_roam_joins_its_target_without_backoff_and_is_not_an_outage)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.expectRoamLeave();
    const WifiPolicyDecision d = policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart);
    ASSERT_TRUE(act(d) == WifiPolicyAction::ROAM_JOIN);
    ASSERT_EQ(d.min_delay_ms, 0U);
    ASSERT_TRUE(policy.roaming());

    policy.onAssociated(kStart + 300U);
    ASSERT_TRUE(policy.roaming());
    policy.onGotIp();
    ASSERT_TRUE(!policy.roaming());
    ASSERT_EQ(policy.outages(), 0U);
}

TEST(a_roam_without_an_address_fails_after_ten_seconds_and_is_an_outage)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.expectRoamLeave();
    (void)policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart);
    policy.onAssociated(kStart);

    ASSERT_TRUE(act(policy.tick(kStart + kPolicyRoamDhcpDeadlineMs - 1U, false)) ==
                WifiPolicyAction::NONE);
    const WifiPolicyDecision d = policy.tick(kStart + kPolicyRoamDhcpDeadlineMs, false);
    ASSERT_TRUE(act(d) == WifiPolicyAction::DHCP_RETRY);
    ASSERT_TRUE(d.no_address);
    ASSERT_EQ(d.min_delay_ms, 0U); // the roam's own scan names the next access point
    ASSERT_TRUE(!policy.roaming());
    ASSERT_EQ(policy.outages(), 1U);

    // The leave that follows is the same outage.
    policy.expectOwnLeave();
    ASSERT_TRUE(act(policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart + 11000U)) ==
                WifiPolicyAction::CONNECT);
    ASSERT_EQ(policy.outages(), 1U);
}

TEST(a_roam_whose_join_fails_is_one_outage)
{
    WifiRecoveryPolicy refused = onlinePolicy(kStart);
    refused.expectRoamLeave();
    (void)refused.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart);
    ASSERT_TRUE(act(refused.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart + 500U)) ==
                WifiPolicyAction::CONNECT);
    (void)refused.onDisconnect(DisconnectKind::NETWORK_MISSING, kStart + 2000U);
    ASSERT_EQ(refused.outages(), 1U);

    WifiRecoveryPolicy never_started = onlinePolicy(kStart);
    never_started.expectRoamLeave();
    (void)never_started.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart);
    ASSERT_TRUE(act(never_started.onConnectStartFailed(kStart)) == WifiPolicyAction::CONNECT);
    ASSERT_TRUE(!never_started.roaming());
    ASSERT_EQ(never_started.outages(), 1U);

    WifiRecoveryPolicy steered = onlinePolicy(kStart);
    (void)steered.onDisconnect(DisconnectKind::ROAMING, kStart);
    ASSERT_TRUE(act(steered.tick(kStart + kPolicyRoamJoinTimeoutMs, false)) ==
                WifiPolicyAction::CONNECT);
    ASSERT_EQ(steered.outages(), 1U);
}

TEST(steered_on_before_the_address_is_confirmed_is_still_one_roam)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.expectRoamLeave();
    (void)policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart);
    policy.onAssociated(kStart + 300U);
    ASSERT_TRUE(act(policy.onDisconnect(DisconnectKind::ROAMING, kStart + 600U)) ==
                WifiPolicyAction::NONE);
    ASSERT_TRUE(policy.roaming());
    policy.onAssociated(kStart + 900U);
    policy.onGotIp();
    ASSERT_EQ(policy.outages(), 0U);
}

TEST(a_plain_leave_after_an_abandoned_roam_leave_is_no_roam)
{
    WifiRecoveryPolicy policy = onlinePolicy(kStart);
    policy.expectRoamLeave();
    policy.expectOwnLeave(); // the user asked for a reconnect meanwhile
    ASSERT_TRUE(act(policy.onDisconnect(DisconnectKind::LOCAL_LEAVE, kStart)) ==
                WifiPolicyAction::CONNECT);
    ASSERT_TRUE(!policy.roaming());
}

TEST(test_join_retries_a_refused_password_for_three_attempts_in_all)
{
    WifiRecoveryPolicy policy;
    policy.clearTestJoinAttempts();
    WifiPolicyDecision d = policy.onTestJoinDisconnect(true);
    ASSERT_TRUE(act(d) == WifiPolicyAction::CONNECT);
    ASSERT_EQ(d.min_delay_ms, kPolicyTestJoinRetryDelayMs);
    ASSERT_EQ(policy.testJoinAttempts(), 1U);
    ASSERT_TRUE(act(policy.onTestJoinDisconnect(true)) == WifiPolicyAction::CONNECT);
    ASSERT_TRUE(act(policy.onTestJoinDisconnect(true)) == WifiPolicyAction::NONE);

    // Any other failure ends it at once, and a new join starts counting again.
    policy.clearTestJoinAttempts();
    ASSERT_TRUE(act(policy.onTestJoinDisconnect(false)) == WifiPolicyAction::NONE);
    policy.clearTestJoinAttempts();
    ASSERT_TRUE(act(policy.onTestJoinDisconnect(true)) == WifiPolicyAction::CONNECT);
    // A non-auth failure counts too: the next refused password is the third attempt.
    ASSERT_TRUE(act(policy.onTestJoinDisconnect(false)) == WifiPolicyAction::NONE);
    ASSERT_TRUE(act(policy.onTestJoinDisconnect(true)) == WifiPolicyAction::NONE);
}

PM_HOST_TEST_MAIN()
