// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_supervisor.cpp
 * @brief Decides when, and to which pool, the miner connects
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "pool/pool_supervisor.h"

#include <cstdio>
#include <cstring>

namespace PMPool
{

namespace
{

/// Bit for a target in a mask of targets that have failed
uint8_t targetBit(PoolTarget target)
{
    return (target == PoolTarget::PRIMARY) ? 0x01U : 0x02U;
}

void copyDetail(char *out, const char *detail)
{
    out[0] = '\0';
    appendPoolDetail(out, kPoolFailureDetailLength, detail);
}

} // namespace

PMCore::FaultCode poolFailureFaultCode(PoolFailure kind)
{
    switch (kind)
    {
    case PoolFailure::DNS:
        return PMCore::FaultCode::POOL_DNS_FAILED;
    case PoolFailure::CONNECT:
    case PoolFailure::LINK_LOST:
        return PMCore::FaultCode::POOL_CONNECT_FAILED;
    case PoolFailure::TLS:
        return PMCore::FaultCode::POOL_TLS_FAILED;
    case PoolFailure::HANDSHAKE_TIMEOUT:
        return PMCore::FaultCode::POOL_HANDSHAKE_TIMEOUT;
    case PoolFailure::AUTH_REJECTED:
        return PMCore::FaultCode::POOL_AUTH_REJECTED;
    case PoolFailure::PROTOCOL:
    case PoolFailure::CONFIG:
        return PMCore::FaultCode::POOL_PROTOCOL_ERROR;
    case PoolFailure::NONE:
    case PoolFailure::STALE_JOB:
    case PoolFailure::REDIRECT:
    default:
        return PMCore::FaultCode::COUNT;
    }
}

const char *poolFailureName(PoolFailure kind)
{
    switch (kind)
    {
    case PoolFailure::NONE:
        return "none";
    case PoolFailure::DNS:
        return "dns";
    case PoolFailure::CONNECT:
        return "connect";
    case PoolFailure::TLS:
        return "tls";
    case PoolFailure::LINK_LOST:
        return "link_lost";
    case PoolFailure::HANDSHAKE_TIMEOUT:
        return "handshake_timeout";
    case PoolFailure::AUTH_REJECTED:
        return "auth_rejected";
    case PoolFailure::PROTOCOL:
        return "protocol";
    case PoolFailure::STALE_JOB:
        return "stale_job";
    case PoolFailure::REDIRECT:
        return "redirect";
    case PoolFailure::CONFIG:
        return "config";
    default:
        return "unknown";
    }
}

// ============================================================================
// PoolSupervisor
// ============================================================================

PoolSupervisor::PoolSupervisor()
    : phase_(Phase::IDLE), network_up_(false), has_primary_(false), has_fallback_(false),
      target_(PoolTarget::PRIMARY), disconnect_pending_(false), redirect_pending_(false),
      switching_back_(false), probe_due_(false), next_attempt_ms_(0U), consecutive_failures_(0U),
      failures_on_target_(0U), failed_targets_mask_(0U), session_start_ms_(0U), authorized_(false),
      got_job_(false), healthy_(false), last_rx_seq_(0U), last_job_seq_(0U), last_rx_ms_(0U),
      last_job_ms_(0U), unexplained_error_ticks_(0U), probe_successes_(0U), next_probe_ms_(0U),
      last_primary_failure_{}, last_end_reason_{}, faults_{}, jitter_(nullptr)
{
}

void PoolSupervisor::setJitterSource(JitterSource source)
{
    jitter_ = source;
}

uint64_t PoolSupervisor::jittered(uint64_t delay_ms) const
{
    if (jitter_ == nullptr)
    {
        return delay_ms;
    }
    const uint64_t spread = delay_ms / 2U; // 75 % .. 125 %
    return (delay_ms - (delay_ms / 4U)) + (static_cast<uint64_t>(jitter_()) % (spread + 1U));
}

bool PoolSupervisor::isConfigured(PoolTarget target) const
{
    return (target == PoolTarget::PRIMARY) ? has_primary_ : has_fallback_;
}

PoolTarget PoolSupervisor::otherTarget(PoolTarget target)
{
    return (target == PoolTarget::PRIMARY) ? PoolTarget::FALLBACK : PoolTarget::PRIMARY;
}

uint64_t PoolSupervisor::backoffMs(uint32_t failures)
{
    uint64_t delay = kBackoffMinMs;
    for (uint32_t i = 1U; (i < failures) && (delay < kBackoffMaxMs); i++)
    {
        delay *= 2U;
    }
    return (delay > kBackoffMaxMs) ? kBackoffMaxMs : delay;
}

void PoolSupervisor::resetProgress()
{
    consecutive_failures_ = 0U;
    failures_on_target_ = 0U;
    failed_targets_mask_ = 0U;
    redirect_pending_ = false;
    switching_back_ = false;
    probe_due_ = false;
    probe_successes_ = 0U;
    authorized_ = false;
    got_job_ = false;
    healthy_ = false;
    last_primary_failure_ = PoolFailureInfo{};

    faults_.connection = PoolFailure::NONE;
    faults_.connection_detail[0] = '\0';
    faults_.on_fallback = false;
    faults_.on_fallback_detail[0] = '\0';
    faults_.stale_job = false;
}

void PoolSupervisor::scheduleImmediate(uint64_t now_ms)
{
    if (!network_up_ || (!has_primary_ && !has_fallback_))
    {
        phase_ = Phase::IDLE;
        return;
    }

    target_ = has_primary_ ? PoolTarget::PRIMARY : PoolTarget::FALLBACK;
    phase_ = Phase::WAITING;
    next_attempt_ms_ = now_ms;
}

void PoolSupervisor::setTargets(bool has_primary, bool has_fallback, uint64_t now_ms)
{
    has_primary_ = has_primary;
    has_fallback_ = has_fallback;

    if ((phase_ == Phase::SESSION) || (phase_ == Phase::CONNECTING))
    {
        disconnect_pending_ = true;
    }

    resetProgress();
    faults_.not_configured = !has_primary && !has_fallback;
    scheduleImmediate(now_ms);
}

void PoolSupervisor::onNetwork(bool up, uint64_t now_ms)
{
    if (up == network_up_)
    {
        return;
    }
    network_up_ = up;

    if (!up)
    {
        if ((phase_ == Phase::SESSION) || (phase_ == Phase::CONNECTING))
        {
            disconnect_pending_ = true;
        }
        resetProgress();
        phase_ = Phase::IDLE;
        return;
    }

    resetProgress();
    scheduleImmediate(now_ms);
}

void PoolSupervisor::onRetryRequested(uint64_t now_ms)
{
    if (!network_up_ || (!has_primary_ && !has_fallback_))
    {
        return;
    }

    if (healthy_ && ((target_ == PoolTarget::PRIMARY) || !has_primary_))
    {
        return; // Already mining on the best pool there is.
    }

    redirect_pending_ = false;

    if (healthy_ && (target_ == PoolTarget::FALLBACK) && has_primary_)
    {
        // Same as a switch-back after good probes: try the primary, fall back at once.
        switching_back_ = true;
        healthy_ = false;
        disconnect_pending_ = true;
        target_ = PoolTarget::PRIMARY;
        phase_ = Phase::WAITING;
        next_attempt_ms_ = now_ms;
        return;
    }

    if (phase_ == Phase::SESSION)
    {
        disconnect_pending_ = true;
    }
    consecutive_failures_ = 0U;
    failures_on_target_ = 0U;
    failed_targets_mask_ = 0U;
    switching_back_ = false;
    target_ = has_primary_ ? PoolTarget::PRIMARY : PoolTarget::FALLBACK;
    phase_ = Phase::WAITING;
    next_attempt_ms_ = now_ms;
}

void PoolSupervisor::onConnectResult(bool ok, const PoolFailureInfo &failure,
                                     const PoolSessionObservation &baseline, uint64_t now_ms)
{
    if (phase_ != Phase::CONNECTING)
    {
        return;
    }

    if (!ok)
    {
        PoolFailureInfo reported = failure;
        if (reported.kind == PoolFailure::NONE)
        {
            reported = makePoolFailure(PoolFailure::CONNECT, "could not connect");
        }
        failSession(reported, false, now_ms);
        return;
    }

    phase_ = Phase::SESSION;
    session_start_ms_ = now_ms;
    authorized_ = false;
    got_job_ = false;
    healthy_ = false;
    last_rx_seq_ = baseline.rx_seq;
    last_job_seq_ = baseline.job_seq;
    last_rx_ms_ = now_ms;
    last_job_ms_ = now_ms;
    unexplained_error_ticks_ = 0U;
}

void PoolSupervisor::observeSession(const PoolSessionObservation &obs, uint64_t now_ms)
{
    if (phase_ != Phase::SESSION)
    {
        return;
    }

    if (obs.rx_seq != last_rx_seq_)
    {
        last_rx_seq_ = obs.rx_seq;
        last_rx_ms_ = now_ms;
    }
    if (obs.job_seq != last_job_seq_)
    {
        last_job_seq_ = obs.job_seq;
        last_job_ms_ = now_ms;
        got_job_ = true;
    }
    if (obs.state == PoolState::AUTHORIZED)
    {
        authorized_ = true;
    }

    const bool ended = (obs.state == PoolState::ERROR) || (obs.state == PoolState::DISCONNECTED);
    if (ended && obs.link_up && (obs.failure.kind == PoolFailure::NONE))
    {
        /* ERROR with the link up and no reason: a send failed, or the client's lock
         * timed out on this read. Give it one tick to explain itself, or to drop. */
        unexplained_error_ticks_++;
    }
    else
    {
        unexplained_error_ticks_ = 0U;
    }

    if (!obs.link_up || (ended && (obs.failure.kind != PoolFailure::NONE)) ||
        (unexplained_error_ticks_ >= 2U))
    {
        PoolFailureInfo reported = obs.failure;
        if (reported.kind == PoolFailure::NONE)
        {
            reported = makePoolFailure(PoolFailure::LINK_LOST, "connection lost");
        }
        failSession(reported, true, now_ms);
        return;
    }

    if (!healthy_ && authorized_ && got_job_)
    {
        becomeHealthy(now_ms);
    }

    const uint64_t in_session_ms = now_ms - session_start_ms_;
    char detail[kPoolFailureDetailLength] = {};

    if (!authorized_ && (in_session_ms >= kAuthorizeDeadlineMs))
    {
        (void)std::snprintf(detail, sizeof(detail), "no login answer within %lu s",
                            static_cast<unsigned long>(kAuthorizeDeadlineMs / 1000U));
        failSession(makePoolFailure(PoolFailure::HANDSHAKE_TIMEOUT, detail), true, now_ms);
    }
    else if (!got_job_ && (in_session_ms >= kFirstJobDeadlineMs))
    {
        (void)std::snprintf(detail, sizeof(detail), "no work within %lu s of login",
                            static_cast<unsigned long>(kFirstJobDeadlineMs / 1000U));
        failSession(makePoolFailure(PoolFailure::HANDSHAKE_TIMEOUT, detail), true, now_ms);
    }
    else if ((now_ms - last_rx_ms_) >= kReceiveIdleMs)
    {
        (void)std::snprintf(detail, sizeof(detail), "pool silent for %lu s",
                            static_cast<unsigned long>(kReceiveIdleMs / 1000U));
        failSession(makePoolFailure(PoolFailure::LINK_LOST, detail), true, now_ms);
    }
    else if (healthy_ && ((now_ms - last_job_ms_) >= kStaleJobMs))
    {
        (void)std::snprintf(detail, sizeof(detail), "no new job for %lu s",
                            static_cast<unsigned long>(kStaleJobMs / 1000U));
        faults_.stale_job = true;
        failSession(makePoolFailure(PoolFailure::STALE_JOB, detail), true, now_ms);
    }
    else
    {
        // Session healthy, or still inside its deadlines.
    }
}

void PoolSupervisor::onProbeResult(bool ok, uint64_t now_ms)
{
    probe_due_ = false;
    next_probe_ms_ = now_ms + kProbeIntervalMs;

    if (!healthy_ || (target_ != PoolTarget::FALLBACK) || (phase_ != Phase::SESSION))
    {
        return;
    }

    probe_successes_ = ok ? (probe_successes_ + 1U) : 0U;
    if (probe_successes_ < kProbeSuccessesToSwitch)
    {
        return;
    }

    probe_successes_ = 0U;
    switching_back_ = true;
    healthy_ = false;
    disconnect_pending_ = true;
    redirect_pending_ = false;
    target_ = PoolTarget::PRIMARY;
    phase_ = Phase::WAITING;
    next_attempt_ms_ = now_ms;
}

PoolCommand PoolSupervisor::nextCommand(uint64_t now_ms)
{
    PoolCommand command = {PoolCommandKind::NONE, target_, false};

    if (disconnect_pending_)
    {
        disconnect_pending_ = false;
        command.kind = PoolCommandKind::DISCONNECT;
        return command;
    }

    if ((phase_ == Phase::WAITING) && (now_ms >= next_attempt_ms_))
    {
        phase_ = Phase::CONNECTING;
        command.kind = PoolCommandKind::CONNECT;
        command.target = target_;
        command.use_redirect = redirect_pending_;
        redirect_pending_ = false;
        return command;
    }

    if ((phase_ == Phase::SESSION) && healthy_ && (target_ == PoolTarget::FALLBACK) &&
        has_primary_ && !probe_due_ && (now_ms >= next_probe_ms_))
    {
        probe_due_ = true;
        command.kind = PoolCommandKind::PROBE_PRIMARY;
        command.target = PoolTarget::PRIMARY;
        return command;
    }

    return command;
}

void PoolSupervisor::failSession(const PoolFailureInfo &failure, bool need_disconnect,
                                 uint64_t now_ms)
{
    if (need_disconnect)
    {
        disconnect_pending_ = true;
    }
    last_end_reason_ = failure;
    unexplained_error_ticks_ = 0U;
    phase_ = Phase::WAITING;
    authorized_ = false;
    got_job_ = false;
    healthy_ = false;
    probe_due_ = false;

    if (failure.kind == PoolFailure::REDIRECT)
    {
        // The pool asked for it: same pool, its endpoint, after its wait. Not a failure.
        uint64_t wait_ms = static_cast<uint64_t>(failure.retry_after_s) * 1000U;
        if (wait_ms > kMaxRedirectWaitMs)
        {
            wait_ms = kMaxRedirectWaitMs;
        }
        redirect_pending_ = true;
        next_attempt_ms_ = now_ms + wait_ms;
        return;
    }

    if (switching_back_)
    {
        // The primary is still not usable: straight back to the fallback that worked.
        switching_back_ = false;
        last_primary_failure_ = failure;
        copyDetail(faults_.on_fallback_detail, failure.detail);
        target_ = PoolTarget::FALLBACK;
        next_attempt_ms_ = now_ms;
        return;
    }

    if (target_ == PoolTarget::PRIMARY)
    {
        last_primary_failure_ = failure;
    }

    consecutive_failures_++;
    failures_on_target_++;
    failed_targets_mask_ = static_cast<uint8_t>(failed_targets_mask_ | targetBit(target_));

    const PoolTarget other = otherTarget(target_);
    const bool rotate = isConfigured(other) && ((failure.kind == PoolFailure::AUTH_REJECTED) ||
                                                (failure.kind == PoolFailure::CONFIG) ||
                                                (failures_on_target_ >= kFailoverAfterFailures));
    if (rotate)
    {
        target_ = other;
        failures_on_target_ = 0U;
    }

    next_attempt_ms_ = now_ms + jittered(backoffMs(consecutive_failures_));

    // Report only once every configured pool has failed and enough attempts have,
    // so a primary that is down for a moment while the fallback works stays quiet.
    const uint8_t configured_mask =
        static_cast<uint8_t>((has_primary_ ? targetBit(PoolTarget::PRIMARY) : 0U) |
                             (has_fallback_ ? targetBit(PoolTarget::FALLBACK) : 0U));
    const bool all_failed = (failed_targets_mask_ & configured_mask) == configured_mask;
    const PMCore::FaultCode code = poolFailureFaultCode(failure.kind);
    if ((code != PMCore::FaultCode::COUNT) && all_failed &&
        ((faults_.connection != PoolFailure::NONE) ||
         (consecutive_failures_ >= kFaultAfterFailures)))
    {
        faults_.connection = failure.kind;
        copyDetail(faults_.connection_detail, failure.detail);
        // Nothing is mining now, the backup pool included.
        faults_.on_fallback = false;
        faults_.on_fallback_detail[0] = '\0';
    }
}

void PoolSupervisor::becomeHealthy(uint64_t now_ms)
{
    healthy_ = true;
    switching_back_ = false;
    consecutive_failures_ = 0U;
    failures_on_target_ = 0U;
    failed_targets_mask_ = 0U;

    faults_.connection = PoolFailure::NONE;
    faults_.connection_detail[0] = '\0';
    faults_.stale_job = false;

    if ((target_ == PoolTarget::FALLBACK) && has_primary_)
    {
        faults_.on_fallback = true;
        copyDetail(faults_.on_fallback_detail, last_primary_failure_.detail);
        probe_successes_ = 0U;
        probe_due_ = false;
        next_probe_ms_ = now_ms + kProbeIntervalMs;
    }
    else
    {
        faults_.on_fallback = false;
        faults_.on_fallback_detail[0] = '\0';
        last_primary_failure_ = PoolFailureInfo{};
    }
}

const PoolSupervisorFaults &PoolSupervisor::faults() const
{
    return faults_;
}

PoolSupervisorStatus PoolSupervisor::status(uint64_t now_ms) const
{
    PoolSupervisorStatus status = {};
    status.active = (phase_ != Phase::IDLE);
    status.mining = (phase_ == Phase::SESSION) && healthy_;
    status.target = target_;
    status.consecutive_failures = consecutive_failures_;
    if ((phase_ == Phase::WAITING) && (next_attempt_ms_ > now_ms))
    {
        status.next_retry_s = static_cast<uint32_t>((next_attempt_ms_ - now_ms + 999U) / 1000U);
    }
    return status;
}

bool PoolSupervisor::inSession() const
{
    return phase_ == Phase::SESSION;
}

const PoolFailureInfo &PoolSupervisor::lastEndReason() const
{
    return last_end_reason_;
}

// ============================================================================
// ShareRejectWindow
// ============================================================================

ShareRejectWindow::ShareRejectWindow() : bits_(0U), count_(0U), active_(false)
{
}

void ShareRejectWindow::record(bool accepted)
{
    bits_ = (bits_ << 1U) | (accepted ? 0U : 1U);
    if (count_ < kWindow)
    {
        count_++;
    }

    const uint32_t rejected = rejects();
    if (!active_)
    {
        active_ = (count_ >= kMinSamples) && ((rejected * 100U) >= (kRaisePct * count_));
    }
    else
    {
        active_ = (rejected * 100U) >= (kClearPct * count_);
    }
}

void ShareRejectWindow::reset()
{
    bits_ = 0U;
    count_ = 0U;
    active_ = false;
}

bool ShareRejectWindow::active() const
{
    return active_;
}

uint32_t ShareRejectWindow::samples() const
{
    return count_;
}

uint32_t ShareRejectWindow::rejects() const
{
    const uint32_t mask = (count_ >= kWindow) ? 0xFFFFFFFFU : ((1U << count_) - 1U);
    uint32_t value = bits_ & mask;
    uint32_t total = 0U;
    while (value != 0U)
    {
        total += value & 1U;
        value >>= 1U;
    }
    return total;
}

} // namespace PMPool
