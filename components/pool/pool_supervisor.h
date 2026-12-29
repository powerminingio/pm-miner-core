// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file pool_supervisor.h
 * @brief Decides when, and to which pool, the miner connects
 *
 * The one owner of pool reconnect, backoff, failover and switch-back. It is a
 * pure state machine: no FreeRTOS, socket or NVS calls, and time is passed in,
 * so the host tests drive it directly. The stratum control task feeds it
 * events and observations, executes the command it returns, and publishes the
 * fault state it keeps.
 *
 * Policy (docs/ERROR_HANDLING.md, Pool):
 * - Backoff 2 s doubling to 30 s, never giving up.
 * - Fail over after 3 consecutive failures on a pool, at once on a refused
 *   login; with both pools down it keeps alternating.
 * - Login within 15 s and the first job within 30 s of the link coming up;
 *   150 s of silence or 300 s without a new job ends the session.
 * - While on the fallback, probe the primary every 300 s and switch back after
 *   2 successful probes; a failed switch-back returns to the fallback at once.
 * - Connection faults are raised only once every configured pool has failed
 *   and at least 3 attempts in a row have, so one reconnect blip never takes
 *   the screen.
 *
 * Not thread-safe: owned by the stratum control task.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>
#include "core/fault_codes.h"
#include "pool/i_pool_client.h"

namespace PMPool
{

/**
 * @brief Which configured pool an attempt or session uses
 */
enum class PoolTarget : uint8_t
{
    PRIMARY = 0, ///< The main pool
    FALLBACK = 1 ///< The backup pool
};

/**
 * @brief What the control task has to do next
 */
enum class PoolCommandKind : uint8_t
{
    NONE = 0,     ///< Nothing to do now
    CONNECT,      ///< Connect to `target`
    DISCONNECT,   ///< Tear the current session down
    PROBE_PRIMARY ///< Check that the primary is reachable (no session)
};

/**
 * @brief One command for the control task
 */
struct PoolCommand
{
    PoolCommandKind kind; ///< What to do
    PoolTarget target;    ///< CONNECT only: which pool
    bool use_redirect;    ///< CONNECT only: use the endpoint the pool asked for
};

/**
 * @brief What the control task reads from the active client each tick
 */
struct PoolSessionObservation
{
    PoolState state;         ///< Client state
    bool link_up;            ///< Transport link is up
    PoolFailureInfo failure; ///< Client's lastFailure()
    uint32_t rx_seq;         ///< Changes whenever bytes arrive
    uint32_t job_seq;        ///< Changes whenever the pool delivers a job
};

/**
 * @brief Pool fault state the control task publishes to the fault registry
 */
struct PoolSupervisorFaults
{
    PoolFailure connection;                            ///< NONE, or why no pool can be used
    char connection_detail[kPoolFailureDetailLength];  ///< Detail for the connection fault
    bool on_fallback;                                  ///< Mining on the backup pool
    char on_fallback_detail[kPoolFailureDetailLength]; ///< Why the primary is not in use
    bool stale_job;                                    ///< A session went quiet on old work
    bool not_configured;                               ///< Neither pool is usable
};

/**
 * @brief Supervisor state for the API
 */
struct PoolSupervisorStatus
{
    bool active;                   ///< An attempt or session is in progress
    bool mining;                   ///< The session is logged in and has work
    PoolTarget target;             ///< Pool in use or being tried
    uint32_t next_retry_s;         ///< Seconds to the next attempt (0 when not waiting)
    uint32_t consecutive_failures; ///< Failed attempts since the last working session
};

/**
 * @brief The fault code that reports a failure kind
 *
 * @param kind Failure kind
 * @return Matching pool fault code, or FaultCode::COUNT for kinds that are not
 *         connection faults (NONE, STALE_JOB, REDIRECT)
 */
PMCore::FaultCode poolFailureFaultCode(PoolFailure kind);

/**
 * @brief Short lower-case name of a failure kind, for logs and the API
 *
 * @param kind Failure kind
 * @return Static string, e.g. "dns" or "auth_rejected"
 */
const char *poolFailureName(PoolFailure kind);

/**
 * @brief Pool connection policy (see file comment)
 */
class PoolSupervisor
{
  public:
    static constexpr uint64_t kBackoffMinMs = 2000U;         ///< First retry delay
    static constexpr uint64_t kBackoffMaxMs = 30000U;        ///< Retry delay cap
    static constexpr uint32_t kFailoverAfterFailures = 3U;   ///< Failures before switching pool
    static constexpr uint32_t kFaultAfterFailures = 3U;      ///< Failures before a fault shows
    static constexpr uint64_t kAuthorizeDeadlineMs = 15000U; ///< Link up to logged in
    static constexpr uint64_t kFirstJobDeadlineMs = 30000U;  ///< Link up to the first job
    static constexpr uint64_t kReceiveIdleMs = 150000U;      ///< Silence that ends a session
    static constexpr uint64_t kStaleJobMs = 300000U;         ///< No new job that ends a session
    static constexpr uint64_t kProbeIntervalMs = 300000U;    ///< Primary probe period on fallback
    static constexpr uint32_t kProbeSuccessesToSwitch = 2U;  ///< Good probes before switching back
    static constexpr uint64_t kMaxRedirectWaitMs = 60000U;   ///< Cap on a pool-requested wait

