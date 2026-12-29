// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_pool_transport.cpp
 * @brief Host tests for PoolTransport link teardown, TLS send bound and failure mapping
 *
 * close() must not free the esp-tls context under a reader blocked in esp_tls_conn_read(): that
 * corrupts the heap. Only a parked reader may see the link freed; a reader that never parks gets
 * the link abandoned (leaked), never destroyed. A stalled TLS send gives up at the 10 s deadline
 * instead of spinning.
 *
 * The receive task never runs on the host: tests stand in for it with
 * PoolTransportTestAccess::setParked() and call its loop directly.
 */

#include "freertos/task.h"
#include "host_test.h"
#include "net_fake.h"
#include "pool/pool_transport.h"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace PMPool;
namespace net = test_stubs::net;

namespace PMPool
{
struct PoolTransportTestAccess
{
    static int readTls(PoolTransport &transport, uint8_t *dst, size_t space)
    {
        return transport.readTls(dst, space);
    }
    static void receiveLoop(PoolTransport &transport)
    {
        transport.receiveLoop();
    }
    static void setStopRequested(PoolTransport &transport, bool stop)
    {
        transport.stop_requested_ = stop;
    }
    /// Stand in for the receive task's parked flag (the task never runs on the host).
    static void setParked(PoolTransport &transport, bool parked)
    {
        transport.recv_parked_ = parked;
    }
};
} // namespace PMPool

namespace
{

class FakeSink : public IPoolProtocolSink
{
  public:
    esp_err_t onLinkUp() override
    {
        link_ups++;
        return link_up_result;
    }
    size_t onBytesReceived(uint8_t *, size_t len) override
    {
        return len;
    }
    size_t maxFrameBytes() const override
    {
        return 512U;
    }
    void onFramingOverflow() override
    {
    }
    void onLinkDown(PoolLinkDownReason reason) override
    {
        downs.push_back(reason);
    }

    esp_err_t link_up_result = ESP_OK;
    int link_ups = 0;
    std::vector<PoolLinkDownReason> downs;
};

PoolTransport &transport()
{
    return PoolTransport::instance();
}

std::string fdEvent(const char *what, int fd)
{
    return std::string(what) + ":" + std::to_string(fd);
}

uint32_t totalDelayMs()
{
    uint32_t total = 0U;
    for (TickType_t ticks : test_stubs::freertos::delayState().delays)
    {
        total += ticks;
    }
    return total;
}

/// Fresh fakes and an attached sink. The previous test's link is torn down first.
void setUp(FakeSink *sink, bool use_tls)
{
    PoolTransportTestAccess::setParked(transport(), true);
    (void)transport().close(PoolLinkDownReason::LOCAL_REQUEST);
    net::reset();
    test_stubs::freertos::resetTasks();
    test_stubs::freertos::resetDelays();
    resetHostTickCount();

    PoolTransportConfig config = {};
    std::snprintf(config.hostname, sizeof(config.hostname), "%s", "pool.example");
    config.port = 3333U;
    config.use_tls = use_tls;
    if (transport().attach(sink, config) != ESP_OK)
    {
        throw 1;
    }
}

void tearDown(FakeSink *sink)
{
    PoolTransportTestAccess::setParked(transport(), true);
    (void)transport().close(PoolLinkDownReason::LOCAL_REQUEST);
    transport().detach(sink);
    test_stubs::freertos::resetDelays();
}

/// After `polls` waits in waitForReceiverParked(), the reader parks.
void parkAfter(int polls)
{
    auto remaining = std::make_shared<int>(polls);
    test_stubs::freertos::delayState().on_delay = [remaining](TickType_t) {
        if (*remaining > 0)
        {
            (*remaining)--;
            if (*remaining == 0)
            {
                net::log("parked");
                PoolTransportTestAccess::setParked(transport(), true);
            }
        }
    };
}

PoolTransportStats stats()
{
    PoolTransportStats out = {};
    if (transport().getStats(&out) != ESP_OK)
    {
        throw 1;
    }
    return out;
}

} // namespace

