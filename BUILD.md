# Build guide

## 1. Prerequisites

- ESP-IDF **v6.1**, activated in the shell you work in, so that `python`, `idf.py` and `esptool` are on
  `PATH`. Every command in this repository's documents is run from that shell.

  | | Linux | Windows |
  | --- | --- | --- |
  | Location | `~/.espressif/v6.1/esp-idf` (Espressif Installation Manager) | `C:\esp\v6.1\esp-idf` |
  | Activate | `source ~/.espressif/tools/activate_idf_v6.1.sh` | `C:\esp\v6.1\esp-idf\export.ps1` |

  A plain git checkout of ESP-IDF is activated with its own `export.sh` or `export.ps1`.
- `PyYAML` in the ESP-IDF Python environment, which the installer adds. On Windows also
  `python -m pip install tzdata`: without it the build stops with "timezone catalog is empty".
- Linux: membership of the `dialout` group for the serial port. The port is `/dev/ttyACM0` on a board's
  native USB and `/dev/ttyUSB0` through a USB-UART bridge, where Windows has `COM3`.
- For the host tests: a C++ compiler, CMake and Ninja ([docs/TEST_PLAN.md](docs/TEST_PLAN.md)).

### Espressif's binary libraries

The first build downloads what ESP-IDF still misses. That includes Espressif's Wi-Fi, PHY, coexistence and
Bluetooth controller libraries: ESP-IDF fetches them from Espressif as binaries, under the Apache License
2.0, and Espressif does not publish their source. They are not part of this project or its GPL-3.0
licence. Every build prints this notice. If you pass on a built image, check the terms of both licences
yourself.

## 2. Boards

Board definitions are `boards/<name>.yaml`. `python tools/build_pipeline.py list` prints them, with what
each is built without. A display, LED, input, on-device UI or dashboard that this repository has no driver
for is left out; `pm_bitcube` therefore runs without its screen. Any other missing driver stops the build.

## 3. Build

```bash
python tools/build_pipeline.py <board>
```

This generates the board configuration into `components/core/generated/`, runs `idf.py build` into
`build_<board>/` with its own `sdkconfig` there, and writes the merged images.

Options:

- `--build-dir <dir>`: build somewhere other than `build_<board>`.
- `--extra-root <dir>`: lay another source root over this one. Its `boards/`, `components/` and
  `product.yaml` join the build. Build directories and the firmware version belong to the last root.
- `--mark-dirty`: end the firmware version in `-dirty` whatever git says.
- `--debug-inject`: test image with `POST /api/debug/inject`, built into `build_<board>_inject`.
  **Never ship it**: anyone on the network can trigger faults with it.
- `--production-test`, `--burn-in`: factory images. They need components this repository does not have, so
  they stop with an error unless an extra root brings them.

`components/core/generated/` is shared by every board and by the host tests. Right after
`build_pipeline.py` has built a board, the plain ESP-IDF flow works on its directory:

```bash
idf.py -B build_bitaxe_gamma -p /dev/ttyACM0 flash monitor
```

After building another board or running the host tests, build through `build_pipeline.py` again, never with
a bare `idf.py build`, or the image picks up the wrong board's configuration.

`build_<board>/sdkconfig` wins over the generated defaults. Delete it after changing a flag in the board
file, a Kconfig default or the ESP-IDF version.

## 4. Artefacts

In `build_<board>/`:

| File | Contents |
| --- | --- |
| `pm-miner.bin` | application image, for updates over the network |
| `<board>.bin` | full-flash image **with** the default settings |
| `<board>_no_nvs.hex` | full-flash image as Intel HEX **without** the settings region |
| `bootloader/bootloader.bin`, `partition_table/partition-table.bin`, `nvs.bin` | the parts |

The application is called `pm-miner.bin` on every board: renaming the CMake project would break the merge
step.

## 5. Flashing over USB

`<board>.bin` resets everything, settings included. `<board>_no_nvs.hex` keeps the settings.

```bash
python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 921600 write-flash 0x0 build_bitaxe_gamma/bitaxe_gamma.bin
python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 921600 write-flash 0x0 build_bitaxe_gamma/bitaxe_gamma_no_nvs.hex
```

esptool 5 (part of ESP-IDF 6.1) wants `write-flash`, not `write_flash`, and an address for every image, the
`.hex` included. Flashing over USB has no board lock: make sure the image is for the board on that port.

## 6. Updating over the network

`POST /api/ota` takes `pm-miner.bin` ([README.md](README.md#firmware-update)). The route exists when the
board file sets `web.enable_ota: true`. The bootloader and the partition table can only be changed over
USB. The design is in [DEVELOPER.md](DEVELOPER.md), section 6b.

### Board identity (`board.ota_id`)

Every build is stamped `<ota_id>@<git describe>`. The miner refuses an image whose board token is not its
own; there is no override. `board.ota_id` defaults to `board.name`, matches `[a-z0-9_]`, has at most 16
characters and is unique across boards. `pm_bitcube` uses `bitcube`, and `nerdqaxe++` uses `nerdqaxe_pp`
because `+` is not allowed.

### Rollback

A new image first runs on trial. It confirms itself after about a minute of clean running; otherwise the
next restart returns to the previous one. Confirmation never depends on the network. While an image is on
trial, another update is refused with 409.

`sdkconfig.defaults` sets `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`, and the build fails without it. The
option is in the bootloader, so a unit that came with another bootloader gets rollback only after a USB
flash.

### Pulled updates

A board with `board.release: true` can look for new releases itself, but only when the build names an
address to ask: `firmware_url` in the `product.yaml` of an extra root. This repository has none, so its
builds never update themselves.

## 7. Moving to a new ESP-IDF

1. Install it beside the old one and activate it.
2. Read its migration guides against the drivers and components used here. Check every `CONFIG_*` name in
   `sdkconfig.defaults` and `tools/build_pipeline.py`: a name that no longer exists is ignored without an
   error.
3. Delete every `build_*/sdkconfig` and build all boards: `python tools/run_tests.py --firmware`.
4. Bring the stubs in `test/stubs/` that mirror ESP-IDF values or signatures in step with the new headers.
5. Compare free internal memory after boot and during setup with the old version, and run the device checks
   in [docs/TEST_PLAN.md](docs/TEST_PLAN.md).
6. Update the version in this file, `AGENTS.md`, `DEVELOPER.md`, `README.md` and `THIRD_PARTY_NOTICES.md`.
