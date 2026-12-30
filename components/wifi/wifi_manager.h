// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_manager.h
 * @brief Wi-Fi manager: STA link, setup SoftAP and mDNS
 *
 * Manages the Wi-Fi STA connection with automatic reconnection. Credentials
 * are stored in NVS (via ConfigManager) and can be updated at runtime
 * through the web interface. It also runs the setup SoftAP, and the mDNS
 * responder while connected as STA.
 *
 * Network up/down changes are published through PMCore::ConnectivityNotifier
 * (notifyState()); components that depend on the network subscribe there.
 * No ESP events are posted.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/component_registry.h"
#include "esp_err.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/timers.h"
#include "provisioning_identity.h"
#include "mdns_announcer.h"
#include "wifi_limits.h"
#include "wifi_scan_cache.h"
#include "wifi_scan_list.h"
#include "wifi_recovery_policy.h"
#include "wifi_roam_policy.h"

namespace PMWifi
{

/** Delay before an on-request hotspot opens or closes (it runs on the reconnect timer). */
static constexpr uint32_t kSetupRequestDelayMs = 50U;

/** Delay before the hotspot opens while online: lets the HTTP reply that asked for it leave. */
static constexpr uint32_t kSetupRequestOnlineDelayMs = 1500U;

/// Period of the recovery supervision tick (deadlines, hotspot timers, verification).
static constexpr uint32_t kWifiSupervisionPeriodMs = 1000U;

/**
 * @brief WiFi connection state
 */
enum class WiFiState
{
    NOT_INITIALIZED, ///< WiFi stack not yet initialized
    DISCONNECTED,    ///< WiFi initialized but not connected
    CONNECTING,      ///< Connection attempt in progress
    CONNECTED,       ///< Associated to AP, waiting for IP
    GOT_IP,          ///< Fully connected with IP address
    ERROR            ///< Unrecoverable error
};

/**
 * @brief Provisioning identity "<prefix>-XXXXXX": board wifi.ap_ssid_prefix plus the last
 *        three STA MAC bytes. The SoftAP SSID, the BLE setup name and the setup QR use it.
 *
 * @param buf     Output, at least kProvisioningSsidLength bytes for the full name
 * @param buf_len Size of @p buf
 */
void formatProvisioningName(char *buf, size_t buf_len);

/**
 * @brief The last three STA MAC bytes as "XXXXXX": the suffix of the setup SSID, the BLE name
 *        and the mDNS "mac" record
 *
 * @param out     Output, kMacSuffixLength bytes for the whole suffix
 * @param out_len Size of @p out
 * @return The esp_read_mac() result; the suffix is "000000" when the MAC cannot be read
 */
esp_err_t formatStaMacSuffix(char *out, size_t out_len);

/**
 * @brief WiFi Station Manager
 *
 * Implements IComponent for lifecycle management. Handles:
 * - ESP-IDF WiFi STA mode initialization
 * - NVS credential loading/saving
 * - Automatic reconnection with exponential backoff
 * - Roaming to a stronger access point of the same network (wifi_roam_policy.h)
 * - DHCP and mDNS hostname configuration
 * - mDNS announcement (`<hostname>.local`, `_http._tcp`) while connected as STA
 * - Network up/down notifications through PMCore::ConnectivityNotifier
 */
/// What moved the station to another access point (status.wifi.last_roam.by).
enum class RoamKind : uint8_t
{
    NONE = 0U,   ///< No roam since boot
    SIGNAL,      ///< Our own: the link was weak and another access point stronger
    ACCESS_POINT ///< The access point asked (802.11v BSS transition)
};

/// The last roam since boot (status.wifi.last_roam).
struct RoamRecord
{
    RoamKind by;
    uint8_t from[6];
    int8_t from_rssi;
    bool has_to;     ///< `to` is known (set on the next association)
    uint8_t to[6];
    int8_t to_rssi;  ///< 0 until read after the station has an address
};

class WiFiManager : public PMCore::IComponent
{
  public:
    WiFiManager();
    ~WiFiManager() override;

    // IComponent interface
    const char *getName() const override
    {
        return "wifi_manager";
    }
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override
    {
        return state_ == WiFiState::GOT_IP;
    }

    // ===== Configuration =====

