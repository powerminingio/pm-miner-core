// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_pool_supervisor.cpp
 * @brief Host tests for the pool supervisor's connection policy
 *
 * The supervisor is a pure state machine with time passed in, so these tests
 * play the stratum control task: they feed events and observations, execute
 * the commands it returns by calling the matching result method, and step a
 * fake clock. Every rule in docs/ERROR_HANDLING.md "Pool" has a test here.
 */

#include "pool/pool_supervisor.h"

#include <cstdio>
#include <cstring>
#include "host_test.h"

using namespace PMPool;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
namespace
{

constexpr PoolTarget P = PoolTarget::PRIMARY;
constexpr PoolTarget F = PoolTarget::FALLBACK;

/// Plays the control task around one supervisor.
struct Rig
{
    PoolSupervisor sup;
    uint64_t now = 0U;
    uint32_t rx_seq = 0U;
    uint32_t job_seq = 0U;
    uint32_t disconnects = 0U;

    PoolSessionObservation obs(PoolState state = PoolState::AUTHORIZED, bool link_up = true,
                               PoolFailure kind = PoolFailure::NONE, const char *detail = "")
    {
        PoolSessionObservation o = {};
        o.state = state;
        o.link_up = link_up;
        o.failure = makePoolFailure(kind, detail);
        o.rx_seq = rx_seq;
        o.job_seq = job_seq;
        return o;
    }

    void start(bool primary, bool fallback)
    {
        sup.setTargets(primary, fallback, now);
        sup.onNetwork(true, now);
    }

    /// Run commands in 100 ms steps until a CONNECT appears; returns the wait.
    uint64_t waitForConnect(PoolTarget expected, bool *out_redirect = nullptr)
    {
        uint64_t waited = 0U;
        for (int i = 0; i < 20000; i++)
        {
            const PoolCommand c = sup.nextCommand(now);
            if (c.kind == PoolCommandKind::DISCONNECT)
            {
                disconnects++;
                continue;
            }
            if (c.kind == PoolCommandKind::CONNECT)
            {
                if (c.target != expected)
                {
                    std::fprintf(stderr, "  connect to %s, expected %s\n",
                                 (c.target == P) ? "primary" : "fallback",
                                 (expected == P) ? "primary" : "fallback");
                    throw 1;
                }
                if (out_redirect != nullptr)
                {
                    *out_redirect = c.use_redirect;
                }
                return waited;
            }
            ASSERT_TRUE(c.kind == PoolCommandKind::NONE);
            now += 100U;
            waited += 100U;
        }
        std::fprintf(stderr, "  no CONNECT within %llu ms\n",
                     static_cast<unsigned long long>(waited));
        throw 1;
    }

    /// Next attempt (to `target`) fails with `kind`; returns how long it waited.
    uint64_t failNext(PoolTarget target, PoolFailure kind = PoolFailure::CONNECT,
                      const char *detail = "refused")
    {
        const uint64_t waited = waitForConnect(target);
        sup.onConnectResult(false, makePoolFailure(kind, detail), obs(), now);
        return waited;
    }

    /// Next attempt (to `target`) links up, logs in and gets a job.
    uint64_t mineNext(PoolTarget target)
    {
        const uint64_t waited = waitForConnect(target);
        sup.onConnectResult(true, PoolFailureInfo{}, obs(PoolState::CONNECTED), now);
        now += 500U;
        rx_seq++;
        job_seq++;
        sup.observeSession(obs(), now);
        ASSERT_TRUE(sup.status(now).mining);
        return waited;
    }

    /// Keep a healthy session alive (bytes and jobs flowing) for `ms`.
    void keepMining(uint64_t ms)
    {
        for (uint64_t t = 0U; t < ms; t += 1000U)
        {
            now += 1000U;
            rx_seq++;
            if ((t % 30000U) == 0U)
            {
                job_seq++;
            }
            sup.observeSession(obs(), now);
            ASSERT_TRUE(sup.inSession());
        }
    }

