// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_recovery_policy.cpp
 * @brief Wi-Fi recovery decisions (pure; see the header for the policy)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "wifi_recovery_policy.h"

namespace PMWifi
{

WifiRecoveryPolicy::WifiRecoveryPolicy()
    : faults_{}, ap_reason_(ProvisioningReason::NONE), verified_(true), has_previous_(false),
      own_leave_expected_(false), auth_count_(0U), security_count_(0U), unknown_count_(0U),
      not_found_streak_(0U), unverified_failures_(0U), stack_failures_(0U), online_(false),
      dhcp_armed_(false), roam_join_armed_(false), roam_join_since_ms_(0U), dhcp_since_ms_(0U),
      offline_since_ms_(0U), ap_since_ms_(0U), ap_idle_since_ms_(0U), ap_retry_since_ms_(0U), retry_attempts_(0U), test_join_attempts_(0U),
      outages_(0U)
{
}

uint32_t WifiRecoveryPolicy::elapsed(uint32_t now_ms, uint32_t since_ms)
{
    return now_ms - since_ms; // unsigned: correct across a wrap
}

static uint8_t saturatingIncrement(uint8_t value)
{
    return (value < 255U) ? static_cast<uint8_t>(value + 1U) : value;
}

void WifiRecoveryPolicy::reset(uint32_t now_ms)
{
    clearCounters();
    faults_ = WifiPolicyFaults{};
    ap_reason_ = ProvisioningReason::NONE;
    own_leave_expected_ = false;
    stack_failures_ = 0U;
    online_ = false;
    dhcp_armed_ = false;
    roam_join_armed_ = false;
    offline_since_ms_ = now_ms;
}

void WifiRecoveryPolicy::setCredentialState(bool verified, bool has_previous)
{
    verified_ = verified;
    has_previous_ = has_previous;
    unverified_failures_ = 0U;
}

void WifiRecoveryPolicy::restartAttempts()
{
    clearCounters();
}

void WifiRecoveryPolicy::expectOwnLeave()
{
    own_leave_expected_ = true;
}

void WifiRecoveryPolicy::clearCounters()
{
    auth_count_ = 0U;
    security_count_ = 0U;
    unknown_count_ = 0U;
    not_found_streak_ = 0U;
    unverified_failures_ = 0U;
}

WifiPolicyDecision WifiRecoveryPolicy::decide(WifiPolicyAction action, uint32_t min_delay_ms) const
{
    WifiPolicyDecision decision = {};
    decision.action = action;
    decision.min_delay_ms = min_delay_ms;
    decision.reason = ProvisioningReason::NONE;
    decision.closed_on_cap = false;
    return decision;
}

void WifiRecoveryPolicy::raiseKindFault(DisconnectKind kind)
{
    switch (kind)
    {
    case DisconnectKind::AUTH_REFUSED:
        faults_.auth_failed = true;
        break;
    case DisconnectKind::SECURITY_MISMATCH:
        faults_.security_mismatch = true;
        break;
    case DisconnectKind::NETWORK_MISSING:
        faults_.ssid_not_found = true;
        break;
    default:
        break;
    }
}

WifiPolicyDecision WifiRecoveryPolicy::enterFallback(ProvisioningReason reason, DisconnectKind kind)
{
    raiseKindFault(kind);
    WifiPolicyDecision decision = decide(WifiPolicyAction::ENTER_FALLBACK_AP,
                                         kPolicyFallbackApDelayMs);
    decision.reason = reason;
    return decision;
}

WifiPolicyDecision WifiRecoveryPolicy::countUnknown()
{
    unknown_count_ = saturatingIncrement(unknown_count_);
    if (unknown_count_ >= kPolicyUnknownBeforeStackRestart)
    {
        unknown_count_ = 0U;
        return decide(WifiPolicyAction::STACK_RESTART, kPolicyStackRestartDelayMs);
    }
    return decide(WifiPolicyAction::CONNECT, 0U);
}

bool WifiRecoveryPolicy::unverifiedExhausted(DisconnectKind kind, WifiPolicyDecision *out)
{
    if (verified_ || (out == nullptr))
    {
        return false;
    }

    unverified_failures_ = saturatingIncrement(unverified_failures_);
    if (unverified_failures_ < kPolicyUnverifiedAttempts)
    {
        return false;
    }

    if (has_previous_)
    {
        clearCounters();
        *out = decide(WifiPolicyAction::REVERT_CREDENTIALS, 0U);
    }
    else
    {
        *out = enterFallback(ProvisioningReason::UNVERIFIED_FAILED, kind);
    }
    return true;
}

WifiPolicyDecision WifiRecoveryPolicy::onDisconnect(DisconnectKind kind, uint32_t now_ms)
{
    // Our own leave and a roam are deliberate moves, not outages.
    const bool deliberate = (own_leave_expected_ && (kind == DisconnectKind::LOCAL_LEAVE)) ||
                            (kind == DisconnectKind::ROAMING);
    if (online_)
    {
        online_ = false;
        offline_since_ms_ = now_ms;
        if (!deliberate)
        {
            outages_++;
        }
    }
    dhcp_armed_ = false;
    roam_join_armed_ = false;

    if (own_leave_expected_)
    {
        own_leave_expected_ = false;
        if (kind == DisconnectKind::LOCAL_LEAVE)
        {
            return decide(WifiPolicyAction::CONNECT, 0U);
        }
    }

    if (kind == DisconnectKind::ROAMING)
    {
        // The supplicant joins the new access point itself; tick() steps in if it never does.
        roam_join_armed_ = true;
        roam_join_since_ms_ = now_ms;
        return decide(WifiPolicyAction::NONE, 0U);
    }

    WifiPolicyDecision decision = decide(WifiPolicyAction::CONNECT, 0U);
    switch (kind)
    {
    case DisconnectKind::NETWORK_MISSING:
        auth_count_ = 0U;
        security_count_ = 0U;
        unknown_count_ = 0U;
        not_found_streak_ = saturatingIncrement(not_found_streak_);
        if (not_found_streak_ >= kPolicyNotFoundReportAfter)
        {
            faults_.ssid_not_found = true;
        }
        break;

    case DisconnectKind::AUTH_REFUSED:
        security_count_ = 0U;
        unknown_count_ = 0U;
        not_found_streak_ = 0U;
        if (auth_count_ < kPolicyAuthAttempts)
        {
            auth_count_ = saturatingIncrement(auth_count_);
        }
        else if (verified_)
        {
            decision = enterFallback(ProvisioningReason::AUTH_FAILED, kind);
        }
        else
        {
            // Unverified credentials: the 4-failure rule below decides.
        }
        break;

    case DisconnectKind::SECURITY_MISMATCH:
        auth_count_ = 0U;
        unknown_count_ = 0U;
        not_found_streak_ = 0U;
        if (security_count_ < kPolicySecurityAttempts)
        {
            security_count_ = saturatingIncrement(security_count_);
            decision = decide(WifiPolicyAction::FULL_RECONFIGURE, 0U);
        }
        else if (verified_)
        {
            decision = enterFallback(ProvisioningReason::SECURITY_MISMATCH, kind);
        }
        else
        {
            // Unverified credentials: the 4-failure rule below decides.
        }
        break;

    default: // LOCAL_LEAVE we did not cause, OTHER
        auth_count_ = 0U;
        security_count_ = 0U;
        not_found_streak_ = 0U;
        decision = countUnknown();
        break;
    }

    WifiPolicyDecision exhausted = {};
    if (unverifiedExhausted(kind, &exhausted))
    {
        decision = exhausted;
    }
    return decision;
}

WifiPolicyDecision WifiRecoveryPolicy::onConnectStartFailed(uint32_t now_ms)
{
    (void)now_ms;
    return countUnknown();
}

void WifiRecoveryPolicy::onAssociated(uint32_t now_ms)
{
    roam_join_armed_ = false;
    dhcp_armed_ = true;
    dhcp_since_ms_ = now_ms;
}

void WifiRecoveryPolicy::onGotIp()
{
    online_ = true;
    dhcp_armed_ = false;
    own_leave_expected_ = false;
    clearCounters();
    stack_failures_ = 0U;
    faults_ = WifiPolicyFaults{};
}

void WifiRecoveryPolicy::onLostIp(uint32_t now_ms)
{
    if (online_)
    {
        outages_++;
    }
    online_ = false;
    offline_since_ms_ = now_ms;
    dhcp_armed_ = true;
    dhcp_since_ms_ = now_ms;
}

void WifiRecoveryPolicy::onApState(ProvisioningReason reason, uint32_t now_ms)
{
    ap_reason_ = reason;
    dhcp_armed_ = false;
    if (reason != ProvisioningReason::NONE)
    {
        ap_since_ms_ = now_ms;
        ap_idle_since_ms_ = now_ms;
        ap_retry_since_ms_ = now_ms;
        faults_.disconnected = false;
    }
    else if (!online_)
    {
        offline_since_ms_ = now_ms;
    }
    else
    {
        // Closed by a successful join: nothing to time.
    }
}

WifiPolicyDecision WifiRecoveryPolicy::onStackRestartResult(bool ok)
{
    if (ok)
    {
        stack_failures_ = 0U;
        faults_.stack_failed = false;
        return decide(WifiPolicyAction::NONE, 0U);
    }

    stack_failures_ = saturatingIncrement(stack_failures_);
    faults_.stack_failed = true;
    if (stack_failures_ > kPolicyStackRestartRetries)
    {
        return decide(WifiPolicyAction::REBOOT, 0U);
    }
    return decide(WifiPolicyAction::STACK_RESTART, kPolicyStackRetryDelayMs);
}

WifiPolicyDecision WifiRecoveryPolicy::tick(uint32_t now_ms, bool setup_peer_connected)
{
    if (ap_reason_ != ProvisioningReason::NONE)
    {
        faults_.disconnected = false;
        if (setup_peer_connected)
        {
            ap_idle_since_ms_ = now_ms;
            ap_retry_since_ms_ = now_ms;
        }

        if (ap_reason_ == ProvisioningReason::ON_REQUEST)
        {
            if (elapsed(now_ms, ap_since_ms_) >= kPolicyOnRequestMaxMs)
            {
                WifiPolicyDecision decision = decide(WifiPolicyAction::CLOSE_ON_REQUEST, 0U);
                decision.closed_on_cap = true;
                return decision;
            }
            if (elapsed(now_ms, ap_idle_since_ms_) >= kPolicyOnRequestIdleMs)
            {
                return decide(WifiPolicyAction::CLOSE_ON_REQUEST, 0U);
            }
            return decide(WifiPolicyAction::NONE, 0U);
        }

        if ((ap_reason_ != ProvisioningReason::NO_CREDENTIALS) &&
            (elapsed(now_ms, ap_retry_since_ms_) >= kPolicyApRetryIntervalMs))
        {
            ap_retry_since_ms_ = now_ms;
            return decide(WifiPolicyAction::RETRY_FROM_AP, 0U);
        }
        return decide(WifiPolicyAction::NONE, 0U);
    }

    if (roam_join_armed_ && (elapsed(now_ms, roam_join_since_ms_) >= kPolicyRoamJoinTimeoutMs))
    {
        roam_join_armed_ = false;
        return decide(WifiPolicyAction::CONNECT, 0U);
    }

    if (dhcp_armed_ && (elapsed(now_ms, dhcp_since_ms_) >= kPolicyDhcpDeadlineMs))
    {
        dhcp_armed_ = false;
        faults_.dhcp_timeout = true;
        WifiPolicyDecision decision = {};
        if (unverifiedExhausted(DisconnectKind::OTHER, &decision))
        {
            return decision;
        }
        decision = countUnknown();
        if (decision.action == WifiPolicyAction::CONNECT)
        {
            decision.action = WifiPolicyAction::DHCP_RETRY;
        }
        return decision;
    }

    const bool specific_fault = faults_.ssid_not_found || faults_.auth_failed ||
                                faults_.security_mismatch || faults_.dhcp_timeout ||
                                faults_.stack_failed;
    faults_.disconnected = !online_ && !specific_fault &&
                           (elapsed(now_ms, offline_since_ms_) >= kPolicyDisconnectedGraceMs);
    return decide(WifiPolicyAction::NONE, 0U);
}

uint32_t WifiRecoveryPolicy::onRequestClosesInMs(uint32_t now_ms) const
{
    if (ap_reason_ != ProvisioningReason::ON_REQUEST)
    {
        return 0U;
    }

    const uint32_t open_ms = elapsed(now_ms, ap_since_ms_);
    const uint32_t idle_ms = elapsed(now_ms, ap_idle_since_ms_);
    const uint32_t cap_left = (open_ms < kPolicyOnRequestMaxMs) ? (kPolicyOnRequestMaxMs - open_ms) : 0U;
    const uint32_t idle_left = (idle_ms < kPolicyOnRequestIdleMs) ? (kPolicyOnRequestIdleMs - idle_ms) : 0U;
    return (cap_left < idle_left) ? cap_left : idle_left;
}

uint32_t WifiRecoveryPolicy::scheduleRetry(uint32_t min_delay_ms)
{
    retry_attempts_ = saturatingIncrement(retry_attempts_);

    // base * 2^(attempt-1), capped.
    uint32_t backoff_ms = kPolicyReconnectBaseDelayMs;
    for (uint8_t i = 1U; (i < retry_attempts_) && (i < 15U); i++)
    {
        backoff_ms *= 2U;
        if (backoff_ms > kPolicyReconnectMaxDelayMs)
        {
            backoff_ms = kPolicyReconnectMaxDelayMs;
            break;
        }
    }
    return (min_delay_ms < backoff_ms) ? backoff_ms : min_delay_ms;
}

void WifiRecoveryPolicy::clearRetryBackoff()
{
    retry_attempts_ = 0U;
}

void WifiRecoveryPolicy::clearTestJoinAttempts()
{
    test_join_attempts_ = 0U;
}

WifiPolicyDecision WifiRecoveryPolicy::onTestJoinDisconnect(bool auth_refused)
{
    test_join_attempts_ = saturatingIncrement(test_join_attempts_);
    if (auth_refused && (test_join_attempts_ < kPolicyAuthAttempts))
    {
        return decide(WifiPolicyAction::CONNECT, kPolicyTestJoinRetryDelayMs);
    }
    return decide(WifiPolicyAction::NONE, 0U);
}

} // namespace PMWifi