TEST(tls_close_shuts_down_waits_for_park_then_destroys)
{
    FakeSink sink;
    setUp(&sink, true);
    ASSERT_EQ(transport().open(), ESP_OK);
    ASSERT_FALSE(transport().isParked()); // open() woke the receive task
    const int fd = 5;

    parkAfter(3);
    ASSERT_EQ(transport().close(PoolLinkDownReason::LOCAL_REQUEST), ESP_OK);

    const size_t shut = net::indexOf(fdEvent("shutdown", fd));
    const size_t parked = net::indexOf("parked");
    const size_t destroyed = net::indexOf("tls_destroy");
    ASSERT_TRUE(shut != SIZE_MAX);
    ASSERT_TRUE(parked != SIZE_MAX);
    ASSERT_TRUE(destroyed != SIZE_MAX);
    ASSERT_TRUE(shut < parked);
    ASSERT_TRUE(parked < destroyed);
    ASSERT_FALSE(transport().isLinkUp());
    ASSERT_EQ(sink.downs.size(), 1U);
    ASSERT_TRUE(sink.downs[0] == PoolLinkDownReason::LOCAL_REQUEST);
    tearDown(&sink);
}

TEST(reader_that_never_parks_gets_the_link_abandoned_not_freed)
{
    FakeSink sink;
    setUp(&sink, true);
    ASSERT_EQ(transport().open(), ESP_OK);

    ASSERT_EQ(transport().close(PoolLinkDownReason::LOCAL_REQUEST), ESP_OK);

    ASSERT_EQ(net::count("tls_destroy"), 0U);
    ASSERT_EQ(net::count(fdEvent("shutdown", 5)), 1U);
    ASSERT_FALSE(transport().isLinkUp()); // forgotten, so nothing touches it again
    ASSERT_TRUE(totalDelayMs() >= kSocketRecvTimeoutMs); // waited a full socket timeout
    tearDown(&sink);
}

TEST(handshake_failure_tears_down_through_the_same_park_wait)
{
    FakeSink sink;
    sink.link_up_result = ESP_FAIL;
    setUp(&sink, true);
    parkAfter(2);

    ASSERT_EQ(transport().open(), ESP_FAIL);

    ASSERT_TRUE(net::indexOf(fdEvent("shutdown", 5)) < net::indexOf("tls_destroy"));
    ASSERT_TRUE(net::indexOf("parked") < net::indexOf("tls_destroy"));
    ASSERT_FALSE(transport().isLinkUp());
    ASSERT_TRUE(transport().lastOpenFailure().kind == PoolFailure::PROTOCOL);
    tearDown(&sink);
}

TEST(drop_link_under_an_active_reader_only_shuts_the_socket_down)
{
    FakeSink sink;
    setUp(&sink, true);
    ASSERT_EQ(transport().open(), ESP_OK);

    transport().dropLink();
    ASSERT_EQ(net::count(fdEvent("shutdown", 5)), 1U);
    ASSERT_EQ(net::count("tls_destroy"), 0U);
    ASSERT_TRUE(transport().isLinkUp()); // the reader frees it on its error path

    PoolTransportTestAccess::setParked(transport(), true);
    transport().dropLink();
    ASSERT_EQ(net::count("tls_destroy"), 1U);
    ASSERT_FALSE(transport().isLinkUp());
    tearDown(&sink);
}