    /// Execute commands due now without advancing time; return the probe count.
    uint32_t runDue(bool probe_ok)
    {
        uint32_t probes = 0U;
        for (int i = 0; i < 4; i++)
        {
            const PoolCommand c = sup.nextCommand(now);
            if (c.kind == PoolCommandKind::NONE)
            {
                break;
            }
            if (c.kind == PoolCommandKind::PROBE_PRIMARY)
            {
                probes++;
                sup.onProbeResult(probe_ok, now);
                break; // a switch-back is left for waitForConnect() to follow
            }
            else if (c.kind == PoolCommandKind::DISCONNECT)
            {
                disconnects++;
            }
            else
            {
                std::fprintf(stderr, "  unexpected CONNECT in runDue\n");
                throw 1;
            }
        }
        return probes;
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Backoff and failover
// ---------------------------------------------------------------------------

TEST(connects_at_once_when_network_comes_up)
{
    Rig r;
    r.sup.setTargets(true, false, r.now);
    ASSERT_TRUE(r.sup.nextCommand(r.now).kind == PoolCommandKind::NONE); // no network yet
    r.sup.onNetwork(true, r.now);
    ASSERT_EQ(r.waitForConnect(P), 0U);
}

TEST(backoff_doubles_to_30s_and_never_gives_up)
{
    Rig r;
    r.start(true, false);
    ASSERT_EQ(r.failNext(P), 0U);
    const uint64_t expected[] = {2000U, 4000U, 8000U, 16000U, 30000U, 30000U, 30000U};
    for (const uint64_t wait : expected)
    {
        ASSERT_EQ(r.failNext(P), wait);
    }
    for (int i = 0; i < 50; i++)
    {
        ASSERT_EQ(r.failNext(P), 30000U);
    }
    ASSERT_TRUE(r.sup.status(r.now).active);
}

TEST(fails_over_after_three_failures)
{
    Rig r;
    r.start(true, true);
    r.failNext(P);
    r.failNext(P);
    r.failNext(P);
    r.failNext(F); // the fourth attempt goes to the fallback
}

TEST(refused_login_fails_over_at_once)
{
    Rig r;
    r.start(true, true);
    r.failNext(P, PoolFailure::AUTH_REJECTED, "Unauthorized worker");
    ASSERT_EQ(r.waitForConnect(F), 2000U);
}

TEST(unusable_settings_fail_over_at_once)
{
    Rig r;
    r.start(true, true);
    r.failNext(P, PoolFailure::CONFIG, "pool URL not usable");
    r.waitForConnect(F);
}

TEST(both_pools_down_keeps_alternating)
{
    Rig r;
    r.start(true, true);
    for (int round = 0; round < 3; round++)
    {
        r.failNext(P);
        r.failNext(P);
        r.failNext(P);
        r.failNext(F);
        r.failNext(F);
        r.failNext(F);
    }
    ASSERT_EQ(r.failNext(P), 30000U);
}

TEST(no_fallback_stays_on_primary)
{
    Rig r;
    r.start(true, false);
    for (int i = 0; i < 6; i++)
    {
        r.failNext(P, PoolFailure::AUTH_REJECTED);
    }
}

TEST(fallback_only_uses_fallback_without_backup_fault_or_probes)
{
    Rig r;
    r.start(false, true);
    r.mineNext(F);
    ASSERT_TRUE(!r.sup.faults().on_fallback);
    r.now += PoolSupervisor::kProbeIntervalMs * 3U;
    r.rx_seq++;
    r.job_seq++;
    r.sup.observeSession(r.obs(), r.now);
    ASSERT_EQ(r.runDue(true), 0U);
}

// ---------------------------------------------------------------------------
// Faults
// ---------------------------------------------------------------------------

TEST(primary_only_raises_after_third_failure)
{
    Rig r;
    r.start(true, false);
    r.failNext(P, PoolFailure::DNS, "pool.example.com");
    r.failNext(P, PoolFailure::DNS, "pool.example.com");
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::NONE);
    r.failNext(P, PoolFailure::DNS, "pool.example.com");
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::DNS);
    ASSERT_EQ(std::strcmp(r.sup.faults().connection_detail, "pool.example.com"), 0);
}

TEST(fault_waits_until_every_pool_has_failed)
{
    Rig r;
    r.start(true, true);
    r.failNext(P);
    r.failNext(P);
    r.failNext(P);
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::NONE);
    r.failNext(F, PoolFailure::TLS, "certificate rejected");
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::TLS);
}

