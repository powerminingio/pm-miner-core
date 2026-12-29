# Provisioning: setup hotspot and BLE setup

How a miner without working Wi-Fi gets set up. There are two ways in, and they run together: an
open **setup hotspot** (SoftAP) whose setup page a phone opens from the screen's QR code or the
typed address, and a **BLE setup service** that speaks the ESP-Miner GATT contract, so provisioning
apps written for ESP-Miner work unchanged. When the hotspot opens and how Wi-Fi recovers
around it is `WiFiManager` / `WifiRecoveryPolicy` (DEVELOPER.md §6, rules in
[ERROR_HANDLING.md](ERROR_HANDLING.md), Wi-Fi); this document covers the two setup channels.

The setup page itself is not part of this repository. Without a page handler
(`HttpServer::setPageHandler()`) the hotspot serves the REST API only: set the miner up over BLE, or
post the settings to `http://192.168.4.1/api/gateway`.

## Setup hotspot (SoftAP)

- When it opens: no SSID configured, repeated auth/handshake or security-mode failures, or new
  credentials that never connect with no previous verified set (DEVELOPER.md §6). From the hotspot
  the stored credentials are retried every 120 s while no phone or BLE central is connected.
- On request (`WiFiManager::openSetupHotspot`): the GPIO0 3 s press
  (`long_press_action: WifiSetup`) or the `wifi_setup` action. The policy closes it after 10 min idle
  or 30 min in total.
- Open network `<wifi.ap_ssid_prefix>-XXXXXX` (last three STA MAC bytes): `Bitcube-XXXXXX` on
  Bitcube boards, otherwise `PMMiner-XXXXXX`. The same string is the BLE advertised name and the
  on-screen QR.
- Settings page at `http://192.168.4.1/config`. `WiFiManager::getProvisioningQrPayload()` gives a
  screen first a Wi-Fi QR code to join the hotspot, then one with the settings address. While the
  hotspot is up, `/` and the old `/settings` path redirect to `/config`
  (`components/http_api/setup_page_routes.cpp`, host-tested); everything else under `/*` is the setup page and its assets.
- No captive portal (below).
- One background network scan as the hotspot opens, before a phone joins.
- Credentials entered in the portal stay in RAM until a test join works; then the hotspot closes.

## No captive portal

The hotspot runs no DNS server, answers no OS connectivity probe and redirects no foreign host.
A phone opens a captive portal's sign-in sheet only for a portal it trusts, which takes a
certificate an offline local hotspot cannot have, so it does not work on current devices. RFC 8908
(DHCP option 114) needs HTTPS with a publicly trusted certificate too. The phone reaches the page
through the screen's QR codes or the typed `http://192.168.4.1/config`, and may report the
network as having no internet meanwhile. Provisioning state is a flag read on `WiFiManager`,
never a gateway JSON build.

