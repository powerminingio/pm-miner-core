# pm-miner-core

Open source firmware for ESP32-S3 Bitcoin miners, written in C++ on ESP-IDF. It drives the ASICs and
their voltage regulators, talks to the pool, keeps the board cool and safe, and serves a REST API. It is
the base of the firmware PowerMining ships on its own miners.

The project is inspired by [ESP-Miner](https://github.com/bitaxeorg/ESP-Miner), the firmware that opened
up home mining, and like it is published under the GPL-3.0.

- Build and flash: [BUILD.md](BUILD.md)
- Architecture and extension: [DEVELOPER.md](DEVELOPER.md)
- Setup over Wi-Fi hotspot and Bluetooth: [docs/PROVISIONING.md](docs/PROVISIONING.md)
- Every error condition and its remedy: [docs/ERROR_HANDLING.md](docs/ERROR_HANDLING.md)
- Testing: [docs/TEST_PLAN.md](docs/TEST_PLAN.md)
- Contributing: [CONTRIBUTING.md](CONTRIBUTING.md)

## Set your own payout address

**A miner that has not been configured mines for PowerMining, not for you.** The board files in `boards/`
come with a working pool and payout address, so a fresh unit hashes as soon as it is online. Set your own
pool user during setup, through the API, or in the board file before you build.

## Supported boards

Each board is one file in `boards/`. All of them use an ESP32-S3.

| Board | ASIC | Voltage regulator | Cooling | Display |
| --- | --- | --- | --- | --- |
| `pm_bitcube` (PowerMining Bitcube) | 1x Avalon A3197 | SiC450, USB-PD input through HUSB238A | PWM fan | not driven by this firmware |
| `bitaxe_gamma` | 1x BM1370 | TPS546D24A | EMC2101 | SSD1306, driver only |
| `nerdqaxe++` | 4x BM1370 | TPS53647 main rail and a switched auxiliary rail | TMP1075 and EMC2302 | ST7789, driver only |

`pm_bitcube` is tested on hardware. The other two are checked by building them.

## What it does

- Stratum V1, V1 over TLS (`stratum+ssl://`) and Stratum V2, with a primary and a fallback pool.
- Wi-Fi with automatic reconnect and roaming; setup through a hotspot or Bluetooth LE.
- Frequency and voltage control, with mining modes and automatic tuning on `pm_bitcube`.
- Thermal protection per zone, fan control, regulator and USB-PD supervision. A fault holds the hash
  power, and the miner resumes on its own when it is safe.
- Fault reporting with a remedy for each fault.
- Firmware update over the network, locked to the board, with automatic rollback.

## What it does not have

There is no web dashboard and no on-device user interface here. Those are part of PowerMining's own
products and are not open source. The REST API gives you everything such an interface needs, and another
repository can add one at build time without changing this one ([DEVELOPER.md](DEVELOPER.md), "Build a
product on this repository").

## Quick start

With ESP-IDF v6.1 installed and activated ([BUILD.md](BUILD.md) section 1):

```bash
python tools/build_pipeline.py bitaxe_gamma
python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 921600 write-flash 0x0 build_bitaxe_gamma/bitaxe_gamma.bin
```

Then set it up:

1. The miner opens the hotspot `PMMiner-XXXXXX` (`Bitcube-XXXXXX` on a Bitcube) and offers Bluetooth
   setup. An app that sets up ESP-Miner devices over Bluetooth also works here.
2. Without an app, join the hotspot and post the settings:

   ```bash
   curl http://192.168.4.1/api/gateway -H 'Content-Type: application/json' -d '{
     "wifi": {"ssid": "<your network>", "password": "<its password>"},
     "pool": {"url": "stratum+tcp://<pool>:3333", "username": "<your address>.<worker>", "password": "x"}}'
   ```
3. The miner tests the network, saves the settings, leaves the hotspot and starts mining.
   `curl http://<miner-ip>/api/status` shows how it is doing.

The hotspot opens by itself when no network is saved or the saved one keeps refusing the password. A 3 s
press of the GPIO0 button opens it on request; a 10 s press is a factory reset.

## REST API

There is no authentication. Keep the miner on a trusted LAN.

| Route | Purpose |
| --- | --- |
| `GET /api/gateway` | `status`, `config`, `metrics` and `schema_version` in one document |
| `POST /api/gateway` | Partial settings update (sections `wifi`, `time`, `pool`, `power_domain`, `mining`, `thermal`, `system`) |
| `GET /api/status` | The `status` object of `/api/gateway` |
| `GET /api/config`, `POST /api/config` | The `config` object; POST is the same as `POST /api/gateway` |
| `GET /api/metrics` | Current metrics |
| `GET /api/metrics/history` | Hashrate history, one value per minute for 24 h, cleared by a reboot |
| `GET /api/logs` | Recent log lines (empty while the log mirror is off) |
| `GET /api/faults`, `POST /api/faults` | Faults, history and boot counters; acknowledge a fault |
| `POST /api/actions` | Run a remedy: `{"action": "<verb>", "confirm": true}` |
| `GET /api/scoreboard` | The three best shares |
| `GET /api/wifi/scan` | Visible Wi-Fi networks (`?refresh=1` starts a new scan) |
| `GET /api/timezones`, `GET /api/timezone/suggest` | Timezone catalogue and detection |
| `GET /api/diagnostics/stacks` | Writes every task's stack low-water mark to the log |
| `POST /api/reboot` | Restart |
| `POST /api/ota[?factory_reset=1]` | Firmware update (when the board file sets `web.enable_ota: true`) |
| `POST /api/ota/pull`, `POST /api/ota/check` | Pulled updates; 404 in this repository's builds ([BUILD.md](BUILD.md) section 6) |

### Settings

`POST /api/gateway` takes a JSON body of up to 1024 bytes. Send only what changes. Everything is validated
first: one invalid field returns 400 and nothing is saved. A 500 means the hardware or a service refused a
valid value; the message lists the sections already applied, which stay applied. `config` reports the
allowed range of each field and what the board has.

No answer contains a password; `password_set` says whether one is saved. Leave `password` out to keep the
saved one. A new `wifi.ssid` without `password` is joined as an open network.

### Status and faults

`status.health` has the overall `state` (`ok`, `info`, `warning`, `error`, `critical`), `mining_halted`,
`halt_code` and `available_actions`. `status.faults` lists the outstanding faults, each with `code`,
`title`, `message`, `hint`, `severity` and `actions`. Every code is described in
[docs/ERROR_HANDLING.md](docs/ERROR_HANDLING.md).

`POST /api/faults` takes `{"acknowledge": "<code>"}` or `{"acknowledge": "all"}`. It returns 400 for an
unknown code and 409 when the fault cannot be dismissed yet.

`POST /api/actions` verbs: `reboot`, `retry_pool`, `restart_mining`, `reconnect_wifi`, `wifi_setup` and
`factory_reset`, which needs `"confirm": true`. An action the miner does not offer returns 404.

### Scoreboard

`GET /api/scoreboard` returns up to three entries, highest difficulty first, in the shape of ESP-Miner's
`/api/system/scoreboard` reduced to two fields:

```json
[{"difficulty":2540000000,"ntime":1789922455},{"difficulty":394060000,"ntime":1790873480}]
```

### Firmware update

```bash
curl --data-binary @build_bitaxe_gamma/pm-miner.bin -H 'Content-Type: application/octet-stream' http://<miner-ip>/api/ota
```

- The body is the bare application image, `pm-miner.bin`, never one of the merged images.
- The image must be built for the same board; another one is refused with 400.
- `?factory_reset=1` also erases the settings, Wi-Fi included.
- `200`: accepted, the miner restarts. `400`: image refused. `409`: the running image is still being
  verified, about a minute after an update. `500`: upload interrupted or flash write failed.
- An image that does not run cleanly for about a minute is rolled back at the next restart.

## Security

The API, the setup hotspot and Bluetooth setup have no authentication. Use the miner only on a trusted
network. The board lock and the rollback limit the damage of a wrong or broken image, but anyone who can
reach the miner can install firmware for its board.

## Licence

Copyright (c) 2026 PowerMining.io. Licensed under the GNU General Public License, version 3 only
([LICENSE](LICENSE)). Third-party software and the projects this firmware learned from are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

**Espressif's Wi-Fi and Bluetooth libraries are not open source.** ESP-IDF downloads them from Espressif as
binaries when you build (Wi-Fi, PHY, coexistence and Bluetooth controller), under the Apache License 2.0
and without source code. They are not part of this project or its GPL-3.0 licence, and this repository does
not contain them. If you pass on a built image, check the terms of both licences yourself.