    /**
     * @brief Set WiFi credentials
     *
     * In station mode they are saved as unverified (wifi_credential_store.h):
     * the set they replace is kept until the new one gets an address, and the
     * recovery policy goes back to it if the new one never works. While the
     * setup hotspot is up they stay in RAM only, and are saved once the
     * portal's test join with them succeeds.
     *
     * @param ssid Network SSID
     * @param password Network password, "" for an open network; nullptr keeps the
     *        current one when @p ssid is the configured network, else means open
     * @param reconnect_immediately If true, trigger reconnect right away
     * @return ESP_OK on success
     */
    esp_err_t setCredentials(const char *ssid, const char *password,
                             bool reconnect_immediately = true);

    /**
     * @brief Clear persisted and in-memory Wi-Fi credentials without reconnecting
     * @return ESP_OK on success
     */
    esp_err_t clearPersistedCredentials();

    /**
     * @brief Reconnect using currently configured credentials
     *
     * Intended for flows where credentials are persisted first and reconnect
     * should happen after an in-flight operation (such as an HTTP response).
     *
     * @return ESP_OK on reconnect request acceptance
     */
    esp_err_t reconnectWithConfiguredCredentials();

    /**
     * @brief Reconnect action (web, fault banner): a fresh attempt now
     *
     * Clears the retry counters. From the setup hotspot it tries the stored
     * credentials (an on-request hotspot closes first); otherwise it rejoins
     * the saved network. Runs on the reconnect timer.
     *
     * @return ESP_OK when queued; ESP_ERR_INVALID_STATE when Wi-Fi is down or
     *         nothing is saved
     */
    esp_err_t requestReconnect();

    /**
     * @brief Open the setup hotspot on request, keeping every saved setting
     *
     * The same SoftAP and portal as first-time setup, opened by the user (the
     * Bitcube hold while offline, the 3 s button, the web action). Online, the
     * station leaves its network for as long as the hotspot is up. Retries to
     * the saved network pause meanwhile (they would hop the radio off the
     * hotspot's channel). Nothing is erased; the portal only replaces the
     * Wi-Fi name and password, and only once a test join with them works. It
     * closes after 10 min with no phone on it, or 30 min in total. Runs on the
     * reconnect timer, like the automatic fallback, so it never races a retry.
     *
     * @return ESP_OK when queued; ESP_ERR_INVALID_STATE when Wi-Fi is down or
     *         the hotspot is already up
     */
    esp_err_t openSetupHotspot();

    /**
     * @brief Close a hotspot opened by openSetupHotspot() and retry the saved network
     *
     * Only the on-request hotspot closes this way: first-time setup and the
     * wrong-password fallback have nothing to go back to.
     *
     * @return ESP_OK when queued; ESP_ERR_INVALID_STATE otherwise
     */
    esp_err_t closeSetupHotspot();

    /**
     * @brief True while the hotspot is up because the user opened it
     */
    bool isSetupHotspotOnRequest() const
    {
        return getProvisioningReason() == ProvisioningReason::ON_REQUEST;
    }

    /**
     * @brief How many times an on-request hotspot failed to come up this boot
     *
     * openSetupHotspot() only queues the request, so a SoftAP that refuses to
     * start is reported here; a display shows its "did not open" line when the
     * count goes up. A count, not a flag, so several readers can watch it.
     */
    uint8_t getSetupHotspotOpenFailures() const
    {
        return setup_open_failures_;
    }

    /// Why the setup hotspot is up (NONE when it is not). The recovery policy owns it.
    ProvisioningReason getProvisioningReason() const;

    /// Seconds until an on-request hotspot closes by itself; 0 when none is open.
    uint32_t getSetupHotspotClosesInS() const;

    /// Phones on the setup hotspot (0 when it is not up).
    uint8_t getProvisioningClientCount() const
    {
        return provisioning_ap_active_ ? provisioning_client_count_ : 0U;
    }

    /// The saved credentials have connected at least once (or predate the check).
    /// The recovery policy owns it.
    bool areCredentialsVerified() const;

    /// Raw ESP-IDF reason of the last station disconnect (0 when none since joining).
    uint16_t getLastDisconnectReasonCode() const
    {
        return (last_disconnect_reason_ == WIFI_REASON_UNSPECIFIED)
                   ? 0U
                   : static_cast<uint16_t>(last_disconnect_reason_);
    }