Manual check on hardware: join `Bitcube-XXXXXX` / `PMMiner-XXXXXX` from a phone with the screen's
QR code, open `/config` (the screen's second QR), scan, save credentials, and confirm the AP closes
after the successful STA test.

Wi-Fi scan while the hotspot is up: `GET /api/wifi/scan` answers from a cache
(`"scanning"`, `"age_s"`, `"networks"`), `?refresh=1` starts a background scan
(`WiFiManager::requestNetworkScan`, at most every 10 s), and a setup page polls while
`scanning` is true. A blocking scan would hold the single httpd task for seconds while the radio
leaves the hotspot channel, right as the setup page opens.

Known limitations:
- Android resolves its probe hosts over plain DNS even with **Private DNS** on, so detection
  works; afterwards the browser may resolve names elsewhere, which is why every link and
  `Location` uses the IP.
- **HTTPS** probes cannot be answered (no certificate); port 443 is closed so they fail at
  once with a reset, and the HTTP probe's redirect decides.
- Android with the `DNS_PROBE_PRIVATE_IP_NO_INTERNET` flag marks a
  network "no internet" as soon as its probe host resolves to a private address, without
  sending the HTTP probe: it stays connected but shows no sign-in page. Users open setup from
  the second QR the screen shows once a phone joins.
- `CONFIG_LWIP_TCP_ACCEPTMBOX_SIZE` must stay well above 6: lwIP resets a new connection when
  its accept mailbox is full, and phones open more than 6 at once.

Setup hotspot security: the hotspot is open and the setup page is plain HTTP. For the EU
(RED delegated act 2022/30, EN 18031-1) this is the exception for credentials exchanged while
establishing a connection with a limited time window: the hotspot exists only to set up the
miner, and it closes when setup succeeds (an on-request one also after 10 min idle / 30 min).

## BLE setup service (`components/bluetooth`)

An ESP-Miner-compatible GATT provisioning service. The protocol was created by
[WantClue](https://github.com/WantClue) and adopted by ESP-Miner in
[PR #1827](https://github.com/bitaxeorg/ESP-Miner/pull/1827); credits are in
[THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md). The point is drop-in client
compatibility: an app that provisions ESP-Miner devices must provision PM-Miner devices with no
changes, so the UUIDs, properties, user-description strings, length limits, command verbs and status
strings are replicated exactly.

| Piece | Value |
|-------|-------|
| Service | `4fafc201-1fb5-459e-8fcc-c5c9c331914b` (primary, advertised in the scan response) |
| Characteristics | `beb5483e-36e1-4688-b7f5-ea07361b26a8` + ordinal 0..7 |
| Order | wifi ssid, wifi password, pool url, pool port, pool user, pool password, status, command |
| Properties | read / write / write-no-response, except status which is read / notify |
| Limits (bytes) | 32, 64, 80, 5, 80, 64, — , 16 |
| Commands | `APPLY`, `RESTART`, `STATUS` |
| Status values | `READY`, `PENDING_APPLY`, `APPLIED_RESTART_REQUIRED`, `RESTARTING`, `READY_AP_0/1`, `ERROR_*` |

### Wi-Fi scan characteristics

Two PM-specific characteristics sit in the same service and list visible Wi-Fi networks, so a
browser app can offer them instead of a typed SSID (`setup_ble_service.cpp`,
`setup_ble_protocol.cpp`). They are additive: nothing above changes, and
a client treats `NotFoundError` on `…6d00` as "no scan" (ESP-Miner, older PM builds), so no
version negotiation is needed. The browser cannot list SSIDs itself, and `GET /api/wifi/scan`
means joining the hotspot (and is plain `http://` under an HTTPS page), so the list has to
come over BLE.

| UUID | Name | Access |
| --- | --- | --- |
| `6a6a30b6-bfdb-48c8-a7ae-97d6d2a66d00` | `SCAN_CONTROL` | read / write / notify |
| `6a6a30b6-bfdb-48c8-a7ae-97d6d2a66d01` | `SCAN_RESULT` | read / write |

They live inside the existing service, not a new one: Web Bluetooth grants access per service, and
anything not named in `filters.services` / `optionalServices` at `requestDevice()` time throws
`SecurityError`. They do not extend upstream's `beb5483e-…` base either, which is shared with
ESP-Miner and would collide at `…26b0` if upstream adds a ninth characteristic.

**`SCAN_CONTROL`.** Write `SCAN` to call `WiFiManager::requestNetworkScan()`; any other value is a
no-op. It goes through the same 10 s throttle as `GET /api/wifi/scan?refresh=1`, and there is no
other scan trigger. Read / notify is a CSV state line `state,count,age_s`:

| state | meaning |
| --- | --- |
| `IDLE` | no scan has completed this boot |
| `SCANNING` | a scan is running; `count` is the previous result, still readable |
| `DONE` | `count` entries available, `age_s` seconds old |
| `THROTTLED` | refused (`ESP_ERR_NOT_FINISHED`, or anyone is on the hotspot); the cache still answers |
| `UNAVAILABLE` | Wi-Fi is down (`ESP_ERR_INVALID_STATE`) or any other `requestNetworkScan()` error |

`age_s` is `-` when nothing has completed. A `SCAN` refused while a scan is already running reports
`SCANNING`, since `DONE` follows anyway; `THROTTLED` / `UNAVAILABLE` stay until the scan view next
changes. The supervisor polls the cache every 500 ms and notifies when the state, the count or the
result changes (a growing `age_s` alone does not), so `SCAN` → `SCANNING` → `DONE` arrive as
notifications and the client never polls (about 4.8 s for a scan with a BLE central connected;
2.8 s with BLE down). The upstream `STATUS` characteristic is not used for this: it carries the
setup state machine.

**`SCAN_RESULT`.** Write one byte: the index to read from. Read returns the entries from that
index, **capped at 480 bytes**, one per line, separated by `\n` with no trailing newline:

```
<rssi>,<auth_mode>,<channel>,<ssid>
```

- `ssid` is last and unescaped, so split on the first three commas only. SSIDs are raw bytes (any
  UTF-8, not NUL-terminated on the wire); the client decodes them. `auth_mode` is the numeric
  `wifi_auth_mode_t` (0 = open).
- A page holds whole lines only; 16 worst-case entries (`kMaxScannedNetworks`, 32-byte SSIDs) take
  two pages. An empty read means the index is past the end. The written index is clamped against
  the live count.
- Hidden networks (empty SSID) and SSIDs containing `\n` or `\r` are skipped device-side. The
  written index and the `count` on the control line count only the entries that are sent, so
  `index += lines received` pages correctly.
- Long reads are consistent: a read at offset 0 builds the page from the live cache into a
  snapshot, and the blob reads that follow (`ctxt->offset > 0`) serve that same snapshot, so a scan
  that finishes mid-read cannot hand the client halves of two pages.
- Reads rather than notifications for the payload: notifications cap at `ATT_MTU − 3` with no
  reassembly and Web Bluetooth does not expose the negotiated MTU, while `readValue()` long-reads
  up to GATT's 512-byte attribute maximum. 16 networks at ~40 bytes each is ~640 bytes, over that
  limit, hence paging from a written index; in practice one or two reads.

A scan takes the radio off the hotspot channel for its length, and a laptop on the hotspot can lose
the AP, whether the scan came from BLE or from `GET /api/wifi/scan?refresh=1`. So
`SCAN` is refused (`THROTTLED`) while anyone is on the hotspot, and the supervisor drops the BLE
client then anyway (one person provisions at a time).
The DRAM cost is two characteristic definitions and a small response buffer; the scan cache lives
in PSRAM. `test/test_setup_ble_protocol.cpp` covers the formatting, the 480-byte cap, index past
the end, an SSID with a comma and a hidden SSID being skipped.

Two things deliberately differ from upstream:

- **Advertised name.** PM-Miner advertises `Bitcube-XXXXXX` (Bitcube boards) or `PMMiner-XXXXXX`, the
  string `WiFiManager` already built for the SoftAP SSID and the on-screen QR, not `Bitaxe-XXXX`. Discovery by service UUID is
  unaffected; discovery by a literal `Bitaxe` name prefix will not find the device. Upstream's own
  reference client (`WantClue/gatt-ble-py`) defaults to yet another prefix and falls back to the
  service UUID, so name filtering was never dependable here.
- **Pool storage.** ESP-Miner keeps `stratumURL` (bare host), `stratumPort` and `stratumTLS` as
  separate JSON members; PM-Miner persists one flat `pool_url` of the form
  `stratum+tcp://host:port`. `setup_ble_protocol.cpp` translates: `splitPoolUrl()` on load,
  `applyPoolUrlWrite()` + `composePoolUrl()` on APPLY. A written scheme sets or clears TLS, a `/path`
  suffix is dropped, and an embedded `:port` applies unless the client also wrote the pool port
  characteristic — all matching upstream `setup_ble_apply_pool_url()`. Because PM-Miner hands the
  parsed port straight to the socket, a recomposed URL with no port is rejected with
  `ERROR_INVALID_POOL_PORT` rather than persisted.

One consequence of keeping upstream's byte limits: the Wi-Fi password and pool password
characteristics accept 64 bytes, but `PMCore::isValidWiFiPassword` / `isValidPoolPassword` cap at 63
(WPA2 ASCII, and PM-Miner's own `kMaxPasswordLength`). A 64-byte value therefore stages fine and is
rejected at APPLY with `ERROR_INVALID_WIFI_PASSWORD` / `ERROR_INVALID_POOL_PASSWORD`. Narrowing the
characteristic instead would break the wire contract, so the check stays at APPLY.

Structure: `setup_ble_protocol.{h,cpp}` holds the wire semantics with no NimBLE and no
ConfigManager (host-tested by `test/test_setup_ble_protocol.cpp`); `setup_ble_service.{h,cpp}` is the
NimBLE glue, NVS persistence and lifecycle, with the NimBLE body guarded on `CONFIG_BT_NIMBLE_ENABLED`.

Lifecycle: `initialize()` only resolves `WiFiManager`; `start()` creates the static
`setup_ble_sup` task, which polls every 500 ms. The radio comes up once
`isProvisioningAPActive()` has held for 5 s with nobody on the hotspot, and is torn down on
`hasIP()` or when the hotspot closes. Every hotspot (first setup, fallback, on request) gets one
attempt; a failed start keeps BLE off until that hotspot closes. Before starting, the supervisor
waits up to 30 s for 40 KB of internal free: after a fallback, the gateway's `NetworkServicesStarter`
stops `timezone_svc`, and every service a `GatewayExtension` started, as the hotspot opens
(`WiFiManager::setSetupHotspotListener`), and their stacks take a moment to come back.
The grace period is load-bearing, not cosmetic — `web_ui` starts right after `wifi`, so httpd has
already claimed its contiguous internal-DRAM block before NimBLE asks for anything.
A `RESTART` command sets a flag the supervisor acts on, so the GATT write response and the status
notification reach the client before the reboot; the reboot then runs the coordinated quiesce
(`PMCore::runCoordinatedQuiesce`, with that 500 ms as its reply grace). The same 500 ms tick refreshes the scan view
(notifying scan control on a change) and applies the hotspot rule: with nobody on the hotspot it
advertises at 150-200 ms; with anyone on it, it stops advertising and terminates a connected
central, and refuses `SCAN` (coexistence starves the SoftAP link otherwise). The
NimBLE host task stack is 5120 bytes (`CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE`; IDF's 4096 leaves
too little free).

Enablement is per board (`bluetooth.enabled` in `boards/*.yaml`), which emits the NimBLE Kconfig
into the generated sdkconfig. The stale-build-dir trap (BUILD.md) applies: delete `build_<board>/sdkconfig`
after flipping the flag or BT silently stays off.

Cost: ~193 KB of app image, ~21 KB of static DIRAM, plus ~28.5 KB the controller takes from the
internal heap at radio start. Measure provisioning before enabling BLE on another board
(`GET /api/diagnostics/stacks`, and the heap lines in the log). To keep the floor down, the NimBLE
**host** heap is placed in PSRAM (`CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL`), central and observer
roles are compiled out, scanning and the scan-duplicate cache are disabled, and
`BT_CTRL_BLE_MAX_ACT` is cut from 6 to 2 (1 adv + 1 connection). The controller's own buffers cannot
move to PSRAM.

The service is unauthenticated, exactly like the open provisioning SoftAP and the web UI it sits
alongside, and it is only reachable while the device is in setup mode.

## Shared constraints

The hotspot and BLE share one radio and the tightest internal-DRAM budget in the product. These
hold together, and breaking any one breaks provisioning ([AGENTS.md](../AGENTS.md), Runtime rules):
- no BLE airtime while anyone is on the hotspot, and never NimBLE's default advertising interval;
- no custom active scan dwell times when BT is enabled (`applyScanTiming()` in
  `components/wifi/wifi_scan_cache.cpp`);
- no service that needs internet holds a stack while a setup hotspot is open;
- httpd send/recv timeouts of 15 s, because coexistence can stall the SoftAP link past 5 s.

httpd needs one contiguous 10,240-byte internal block during SoftAP provisioning.

## Testing

Host tests: `setup_page_routes_tests`, `setup_ble_protocol_tests`, `wifi_credential_store_tests`,
`wifi_recovery_policy_tests` and `provisioning_identity_tests` (the `<prefix>-XXXXXX` name and the
setup QR). On a device, follow [TEST_PLAN.md](TEST_PLAN.md), Provisioning.
