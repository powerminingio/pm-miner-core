#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Runtime-stability audit checks for critical callback and reconnect paths.

This suite is intentionally strict. A failing test means the code still contains
the audited stability risk.
"""

import pathlib
import re
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from source_text import ROOT_DIR, extract_function_body  # noqa: E402
SYSTEM_INIT = ROOT_DIR / "main" / "system_init.cpp"
STRATUM_CLIENT = ROOT_DIR / "components" / "pool" / "stratum_client.cpp"
POOL_TRANSPORT = ROOT_DIR / "components" / "pool" / "pool_transport.cpp"
WIFI_MANAGER = ROOT_DIR / "components" / "wifi" / "wifi_manager.cpp"


def extract_if_block(body: str, anchor: str) -> str:
    """Extract the first if-block immediately following an anchor string."""
    anchor_index = body.find(anchor)
    if anchor_index < 0:
        raise AssertionError(f"Anchor not found: {anchor}")

    if_index = body.find("if", anchor_index + len(anchor))
    if if_index < 0:
        raise AssertionError(f"No if-block found after anchor: {anchor}")

    brace_start = body.find("{", if_index)
    if brace_start < 0:
        raise AssertionError(f"If-block missing opening brace after anchor: {anchor}")

    depth = 0
    for idx in range(brace_start, len(body)):
        ch = body[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return body[brace_start + 1 : idx]

    raise AssertionError(f"Unbalanced braces in if-block after anchor: {anchor}")


class RuntimeStabilityAuditTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.system_init = SYSTEM_INIT.read_text(encoding="utf-8")
        cls.stratum_client = STRATUM_CLIENT.read_text(encoding="utf-8")
        cls.pool_transport = POOL_TRANSPORT.read_text(encoding="utf-8")
        cls.wifi_manager = WIFI_MANAGER.read_text(encoding="utf-8")

    def test_initial_handshake_failure_cleans_up_transport(self):
        # The shared transport runs the handshake: it calls IPoolProtocolSink::onLinkUp() and owns
        # the teardown.
        body = extract_function_body(
            self.pool_transport,
            "esp_err_t PoolTransport::open()",
        )
        failure_block = extract_if_block(body, "err = sink->onLinkUp();")

        # The receive task is already awake there, so teardown must go through
        # stopReceiverAndCloseLink(), never a bare closeLink() under the reader.
        self.assertIn(
            "stopReceiverAndCloseLink();",
            failure_block,
            msg=(
                "PoolTransport::open() leaves the link open when the protocol handshake "
                "fails. Socket/TLS teardown should happen before returning error."
            ),
        )

    def test_receive_loop_parks_instead_of_reconnecting(self):
        # Reconnecting is the pool supervisor's job alone. A receive loop that
        # reopened the link itself retried the same host every 5 s forever, with
        # no backoff and no failover.
        loop_body = extract_function_body(
            self.pool_transport,
            "void PoolTransport::receiveLoop()",
        )
        self.assertNotIn("openLink(", loop_body)
        self.assertNotIn("onLinkUp(", loop_body)
        self.assertNotIn("vTaskDelay", loop_body)
        self.assertIn("reportLinkLost(PoolLinkDownReason::TRANSPORT_ERROR);", loop_body)
        self.assertIn("reportLinkLost(PoolLinkDownReason::PEER_CLOSED);", loop_body)
        self.assertIn("fireLinkDownHook();", loop_body)

        # A pool-initiated reconnect runs on the receive task, so it must retarget the
        # transport and drop the link rather than waiting for that task to park.
        reconnect_body = extract_function_body(
            self.stratum_client,
            "void StratumClient::handleClientReconnect(const PMHelpers::JsonView &view,",
        )
        self.assertIn(
            "transport.redirect(",
            reconnect_body,
            msg="client.reconnect does not retarget the shared transport.",
        )
        self.assertIn(
            "transport.dropLink();",
            reconnect_body,
            msg=(
                "client.reconnect does not tear down the transport. Half-open reconnect "
                "state is a stability risk."
            ),
        )
        self.assertNotIn(
            "transport.close(",
            reconnect_body,
            msg=(
                "client.reconnect calls the parking close() from the receive task, which "
                "would stall for the full park timeout."
            ),
        )
        # The pool's wait is the supervisor's to honour; sleeping here would stall
        # the receive task for up to the pool's chosen wait.
        self.assertNotIn("vTaskDelay", reconnect_body)
        self.assertIn("PoolFailure::REDIRECT", reconnect_body)

    def test_transport_access_is_serialized_before_send_and_close(self):
        send_body = extract_function_body(
            self.pool_transport,
            "esp_err_t PoolTransport::sendv(const PoolIoVec *vecs, size_t count)",
        )
        close_body = extract_function_body(
            self.pool_transport,
            "void PoolTransport::closeLink()",
        )

        first_send_access = send_body.find("if (tls_handle_ == nullptr && socket_fd_ < 0)")
        self.assertGreaterEqual(first_send_access, 0, msg="sendv() transport branch missing")
        send_prefix = send_body[:first_send_access]
        self.assertRegex(
            send_prefix,
            re.compile(r"xSemaphoreTake\s*\(\s*io_mutex_"),
            msg=(
                "sendv() reaches tls_handle_/socket_fd_ without taking io_mutex_. "
                "Transport access is still unsynchronized."
            ),
        )

        first_close_access = close_body.find("if (tls_handle_ != nullptr)")
        self.assertGreaterEqual(first_close_access, 0, msg="closeLink() transport branch missing")
        close_prefix = close_body[:first_close_access]
        self.assertRegex(
            close_prefix,
            re.compile(r"xSemaphoreTake\s*\(\s*io_mutex_"),
            msg=(
                "closeLink() reaches tls_handle_/socket_fd_ without taking io_mutex_. "
                "Close path still races send/recv paths."
            ),
        )

    def test_wifi_reconnect_state_mutation_is_serialized(self):
        schedule_body = extract_function_body(
            self.wifi_manager,
            "void WiFiManager::scheduleReconnect(ReconnectAction action, uint32_t min_delay_ms)",
        )
        timer_body = extract_function_body(
            self.wifi_manager,
            "void WiFiManager::reconnectTimerCallback(TimerHandle_t timer)",
        )

        self.assertRegex(
            schedule_body,
            re.compile(r"(xSemaphoreTake|portENTER_CRITICAL)"),
            msg=(
                "scheduleReconnect() mutates reconnect state with no visible lock. "
                "Wi-Fi event and timer paths can race."
            ),
        )
        self.assertRegex(
            timer_body,
            re.compile(r"(xSemaphoreTake|portENTER_CRITICAL)"),
            msg=(
                "reconnectTimerCallback() mutates reconnect state with no visible lock. "
                "Timer and event paths can race."
            ),
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