    /// Short name of the last disconnect reason ("NO_AP_FOUND", "AUTH_FAIL", ...).
    const char *getLastDisconnectReasonName() const;

    /// Times the device went offline since boot (WifiRecoveryPolicy::outages); a
    /// rejoin does not clear it, unlike getReconnectCount().
    uint32_t getOutageCount() const;

    /// Raw ESP-IDF reason of the disconnect that ended the last connection (0 when
    /// none since boot, or the last outage was a lost lease). Kept after rejoining.
    uint16_t getLastOutageReasonCode() const
    {
        return (last_outage_reason_ == WIFI_REASON_UNSPECIFIED)
                   ? 0U
                   : static_cast<uint16_t>(last_outage_reason_);
    }

    /// Short name of getLastOutageReasonCode().
    const char *getLastOutageReasonName() const;

    /// The access point the station is associated with: false when it is not.
    bool getApInfo(uint8_t bssid[6], uint8_t *channel) const;

    /// Roams since boot, ours and the access points' (never cleared).
    uint32_t getRoamCount() const;

    /// The last roam since boot: false when there has been none.
    bool getLastRoam(RoamRecord *out) const;

    /**
     * @brief Tell the manager how to ask whether someone is setting the miner up
     *
     * A BLE central connected to the setup service counts like a phone on the
     * hotspot: the fallback hotspot does not hop off-channel to retry the saved
     * network while it is in use. Injected so wifi never depends on bluetooth.
     */
    void setSetupPeerQuery(bool (*query)(void *ctx), void *ctx);

    /**
     * @brief Tell the manager whom to call when a setup hotspot opens
     *
     * Called once the hotspot is up, for every reason (first setup, a fallback,
     * on request), on the task that opened it (usually the Wi-Fi timer task), so
     * the callback must not block. DeviceGateway uses it to stop the
     * internet-only services and hand their stacks back for BLE setup.
     * Injected so wifi never depends on gateway.
     */
    void setSetupHotspotListener(void (*listener)(void *ctx), void *ctx);

    /**
     * @brief Tell the manager whether the setup BLE radio is up
     *
     * Wi-Fi/BLE coexistence needs modem sleep while the BT controller runs, and
     * mDNS needs it off (modem sleep drops most multicast). Call with true
     * before the controller starts and with false once it is deinitialised;
     * Wi-Fi power save follows. Injected so wifi never depends on bluetooth.
     */
    void setSetupBleRadioActive(bool active)
    {
        mdns_.setSetupBleRadioActive(active);
    }

    /**
     * @brief True when the last failure to join was the network not being there
     *        (out of range, switched off, renamed), rather than being refused
     */
    bool lastFailureWasNetworkMissing() const;

    /**
     * @brief Check whether the last provisioning STA connect test failed
     * @return true when credentials were rejected during setup while AP remains active
     */
    bool hadProvisioningConnectTestFailure() const
    {
        return provisioning_test_failed_;
    }

    /**
     * @brief Check whether a provisioning STA connect test is in progress
     * @return true while AP remains up and STA credentials are being validated
     */
    bool isProvisioningConnectTestActive() const
    {
        return provisioning_sta_test_active_;
    }

    /**
     * @brief Set DHCP and mDNS hostname
     * @param hostname Hostname string
     * @return ESP_OK on success
     */
    esp_err_t setHostname(const char *hostname);

    /**
     * @brief Get the hostname mDNS is actually announcing
     *
     * Differs from the configured hostname when another host on the network
     * already owned the name and mDNS renamed this device (e.g. "bitcube-2").
     *
     * @param buf Output buffer
     * @param buf_len Buffer length
     * @return ESP_OK on success, ESP_ERR_INVALID_STATE if mDNS is not running
     */
    esp_err_t getAnnouncedHostname(char *buf, size_t buf_len) const
    {
        return mdns_.getAnnouncedHostname(buf, buf_len);
    }

    // ===== Status =====

    /**
     * @brief Get current WiFi state
     * @return Current WiFiState
     */
    WiFiState getState() const
    {
        return state_;
    }

    /**
     * @brief Check if WiFi has an IP address
     * @return true if connected with IP
     */
    bool hasIP() const
    {
        return state_ == WiFiState::GOT_IP;
    }