TEST(fault_follows_the_latest_reason)
{
    Rig r;
    r.start(true, false);
    r.failNext(P);
    r.failNext(P);
    r.failNext(P);
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::CONNECT);
    r.failNext(P, PoolFailure::DNS, "gone");
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::DNS);
}

TEST(fallback_taking_over_shows_only_the_backup_warning)
{
    Rig r;
    r.start(true, true);
    r.failNext(P, PoolFailure::AUTH_REJECTED, "Unauthorized worker");
    r.mineNext(F);
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::NONE);
    ASSERT_TRUE(r.sup.faults().on_fallback);
    ASSERT_EQ(std::strcmp(r.sup.faults().on_fallback_detail, "Unauthorized worker"), 0);
}

TEST(backup_warning_gives_way_when_the_fallback_fails_too)
{
    Rig r;
    r.start(true, true);
    r.failNext(P, PoolFailure::AUTH_REJECTED, "Unauthorized worker");
    r.mineNext(F);
    ASSERT_TRUE(r.sup.faults().on_fallback);

    r.now += 1000U;
    r.sup.observeSession(r.obs(PoolState::ERROR, false, PoolFailure::LINK_LOST, "gone"), r.now);
    ASSERT_TRUE(r.sup.faults().on_fallback); // one drop: still the backup's problem
    r.failNext(F);
    r.failNext(F);
    r.failNext(P, PoolFailure::AUTH_REJECTED, "Unauthorized worker");
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::AUTH_REJECTED);
    ASSERT_TRUE(!r.sup.faults().on_fallback);

    r.mineNext(F);
    ASSERT_TRUE(r.sup.faults().on_fallback);
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::NONE);
}

TEST(working_session_clears_faults_and_backoff)
{
    Rig r;
    r.start(true, false);
    for (int i = 0; i < 5; i++)
    {
        r.failNext(P);
    }
    ASSERT_TRUE(r.sup.faults().connection != PoolFailure::NONE);
    r.mineNext(P);
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::NONE);
    ASSERT_EQ(r.sup.status(r.now).consecutive_failures, 0U);

    // A drop after that retries quickly again.
    r.now += 1000U;
    r.sup.observeSession(r.obs(PoolState::ERROR, false, PoolFailure::LINK_LOST, "reset"), r.now);
    ASSERT_EQ(r.waitForConnect(P), 2000U);
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::NONE);
}

TEST(not_configured_raises_and_never_connects)
{
    Rig r;
    r.start(false, false);
    ASSERT_TRUE(r.sup.faults().not_configured);
    for (int i = 0; i < 100; i++)
    {
        r.now += 1000U;
        ASSERT_TRUE(r.sup.nextCommand(r.now).kind == PoolCommandKind::NONE);
    }
    r.sup.setTargets(true, false, r.now);
    ASSERT_TRUE(!r.sup.faults().not_configured);
    ASSERT_EQ(r.waitForConnect(P), 0U);
}

