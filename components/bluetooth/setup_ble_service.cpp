// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file setup_ble_service.cpp
 * @brief ESP-Miner-compatible BLE setup service
 *
 * Based on ESP-Miner's main/setup_ble.c by WantClue (https://github.com/bitaxeorg/ESP-Miner, pull
 * request #1827, GPL-3.0), rewritten in C++ and extended. See THIRD_PARTY_NOTICES.md section 6.1.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "bluetooth/setup_ble_service.h"

#include "core/config_manager.h"
#include "core/generated/board_config.h"
#include "core/generated/component_manifest.h"
#include "core/input_validation.h"
#include "core/restart_sequence.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "helpers/format/bounded_copy.h"
#include "helpers/memory/heap_caps_helper.h"
#include "pool/pool_nvs_keys.h"
#include "wifi/wifi_credential_store.h"
#include "wifi/wifi_manager.h"

#include <cstdio>
#include <cstring>

#if defined(CONFIG_BT_NIMBLE_ENABLED) && CONFIG_BT_NIMBLE_ENABLED
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#if defined(CONFIG_ESP_COEX_ENABLED) && CONFIG_ESP_COEX_ENABLED
#include "esp_coexist.h"
#endif
#endif

namespace PMBluetooth
{

namespace
{

const char *const TAG = "setup_ble";

// NVS keys: the owner's (pool/pool_nvs_keys.h; Wi-Fi goes through wifi_credential_store.h).
using PMPool::NVS_KEY_POOL_PASS;
using PMPool::NVS_KEY_POOL_URL;
using PMPool::NVS_KEY_POOL_USER;

/// Composed pool URL: scheme (14) + host (80) + ':' + port (5) + NUL.
constexpr size_t COMPOSED_POOL_URL_LEN = 101U;

/// Advertised local name, e.g. "Bitcube-A1B2C3" (PMWifi::formatProvisioningName).
constexpr size_t DEVICE_NAME_LEN = 20U;

/// Name, priority and stack come from components/bluetooth/manifest.yaml (setup_ble_sup).
constexpr uint32_t SUPERVISOR_STACK_BYTES = GeneratedConfig::Bluetooth::kSetupBleSupStackSize;
INTERNAL_STACK_BSS_ATTR StackType_t s_supervisor_stack[SUPERVISOR_STACK_BYTES] = {};
StaticTask_t s_supervisor_task_storage = {};

/* Copies of the Wi-Fi scan cache and their entry views, one set per task that reads it, and the
 * SCAN_RESULT page. PSRAM like the cache itself: they would cost ~1.8 KB of the internal DRAM
 * that provisioning is short of, and 640 bytes of the 5 KB NimBLE host stack. Neither task
 * touches them during a flash operation. */
EXT_RAM_BSS_ATTR PMWifi::ScannedNetwork s_poll_networks[PMWifi::kMaxScannedNetworks] = {};
EXT_RAM_BSS_ATTR SetupBleScanEntry s_poll_entries[PMWifi::kMaxScannedNetworks] = {};
EXT_RAM_BSS_ATTR PMWifi::ScannedNetwork s_page_networks[PMWifi::kMaxScannedNetworks] = {};
EXT_RAM_BSS_ATTR SetupBleScanEntry s_page_entries[PMWifi::kMaxScannedNetworks] = {};
EXT_RAM_BSS_ATTR char s_page_snapshot[SETUP_BLE_SCAN_PAGE_MAX + 1U] = {};

SetupBleScanEntry toScanEntry(const PMWifi::ScannedNetwork &network)
{
    SetupBleScanEntry entry = {};
    entry.ssid = network.ssid;
    entry.rssi = network.rssi;
    entry.auth_mode = static_cast<uint8_t>(network.auth_mode);
    entry.channel = network.channel;
    return entry;
}

} // namespace

SetupBleService *SetupBleService::instance_ = nullptr;

#if defined(CONFIG_BT_NIMBLE_ENABLED) && CONFIG_BT_NIMBLE_ENABLED

namespace
{

/* NimBLE stores 128-bit UUIDs least-significant byte first, so these arrays read
 * backwards relative to the canonical text form. They are byte-identical to
 * ESP-Miner main/setup_ble.c and must not be changed: they are the contract a
 * third-party provisioning app discovers the device by. */

/// Service 4fafc201-1fb5-459e-8fcc-c5c9c331914b
const ble_uuid128_t SERVICE_UUID = BLE_UUID128_INIT(0x4b, 0x91, 0x31, 0xc3, 0xc9, 0xc5, 0xcc, 0x8f,
                                                    0x9e, 0x45, 0xb5, 0x1f, 0x01, 0xc2, 0xaf, 0x4f);

/// beb5483e-36e1-4688-b7f5-ea07361b26a8 .. ..af, indexed by SetupBleField.
const ble_uuid128_t CHARACTERISTIC_UUIDS[SETUP_BLE_FIELD_COUNT] = {
    BLE_UUID128_INIT(0xa8, 0x26, 0x1b, 0x36, 0x07, 0xea, 0xf5, 0xb7, 0x88, 0x46, 0xe1, 0x36, 0x3e,
                     0x48, 0xb5, 0xbe),
    BLE_UUID128_INIT(0xa9, 0x26, 0x1b, 0x36, 0x07, 0xea, 0xf5, 0xb7, 0x88, 0x46, 0xe1, 0x36, 0x3e,
                     0x48, 0xb5, 0xbe),
    BLE_UUID128_INIT(0xaa, 0x26, 0x1b, 0x36, 0x07, 0xea, 0xf5, 0xb7, 0x88, 0x46, 0xe1, 0x36, 0x3e,
                     0x48, 0xb5, 0xbe),
    BLE_UUID128_INIT(0xab, 0x26, 0x1b, 0x36, 0x07, 0xea, 0xf5, 0xb7, 0x88, 0x46, 0xe1, 0x36, 0x3e,
                     0x48, 0xb5, 0xbe),
    BLE_UUID128_INIT(0xac, 0x26, 0x1b, 0x36, 0x07, 0xea, 0xf5, 0xb7, 0x88, 0x46, 0xe1, 0x36, 0x3e,
                     0x48, 0xb5, 0xbe),
    BLE_UUID128_INIT(0xad, 0x26, 0x1b, 0x36, 0x07, 0xea, 0xf5, 0xb7, 0x88, 0x46, 0xe1, 0x36, 0x3e,
                     0x48, 0xb5, 0xbe),
    BLE_UUID128_INIT(0xae, 0x26, 0x1b, 0x36, 0x07, 0xea, 0xf5, 0xb7, 0x88, 0x46, 0xe1, 0x36, 0x3e,
                     0x48, 0xb5, 0xbe),
    BLE_UUID128_INIT(0xaf, 0x26, 0x1b, 0x36, 0x07, 0xea, 0xf5, 0xb7, 0x88, 0x46, 0xe1, 0x36, 0x3e,
                     0x48, 0xb5, 0xbe),
};

/* PM-specific Wi-Fi scan characteristics (docs/PROVISIONING.md, Wi-Fi scan characteristics). Inside the
 * same service, so a Web Bluetooth client that already has permission for it
 * reaches them, but deliberately outside upstream's beb5483e-... base, which
 * ESP-Miner may extend itself. */

/// 6a6a30b6-bfdb-48c8-a7ae-97d6d2a66d00 / ..01, indexed by ScanCharacteristic.
const ble_uuid128_t SCAN_CHARACTERISTIC_UUIDS[2] = {
    BLE_UUID128_INIT(0x00, 0x6d, 0xa6, 0xd2, 0xd6, 0x97, 0xae, 0xa7, 0xc8, 0x48, 0xdb, 0xbf, 0xb6,
                     0x30, 0x6a, 0x6a),
    BLE_UUID128_INIT(0x01, 0x6d, 0xa6, 0xd2, 0xd6, 0x97, 0xae, 0xa7, 0xc8, 0x48, 0xdb, 0xbf, 0xb6,
                     0x30, 0x6a, 0x6a),
};

enum class ScanCharacteristic : uint8_t
{
    CONTROL = 0U,
    RESULT,
    COUNT
};

constexpr size_t SCAN_CHARACTERISTIC_COUNT = static_cast<size_t>(ScanCharacteristic::COUNT);

char s_scan_descriptor_labels[SCAN_CHARACTERISTIC_COUNT][20] = {"WiFi Scan", "WiFi Scan Results"};

ScanCharacteristic s_scan_ids[SCAN_CHARACTERISTIC_COUNT] = {ScanCharacteristic::CONTROL,
                                                            ScanCharacteristic::RESULT};

constexpr ble_gatt_chr_flags SCAN_CONTROL_FLAGS =
    BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY;
constexpr ble_gatt_chr_flags SCAN_RESULT_FLAGS = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE;

/* Characteristic User Description (0x2901). Generic BLE apps have no lookup
 * entry for these custom UUIDs, so without it every characteristic shows up as
 * "Unknown Characteristic". The strings are upstream's. */
const ble_uuid16_t USER_DESCRIPTION_UUID = BLE_UUID16_INIT(0x2901);

/// Non-const so the addresses can be handed to NimBLE as void* callback args
/// without casting away constness.
char s_descriptor_labels[SETUP_BLE_FIELD_COUNT][16] = {
    "WiFi SSID", "WiFi Password", "Pool URL",     "Pool Port",
    "Pool User", "Pool Password", "Setup Status", "Command",
};

/// Field identity handed to the access callback through its void* argument.
SetupBleField s_field_ids[SETUP_BLE_FIELD_COUNT] = {
    SetupBleField::WIFI_SSID, SetupBleField::WIFI_PASSWORD, SetupBleField::POOL_URL,
    SetupBleField::POOL_PORT, SetupBleField::POOL_USER,     SetupBleField::POOL_PASSWORD,
    SetupBleField::STATUS,    SetupBleField::COMMAND,
};

/// Read/write/write-without-response, as upstream declares them.
constexpr ble_gatt_chr_flags VALUE_FLAGS =
    BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP;

/// Status is the one notifying characteristic and is not writable.
constexpr ble_gatt_chr_flags STATUS_FLAGS = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY;

} // namespace

const struct ble_gatt_svc_def *SetupBleService::serviceDefinition()
{
    // Built as function-local statics rather than namespace-scope tables so the
    // private callbacks stay private. Initialised once, on first call from
    // startBle(), and referenced by NimBLE for the lifetime of the service.
    static ble_gatt_dsc_def descriptors[SETUP_BLE_FIELD_COUNT][2] = {};
    static ble_gatt_dsc_def scan_descriptors[SCAN_CHARACTERISTIC_COUNT][2] = {};
    // Upstream's fields, then the scan pair, then the zeroed terminator.
    static ble_gatt_chr_def characteristics[SETUP_BLE_FIELD_COUNT + SCAN_CHARACTERISTIC_COUNT + 1U] =
        {};
    static ble_gatt_svc_def services[2] = {};

    for (size_t index = 0U; index < SETUP_BLE_FIELD_COUNT; index++)
    {
        descriptors[index][0].uuid = &USER_DESCRIPTION_UUID.u;
        descriptors[index][0].att_flags = BLE_ATT_F_READ;
        descriptors[index][0].access_cb = SetupBleService::descriptorAccessCb;
        descriptors[index][0].arg = static_cast<void *>(s_descriptor_labels[index]);

        characteristics[index].uuid = &CHARACTERISTIC_UUIDS[index].u;
        characteristics[index].access_cb = SetupBleService::gattAccessCb;
        characteristics[index].arg = static_cast<void *>(&s_field_ids[index]);
        characteristics[index].descriptors = descriptors[index];
        characteristics[index].flags =
            (s_field_ids[index] == SetupBleField::STATUS) ? STATUS_FLAGS : VALUE_FLAGS;
    }

    for (size_t index = 0U; index < SCAN_CHARACTERISTIC_COUNT; index++)
    {
        scan_descriptors[index][0].uuid = &USER_DESCRIPTION_UUID.u;
        scan_descriptors[index][0].att_flags = BLE_ATT_F_READ;
        scan_descriptors[index][0].access_cb = SetupBleService::descriptorAccessCb;
        scan_descriptors[index][0].arg = static_cast<void *>(s_scan_descriptor_labels[index]);

        ble_gatt_chr_def &chr = characteristics[SETUP_BLE_FIELD_COUNT + index];
        chr.uuid = &SCAN_CHARACTERISTIC_UUIDS[index].u;
        chr.access_cb = SetupBleService::scanAccessCb;
        chr.arg = static_cast<void *>(&s_scan_ids[index]);
        chr.descriptors = scan_descriptors[index];
        chr.flags = (s_scan_ids[index] == ScanCharacteristic::CONTROL) ? SCAN_CONTROL_FLAGS
                                                                        : SCAN_RESULT_FLAGS;
    }

    if (instance_ != nullptr)
    {
        characteristics[static_cast<size_t>(SetupBleField::STATUS)].val_handle =
            &instance_->status_val_handle_;
        characteristics[SETUP_BLE_FIELD_COUNT +
                        static_cast<size_t>(ScanCharacteristic::CONTROL)]
            .val_handle = &instance_->scan_control_val_handle_;
    }

    services[0].type = BLE_GATT_SVC_TYPE_PRIMARY;
    services[0].uuid = &SERVICE_UUID.u;
    services[0].characteristics = characteristics;

    return services;
}

int SetupBleService::gattAccessCb(uint16_t conn_handle, uint16_t attr_handle,
                                  struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;

    SetupBleService *self = instance_;
    if ((self == nullptr) || (arg == nullptr) || (ctxt == nullptr))
    {
        return BLE_ATT_ERR_UNLIKELY;
    }

    const SetupBleField field = *static_cast<const SetupBleField *>(arg);

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR)
    {
        const char *value = readSetupBleField(self->state_, field);
        const int rc = os_mbuf_append(ctxt->om, value, std::strlen(value));
        return (rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR)
    {
        char value[SETUP_BLE_MAX_VALUE_LEN + 1U] = {};
        const uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        if (len >= sizeof(value))
        {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }

        uint16_t copied = 0U;
        if (ble_hs_mbuf_to_flat(ctxt->om, value, sizeof(value) - 1U, &copied) != 0)
        {
            return BLE_ATT_ERR_UNLIKELY;
        }
        value[copied] = '\0';

        const SetupBleWriteResult result =
            writeSetupBleField(self->state_, field, value, copied);
        switch (result)
        {
            case SetupBleWriteResult::INVALID_LENGTH:
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            case SetupBleWriteResult::NOT_PERMITTED:
                return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
            default:
                break;
        }

        if (field == SetupBleField::COMMAND)
        {
            self->handleCommand(
                parseSetupBleCommand(readSetupBleField(self->state_, SetupBleField::COMMAND)));
        }
        else
        {
            self->publishStatus(SETUP_BLE_STATUS_PENDING_APPLY);
        }

        return 0;
    }

    return BLE_ATT_ERR_UNLIKELY;
}

int SetupBleService::descriptorAccessCb(uint16_t conn_handle, uint16_t attr_handle,
                                        struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;

    if ((ctxt == nullptr) || (arg == nullptr) || (ctxt->op != BLE_GATT_ACCESS_OP_READ_DSC))
    {
        return BLE_ATT_ERR_UNLIKELY;
    }

    const char *label = static_cast<const char *>(arg);
    const int rc = os_mbuf_append(ctxt->om, label, std::strlen(label));
    return (rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

int SetupBleService::scanAccessCb(uint16_t conn_handle, uint16_t attr_handle,
                                  struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;

    SetupBleService *self = instance_;
    if ((self == nullptr) || (arg == nullptr) || (ctxt == nullptr))
    {
        return BLE_ATT_ERR_UNLIKELY;
    }

    const ScanCharacteristic which = *static_cast<const ScanCharacteristic *>(arg);

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR)
    {
        int rc = 0;
        if (which == ScanCharacteristic::CONTROL)
        {
            char line[SETUP_BLE_SCAN_CONTROL_LEN] = {};
            self->formatScanControl(line, sizeof(line));
            rc = os_mbuf_append(ctxt->om, line, std::strlen(line));
        }
        else
        {
            // A long read arrives as one request per MTU-sized piece, and NimBLE
            // trims each response to the requested offset. Build the page on the
            // first piece only, so a scan finishing mid-read cannot hand the
            // client halves of two different pages.
            if (ctxt->offset == 0U)
            {
                self->buildScanPage();
            }
            rc = os_mbuf_append(ctxt->om, s_page_snapshot, self->page_snapshot_len_);
        }
        return (rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR)
    {
        const uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        if (which == ScanCharacteristic::CONTROL)
        {
            // Anything other than the SCAN verb is a no-op, over-long values included.
            char value[SETUP_BLE_MAX_COMMAND_LEN + 1U] = {};
            uint16_t copied = 0U;
            if ((len < sizeof(value)) &&
                (ble_hs_mbuf_to_flat(ctxt->om, value, sizeof(value) - 1U, &copied) == 0) &&
                parseSetupBleScanCommand(value, copied))
            {
                self->handleScanRequest();
            }
            return 0;
        }

        // SCAN_RESULT: one byte, the first entry to read. Any value is accepted;
        // buildScanPage() walks the live cache, so an index past it reads empty.
        if (len != 1U)
        {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        uint8_t index = 0U;
        uint16_t copied = 0U;
        if ((ble_hs_mbuf_to_flat(ctxt->om, &index, 1U, &copied) != 0) || (copied != 1U))
        {
            return BLE_ATT_ERR_UNLIKELY;
        }
        self->scan_result_index_ = index;
        return 0;
    }

    return BLE_ATT_ERR_UNLIKELY;
}

int SetupBleService::gapEventCb(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    SetupBleService *self = instance_;
    if ((self == nullptr) || (event == nullptr) || !self->ble_started_)
    {
        return 0;
    }

    switch (event->type)
    {
        case BLE_GAP_EVENT_LINK_ESTAB:
            // A failed connection attempt leaves advertising stopped. Upstream
            // reads this through the `connect` union member; `link_estab` is
            // the one the header documents for this event and is
            // layout-identical at `.status`.
            if (event->link_estab.status != 0)
            {
                self->advertise();
            }
            else if (self->central_count_ < 255U)
            {
                self->conn_handle_ = event->link_estab.conn_handle;
                self->central_count_ = static_cast<uint8_t>(self->central_count_ + 1U);
            }
            else
            {
                // Saturated; cannot happen with the single-connection config.
            }
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            if (self->central_count_ > 0U)
            {
                self->central_count_ = static_cast<uint8_t>(self->central_count_ - 1U);
            }
            // The next client starts from page 0 with no refusal pending.
            self->scan_result_index_ = 0U;
            self->page_snapshot_len_ = 0U;
            portENTER_CRITICAL(&self->scan_lock_);
            self->scan_refusal_ = SetupBleScanState::IDLE;
            portEXIT_CRITICAL(&self->scan_lock_);
            self->advertise();
            break;
        case BLE_GAP_EVENT_ADV_COMPLETE:
            self->advertise();
            break;
        default:
            break;
    }

    return 0;
}

void SetupBleService::onHostSync()
{
    SetupBleService *self = instance_;
    if (self == nullptr)
    {
        return;
    }

    const int rc = ble_hs_id_infer_auto(0, &self->own_addr_type_);
    if (rc != 0)
    {
        ESP_LOGE(TAG, "Failed to infer BLE address type: %d", rc);
        return;
    }

    self->ble_synced_ = true;
    self->advertise();
}

void SetupBleService::hostTask(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void SetupBleService::advertise()
{
    // Every path back to advertising (sync, disconnect, adv complete) comes
    // through here, so this one check keeps BLE quiet while someone is on the
    // hotspot. applyHotspotPolicy() resumes once they leave.
    if (!advertisingAllowed())
    {
        return;
    }

    struct ble_gap_adv_params adv_params = {};
    struct ble_hs_adv_fields fields = {};
    struct ble_hs_adv_fields rsp_fields = {};

    /* A legacy advertising PDU holds 31 bytes, and the 128-bit service UUID
     * costs 18 of them, so the primary PDU carries flags, TX power and the
     * complete local name while the UUID goes in the scan response. This split
     * matches upstream, and it is the scan response that provisioning apps
     * filter on. */
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    const char *device_name = ble_svc_gap_device_name();
    // Two-step static_cast rather than a reinterpret_cast, which the MISRA
    // audit in test/test_misra_compliance.py rejects.
    fields.name = static_cast<const uint8_t *>(static_cast<const void *>(device_name));
    fields.name_len = static_cast<uint8_t>(std::strlen(device_name));
    fields.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0)
    {
        ESP_LOGE(TAG, "Failed to set BLE advertising data: %d", rc);
        return;
    }

    rsp_fields.uuids128 = &SERVICE_UUID;
    rsp_fields.num_uuids128 = 1;
    rsp_fields.uuids128_is_complete = 1;

    rc = ble_gap_adv_rsp_set_fields(&rsp_fields);
    if (rc != 0)
    {
        ESP_LOGE(TAG, "Failed to set BLE scan response data: %d", rc);
        return;
    }

    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    /* Never NimBLE's default. Left at zero, it substitutes
     * BLE_GAP_ADV_FAST_INTERVAL1 (30-60 ms) for an undirected connectable
     * advertiser, which grabs the radio ~20-30 times a second, forever. This
     * service runs *concurrently with the provisioning SoftAP*, and that much
     * BLE airtime starved a phone's AP link: TCP sends stalled past httpd's send
     * timeout and the portal could not deliver a response
     * (`httpd_sock_err: error in send : 11`, EAGAIN), so setup never completed.
     *
     * That link only exists while someone is on the hotspot, and then this
     * service does not advertise at all (see the check above). With nobody
     * there, 150-200 ms lets a setup app find the device quickly. The interval is
     * not part of the GATT contract, so it does not affect an ESP-Miner app. */
    adv_params.itvl_min = BLE_GAP_ADV_ITVL_MS(SETUP_BLE_ADV_INTERVAL_MIN_MS);
    adv_params.itvl_max = BLE_GAP_ADV_ITVL_MS(SETUP_BLE_ADV_INTERVAL_MAX_MS);

    rc = ble_gap_adv_start(own_addr_type_, nullptr, BLE_HS_FOREVER, &adv_params,
                           SetupBleService::gapEventCb, nullptr);
    if (rc != 0)
    {
        ESP_LOGE(TAG, "Failed to start BLE advertising: %d", rc);
    }
}

void SetupBleService::applyHotspotPolicy()
{
    if (!ble_started_ || !ble_synced_)
    {
        return;
    }

    if (advertisingAllowed())
    {
        // Nobody on the hotspot: advertise again unless a setup app is connected
        // (single connection) or advertising is already up.
        if ((central_count_ == 0U) && (ble_gap_adv_active() == 0))
        {
            ESP_LOGI(TAG, "Setup hotspot is free; BLE advertising");
            advertise();
        }
        return;
    }

    // Someone is on the hotspot, and one person provisions at a time: go quiet
    // and drop the setup app, so BLE takes no airtime from their link and a BLE
    // scan cannot knock them off it.
    if (ble_gap_adv_active() != 0)
    {
        (void)ble_gap_adv_stop();
        ESP_LOGI(TAG, "Someone joined the setup hotspot; BLE advertising stopped");
    }
    if (central_count_ > 0U)
    {
        // Repeated each tick until the disconnect lands; EALREADY meanwhile.
        if (ble_gap_terminate(conn_handle_, BLE_ERR_REM_USER_CONN_TERM) == 0)
        {
            ESP_LOGI(TAG, "Someone joined the setup hotspot; dropping the BLE setup app");
        }
    }
}

esp_err_t SetupBleService::startBle()
{
    if (ble_started_)
    {
        return ESP_OK;
    }

    loadCurrentConfig();
    resetScanState();

    // Coexistence needs Wi-Fi modem sleep before the BT controller starts.
    setWifiForBleRadio(true);

    esp_err_t init_err = nimble_port_init();
    if (init_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize NimBLE host: %s", esp_err_to_name(init_err));
        setWifiForBleRadio(false);
        return init_err;
    }

    char device_name[DEVICE_NAME_LEN] = {};
    buildDeviceName(device_name, sizeof(device_name));

    ble_svc_gap_init();
    ble_svc_gatt_init();
    // Must follow ble_svc_gap_init(), which resets the name to the compile-time
    // default ("nimble").
    int rc = ble_svc_gap_device_name_set(device_name);
    if (rc != 0)
    {
        ESP_LOGW(TAG, "Failed to set BLE device name: %d", rc);
    }

    const struct ble_gatt_svc_def *services = serviceDefinition();
    rc = ble_gatts_count_cfg(services);
    if (rc == 0)
    {
        rc = ble_gatts_add_svcs(services);
    }
    if (rc != 0)
    {
        ESP_LOGE(TAG, "Failed to register setup BLE GATT service: %d", rc);
        (void)nimble_port_deinit();
        setWifiForBleRadio(false);
        return ESP_FAIL;
    }

#if defined(CONFIG_ESP_COEX_ENABLED) && CONFIG_ESP_COEX_ENABLED
    /* This service is only ever up while the provisioning SoftAP is serving the setup portal,
     * and that link is the one the user is actively waiting on. Bias the coexistence arbiter
     * toward Wi-Fi for the duration; BLE only has to stay discoverable and answer the occasional
     * GATT read. ESP-IDF 6.1 marks this call deprecated but offers no equivalent, and the
     * hotspot link is worse without it: kept on purpose. */
    const esp_err_t coex_err = esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
    if (coex_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Could not bias coexistence toward Wi-Fi: %s", esp_err_to_name(coex_err));
    }
#endif

    ble_hs_cfg.sync_cb = SetupBleService::onHostSync;
    nimble_port_freertos_init(SetupBleService::hostTask);

    ble_started_ = true;
    ESP_LOGI(TAG, "Setup BLE started as %s", device_name);
    return ESP_OK;
}

void SetupBleService::stopBle()
{
    if (!ble_started_)
    {
        return;
    }

    ESP_LOGI(TAG, "Stopping setup BLE");
    if (ble_synced_)
    {
        (void)ble_gap_adv_stop();
    }

    const int rc = nimble_port_stop();
    if (rc == 0)
    {
        (void)nimble_port_deinit();
        // The controller is gone, so Wi-Fi may leave modem sleep (mDNS needs that).
        setWifiForBleRadio(false);
    }
    else
    {
        ESP_LOGW(TAG, "Failed to stop NimBLE host: %d", rc);
    }

    ble_started_ = false;
    ble_synced_ = false;
    central_count_ = 0U;
    conn_handle_ = 0U;
    status_val_handle_ = 0U;
    scan_control_val_handle_ = 0U;
    resetScanState();
}

#else // CONFIG_BT_NIMBLE_ENABLED

esp_err_t SetupBleService::startBle()
{
    ESP_LOGW(TAG, "NimBLE is not enabled in this build; setup BLE is unavailable");
    return ESP_ERR_NOT_SUPPORTED;
}

void SetupBleService::stopBle()
{
}

void SetupBleService::advertise()
{
}

void SetupBleService::applyHotspotPolicy()
{
}

#endif // CONFIG_BT_NIMBLE_ENABLED

void SetupBleService::setWifiForBleRadio(bool active)
{
    if (wifi_ != nullptr)
    {
        wifi_->setSetupBleRadioActive(active);
    }
}

void SetupBleService::buildDeviceName(char *buf, size_t buf_len) const
{
    // Prefer the identity WiFiManager already built, so the BLE name, the
    // SoftAP SSID and the on-screen QR all read the same.
    if ((wifi_ != nullptr) && (wifi_->getProvisioningSSID(buf, buf_len) == ESP_OK) &&
        (buf[0] != '\0'))
    {
        return;
    }

    PMWifi::formatProvisioningName(buf, buf_len);
}

void SetupBleService::publishStatus(const char *status)
{
    setSetupBleStatus(state_, status);

#if defined(CONFIG_BT_NIMBLE_ENABLED) && CONFIG_BT_NIMBLE_ENABLED
    if (ble_started_ && (status_val_handle_ != 0U))
    {
        ble_gatts_chr_updated(status_val_handle_);
    }
#endif
}

bool SetupBleService::advertisingAllowed() const
{
    return (wifi_ != nullptr) && (wifi_->getProvisioningClientCount() == 0U);
}

void SetupBleService::handleScanRequest()
{
    if (wifi_ == nullptr)
    {
        return;
    }

    // The only scan trigger here, and it goes through WiFiManager's throttle:
    // every scan hops the radio off the hotspot channel. Never while someone is
    // on the hotspot: a scan knocked a laptop off it. The supervisor drops this
    // client on its next tick anyway.
    const esp_err_t err = advertisingAllowed() ? wifi_->requestNetworkScan() : ESP_ERR_NOT_FINISHED;

    portENTER_CRITICAL(&scan_lock_);
    if (err == ESP_OK)
    {
        // Report SCANNING now rather than on the next supervisor poll.
        scan_view_state_ = SetupBleScanState::SCANNING;
        scan_refusal_ = SetupBleScanState::IDLE;
    }
    else if (err == ESP_ERR_NOT_FINISHED)
    {
        scan_refusal_ = SetupBleScanState::THROTTLED;
    }
    else
    {
        scan_refusal_ = SetupBleScanState::UNAVAILABLE;
    }
    portEXIT_CRITICAL(&scan_lock_);

    ESP_LOGI(TAG, "BLE scan request: %s", esp_err_to_name(err));
    notifyScanControl();
}

void SetupBleService::formatScanControl(char *out, size_t out_size) const
{
    portENTER_CRITICAL(&scan_lock_);
    SetupBleScanState state = scan_view_state_;
    const size_t count = scan_view_count_;
    const uint32_t age_ms = scan_view_age_ms_;
    const SetupBleScanState refusal = scan_refusal_;
    portEXIT_CRITICAL(&scan_lock_);

    // A refusal while a scan runs is reported as SCANNING: DONE follows anyway.
    if ((refusal != SetupBleScanState::IDLE) && (state != SetupBleScanState::SCANNING))
    {
        state = refusal;
    }
    (void)formatSetupBleScanControl(state, count, age_ms, out, out_size);
}

void SetupBleService::buildScanPage()
{
    page_snapshot_len_ = 0U;
    s_page_snapshot[0] = '\0';
    if (wifi_ == nullptr)
    {
        return;
    }

    size_t count = 0U;
    wifi_->getScannedNetworks(s_page_networks, PMWifi::kMaxScannedNetworks, &count, nullptr,
                              nullptr);
    for (size_t index = 0U; index < count; index++)
    {
        s_page_entries[index] = toScanEntry(s_page_networks[index]);
    }
    page_snapshot_len_ = buildSetupBleScanPage(s_page_entries, count, scan_result_index_,
                                               s_page_snapshot, sizeof(s_page_snapshot));
}

void SetupBleService::notifyScanControl()
{
#if defined(CONFIG_BT_NIMBLE_ENABLED) && CONFIG_BT_NIMBLE_ENABLED
    if (ble_started_ && (scan_control_val_handle_ != 0U))
    {
        ble_gatts_chr_updated(scan_control_val_handle_);
    }
#endif
}

void SetupBleService::pollScanState()
{
    if (wifi_ == nullptr)
    {
        return;
    }

    size_t count = 0U;
    uint32_t age_ms = UINT32_MAX;
    bool scanning = false;
    wifi_->getScannedNetworks(s_poll_networks, PMWifi::kMaxScannedNetworks, &count, &age_ms,
                              &scanning);

    for (size_t index = 0U; index < count; index++)
    {
        s_poll_entries[index] = toScanEntry(s_poll_networks[index]);
    }
    const size_t visible = countVisibleSetupBleScanEntries(s_poll_entries, count);

    SetupBleScanState state = SetupBleScanState::DONE;
    if (scanning)
    {
        state = SetupBleScanState::SCANNING;
    }
    else if (age_ms == UINT32_MAX)
    {
        state = SetupBleScanState::IDLE;
    }
    else
    {
        // DONE.
    }

    // A new result restarts its age. Polls are 500 ms apart and scans at least
    // 10 s, so the age only ever goes down when a result lands.
    const bool new_result = (age_ms < polled_scan_age_ms_);
    polled_scan_age_ms_ = age_ms;

    portENTER_CRITICAL(&scan_lock_);
    const bool changed =
        (state != scan_view_state_) || (visible != scan_view_count_) || new_result;
    scan_view_state_ = state;
    scan_view_count_ = visible;
    scan_view_age_ms_ = age_ms;
    if (changed)
    {
        scan_refusal_ = SetupBleScanState::IDLE;
    }
    portEXIT_CRITICAL(&scan_lock_);

    // age_s ticking up on its own is not a change worth a notification.
    if (changed)
    {
        notifyScanControl();
    }
}

void SetupBleService::resetScanState()
{
    portENTER_CRITICAL(&scan_lock_);
    scan_view_state_ = SetupBleScanState::IDLE;
    scan_view_count_ = 0U;
    scan_view_age_ms_ = UINT32_MAX;
    scan_refusal_ = SetupBleScanState::IDLE;
    portEXIT_CRITICAL(&scan_lock_);

    polled_scan_age_ms_ = UINT32_MAX;
    scan_result_index_ = 0U;
    page_snapshot_len_ = 0U;
}

void SetupBleService::loadCurrentConfig()
{
    auto &cfg = PMCore::ConfigManager::instance();

    resetSetupBleState(state_);

    // The saved SSID as the station resolves it (the credential store owns the keys).
    const SetupBleText ssid = setupBleText(state_, SetupBleField::WIFI_SSID);
    (void)PMWifi::loadCurrentCredentials(cfg, ssid.data, ssid.size, nullptr, 0U);

    const BoardConfig::PoolConfig *pool_cfg = BoardConfig::getPoolConfig();
    const char *default_user = ((pool_cfg != nullptr) && (pool_cfg->primary.username != nullptr))
                                   ? pool_cfg->primary.username
                                   : "";

    char stored_url[COMPOSED_POOL_URL_LEN] = {};
    readStoredPoolUrl(stored_url, sizeof(stored_url));

    // The BLE contract exposes host and port separately, the way ESP-Miner
    // stores them, while PM-Miner persists one flat URL.
    PoolEndpoint endpoint = {};
    if (splitPoolUrl(stored_url, endpoint))
    {
        const SetupBleText host = setupBleText(state_, SetupBleField::POOL_URL);
        PMHelpers::copyBounded(host.data, host.size, endpoint.host);
        if (endpoint.port != 0U)
        {
            const SetupBleText port = setupBleText(state_, SetupBleField::POOL_PORT);
            (void)std::snprintf(port.data, port.size, "%u", static_cast<unsigned>(endpoint.port));
        }
    }

    const SetupBleText user = setupBleText(state_, SetupBleField::POOL_USER);
    size_t user_len = user.size;
    (void)cfg.getString(NVS_KEY_POOL_USER, user.data, &user_len, default_user, false);

    // The reset above left the passwords and the command empty, and they stay so: like ESP-Miner,
    // the service never reads a saved password back to a client.

    publishStatus(SETUP_BLE_STATUS_READY);
}

void SetupBleService::readStoredPoolUrl(char *out, size_t out_size) const
{
    const BoardConfig::PoolConfig *pool_cfg = BoardConfig::getPoolConfig();
    const char *default_url =
        ((pool_cfg != nullptr) && (pool_cfg->primary.url != nullptr)) ? pool_cfg->primary.url : "";

    size_t out_len = out_size;
    (void)PMCore::ConfigManager::instance().getString(NVS_KEY_POOL_URL, out, &out_len, default_url,
                                                      false);
}

esp_err_t SetupBleService::applyStagedConfig()
{
    auto &cfg = PMCore::ConfigManager::instance();

    const bool ssid_written = isSetupBleFieldWritten(state_, SetupBleField::WIFI_SSID);
    const bool wifi_pass_written = isSetupBleFieldWritten(state_, SetupBleField::WIFI_PASSWORD);
    const bool url_written = isSetupBleFieldWritten(state_, SetupBleField::POOL_URL);
    const bool port_written = isSetupBleFieldWritten(state_, SetupBleField::POOL_PORT);
    const bool user_written = isSetupBleFieldWritten(state_, SetupBleField::POOL_USER);
    const bool pool_pass_written = isSetupBleFieldWritten(state_, SetupBleField::POOL_PASSWORD);

    const char *const ssid = readSetupBleField(state_, SetupBleField::WIFI_SSID);
    const char *const wifi_password = readSetupBleField(state_, SetupBleField::WIFI_PASSWORD);
    const char *const pool_user = readSetupBleField(state_, SetupBleField::POOL_USER);
    const char *const pool_password = readSetupBleField(state_, SetupBleField::POOL_PASSWORD);

    // Validate everything before writing anything, so a rejected field never
    // leaves half a configuration behind.
    if (ssid_written && !PMCore::isValidWiFiSsid(ssid, false))
    {
        publishStatus(SETUP_BLE_STATUS_ERR_SSID);
        return ESP_ERR_INVALID_ARG;
    }
    if (wifi_pass_written && !PMCore::isValidWiFiPassword(wifi_password, true))
    {
        publishStatus(SETUP_BLE_STATUS_ERR_WIFI_PASSWORD);
        return ESP_ERR_INVALID_ARG;
    }
    if (user_written && !PMCore::isValidPoolUsername(pool_user))
    {
        publishStatus(SETUP_BLE_STATUS_ERR_POOL_USER);
        return ESP_ERR_INVALID_ARG;
    }
    if (pool_pass_written && !PMCore::isValidPoolPassword(pool_password))
    {
        publishStatus(SETUP_BLE_STATUS_ERR_POOL_PASSWORD);
        return ESP_ERR_INVALID_ARG;
    }

    char composed_url[COMPOSED_POOL_URL_LEN] = {};
    if (url_written || port_written)
    {
        char stored_url[COMPOSED_POOL_URL_LEN] = {};
        readStoredPoolUrl(stored_url, sizeof(stored_url));

        const PoolUrlBuildResult build_result =
            buildPoolUrlFromState(state_, stored_url, composed_url, sizeof(composed_url));
        if (build_result == PoolUrlBuildResult::INVALID_PORT)
        {
            publishStatus(SETUP_BLE_STATUS_ERR_POOL_PORT);
            return ESP_ERR_INVALID_ARG;
        }
        if (build_result != PoolUrlBuildResult::OK)
        {
            publishStatus(SETUP_BLE_STATUS_ERR_POOL_URL);
            return ESP_ERR_INVALID_ARG;
        }
    }

    esp_err_t err = ESP_OK;
    if (ssid_written || wifi_pass_written)
    {
        // Saved as unverified (wifi_credential_store.h): if they never connect
        // after the restart, Wi-Fi goes back to a previous working network or
        // reopens the setup hotspot, instead of retrying a typo forever.
        err = PMWifi::stageUnverifiedCredentials(cfg, ssid_written ? ssid : nullptr,
                                                 wifi_pass_written ? wifi_password : nullptr,
                                                 nullptr);
    }
    if ((err == ESP_OK) && (composed_url[0] != '\0'))
    {
        err = cfg.setString(NVS_KEY_POOL_URL, composed_url);
    }
    if ((err == ESP_OK) && user_written)
    {
        err = cfg.setString(NVS_KEY_POOL_USER, pool_user);
    }
    if ((err == ESP_OK) && pool_pass_written)
    {
        err = cfg.setString(NVS_KEY_POOL_PASS, pool_password);
    }

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to persist BLE setup values: %s", esp_err_to_name(err));
        publishStatus(SETUP_BLE_STATUS_ERR_PERSIST);
        return err;
    }

    clearSetupBleWritten(state_);
    publishStatus(SETUP_BLE_STATUS_APPLIED);
    ESP_LOGI(TAG, "Applied BLE setup values; restart required");
    return ESP_OK;
}

void SetupBleService::handleCommand(SetupBleCommand command)
{
    switch (command)
    {
        case SetupBleCommand::APPLY:
            (void)applyStagedConfig();
            break;

        case SetupBleCommand::RESTART:
            publishStatus(SETUP_BLE_STATUS_RESTARTING);
            // Deferred to the supervisor so the GATT write response and the
            // status notification reach the client before the reboot.
            restart_requested_ = true;
            break;

        case SetupBleCommand::STATUS:
        {
            const bool ap_active = (wifi_ != nullptr) && wifi_->isProvisioningAPActive();
            char status[SETUP_BLE_STATUS_LEN] = {};
            (void)std::snprintf(status, sizeof(status), "READY_AP_%d", ap_active ? 1 : 0);
            publishStatus(status);
            break;
        }

        default:
            publishStatus(SETUP_BLE_STATUS_ERR_UNKNOWN_CMD);
            break;
    }
}

void SetupBleService::serviceSupervisorTick()
{
    if (restart_requested_)
    {
        ESP_LOGI(TAG, "Restarting on BLE request");
        // The quiesce every deliberate restart runs (mining, then ASICs, then VRs),
        // after the grace that lets the RESTARTING status notification leave.
        PMCore::runCoordinatedQuiesce("ble restart", SETUP_BLE_RESTART_DELAY_MS);
        // The quiesce is the deepest path on this 4 KB stack: log what it left.
        ESP_LOGI(TAG, "setup_ble_sup stack: %u bytes never used",
                 static_cast<unsigned int>(uxTaskGetStackHighWaterMark(nullptr)));
        esp_restart();
    }

    if (wifi_ == nullptr)
    {
        return;
    }

    if (!wifi_->isProvisioningAPActive())
    {
        // No hotspot: free the radio, and give the next hotspot (a fallback
        // after the saved network fails, or one opened on request) its own try.
        if (ble_started_)
        {
            stopBle();
        }
        ap_active_ms_ = 0U;
        memory_wait_ms_ = 0U;
        session_done_ = false;
        return;
    }

    if (ble_started_)
    {
        if (wifi_->hasIP())
        {
            // Wi-Fi is up while the hotspot is still closing (the provisioning
            // handover): free the radio now.
            stopBle();
            return;
        }
        pollScanState();
        applyHotspotPolicy();
        return;
    }

    if (session_done_ || wifi_->hasIP())
    {
        return;
    }

    ap_active_ms_ += SETUP_BLE_POLL_INTERVAL_MS;
    // Not while someone is on the hotspot: BLE would stay quiet anyway, and the
    // radio's ~28.5 KB is better left to the portal they are using.
    if ((ap_active_ms_ < SETUP_BLE_START_GRACE_MS) || !advertisingAllowed())
    {
        return;
    }

    /* After a fallback the network services are still handing back their stacks (DeviceGateway
     * stops them as the hotspot opens), and with them held the controller's allocation fails
     * outright. Wait for room, then try once regardless. */
    const PMHelpers::HeapSnapshot heap = PMHelpers::captureHeapSnapshot();
    if ((heap.internal_free < SETUP_BLE_MIN_INTERNAL_FREE) &&
        (memory_wait_ms_ < SETUP_BLE_MEMORY_WAIT_MS))
    {
        if (memory_wait_ms_ == 0U)
        {
            ESP_LOGI(TAG, "Waiting for internal DRAM before starting BLE: %u free, %u wanted",
                     static_cast<unsigned>(heap.internal_free),
                     static_cast<unsigned>(SETUP_BLE_MIN_INTERNAL_FREE));
        }
        memory_wait_ms_ += SETUP_BLE_POLL_INTERVAL_MS;
        return;
    }

    char heap_msg[128] = {};
    PMHelpers::formatHeapSnapshot(heap, heap_msg, sizeof(heap_msg));
    ESP_LOGI(TAG, "Starting BLE: %s", heap_msg);
    if (startBle() != ESP_OK)
    {
        // Do not spin on a failing radio: one attempt per hotspot. The portal
        // still works.
        ESP_LOGW(TAG, "BLE stays off for this setup hotspot");
        session_done_ = true;
    }
}

void SetupBleService::runSupervisor()
{
    while (!supervisor_stop_requested_)
    {
        vTaskDelay(pdMS_TO_TICKS(SETUP_BLE_POLL_INTERVAL_MS));
        serviceSupervisorTick();
    }

    supervisor_task_ = nullptr;
    vTaskDelete(nullptr);
}

void SetupBleService::supervisorTask(void *arg)
{
    auto *self = static_cast<SetupBleService *>(arg);
    if (self == nullptr)
    {
        vTaskDelete(nullptr);
        return;
    }
    self->runSupervisor();
}

esp_err_t SetupBleService::initialize()
{
    instance_ = this;

    // Bound by the composition root (createBluetooth()).
    if (wifi_ == nullptr)
    {
        ESP_LOGE(TAG, "WiFiManager not bound; setup BLE cannot run");
        return ESP_ERR_INVALID_STATE;
    }

    // A connected setup app counts as someone using the setup hotspot: Wi-Fi
    // then holds its periodic retry of the saved network.
    wifi_->setSetupPeerQuery(&SetupBleService::centralConnectedQuery, this);

    resetSetupBleState(state_);
    ESP_LOGI(TAG, "Setup BLE initialized (starts only in provisioning mode)");
    return ESP_OK;
}

bool SetupBleService::centralConnectedQuery(void *ctx)
{
    const auto *self = static_cast<const SetupBleService *>(ctx);
    return (self != nullptr) && self->ble_started_ && (self->central_count_ > 0U);
}

esp_err_t SetupBleService::start()
{
    if (supervisor_task_ != nullptr)
    {
        return ESP_OK;
    }

    supervisor_stop_requested_ = false;
    supervisor_task_ =
        xTaskCreateStatic(SetupBleService::supervisorTask,
                          GeneratedConfig::Bluetooth::kSetupBleSupName, SUPERVISOR_STACK_BYTES,
                          this, GeneratedConfig::Bluetooth::kSetupBleSupPriority,
                          s_supervisor_stack, &s_supervisor_task_storage);

    if (supervisor_task_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create setup BLE supervisor task");
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

esp_err_t SetupBleService::stop()
{
    supervisor_stop_requested_ = true;
    stopBle();
    return ESP_OK;
}

} // namespace PMBluetooth