    /**
     * @brief Get current IP address
     * @return IP address as uint32_t (network byte order), 0 if not connected
     */
    uint32_t getIPAddress() const
    {
        return ip_address_;
    }

    /**
     * @brief Get current SSID
     * @param buf Output buffer
     * @param buf_len Buffer length
     * @return ESP_OK on success
     */
    esp_err_t getSSID(char *buf, size_t buf_len) const;
    /** The configured network's password (a product can show it as a Wi-Fi QR code). */
    esp_err_t getPassword(char *buf, size_t buf_len) const;

    /**
     * @brief Get RSSI (signal strength)
     * @return RSSI in dBm, 0 if not connected
     */
    int8_t getRSSI() const;

    /**
     * @brief Start a background scan for visible networks
     *
     * Never blocks: results land in the scan cache on WIFI_EVENT_SCAN_DONE. The
     * caller is usually the single httpd task, which has to keep serving the
     * setup page meanwhile. Refused while a scan runs, during the
     * portal's test join, and within 10 s of the last scan (each one hops the
     * radio off the hotspot channel). The hotspot scans once as it opens, before
     * a phone has joined.
     *
     * @return ESP_OK when started; ESP_ERR_NOT_FINISHED when refused for one of
     *         the reasons above; ESP_ERR_INVALID_STATE when Wi-Fi is down
     */
    esp_err_t requestNetworkScan();

    /**
     * @brief Copy the deduplicated networks of the last completed scan, strongest first
     *
     * @param out_networks Output array
     * @param max_networks Output array capacity
     * @param out_count    Number of entries written
     * @param out_age_ms   Age of the result; UINT32_MAX when no scan has completed (optional)
     * @param out_scanning True while a scan is running (optional)
     */
    void getScannedNetworks(ScannedNetwork *out_networks, size_t max_networks, size_t *out_count,
                            uint32_t *out_age_ms, bool *out_scanning) const
    {
        scan_cache_.getScannedNetworks(out_networks, max_networks, out_count, out_age_ms,
                                       out_scanning);
    }

    /**
     * @brief Get reconnection attempt count
     * @return Retries scheduled since the last association or fresh attempt
     *         (WifiRecoveryPolicy::retryAttempts)
     */
    uint8_t getReconnectCount() const;

    /**
     * @brief Check if provisioning SoftAP fallback is active
     *
     * Provisioning mode is enabled when no SSID is stored, after the saved
     * network refuses the password (or its security) a few times, when newly
     * saved credentials never worked and there is no previous set to go back
     * to, and on request (openSetupHotspot); PMWifi::ProvisioningReason names
     * each case. A saved network that is simply not there is retried, never
     * abandoned. The device then hosts the settings page over SoftAP.
     *
     * @return true when provisioning AP mode is active
     */
    bool isProvisioningAPActive() const
    {
        return provisioning_ap_active_;
    }

    /**
     * @brief Check if at least one station is connected to provisioning AP
     *
     * @return true when a client is associated with the provisioning SoftAP
     */
    bool isProvisioningClientConnected() const
    {
        return provisioning_ap_active_ && (provisioning_client_count_ > 0U);
    }

    /**
     * @brief Get provisioning AP IPv4 address
     *
     * @return AP IP address in host byte order, 0 when unavailable
     */
    uint32_t getProvisioningAPIPAddress() const;

    /**
     * @brief Get provisioning AP SSID
     *
     * @param buf Output buffer
     * @param buf_len Buffer length
     * @return ESP_OK on success, ESP_ERR_INVALID_STATE if AP provisioning is inactive
     */
    esp_err_t getProvisioningSSID(char *buf, size_t buf_len) const;

    /**
     * @brief Get provisioning AP password
     *
     * @param buf Output buffer
     * @param buf_len Buffer length
     * @return ESP_OK on success, ESP_ERR_INVALID_STATE if AP provisioning is inactive
     */
    esp_err_t getProvisioningPassword(char *buf, size_t buf_len) const;