TEST(fault_code_mapping)
{
    ASSERT_TRUE(poolFailureFaultCode(PoolFailure::DNS) == PMCore::FaultCode::POOL_DNS_FAILED);
    ASSERT_TRUE(poolFailureFaultCode(PoolFailure::CONNECT) ==
                PMCore::FaultCode::POOL_CONNECT_FAILED);
    ASSERT_TRUE(poolFailureFaultCode(PoolFailure::LINK_LOST) ==
                PMCore::FaultCode::POOL_CONNECT_FAILED);
    ASSERT_TRUE(poolFailureFaultCode(PoolFailure::TLS) == PMCore::FaultCode::POOL_TLS_FAILED);
    ASSERT_TRUE(poolFailureFaultCode(PoolFailure::HANDSHAKE_TIMEOUT) ==
                PMCore::FaultCode::POOL_HANDSHAKE_TIMEOUT);
    ASSERT_TRUE(poolFailureFaultCode(PoolFailure::AUTH_REJECTED) ==
                PMCore::FaultCode::POOL_AUTH_REJECTED);
    ASSERT_TRUE(poolFailureFaultCode(PoolFailure::PROTOCOL) ==
                PMCore::FaultCode::POOL_PROTOCOL_ERROR);
    ASSERT_TRUE(poolFailureFaultCode(PoolFailure::CONFIG) ==
                PMCore::FaultCode::POOL_PROTOCOL_ERROR);
    ASSERT_TRUE(poolFailureFaultCode(PoolFailure::STALE_JOB) == PMCore::FaultCode::COUNT);
    ASSERT_TRUE(poolFailureFaultCode(PoolFailure::REDIRECT) == PMCore::FaultCode::COUNT);
    ASSERT_TRUE(poolFailureFaultCode(PoolFailure::NONE) == PMCore::FaultCode::COUNT);
}

// ---------------------------------------------------------------------------
// Session deadlines
// ---------------------------------------------------------------------------

TEST(no_login_within_15s_is_a_handshake_timeout)
{
    Rig r;
    r.start(true, false);
    r.waitForConnect(P);
    r.sup.onConnectResult(true, PoolFailureInfo{}, r.obs(PoolState::CONNECTED), r.now);
    for (int s = 1; s < 15; s++)
    {
        r.now += 1000U;
        r.rx_seq++;
        r.sup.observeSession(r.obs(PoolState::AUTHORIZING), r.now);
        ASSERT_TRUE(r.sup.inSession());
    }
    r.now += 1000U;
    r.sup.observeSession(r.obs(PoolState::AUTHORIZING), r.now);
    ASSERT_TRUE(!r.sup.inSession());
    ASSERT_TRUE(r.sup.lastEndReason().kind == PoolFailure::HANDSHAKE_TIMEOUT);
    ASSERT_TRUE(r.sup.nextCommand(r.now).kind == PoolCommandKind::DISCONNECT);
}

TEST(no_job_within_30s_is_a_handshake_timeout)
{
    Rig r;
    r.start(true, false);
    r.waitForConnect(P);
    r.sup.onConnectResult(true, PoolFailureInfo{}, r.obs(PoolState::CONNECTED), r.now);
    for (int s = 1; s < 30; s++)
    {
        r.now += 1000U;
        r.rx_seq++;
        r.sup.observeSession(r.obs(PoolState::AUTHORIZED), r.now);
        ASSERT_TRUE(r.sup.inSession());
        ASSERT_TRUE(!r.sup.status(r.now).mining);
    }
    r.now += 1000U;
    r.sup.observeSession(r.obs(PoolState::AUTHORIZED), r.now);
    ASSERT_TRUE(r.sup.lastEndReason().kind == PoolFailure::HANDSHAKE_TIMEOUT);
}

TEST(silence_for_150s_ends_the_session)
{
    Rig r;
    r.start(true, false);
    r.mineNext(P);
    const uint64_t last_rx = r.now;
    while (r.sup.inSession())
    {
        r.now += 1000U;
        r.sup.observeSession(r.obs(), r.now); // nothing arrives
        ASSERT_TRUE((r.now - last_rx) <= PoolSupervisor::kReceiveIdleMs);
    }
    ASSERT_EQ(r.now - last_rx, PoolSupervisor::kReceiveIdleMs);
    ASSERT_TRUE(r.sup.lastEndReason().kind == PoolFailure::LINK_LOST);
    ASSERT_EQ(r.waitForConnect(P), 2000U);
}