TEST(read_after_a_stop_request_never_enters_mbedtls)
{
    FakeSink sink;
    setUp(&sink, true);
    ASSERT_EQ(transport().open(), ESP_OK);
    uint8_t buffer[64] = {};

    PoolTransportTestAccess::setStopRequested(transport(), true);
    ASSERT_EQ(PoolTransportTestAccess::readTls(transport(), buffer, sizeof(buffer)),
              ESP_TLS_ERR_SSL_WANT_READ);
    ASSERT_EQ(net::count("tls_read"), 0U);

    PoolTransportTestAccess::setStopRequested(transport(), false);
    net::state().tls_read_results.push_back(10);
    ASSERT_EQ(PoolTransportTestAccess::readTls(transport(), buffer, sizeof(buffer)), 10);
    ASSERT_EQ(net::count("tls_read"), 1U);
    tearDown(&sink);
}

TEST(read_with_nothing_on_the_socket_does_not_enter_mbedtls)
{
    FakeSink sink;
    setUp(&sink, true);
    ASSERT_EQ(transport().open(), ESP_OK);
    uint8_t buffer[64] = {};
    net::state().select_results.push_back(0); // poll timed out
    ASSERT_EQ(PoolTransportTestAccess::readTls(transport(), buffer, sizeof(buffer)),
              ESP_TLS_ERR_SSL_WANT_READ);
    ASSERT_EQ(net::count("tls_read"), 0U);
    tearDown(&sink);
}

TEST(stalled_tls_send_gives_up_at_the_ten_second_deadline)
{
    FakeSink sink;
    setUp(&sink, true);
    ASSERT_EQ(transport().open(), ESP_OK);
    for (int i = 0; i < 1000; i++)
    {
        net::state().tls_write_results.push_back(ESP_TLS_ERR_SSL_WANT_WRITE);
    }
    const TickType_t start = xTaskGetTickCount();
    const char payload[] = "{\"id\":1}\n";
    ASSERT_EQ(transport().send(payload, sizeof(payload) - 1U), ESP_FAIL);
    const TickType_t elapsed = xTaskGetTickCount() - start;
    ASSERT_TRUE(elapsed >= kConnectTimeoutMs);
    ASSERT_TRUE(elapsed < kConnectTimeoutMs + 200U);
    ASSERT_EQ(stats().transport_error_count, 1U);
    tearDown(&sink);
}

TEST(tls_want_write_retries_the_same_buffer_until_it_moves)
{
    FakeSink sink;
    setUp(&sink, true);
    ASSERT_EQ(transport().open(), ESP_OK);
    const char payload[] = "{\"id\":2}\n";
    const size_t len = sizeof(payload) - 1U;
    net::state().tls_write_results = {ESP_TLS_ERR_SSL_WANT_WRITE, ESP_TLS_ERR_SSL_WANT_READ,
                                      static_cast<ssize_t>(len)};
    ASSERT_EQ(transport().send(payload, len), ESP_OK);
    ASSERT_EQ(net::count("tls_write"), 3U);
    ASSERT_EQ(stats().bytes_sent, static_cast<uint64_t>(len));
    tearDown(&sink);
}

TEST(tls_connect_failures_map_to_dns_connect_and_tls)
{
    struct Case
    {
        esp_err_t last_error;
        int flags;
        PoolFailure kind;
    };
    const Case cases[] = {
        {ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME, 0, PoolFailure::DNS},
        {ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST, 0, PoolFailure::CONNECT},
        {ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT, 0, PoolFailure::CONNECT},
        {ESP_ERR_ESP_TLS_TCP_CLOSED_FIN, 0, PoolFailure::CONNECT},
        {ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED, 8, PoolFailure::TLS},
    };
    for (const Case &c : cases)
    {
        FakeSink sink;
        setUp(&sink, true);
        net::state().conn_new_result = -1;
        net::state().last_error = c.last_error;
        net::state().tls_flags = c.flags;
        ASSERT_EQ(transport().open(), ESP_FAIL);
        const PoolFailureInfo failure = transport().lastOpenFailure();
        ASSERT_TRUE(failure.kind == c.kind);
        ASSERT_EQ(net::count("tls_destroy"), 1U); // nobody reads a link that never came up
        ASSERT_EQ(stats().transport_error_count, 1U);
        if (c.kind == PoolFailure::DNS)
        {
            ASSERT_STREQ(failure.detail, "pool.example");
        }
        if (c.flags != 0)
        {
            ASSERT_STREQ(failure.detail, "certificate rejected (flags 0x8)");
        }
        tearDown(&sink);
    }
}