    /**
     * @brief Get provisioning Wi-Fi QR payload
     *
     * Payload is context-aware:
     *   - no AP clients: Wi-Fi QR (WIFI:T:nopass;S:<ssid>;;)
     *   - AP client connected: settings URL QR (http://192.168.4.1/config)
     *
     * @param buf Output buffer
     * @param buf_len Buffer length
     * @return ESP_OK on success, ESP_ERR_INVALID_STATE if AP provisioning is inactive
     */
    esp_err_t getProvisioningQrPayload(char *buf, size_t buf_len) const;

    /**
     * @brief Get provisioning settings URL
     *
     * @param buf Output buffer
     * @param buf_len Buffer length
     * @return ESP_OK on success, ESP_ERR_INVALID_STATE if AP provisioning is inactive
     */
    esp_err_t getProvisioningSettingsUrl(char *buf, size_t buf_len) const;

  private:
    enum class ReconnectAction
    {
        NONE,
        CONNECT,
        FULL_RECONFIGURE,
        WIFI_STACK_RESTART,
        ENTER_PROVISIONING,
        PROVISIONING_TEST_RETRY,
        PROVISIONING_TEST_TIMEOUT,
        OPEN_SETUP_ON_REQUEST,
        CLOSE_SETUP_ON_REQUEST,
        DHCP_RETRY,
        ROAM,
        ROAM_JOIN,
        REVERT_CREDENTIALS,
        RETRY_FROM_AP,
        USER_RECONNECT,
        REBOOT
    };

    // ESP event handlers (static → instance dispatch)
    static void wifiEventHandler(void *arg, esp_event_base_t event_base, int32_t event_id,
                                 void *event_data);
    static void ipEventHandler(void *arg, esp_event_base_t event_base, int32_t event_id,
                               void *event_data);

    // Instance event handlers
    void onWifiEvent(int32_t event_id, void *event_data);
    void onIPEvent(int32_t event_id, void *event_data);

    // Internal helpers
    esp_err_t loadCredentialsFromNVS();
    esp_err_t connectToConfiguredNetwork();
    esp_err_t connectFromProvisioningTest();
    /// @p target: join this access point only; nullptr: the strongest of the network.
    esp_err_t configureStaConnection(const ScannedNetwork *target);
    /// The strongest access point that is not avoided, when one is avoided and a scan is fresh.
    bool findJoinTarget(ScannedNetwork *out) const;
    esp_err_t joinRoamTarget();
    /// The policy has given a roam up: its target is avoided and the kept address goes.
    void onRoamFailed();
    void dropHeldAddress();
    void finalizeProvisioningStaSuccess();
    void abortProvisioningStaTest();
    void handleProvisioningTestDisconnect(wifi_err_reason_t reason);
    void scheduleProvisioningTestAction(ReconnectAction action, uint32_t delay_ms);
    void queueTimerAction(ReconnectAction action, uint32_t delay_ms);
    void armReconnectTimer(uint32_t delay_ms);
    void cancelPendingReconnect();
    /// The pending action is a setup hotspot open/close the user asked for (reconnect_lock_ held).
    bool isSetupRequestPendingLocked() const;
    esp_err_t startProvisioningAP(ProvisioningReason reason);
    void markProvisioningApDown();
    static uint32_t nowMs();
    void applyPolicyDecision(const WifiPolicyDecision &decision);
    void publishPolicyFaults();
    void onConnectStartFailed();
    void revertToPreviousCredentials();
    void performStackRestart();
    void performVerification();
    void closeOnRequestHotspot();
    static void supervisionTimerCallback(TimerHandle_t timer);
    void superviseRoaming();
    void evaluateRoamScan(const wifi_ap_record_t &ap, uint32_t now_ms);
    /// The access point the station is on gave no address: avoid it and look for another.
    void avoidCurrentAccessPoint(bool scan);
    /// roam_lock_ held.
    void recordRoamStartLocked(RoamKind by, const uint8_t from[6], int8_t from_rssi);
    static esp_err_t reconnectActionHandler(void *ctx);
    static esp_err_t openSetupActionHandler(void *ctx);
    void requestHotspotScan();
    void buildProvisioningIdentity();
    void buildProvisioningQrPayload();
    static void mdnsHostnameChangedCallback(const char *hostname, void *arg);
    void notifyState(WiFiState new_state);
    void scheduleReconnect(ReconnectAction action, uint32_t min_delay_ms);
    static void reconnectTimerCallback(TimerHandle_t timer);
    // The timer action executor: the provisioning gate and the dispatch, then one helper per kind
    // of action.
    void runTimerAction(ReconnectAction action);
    void runProvisioningTestStep(ReconnectAction action);
    void runStationRetry(ReconnectAction action);
    void runSetupHotspotAction(ReconnectAction action);
    void runUserReconnect();