TEST(no_new_job_for_300s_is_stale_and_reconnects)
{
    Rig r;
    r.start(true, false);
    r.mineNext(P);
    const uint64_t last_job = r.now;
    while (r.sup.inSession())
    {
        r.now += 1000U;
        r.rx_seq++; // the pool still talks (share answers), but sends no new job
        r.sup.observeSession(r.obs(), r.now);
    }
    ASSERT_EQ(r.now - last_job, PoolSupervisor::kStaleJobMs);
    ASSERT_TRUE(r.sup.lastEndReason().kind == PoolFailure::STALE_JOB);
    ASSERT_TRUE(r.sup.faults().stale_job);
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::NONE);
    r.mineNext(P);
    ASSERT_TRUE(!r.sup.faults().stale_job);
}

TEST(healthy_session_survives_long_runs)
{
    Rig r;
    r.start(true, false);
    r.mineNext(P);
    r.keepMining(3600000U);
    ASSERT_TRUE(r.sup.status(r.now).mining);
}

TEST(error_without_reason_gets_one_tick_to_explain)
{
    Rig r;
    r.start(true, false);
    r.mineNext(P);
    r.now += 1000U;
    r.sup.observeSession(r.obs(PoolState::ERROR, true), r.now);
    ASSERT_TRUE(r.sup.inSession());
    r.now += 1000U;
    r.sup.observeSession(r.obs(PoolState::ERROR, true), r.now);
    ASSERT_TRUE(!r.sup.inSession());
    ASSERT_TRUE(r.sup.lastEndReason().kind == PoolFailure::LINK_LOST);
}

TEST(error_with_reason_ends_at_once)
{
    Rig r;
    r.start(true, true);
    r.waitForConnect(P);
    r.sup.onConnectResult(true, PoolFailureInfo{}, r.obs(PoolState::CONNECTED), r.now);
    r.now += 300U;
    r.sup.observeSession(
        r.obs(PoolState::ERROR, true, PoolFailure::AUTH_REJECTED, "Unauthorized worker"), r.now);
    ASSERT_TRUE(!r.sup.inSession());
    r.waitForConnect(F);
}

// ---------------------------------------------------------------------------
// Switch-back
// ---------------------------------------------------------------------------

namespace
{

/// Primary refuses, fallback works.
void onFallback(Rig &r)
{
    r.start(true, true);
    r.failNext(P, PoolFailure::AUTH_REJECTED, "Unauthorized worker");
    r.mineNext(F);
}

/// Advance to the next probe while mining and answer it.
uint32_t probeCycle(Rig &r, bool ok)
{
    r.keepMining(PoolSupervisor::kProbeIntervalMs - 1000U);
    ASSERT_EQ(r.runDue(ok), 0U);
    r.keepMining(1000U);
    return r.runDue(ok);
}

} // namespace

TEST(probes_the_primary_every_300s_on_fallback)
{
    Rig r;
    onFallback(r);
    ASSERT_EQ(probeCycle(r, false), 1U);
    ASSERT_EQ(probeCycle(r, false), 1U);
    ASSERT_TRUE(r.sup.inSession()); // failed probes never touch the session
}

TEST(two_good_probes_switch_back)
{
    Rig r;
    onFallback(r);
    ASSERT_EQ(probeCycle(r, true), 1U);
    ASSERT_TRUE(r.sup.inSession());
    ASSERT_EQ(probeCycle(r, true), 1U);
    ASSERT_EQ(r.waitForConnect(P), 0U);
    r.sup.onConnectResult(true, PoolFailureInfo{}, r.obs(PoolState::CONNECTED), r.now);
    r.now += 500U;
    r.rx_seq++;
    r.job_seq++;
    r.sup.observeSession(r.obs(), r.now);
    ASSERT_TRUE(r.sup.status(r.now).mining);
    ASSERT_TRUE(!r.sup.faults().on_fallback);
}

TEST(a_bad_probe_restarts_the_count)
{
    Rig r;
    onFallback(r);
    probeCycle(r, true);
    probeCycle(r, false);
    probeCycle(r, true);
    ASSERT_TRUE(r.sup.inSession());
    probeCycle(r, true);
    r.waitForConnect(P);
}