TEST(tcp_dns_failure_is_reported_as_dns)
{
    FakeSink sink;
    setUp(&sink, false);
    net::state().getaddrinfo_result = 202;
    ASSERT_EQ(transport().open(), ESP_ERR_NOT_FOUND);
    ASSERT_TRUE(transport().lastOpenFailure().kind == PoolFailure::DNS);
    ASSERT_EQ(stats().transport_error_count, 1U);
    tearDown(&sink);
}

TEST(tcp_connect_timeout_is_reported_as_connect)
{
    FakeSink sink;
    setUp(&sink, false);
    net::state().connect_errno = EINPROGRESS;
    net::state().select_results.push_back(0); // nothing within the deadline
    ASSERT_EQ(transport().open(), ESP_FAIL);
    const PoolFailureInfo failure = transport().lastOpenFailure();
    ASSERT_TRUE(failure.kind == PoolFailure::CONNECT);
    ASSERT_STREQ(failure.detail, "no answer within 10 s");
    ASSERT_EQ(net::count("close:5"), 1U);
    tearDown(&sink);
}

TEST(peer_close_counts_a_disconnect_and_reports_peer_closed)
{
    FakeSink sink;
    setUp(&sink, false);
    ASSERT_EQ(transport().open(), ESP_OK);
    net::state().recv_results.push_back(0);

    PoolTransportTestAccess::receiveLoop(transport());

    ASSERT_FALSE(transport().isLinkUp());
    ASSERT_EQ(net::count("close:5"), 1U);
    ASSERT_EQ(stats().disconnect_count, 1U);
    ASSERT_EQ(sink.downs.size(), 1U);
    ASSERT_TRUE(sink.downs[0] == PoolLinkDownReason::PEER_CLOSED);
    tearDown(&sink);
}

TEST(tcp_receive_error_reports_a_transport_error)
{
    FakeSink sink;
    setUp(&sink, false);
    ASSERT_EQ(transport().open(), ESP_OK);
    net::state().recv_results.push_back(-1);
    net::state().recv_errno = ECONNRESET;

    PoolTransportTestAccess::receiveLoop(transport());

    ASSERT_FALSE(transport().isLinkUp());
    ASSERT_EQ(stats().transport_error_count, 1U);
    ASSERT_EQ(sink.downs.size(), 1U);
    ASSERT_TRUE(sink.downs[0] == PoolLinkDownReason::TRANSPORT_ERROR);
    tearDown(&sink);
}

TEST(tcp_receive_timeout_keeps_reading)
{
    FakeSink sink;
    setUp(&sink, false);
    ASSERT_EQ(transport().open(), ESP_OK);
    net::state().recv_results = {-1, 12, 0}; // EAGAIN (SO_RCVTIMEO), data, then peer close

    PoolTransportTestAccess::receiveLoop(transport());

    ASSERT_EQ(net::count("recv"), 3U);
    ASSERT_EQ(stats().bytes_received, 12U);
    ASSERT_TRUE(sink.downs[0] == PoolLinkDownReason::PEER_CLOSED);
    tearDown(&sink);
}

TEST(every_client_composes_in_the_one_transmit_staging_buffer)
{
    ASSERT_TRUE(transport().txStagingReady());
    void *const first = transport().acquireTxStaging(1000U);
    ASSERT_TRUE(first != nullptr);
    transport().releaseTxStaging();

    void *const second = transport().acquireTxStaging(1000U);
    ASSERT_TRUE(second == first);
    transport().releaseTxStaging();
}

PM_HOST_TEST_MAIN()
