// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file setup_ble_service.h
 * @brief ESP-Miner-compatible BLE setup service
 *
 * Exposes the same GATT service an ESP-Miner device exposes (upstream
 * PR #1827), so a desktop or mobile provisioning app written against
 * ESP-Miner configures a PM-Miner device with no changes:
 *
 *   service  4fafc201-1fb5-459e-8fcc-c5c9c331914b
 *   chars    beb5483e-36e1-4688-b7f5-ea07361b26a8 .. ..af
 *            (wifi ssid, wifi password, pool url, pool port, pool user,
 *             pool password, status, command)
 *
 * plus two PM-specific characteristics in the same service that list visible
 * Wi-Fi networks (docs/PROVISIONING.md, Wi-Fi scan characteristics):
 *
 *            6a6a30b6-bfdb-48c8-a7ae-97d6d2a66d00  scan control (read/write/notify)
 *            6a6a30b6-bfdb-48c8-a7ae-97d6d2a66d01  scan result  (read/write)
 *
 * The advertised local name is PM-Miner's own provisioning identity
 * (<wifi.ap_ssid_prefix>-XXXXXX: Bitcube-XXXXXX on Bitcube boards, PMMiner-XXXXXX
 * elsewhere; identical to the SoftAP SSID and the on-screen QR) rather than
 * upstream's Bitaxe-XXXX. Discovery by service UUID -- which is carried in
 * the scan response exactly as upstream does it -- is unaffected.
 *
 * The service is only live while the device is in setup mode: it starts a few
 * seconds after a setup hotspot comes up (first setup, a fallback after the
 * saved network failed, or one opened on request) and is torn down as soon as
 * Wi-Fi connects. Each hotspot gets its own attempt. While anyone is on the
 * hotspot it does not advertise and drops a connected setup app: one person
 * provisions at a time.
 *
 * Based on ESP-Miner's main/setup_ble.c by WantClue (https://github.com/bitaxeorg/ESP-Miner, pull
 * request #1827, GPL-3.0), rewritten in C++ and extended. See THIRD_PARTY_NOTICES.md section 6.1.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "bluetooth/setup_ble_protocol.h"
#include "core/component_registry.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace PMWifi
{
class WiFiManager;
}

// Forward declared at global scope so the NimBLE signatures below match the
// host stack exactly without pulling NimBLE headers into this header. They must
// all be declared here: naming an undeclared struct inside the namespace below
// would implicitly declare a distinct PMBluetooth:: type instead.
struct ble_gatt_access_ctxt;
struct ble_gap_event;
struct ble_gatt_svc_def;

namespace PMBluetooth
{

/// Supervisor poll period.
static constexpr uint32_t SETUP_BLE_POLL_INTERVAL_MS = 500U;

/// How long the provisioning AP must stay up before the radio is brought up. Deliberately later
/// than the web server start so httpd has already claimed its contiguous internal-DRAM block.
static constexpr uint32_t SETUP_BLE_START_GRACE_MS = 5000U;

/// Delay between acknowledging a RESTART command and rebooting, so the GATT
/// write response and the status notification reach the client first.
static constexpr uint32_t SETUP_BLE_RESTART_DELAY_MS = 500U;

/// Advertising interval, used only while nobody is on the hotspot (with someone
/// on it the service does not advertise at all). Still 3-6x slower than
/// NimBLE's 30-60 ms default for a connectable advertiser, which starved the
/// SoftAP link through Wi-Fi/BT coexistence.
static constexpr uint32_t SETUP_BLE_ADV_INTERVAL_MIN_MS = 150U;
static constexpr uint32_t SETUP_BLE_ADV_INTERVAL_MAX_MS = 200U;

/// Internal DRAM the radio needs before it is started: the controller takes ~28.5 KB and the host
/// task its stack, plus margin. After a fallback the online-only services are still giving theirs
/// back, so the supervisor waits for this much, up to SETUP_BLE_MEMORY_WAIT_MS.
static constexpr size_t SETUP_BLE_MIN_INTERNAL_FREE = 40U * 1024U;
static constexpr uint32_t SETUP_BLE_MEMORY_WAIT_MS = 30000U;

/**
 * @brief BLE provisioning service component
 *
 * Registered under component type "bluetooth". initialize() only resolves
 * dependencies; the radio is not touched until the supervisor observes the
 * provisioning AP.
 */
class SetupBleService : public PMCore::IComponent
{
  public:
    SetupBleService() = default;
    ~SetupBleService() override = default;

    /**
     * @brief Hand over the Wi-Fi manager (the composition root, before initialize())
     *
     * Unbound (nullptr), initialize() fails with ESP_ERR_INVALID_STATE.
     */
    void bind(PMWifi::WiFiManager *wifi)
    {
        wifi_ = wifi;
    }

    // IComponent interface
    const char *getName() const override
    {
        return "setup_ble";
    }
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override
    {
        return ble_started_;
    }

  private:
    // ===== Supervisor =====
    static void supervisorTask(void *arg);
    void runSupervisor();
    void serviceSupervisorTick();

    // ===== Radio lifecycle =====
    esp_err_t startBle();
    void stopBle();
    void setWifiForBleRadio(bool active);
    void buildDeviceName(char *buf, size_t buf_len) const;

    // ===== NimBLE host callbacks (static, dispatched through instance_) =====
    /// Builds the GATT tables. Defined only when NimBLE is enabled; kept a
    /// member so the callbacks it references can stay private.
    static const struct ble_gatt_svc_def *serviceDefinition();
    static int gattAccessCb(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg);
    static int descriptorAccessCb(uint16_t conn_handle, uint16_t attr_handle,
                                  struct ble_gatt_access_ctxt *ctxt, void *arg);
    static int scanAccessCb(uint16_t conn_handle, uint16_t attr_handle,
                            struct ble_gatt_access_ctxt *ctxt, void *arg);
    static int gapEventCb(struct ble_gap_event *event, void *arg);
    static bool centralConnectedQuery(void *ctx);
    static void onHostSync();
    static void hostTask(void *param);
    void advertise();
    /// True while nobody is on the setup hotspot.
    bool advertisingAllowed() const;
    /// Stops advertising and drops the setup app while someone is on the
    /// hotspot; advertises again once they leave.
    void applyHotspotPolicy();

    // ===== Protocol =====
    void loadCurrentConfig();
    void publishStatus(const char *status);
    void handleCommand(SetupBleCommand command);
    esp_err_t applyStagedConfig();
    void readStoredPoolUrl(char *out, size_t out_size) const;

    // ===== Wi-Fi scan extension =====
    void handleScanRequest();
    void formatScanControl(char *out, size_t out_size) const;
    /// Renders the SCAN_RESULT page at scan_result_index_ into the snapshot.
    void buildScanPage();
    void notifyScanControl();
    /// Refreshes the scan view from the Wi-Fi cache and notifies SCAN_CONTROL
    /// when the state, count or result changed.
    void pollScanState();
    void resetScanState();

    SetupBleState state_ = {};
    PMWifi::WiFiManager *wifi_ = nullptr;

    TaskHandle_t supervisor_task_ = nullptr;
    volatile bool supervisor_stop_requested_ = false;
    volatile bool restart_requested_ = false;

    uint32_t ap_active_ms_ = 0U;
    /// Time spent waiting for SETUP_BLE_MIN_INTERNAL_FREE this hotspot session.
    uint32_t memory_wait_ms_ = 0U;
    bool ble_started_ = false;
    bool ble_synced_ = false;
    uint8_t central_count_ = 0U; ///< Connected setup apps (GAP events; read by the Wi-Fi timer task)
    /// Connection of the setup app, valid while central_count_ > 0 (host task writes).
    uint16_t conn_handle_ = 0U;
    /// This hotspot session is over for BLE (Wi-Fi connected, or the radio failed
    /// to start). Cleared when the hotspot closes, so the next one gets an attempt.
    bool session_done_ = false;

    uint8_t own_addr_type_ = 0U;
    uint16_t status_val_handle_ = 0U;
    uint16_t scan_control_val_handle_ = 0U;

    // Scan view. The supervisor refreshes it from the Wi-Fi cache every poll, a
    // SCAN write updates it from the NimBLE host task, and a SCAN_CONTROL read can
    // run on either (ble_gatts_chr_updated reads in the caller's context), so
    // these four are guarded by scan_lock_.
    SetupBleScanState scan_view_state_ = SetupBleScanState::IDLE;
    size_t scan_view_count_ = 0U;
    uint32_t scan_view_age_ms_ = UINT32_MAX;
    /// THROTTLED/UNAVAILABLE from the last SCAN write, IDLE when none; cleared
    /// when the scan view changes.
    SetupBleScanState scan_refusal_ = SetupBleScanState::IDLE;
    /// Guards the scan view and scan_refusal_ (supervisor vs NimBLE host task).
    mutable portMUX_TYPE scan_lock_ = portMUX_INITIALIZER_UNLOCKED;

    /// Supervisor only: result age on the previous poll, to spot a new result.
    uint32_t polled_scan_age_ms_ = UINT32_MAX;
    /// Host task only: first visible entry SCAN_RESULT reads from.
    uint8_t scan_result_index_ = 0U;
    /// Host task only: bytes of the SCAN_RESULT page held in the .cpp's PSRAM snapshot.
    size_t page_snapshot_len_ = 0U;

    // NimBLE callbacks reach the instance through this pointer; the GATT access
    // callback argument is already spoken for by the field id.
    static SetupBleService *instance_;
};

} // namespace PMBluetooth