    PoolSupervisor();

    /// Random source for retry jitter; nullptr (the default) means no jitter
    using JitterSource = uint32_t (*)();

    /**
     * @brief Spread each retry delay by +-25 % with this random source
     *
     * Many miners behind one pool outage would otherwise all retry on the same
     * schedule. Off until set, so tests see the exact delays.
     */
    void setJitterSource(JitterSource source);

    /**
     * @brief Set which pools are usable; a change of settings restarts from the primary
     *
     * Tears down any session, clears the counters and faults, and connects at
     * once if the network is up.
     *
     * @param has_primary Primary pool settings are valid
     * @param has_fallback Fallback pool settings are valid
     * @param now_ms Current time
     */
    void setTargets(bool has_primary, bool has_fallback, uint64_t now_ms);

    /**
     * @brief Network (station IP) came up or went down
     *
     * Down ends any session, clears the counters and the pool faults: a pool
     * cannot be judged without a network. Up connects at once.
     *
     * @param up true when the network is up
     * @param now_ms Current time
     */
    void onNetwork(bool up, uint64_t now_ms);

    /**
     * @brief The user asked to retry the pool now
     *
     * Mining on the primary: nothing. Mining on the fallback: try the primary
     * now and return to the fallback at once if it fails. Otherwise: reset the
     * backoff and connect to the primary now.
     *
     * @param now_ms Current time
     */
    void onRetryRequested(uint64_t now_ms);

    /**
     * @brief Result of the CONNECT command just executed
     *
     * @param ok connect() returned ESP_OK (link up, handshake sent)
     * @param failure Why it failed (ignored when ok)
     * @param baseline Counters read before connecting
     * @param now_ms Current time
     */
    void onConnectResult(bool ok, const PoolFailureInfo &failure,
                         const PoolSessionObservation &baseline, uint64_t now_ms);

    /**
     * @brief Feed the active client's state; detects failures and deadlines
     *
     * Ignored unless a session is up.
     *
     * @param obs What the client reports now
     * @param now_ms Current time
     */
    void observeSession(const PoolSessionObservation &obs, uint64_t now_ms);

    /**
     * @brief Result of the PROBE_PRIMARY command just executed
     *
     * @param ok The primary accepted a TCP connection
     * @param now_ms Current time
     */
    void onProbeResult(bool ok, uint64_t now_ms);

    /**
     * @brief The next command to execute; call until it returns NONE
     *
     * @param now_ms Current time
     * @return The command
     */
    PoolCommand nextCommand(uint64_t now_ms);

    /**
     * @brief Current fault state
     * @return Reference valid until the next call that changes state
     */
    const PoolSupervisorFaults &faults() const;

    /**
     * @brief Current status for the API
     * @param now_ms Current time
     * @return Status snapshot
     */
    PoolSupervisorStatus status(uint64_t now_ms) const;

    /**
     * @brief Whether a session (link up, maybe still logging in) exists
     * @return true while in a session
     */
    bool inSession() const;