TEST(failed_switch_back_returns_to_fallback_at_once)
{
    Rig r;
    onFallback(r);
    probeCycle(r, true);
    probeCycle(r, true);
    r.failNext(P, PoolFailure::AUTH_REJECTED, "still refused");
    ASSERT_EQ(r.waitForConnect(F), 0U);
    ASSERT_EQ(r.sup.status(r.now).consecutive_failures, 0U);
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::NONE);
    ASSERT_TRUE(r.sup.faults().on_fallback);
    ASSERT_EQ(std::strcmp(r.sup.faults().on_fallback_detail, "still refused"), 0);
}

// ---------------------------------------------------------------------------
// User and network events
// ---------------------------------------------------------------------------

TEST(retry_resets_backoff_and_goes_to_primary_now)
{
    Rig r;
    r.start(true, true);
    for (int i = 0; i < 7; i++)
    {
        r.failNext((i < 3) ? P : ((i < 6) ? F : P));
    }
    r.sup.onRetryRequested(r.now);
    ASSERT_EQ(r.waitForConnect(P), 0U);
    r.sup.onConnectResult(false, makePoolFailure(PoolFailure::CONNECT, "x"), r.obs(), r.now);
    ASSERT_EQ(r.waitForConnect(P), 2000U);
}

TEST(retry_on_fallback_tries_the_primary)
{
    Rig r;
    onFallback(r);
    r.sup.onRetryRequested(r.now);
    const uint32_t before = r.disconnects;
    ASSERT_EQ(r.waitForConnect(P), 0U);
    ASSERT_EQ(r.disconnects, before + 1U);
}

TEST(retry_while_mining_on_primary_does_nothing)
{
    Rig r;
    r.start(true, true);
    r.mineNext(P);
    r.sup.onRetryRequested(r.now);
    ASSERT_TRUE(r.sup.nextCommand(r.now).kind == PoolCommandKind::NONE);
    ASSERT_TRUE(r.sup.status(r.now).mining);
}

TEST(network_loss_ends_the_session_and_clears_faults)
{
    Rig r;
    r.start(true, false);
    for (int i = 0; i < 4; i++)
    {
        r.failNext(P);
    }
    ASSERT_TRUE(r.sup.faults().connection != PoolFailure::NONE);
    r.mineNext(P);
    r.sup.onNetwork(false, r.now);
    ASSERT_TRUE(r.sup.nextCommand(r.now).kind == PoolCommandKind::DISCONNECT);
    for (int i = 0; i < 120; i++)
    {
        r.now += 1000U;
        ASSERT_TRUE(r.sup.nextCommand(r.now).kind == PoolCommandKind::NONE);
    }
    ASSERT_TRUE(!r.sup.status(r.now).active);
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::NONE);
    r.sup.onNetwork(true, r.now);
    ASSERT_EQ(r.waitForConnect(P), 0U);
}

TEST(network_loss_during_backoff_does_not_count)
{
    Rig r;
    r.start(true, false);
    r.failNext(P);
    r.failNext(P);
    r.sup.onNetwork(false, r.now);
    r.sup.onNetwork(true, r.now);
    r.failNext(P);
    r.failNext(P);
    ASSERT_TRUE(r.sup.faults().connection == PoolFailure::NONE);
}

TEST(new_settings_restart_from_the_primary)
{
    Rig r;
    onFallback(r);
    r.sup.setTargets(true, true, r.now);
    ASSERT_TRUE(!r.sup.faults().on_fallback);
    ASSERT_TRUE(r.sup.nextCommand(r.now).kind == PoolCommandKind::DISCONNECT);
    ASSERT_EQ(r.waitForConnect(P), 0U);
}

TEST(pool_redirect_reconnects_to_the_same_pool_without_counting)
{
    Rig r;
    r.start(true, true);
    r.mineNext(P);
    PoolSessionObservation o = r.obs(PoolState::ERROR, false, PoolFailure::REDIRECT, "p2:3334");
    o.failure.retry_after_s = 5U;
    r.now += 1000U;
    r.sup.observeSession(o, r.now);
    bool redirect = false;
    ASSERT_EQ(r.waitForConnect(P, &redirect), 5000U);
    ASSERT_TRUE(redirect);
    ASSERT_EQ(r.sup.status(r.now).consecutive_failures, 0U);
}

