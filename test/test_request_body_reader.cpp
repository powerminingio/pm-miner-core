// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_request_body_reader.cpp
 * @brief Host tests: a request body read gives up on a client that stops sending
 *
 * httpd runs one handler at a time, so a client that goes quiet mid-body must not hold the whole
 * web server with endless socket-timeout retries. Every body read goes through request_body_reader.
 */

#include "request_body_reader.h"
#include <cstring>
#include "host_test.h"

using PMWebUI::BodyRecvResult;
using PMWebUI::BodyRecvSource;
using PMWebUI::BodyRecvStatus;

static constexpr int kTimeout = -3; // HTTPD_SOCK_ERR_TIMEOUT
static constexpr int kClosed = 0;
static constexpr int kSockFail = -1;

/// A scripted peer: each step is a byte count to deliver (> 0) or a recv result (<= 0).
struct FakePeer
{
    const int *steps;
    size_t step_count;
    size_t next;
    const char *data;
    size_t data_pos;
    size_t calls;
};

static int fakeRecv(void *ctx, char *buf, size_t len)
{
    FakePeer *peer = static_cast<FakePeer *>(ctx);
    peer->calls++;
    if (peer->calls > 1000U)
    {
        // An unbounded retry loop: end it as an error so the test fails instead of hanging.
        return kSockFail;
    }
    // Past the script the peer has gone quiet: timeouts forever.
    const int step = (peer->next < peer->step_count) ? peer->steps[peer->next] : kTimeout;
    peer->next++;
    if (step <= 0)
    {
        return step;
    }
    const size_t n = (static_cast<size_t>(step) < len) ? static_cast<size_t>(step) : len;
    std::memcpy(buf, &peer->data[peer->data_pos], n);
    peer->data_pos += n;
    return static_cast<int>(n);
}

static BodyRecvSource sourceFor(FakePeer *peer, uint32_t max_timeouts)
{
    return {fakeRecv, peer, kTimeout, max_timeouts};
}

static const char kBody[] = "{\"pool\":{\"url\":\"stratum+tcp://example\"}}";

TEST(whole_body_in_pieces_with_timeouts_between)
{
    const int steps[] = {5, kTimeout, kTimeout, kTimeout, 7, kTimeout, 100};
    FakePeer peer = {steps, sizeof(steps) / sizeof(steps[0]), 0U, kBody, 0U, 0U};
    char buf[64] = {};
    const size_t len = std::strlen(kBody);
    const BodyRecvResult r = PMWebUI::receiveExactly(sourceFor(&peer, 4U), buf, len);
    ASSERT_TRUE(r.status == BodyRecvStatus::OK);
    ASSERT_TRUE(r.received == len);
    ASSERT_TRUE(r.last_error == 0);
    ASSERT_TRUE(std::memcmp(buf, kBody, len) == 0);
}

TEST(a_silent_client_is_cut_off_at_the_bound)
{
    // The gateway POST hang: the body starts, then nothing but timeouts.
    const int steps[] = {5};
    FakePeer peer = {steps, 1U, 0U, kBody, 0U, 0U};
    char buf[64] = {};
    const BodyRecvResult r = PMWebUI::receiveExactly(sourceFor(&peer, 4U), buf, std::strlen(kBody));
    ASSERT_TRUE(r.status == BodyRecvStatus::TIMED_OUT);
    ASSERT_TRUE(r.received == 5U);
    ASSERT_TRUE(r.last_error == kTimeout);
    ASSERT_TRUE(peer.calls == 5U); // the data, then the 4th timeout ends it
}

TEST(the_timeout_count_restarts_when_data_arrives)
{
    // Three timeouts, data, three timeouts, data: never four in a row.
    const int steps[] = {kTimeout, kTimeout, kTimeout, 10, kTimeout, kTimeout, kTimeout, 100};
    FakePeer peer = {steps, sizeof(steps) / sizeof(steps[0]), 0U, kBody, 0U, 0U};
    char buf[64] = {};
    const size_t len = std::strlen(kBody);
    const BodyRecvResult r = PMWebUI::receiveExactly(sourceFor(&peer, 4U), buf, len);
    ASSERT_TRUE(r.status == BodyRecvStatus::OK);
    ASSERT_TRUE(r.received == len);
}

TEST(an_error_or_close_fails_at_once)
{
    const int closed[] = {5, kClosed};
    FakePeer peer = {closed, 2U, 0U, kBody, 0U, 0U};
    char buf[64] = {};
    BodyRecvResult r = PMWebUI::receiveExactly(sourceFor(&peer, 4U), buf, std::strlen(kBody));
    ASSERT_TRUE(r.status == BodyRecvStatus::FAILED);
    ASSERT_TRUE(r.received == 5U);
    ASSERT_TRUE(r.last_error == kClosed);

    const int failed[] = {kTimeout, kSockFail};
    FakePeer peer2 = {failed, 2U, 0U, kBody, 0U, 0U};
    r = PMWebUI::receiveExactly(sourceFor(&peer2, 4U), buf, std::strlen(kBody));
    ASSERT_TRUE(r.status == BodyRecvStatus::FAILED);
    ASSERT_TRUE(r.received == 0U);
    ASSERT_TRUE(r.last_error == kSockFail);
}

TEST(receive_some_returns_the_first_data_and_keeps_the_ota_bound)
{
    // OTA: one chunk per call, at most 12 timeouts in a row (11 retried, the 12th ends it).
    const int steps[] = {kTimeout, kTimeout, 3};
    FakePeer peer = {steps, 3U, 0U, kBody, 0U, 0U};
    char buf[64] = {};
    BodyRecvResult r = PMWebUI::receiveSome(sourceFor(&peer, 12U), buf, 32U);
    ASSERT_TRUE(r.status == BodyRecvStatus::OK);
    ASSERT_TRUE(r.received == 3U);

    FakePeer silent = {nullptr, 0U, 0U, kBody, 0U, 0U};
    r = PMWebUI::receiveSome(sourceFor(&silent, 12U), buf, 32U);
    ASSERT_TRUE(r.status == BodyRecvStatus::TIMED_OUT);
    ASSERT_TRUE(r.received == 0U);
    ASSERT_TRUE(silent.calls == 12U);
}

PM_HOST_TEST_MAIN()