    // State
    WiFiState state_ = WiFiState::NOT_INITIALIZED;
    uint32_t ip_address_ = 0;
    wifi_err_reason_t last_disconnect_reason_ = WIFI_REASON_UNSPECIFIED;
    wifi_err_reason_t last_outage_reason_ = WIFI_REASON_UNSPECIFIED;
    ReconnectAction reconnect_action_ = ReconnectAction::NONE;
    portMUX_TYPE reconnect_lock_ = portMUX_INITIALIZER_UNLOCKED;

    // Recovery decisions (pure). Called from the event loop and the timer task,
    // so every call holds policy_lock_; faults are published outside it.
    WifiRecoveryPolicy policy_;
    mutable portMUX_TYPE policy_lock_ = portMUX_INITIALIZER_UNLOCKED;
    ProvisioningReason pending_provisioning_reason_ = ProvisioningReason::NONE;
    volatile bool verification_pending_ = false; ///< Got an address on unverified credentials
    bool portal_credentials_pending_ = false;    ///< Set from the portal; RAM only until they work
    bool background_ap_retry_ = false;           ///< The test join is the hotspot's own retry
    uint8_t setup_open_failures_ = 0U; ///< Written on the timer task only
    bool (*setup_peer_query_)(void *ctx) = nullptr;
    void *setup_peer_query_ctx_ = nullptr;
    void (*setup_hotspot_listener_)(void *ctx) = nullptr;
    void *setup_hotspot_listener_ctx_ = nullptr;

    // Configuration
    char ssid_[kMaxSsidLength] = {};
    char password_[kMaxPasswordLength] = {};
    char hostname_[kMaxHostnameLength] = {};
    char provisioning_ssid_[kProvisioningSsidLength] = {};
    char provisioning_password_[kProvisioningPasswordLength] = {};
    char provisioning_qr_payload_[kProvisioningQrPayloadLength] = {};
    uint8_t provisioning_client_count_ = 0U;

    // Background scan and its cached result (wifi_scan_cache.h)
    WifiScanCache scan_cache_;

    // Roaming (pure decisions) and its record. The supervision tick (timer task) and the
    // disconnect and connect events (event loop) use them, httpd reads them: roam_lock_.
    WifiRoamPolicy roam_policy_;
    RoamRecord last_roam_ = {};
    uint32_t roam_count_ = 0U;
    bool roam_awaiting_join_ = false; ///< The next association fills last_roam_.to
    bool roam_awaiting_rssi_ = false; ///< The next tick with an address fills last_roam_.to_rssi
    ScannedNetwork roam_target_ = {}; ///< Joined or to be joined by the roam; channel 0: unknown
    uint32_t roam_started_ms_ = 0U;   ///< Left the old access point
    uint32_t roam_joined_ms_ = 0U;    ///< Associated with the new one
    bool sta_directed_ = false;       ///< The driver's config names one access point
    mutable portMUX_TYPE roam_lock_ = portMUX_INITIALIZER_UNLOCKED;

    // ESP-IDF handles
    esp_netif_t *sta_netif_ = nullptr;
    esp_netif_t *ap_netif_ = nullptr;
    esp_event_handler_instance_t wifi_event_handle_ = nullptr;
    esp_event_handler_instance_t ip_event_handle_ = nullptr;

    // Reconnect timer (non-blocking deferred reconnect)
    TimerHandle_t reconnect_timer_ = nullptr;
    StaticTimer_t reconnect_timer_storage_ = {};

    // Supervision timer (periodic policy tick)
    TimerHandle_t supervision_timer_ = nullptr;
    StaticTimer_t supervision_timer_storage_ = {};

    // Runtime mode flags
    bool wifi_started_ = false;
    bool provisioning_ap_active_ = false;
    bool provisioning_sta_test_active_ = false;
    bool provisioning_test_failed_ = false;

    // mDNS responder and Wi-Fi power save (mdns_announcer.h)
    MdnsAnnouncer mdns_;
};

} // namespace PMWifi