TEST(pool_redirect_wait_is_capped)
{
    Rig r;
    r.start(true, false);
    r.mineNext(P);
    PoolSessionObservation o = r.obs(PoolState::ERROR, false, PoolFailure::REDIRECT, "p2");
    o.failure.retry_after_s = 86400U;
    r.sup.observeSession(o, r.now);
    ASSERT_EQ(r.waitForConnect(P), PoolSupervisor::kMaxRedirectWaitMs);
    ASSERT_EQ(PoolSupervisor::kMaxRedirectWaitMs, 60000U);
}

TEST(status_reports_target_and_next_retry)
{
    Rig r;
    r.start(true, false);
    r.failNext(P);
    r.failNext(P);
    const PoolSupervisorStatus s = r.sup.status(r.now);
    ASSERT_TRUE(s.active);
    ASSERT_TRUE(!s.mining);
    ASSERT_TRUE(s.target == P);
    ASSERT_EQ(s.next_retry_s, 4U);
    ASSERT_EQ(s.consecutive_failures, 2U);
}

// ---------------------------------------------------------------------------
// Reject window
// ---------------------------------------------------------------------------

TEST(reject_rate_needs_16_samples)
{
    ShareRejectWindow w;
    for (int i = 0; i < 15; i++)
    {
        w.record(false);
        ASSERT_TRUE(!w.active());
    }
    w.record(false);
    ASSERT_TRUE(w.active());
}

TEST(reject_rate_raises_at_half)
{
    ShareRejectWindow w;
    for (int i = 0; i < 16; i++)
    {
        w.record((i % 2) == 0); // 8 of 16 rejected
    }
    ASSERT_TRUE(w.active());
    ASSERT_EQ(w.rejects(), 8U);
}

TEST(reject_rate_stays_below_half)
{
    ShareRejectWindow w;
    for (int i = 0; i < 32; i++)
    {
        w.record((i % 3) != 0); // a third rejected
    }
    ASSERT_TRUE(!w.active());
}

TEST(reject_rate_clears_below_a_quarter_with_hysteresis)
{
    ShareRejectWindow w;
    for (int i = 0; i < 32; i++)
    {
        w.record(false);
    }
    ASSERT_TRUE(w.active());
    int accepted = 0;
    while (w.active())
    {
        w.record(true);
        accepted++;
        ASSERT_TRUE(accepted <= 32);
    }
    // Clears once fewer than 8 of the last 32 were rejected.
    ASSERT_EQ(w.rejects(), 7U);
    ASSERT_EQ(accepted, 25);
}

TEST(reject_window_keeps_only_32)
{
    ShareRejectWindow w;
    for (int i = 0; i < 100; i++)
    {
        w.record(true);
    }
    ASSERT_EQ(w.samples(), 32U);
    ASSERT_EQ(w.rejects(), 0U);
    w.reset();
    ASSERT_EQ(w.samples(), 0U);
}

uint32_t g_jitter_value = 0U;

uint32_t fixedJitter()
{
    return g_jitter_value;
}

TEST(retry_delays_are_spread_25_percent_either_way_when_jitter_is_on)
{
    for (const uint32_t value : {0U, 1000U, 0xFFFFFFFFU})
    {
        Rig r;
        g_jitter_value = value;
        r.sup.setJitterSource(fixedJitter);
        r.start(true, false);
        ASSERT_EQ(r.failNext(P), 0U);
        const uint64_t first = r.failNext(P); // nominal 2000 ms
        ASSERT_TRUE(first >= 1500U);
        ASSERT_TRUE(first <= 2500U);
        for (int i = 0; i < 8; i++)
        {
            (void)r.failNext(P);
        }
        const uint64_t capped = r.failNext(P); // nominal 30000 ms
        ASSERT_TRUE(capped >= 22500U);
        ASSERT_TRUE(capped <= 37500U);
    }
    g_jitter_value = 0U;
}

PM_HOST_TEST_MAIN()