    /**
     * @brief Why the last attempt or session ended
     * @return The failure, kind NONE before the first one
     */
    const PoolFailureInfo &lastEndReason() const;

  private:
    enum class Phase : uint8_t
    {
        IDLE,       ///< No network or nothing configured
        WAITING,    ///< Waiting for next_attempt_ms_
        CONNECTING, ///< CONNECT issued, waiting for onConnectResult()
        SESSION     ///< Link up
    };

    /**
     * @brief End the attempt or session and schedule what comes next
     *
     * @param failure Why it ended
     * @param need_disconnect A session exists that must be torn down
     * @param now_ms Current time
     */
    void failSession(const PoolFailureInfo &failure, bool need_disconnect, uint64_t now_ms);

    /**
     * @brief The session is logged in and has work: reset counters, settle faults
     * @param now_ms Current time
     */
    void becomeHealthy(uint64_t now_ms);

    /**
     * @brief Drop every counter, timer and fault (network loss, new settings)
     */
    void resetProgress();

    /**
     * @brief Start connecting now if the network is up and a pool is usable
     * @param now_ms Current time
     */
    void scheduleImmediate(uint64_t now_ms);

    /**
     * @brief Whether a target has usable settings
     * @param target Target to check
     * @return true when configured
     */
    bool isConfigured(PoolTarget target) const;

    /**
     * @brief The other pool
     * @param target Current pool
     * @return The other one
     */
    static PoolTarget otherTarget(PoolTarget target);

    /**
     * @brief Retry delay after a number of failures in a row
     * @param failures Consecutive failures (>= 1)
     * @return Delay in milliseconds
     */
    static uint64_t backoffMs(uint32_t failures);

    /// delay +-25 % from jitter_, or delay unchanged without a source
    uint64_t jittered(uint64_t delay_ms) const;

    Phase phase_;
    bool network_up_;
    bool has_primary_;
    bool has_fallback_;
    PoolTarget target_;

    bool disconnect_pending_;
    bool redirect_pending_;
    bool switching_back_;
    bool probe_due_;
    uint64_t next_attempt_ms_;

    uint32_t consecutive_failures_;
    uint32_t failures_on_target_;
    uint8_t failed_targets_mask_;

    uint64_t session_start_ms_;
    bool authorized_;
    bool got_job_;
    bool healthy_;
    uint32_t last_rx_seq_;
    uint32_t last_job_seq_;
    uint64_t last_rx_ms_;
    uint64_t last_job_ms_;
    uint32_t unexplained_error_ticks_;

    uint32_t probe_successes_;
    uint64_t next_probe_ms_;

    PoolFailureInfo last_primary_failure_;
    PoolFailureInfo last_end_reason_;
    PoolSupervisorFaults faults_;

    JitterSource jitter_;
};

/**
 * @brief Share reject rate over the last 32 results, with hysteresis
 *
 * Active once at least 16 results are in and half or more were rejected;
 * inactive again below a quarter. Not thread-safe: the owner locks it.
 */
class ShareRejectWindow
{
  public:
    static constexpr uint32_t kWindow = 32U;     ///< Results kept
    static constexpr uint32_t kMinSamples = 16U; ///< Results needed before raising
    static constexpr uint32_t kRaisePct = 50U;   ///< Raise at or above this reject share
    static constexpr uint32_t kClearPct = 25U;   ///< Clear below this reject share

    ShareRejectWindow();

    /**
     * @brief Add one share result and re-evaluate
     * @param accepted true when the pool accepted the share
     */
    void record(bool accepted);

    /**
     * @brief Forget every result (new pool)
     */
    void reset();

    /**
     * @brief Whether the reject rate is currently too high
     * @return true when active
     */
    bool active() const;

    /**
     * @brief Results in the window
     * @return 0..kWindow
     */
    uint32_t samples() const;

    /**
     * @brief Rejected results in the window
     * @return 0..samples()
     */
    uint32_t rejects() const;

  private:
    uint32_t bits_;  ///< 1 = rejected; newest in bit 0
    uint32_t count_; ///< Valid bits
    bool active_;    ///< Hysteresis state
};

} // namespace PMPool
