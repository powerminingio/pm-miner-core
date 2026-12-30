// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_manager.cpp
 * @brief WiFi Station Manager implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "wifi_manager.h"
#include "wifi/wifi_nvs_keys.h"
#include "provisioning_identity.h"
#include "setup_hotspot_address.h"
#include "sta_address_hold.h"
#include "sta_dns_fallback.h"
#include "wifi_disconnect_reason.h"
#include "wifi_credential_store.h"
#include "core/connectivity_notifier.h"
#include "core/config_manager.h"
#include "core/factory_reset.h"
#include "core/fault_actions.h"
#include "core/fault_registry.h"
#include "core/generated/board_config.h"
#include "core/input_validation.h"
#include "core/restart_sequence.h"
#include "helpers/format/bounded_copy.h"
#include "helpers/memory/heap_caps_helper.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include <cstdio>
#include <cstring>

static const char *const TAG = "WiFiManager";

static constexpr uint8_t kProvisioningApChannel = 1U;
static constexpr uint8_t kProvisioningMaxConnections = 4U;
/// Retry delay when the setup hotspot itself refuses to start.
static constexpr uint32_t kProvisioningStartRetryMs = 5000U;
/// A scan older than this does not choose the access point to join.
static constexpr uint32_t kJoinTargetMaxAgeMs = 30000U;

namespace PMWifi
{

namespace
{
/// A getter's copy out: ESP_ERR_INVALID_ARG for a missing source or buffer.
static esp_err_t copyToBuffer(const char *src, char *dst, size_t dst_len)
{
    if (src == nullptr || dst == nullptr || dst_len == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    PMHelpers::copyBounded(dst, dst_len, src);
    return ESP_OK;
}

static const char *provisioningReasonLabel(ProvisioningReason reason)
{
    switch (reason)
    {
    case ProvisioningReason::NO_CREDENTIALS:
        return "no Wi-Fi saved";
    case ProvisioningReason::AUTH_FAILED:
        return "the saved network refused the password";
    case ProvisioningReason::SECURITY_MISMATCH:
        return "the saved network's security did not match";
    case ProvisioningReason::UNVERIFIED_FAILED:
        return "the new Wi-Fi settings never connected";
    case ProvisioningReason::ON_REQUEST:
        return "opened on request";
    default:
        return "";
    }
}

} // namespace

WiFiManager::WiFiManager()
{
    // Create one-shot reconnect timer (does not start automatically)
    reconnect_timer_ =
        xTimerCreateStatic("wifi_reconnect", pdMS_TO_TICKS(1U), pdFALSE, this,
                           &WiFiManager::reconnectTimerCallback, &reconnect_timer_storage_);
    if (reconnect_timer_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create reconnect timer");
    }

    // Periodic recovery tick: DHCP deadline, hotspot timers and retries,
    // verification of new credentials. Started with the radio.
    supervision_timer_ =
        xTimerCreateStatic("wifi_supervise", pdMS_TO_TICKS(kWifiSupervisionPeriodMs), pdTRUE,
                           this, &WiFiManager::supervisionTimerCallback,
                           &supervision_timer_storage_);
    if (supervision_timer_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create supervision timer");
    }
}

WiFiManager::~WiFiManager()
{
    stop();

    if (reconnect_timer_ != nullptr)
    {
        (void)xTimerStop(reconnect_timer_, 0U);
        reconnect_timer_ = nullptr;
    }
    if (supervision_timer_ != nullptr)
    {
        (void)xTimerStop(supervision_timer_, 0U);
        supervision_timer_ = nullptr;
    }
}

// ===== IComponent Lifecycle =====

esp_err_t WiFiManager::initialize()
{
    ESP_LOGI(TAG, "Initializing WiFi manager...");

    // Initialize TCP/IP stack (safe to call multiple times)
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGE(TAG, "Failed to init netif: %s", esp_err_to_name(err));
        return err;
    }

    // Create default event loop (safe to call multiple times)
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGE(TAG, "Failed to create event loop: %s", esp_err_to_name(err));
        return err;
    }

    // Create default WiFi STA netif
    sta_netif_ = esp_netif_create_default_wifi_sta();
    if (sta_netif_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create STA netif");
        return ESP_FAIL;
    }

    (void)configureStaPersistentFallbackDns(sta_netif_);

    // Initialize WiFi with default config
    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&wifi_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to init WiFi: %s", esp_err_to_name(err));
        return err;
    }

    // Keep WiFi config in RAM only. Credentials are managed via ConfigManager/NVS.
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set WiFi storage to RAM: %s", esp_err_to_name(err));
        return err;
    }

    // Register event handlers
    err = esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &WiFiManager::wifiEventHandler, this, &wifi_event_handle_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register WiFi event handler: %s", esp_err_to_name(err));
        return err;
    }

    // Every IP event: STA_GOT_IP and STA_LOST_IP are handled, the rest ignored.
    err = esp_event_handler_instance_register(
        IP_EVENT, ESP_EVENT_ANY_ID, &WiFiManager::ipEventHandler, this, &ip_event_handle_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register IP event handler: %s", esp_err_to_name(err));
        return err;
    }

    // Set WiFi mode to STA
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set WiFi mode: %s", esp_err_to_name(err));
        return err;
    }

    // Load hostname from board config
    const char *default_hostname = "";
    const BoardConfig::WiFiConfig *wifi_cfg_board = BoardConfig::getWiFiConfig();
    if (wifi_cfg_board != nullptr && wifi_cfg_board->hostname != nullptr)
    {
        default_hostname = wifi_cfg_board->hostname;
        PMHelpers::copyBounded(hostname_, sizeof(hostname_), wifi_cfg_board->hostname);
    }

    if (!PMCore::isValidDhcpHostname(hostname_, true))
    {
        ESP_LOGW(TAG, "Board hostname invalid, clearing");
        hostname_[0] = '\0';
    }

    // Override hostname from NVS if present. An empty or invalid stored name is not a name:
    // the board default applies (an empty one reached NVS from a blank setup-wizard field).
    char stored_hostname[sizeof(hostname_)] = {};
    PMHelpers::copyBounded(stored_hostname, sizeof(stored_hostname), hostname_);
    size_t host_len = sizeof(stored_hostname);
    PMCore::ConfigManager::instance().getString(NVS_KEY_WIFI_HOST, stored_hostname, &host_len);
    const char *effective_hostname =
        PMCore::effectiveDhcpHostname(stored_hostname, default_hostname);
    if (std::strcmp(effective_hostname, stored_hostname) != 0)
    {
        ESP_LOGW(TAG, "Stored hostname empty or invalid, using the board default");
    }
    PMHelpers::copyBounded(hostname_, sizeof(hostname_), effective_hostname);

    // Set hostname on netif
    if (hostname_[0] != '\0')
    {
        esp_netif_set_hostname(sta_netif_, hostname_);
        ESP_LOGI(TAG, "Hostname: %s", hostname_);
    }

    // Load credentials from NVS
    loadCredentialsFromNVS();
    const StoredCredentialState stored =
        loadStoredCredentialState(PMCore::ConfigManager::instance());
    portENTER_CRITICAL(&policy_lock_);
    policy_.setCredentialState(stored.verified, stored.has_previous);
    portEXIT_CRITICAL(&policy_lock_);
    if (!stored.verified)
    {
        ESP_LOGI(TAG, "Saved Wi-Fi credentials have not connected yet%s",
                 stored.has_previous ? " (previous network kept)" : "");
    }

    wifi_started_ = false;
    provisioning_ap_active_ = false;
    provisioning_client_count_ = 0U;
    provisioning_ssid_[0] = '\0';
    provisioning_password_[0] = '\0';
    provisioning_qr_payload_[0] = '\0';

    state_ = WiFiState::DISCONNECTED;
    portENTER_CRITICAL(&policy_lock_);
    policy_.clearRetryBackoff();
    portEXIT_CRITICAL(&policy_lock_);
    last_disconnect_reason_ = WIFI_REASON_UNSPECIFIED;
    reconnect_action_ = ReconnectAction::NONE;
    ESP_LOGI(TAG, "WiFi manager initialized");
    return ESP_OK;
}

esp_err_t WiFiManager::start()
{
    ESP_LOGI(TAG, "Starting WiFi...");

    // Start WiFi driver
    esp_err_t err = esp_wifi_start();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to start WiFi: %s", esp_err_to_name(err));
        notifyState(WiFiState::ERROR);
        return err;
    }
    wifi_started_ = true;

    portENTER_CRITICAL(&policy_lock_);
    policy_.reset(nowMs());
    portEXIT_CRITICAL(&policy_lock_);

    // The remedies this component can perform; the web and the fault banner
    // offer them only while a handler is registered.
    (void)PMCore::registerFaultActionHandler(PMCore::FaultAction::RECONNECT_WIFI,
                                             &WiFiManager::reconnectActionHandler, this);
    (void)PMCore::registerFaultActionHandler(PMCore::FaultAction::OPEN_WIFI_SETUP,
                                             &WiFiManager::openSetupActionHandler, this);

    if ((supervision_timer_ != nullptr) && (xTimerStart(supervision_timer_, 0U) != pdPASS))
    {
        ESP_LOGE(TAG, "Failed to start supervision timer");
    }

    if (ssid_[0] == '\0')
    {
        ESP_LOGW(TAG, "No WiFi credentials configured at boot, enabling provisioning AP");
        return startProvisioningAP(ProvisioningReason::NO_CREDENTIALS);
    }

    last_disconnect_reason_ = WIFI_REASON_UNSPECIFIED;
    reconnect_action_ = ReconnectAction::NONE;
    portENTER_CRITICAL(&policy_lock_);
    policy_.clearRetryBackoff();
    portEXIT_CRITICAL(&policy_lock_);
    return connectToConfiguredNetwork();
}

esp_err_t WiFiManager::stop()
{
    ESP_LOGI(TAG, "Stopping WiFi...");

    // Cancel any pending reconnect and the supervision tick
    if (supervision_timer_ != nullptr)
    {
        (void)xTimerStop(supervision_timer_, 0U);
    }
    if (reconnect_timer_ != nullptr)
    {
        (void)xTimerStop(reconnect_timer_, 0U);
    }
    portENTER_CRITICAL(&reconnect_lock_);
    reconnect_action_ = ReconnectAction::NONE;
    portEXIT_CRITICAL(&reconnect_lock_);

    if (wifi_started_)
    {
        // wifi_started_ goes false first: the disconnect event that follows
        // then schedules nothing (scheduleReconnect refuses while stopped).
        wifi_started_ = false;
        esp_wifi_disconnect();
        esp_wifi_stop();
    }

    markProvisioningApDown();
    dropHeldAddress();

    // Before the STA netif is destroyed: mDNS holds a pointer to it.
    mdns_.stop();

    // Unregister event handlers
    if (wifi_event_handle_ != nullptr)
    {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handle_);
        wifi_event_handle_ = nullptr;
    }
    if (ip_event_handle_ != nullptr)
    {
        esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, ip_event_handle_);
        ip_event_handle_ = nullptr;
    }

    // Deinit WiFi
    esp_wifi_deinit();

    // Destroy netifs
    if (ap_netif_ != nullptr)
    {
        esp_netif_destroy_default_wifi(ap_netif_);
        ap_netif_ = nullptr;
    }
    if (sta_netif_ != nullptr)
    {
        esp_netif_destroy_default_wifi(sta_netif_);
        sta_netif_ = nullptr;
    }

    ip_address_ = 0;
    notifyState(WiFiState::DISCONNECTED);

    ESP_LOGI(TAG, "WiFi stopped");
    return ESP_OK;
}

// ===== Configuration =====

esp_err_t WiFiManager::setCredentials(const char *ssid, const char *password,
                                      bool reconnect_immediately)
{
    if (ssid == nullptr || !PMCore::isValidWiFiSsid(ssid, false))
    {
        return ESP_ERR_INVALID_ARG;
    }

    // No password given: the configured network keeps its own, any other one is open.
    const bool keep_password = (password == nullptr) && (std::strcmp(ssid, ssid_) == 0);
    const char *resolved_password =
        keep_password ? password_ : ((password != nullptr) ? password : "");
    if (!PMCore::isValidWiFiPassword(resolved_password, true))
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (provisioning_ap_active_)
    {
        // From the setup portal: RAM only until the test join with them works
        // (performVerification saves them on the next supervision tick), so a typo
        // never replaces what is saved and a reboot mid-test loses nothing that worked.
        PMHelpers::copyBounded(ssid_, sizeof(ssid_), ssid);
        if (!keep_password)
        {
            PMHelpers::copyBounded(password_, sizeof(password_), resolved_password);
        }
        portal_credentials_pending_ = true;
    }
    else
    {
        // Station mode: saved now, but unverified, with the set they replace kept.
        StoredCredentialState stored = {};
        const esp_err_t err = stageUnverifiedCredentials(PMCore::ConfigManager::instance(), ssid,
                                                         resolved_password, &stored);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to persist WiFi credentials");
            return err;
        }
        PMHelpers::copyBounded(ssid_, sizeof(ssid_), ssid);
        if (!keep_password)
        {
            PMHelpers::copyBounded(password_, sizeof(password_), resolved_password);
        }
        portENTER_CRITICAL(&policy_lock_);
        policy_.setCredentialState(stored.verified, stored.has_previous);
        policy_.restartAttempts();
        portEXIT_CRITICAL(&policy_lock_);
    }

    // If requested, reconnect with new credentials.
    if (reconnect_immediately && wifi_started_)
    {
        return reconnectWithConfiguredCredentials();
    }

    return ESP_OK;
}

esp_err_t WiFiManager::reconnectWithConfiguredCredentials()
{
    if (!wifi_started_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (ssid_[0] == '\0')
    {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_LOGI(TAG, "Reconnecting with configured credentials: %s", ssid_);
    last_disconnect_reason_ = WIFI_REASON_UNSPECIFIED;
    cancelPendingReconnect();
    portENTER_CRITICAL(&policy_lock_);
    policy_.clearRetryBackoff();
    policy_.restartAttempts();
    portEXIT_CRITICAL(&policy_lock_);
    portENTER_CRITICAL(&roam_lock_);
    roam_policy_.clearAvoided();
    portEXIT_CRITICAL(&roam_lock_);
    if (provisioning_ap_active_)
    {
        background_ap_retry_ = false;
        return connectFromProvisioningTest();
    }
    return connectToConfiguredNetwork();
}

esp_err_t WiFiManager::requestReconnect()
{
    if (!wifi_started_ || (ssid_[0] == '\0') || (reconnect_timer_ == nullptr))
    {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "Wi-Fi reconnect requested");
    // Online, the rejoin drops the link: let the HTTP reply that asked for it leave first.
    queueTimerAction(ReconnectAction::USER_RECONNECT,
                     hasIP() ? kSetupRequestOnlineDelayMs : kSetupRequestDelayMs);
    return ESP_OK;
}

esp_err_t WiFiManager::openSetupHotspot()
{
    if (!wifi_started_ || provisioning_ap_active_ || (reconnect_timer_ == nullptr))
    {
        return ESP_ERR_INVALID_STATE;
    }
    // Online, the station leaves its network when the hotspot comes up: give
    // the HTTP reply (web action) time to leave first.
    const bool online = hasIP();
    ESP_LOGI(TAG, "Setup hotspot requested%s", online ? " (leaving the network)" : "");
    queueTimerAction(ReconnectAction::OPEN_SETUP_ON_REQUEST,
                     online ? kSetupRequestOnlineDelayMs : kSetupRequestDelayMs);
    return ESP_OK;
}

ProvisioningReason WiFiManager::getProvisioningReason() const
{
    if (!provisioning_ap_active_)
    {
        return ProvisioningReason::NONE;
    }
    portENTER_CRITICAL(&policy_lock_);
    const ProvisioningReason reason = policy_.apReason();
    portEXIT_CRITICAL(&policy_lock_);
    return reason;
}

bool WiFiManager::areCredentialsVerified() const
{
    portENTER_CRITICAL(&policy_lock_);
    const bool verified = policy_.credentialsVerified();
    portEXIT_CRITICAL(&policy_lock_);
    return verified;
}

uint8_t WiFiManager::getReconnectCount() const
{
    portENTER_CRITICAL(&policy_lock_);
    const uint8_t count = policy_.retryAttempts();
    portEXIT_CRITICAL(&policy_lock_);
    return count;
}

uint32_t WiFiManager::getSetupHotspotClosesInS() const
{
    if (!isSetupHotspotOnRequest())
    {
        return 0U;
    }
    portENTER_CRITICAL(&policy_lock_);
    const uint32_t ms = policy_.onRequestClosesInMs(nowMs());
    portEXIT_CRITICAL(&policy_lock_);
    return (ms + 999U) / 1000U;
}

const char *WiFiManager::getLastDisconnectReasonName() const
{
    return wifiReasonToString(last_disconnect_reason_);
}

uint32_t WiFiManager::getOutageCount() const
{
    portENTER_CRITICAL(&policy_lock_);
    const uint32_t count = policy_.outages();
    portEXIT_CRITICAL(&policy_lock_);
    return count;
}

const char *WiFiManager::getLastOutageReasonName() const
{
    return wifiReasonToString(last_outage_reason_);
}

bool WiFiManager::getApInfo(uint8_t bssid[6], uint8_t *channel) const
{
    if ((bssid == nullptr) || (channel == nullptr) || !hasIP())
    {
        return false;
    }

    wifi_ap_record_t ap_info = {};
    if (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK)
    {
        return false;
    }
    (void)std::memcpy(bssid, ap_info.bssid, sizeof(ap_info.bssid));
    *channel = ap_info.primary;
    return true;
}

uint32_t WiFiManager::getRoamCount() const
{
    portENTER_CRITICAL(&roam_lock_);
    const uint32_t count = roam_count_;
    portEXIT_CRITICAL(&roam_lock_);
    return count;
}

bool WiFiManager::getLastRoam(RoamRecord *out) const
{
    if (out == nullptr)
    {
        return false;
    }
    portENTER_CRITICAL(&roam_lock_);
    *out = last_roam_;
    portEXIT_CRITICAL(&roam_lock_);
    return out->by != RoamKind::NONE;
}

void WiFiManager::recordRoamStartLocked(RoamKind by, const uint8_t from[6], int8_t from_rssi)
{
    last_roam_ = RoamRecord{};
    last_roam_.by = by;
    (void)std::memcpy(last_roam_.from, from, sizeof(last_roam_.from));
    last_roam_.from_rssi = from_rssi;
    if (roam_count_ < UINT32_MAX)
    {
        roam_count_++;
    }
    roam_awaiting_join_ = true;
    roam_awaiting_rssi_ = false;
    roam_started_ms_ = nowMs();
}

void WiFiManager::setSetupPeerQuery(bool (*query)(void *ctx), void *ctx)
{
    setup_peer_query_ctx_ = ctx;
    setup_peer_query_ = query;
}

void WiFiManager::setSetupHotspotListener(void (*listener)(void *ctx), void *ctx)
{
    setup_hotspot_listener_ctx_ = ctx;
    setup_hotspot_listener_ = listener;
}

esp_err_t WiFiManager::reconnectActionHandler(void *ctx)
{
    auto *self = static_cast<WiFiManager *>(ctx);
    return (self != nullptr) ? self->requestReconnect() : ESP_ERR_INVALID_STATE;
}

esp_err_t WiFiManager::openSetupActionHandler(void *ctx)
{
    auto *self = static_cast<WiFiManager *>(ctx);
    return (self != nullptr) ? self->openSetupHotspot() : ESP_ERR_INVALID_STATE;
}

esp_err_t WiFiManager::closeSetupHotspot()
{
    if (!isSetupHotspotOnRequest() || provisioning_sta_test_active_ || (reconnect_timer_ == nullptr))
    {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "Setup hotspot closed from the device");
    queueTimerAction(ReconnectAction::CLOSE_SETUP_ON_REQUEST, kSetupRequestDelayMs);
    return ESP_OK;
}

bool WiFiManager::lastFailureWasNetworkMissing() const
{
    return isTransientDisconnectReason(last_disconnect_reason_);
}

esp_err_t WiFiManager::setHostname(const char *hostname)
{
    if (hostname == nullptr || !PMCore::isValidDhcpHostname(hostname, true))
    {
        return ESP_ERR_INVALID_ARG;
    }

    // An empty name asks for the board's own: it must never be stored, or the device comes
    // up nameless and mDNS stays off until someone sets a name again.
    const BoardConfig::WiFiConfig *wifi_cfg_board = BoardConfig::getWiFiConfig();
    const char *board_hostname = (wifi_cfg_board != nullptr) ? wifi_cfg_board->hostname : nullptr;
    PMHelpers::copyBounded(hostname_, sizeof(hostname_),
                           PMCore::effectiveDhcpHostname(hostname, board_hostname));

    // Save to NVS
    esp_err_t err = PMCore::ConfigManager::instance().setString(NVS_KEY_WIFI_HOST, hostname_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to save hostname to NVS");
        return err;
    }

    // Apply to netif if initialized
    if (sta_netif_ != nullptr)
    {
        esp_netif_set_hostname(sta_netif_, hostname_);
    }

    mdns_.updateHostname(hostname_);

    return ESP_OK;
}

// ===== Status =====

esp_err_t WiFiManager::getSSID(char *buf, size_t buf_len) const
{
    return copyToBuffer(ssid_, buf, buf_len);
}

esp_err_t WiFiManager::getPassword(char *buf, size_t buf_len) const
{
    return copyToBuffer(password_, buf, buf_len);
}

int8_t WiFiManager::getRSSI() const
{
    if (state_ != WiFiState::GOT_IP && state_ != WiFiState::CONNECTED)
    {
        return 0;
    }

    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK)
    {
        return ap_info.rssi;
    }
    return 0;
}

esp_err_t WiFiManager::requestNetworkScan()
{
    if (!wifi_started_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_err_t err = esp_wifi_get_mode(&mode);
    if (err != ESP_OK)
    {
        return err;
    }
    if ((mode != WIFI_MODE_STA) && (mode != WIFI_MODE_APSTA))
    {
        return ESP_ERR_INVALID_STATE;
    }

    // The portal's test join owns the station interface; a scan would abort it.
    if (provisioning_sta_test_active_)
    {
        return ESP_ERR_NOT_FINISHED;
    }

    return scan_cache_.startScan();
}

void WiFiManager::requestHotspotScan()
{
    // Scan once as the hotspot opens, before a phone has joined, so the setup page
    // can list networks without hopping the radio off the hotspot channel while
    // someone is on it.
    const esp_err_t err = requestNetworkScan();
    if ((err != ESP_OK) && (err != ESP_ERR_NOT_FINISHED))
    {
        ESP_LOGW(TAG, "Hotspot network scan did not start: %s", esp_err_to_name(err));
    }
}

esp_err_t WiFiManager::getProvisioningSSID(char *buf, size_t buf_len) const
{
    if (!provisioning_ap_active_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return copyToBuffer(provisioning_ssid_, buf, buf_len);
}

esp_err_t WiFiManager::getProvisioningPassword(char *buf, size_t buf_len) const
{
    if (!provisioning_ap_active_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return copyToBuffer(provisioning_password_, buf, buf_len);
}

esp_err_t WiFiManager::getProvisioningQrPayload(char *buf, size_t buf_len) const
{
    if (!provisioning_ap_active_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    return copyToBuffer(provisioningQrText(provisioning_client_count_, provisioning_qr_payload_),
                        buf, buf_len);
}

esp_err_t WiFiManager::getProvisioningSettingsUrl(char *buf, size_t buf_len) const
{
    if (!provisioning_ap_active_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return copyToBuffer(kSetupSettingsUrl, buf, buf_len);
}

uint32_t WiFiManager::getProvisioningAPIPAddress() const
{
    if (!provisioning_ap_active_ || ap_netif_ == nullptr)
    {
        return 0U;
    }

    esp_netif_ip_info_t ip_info = {};
    if (esp_netif_get_ip_info(ap_netif_, &ip_info) == ESP_OK)
    {
        return ip_info.ip.addr;
    }

    return static_cast<uint32_t>(kSetupApIp[0]) |
           (static_cast<uint32_t>(kSetupApIp[1]) << 8U) |
           (static_cast<uint32_t>(kSetupApIp[2]) << 16U) |
           (static_cast<uint32_t>(kSetupApIp[3]) << 24U);
}

// ===== Static Event Handlers =====

void WiFiManager::wifiEventHandler(void *arg, esp_event_base_t event_base, int32_t event_id,
                                   void *event_data)
{
    (void)event_base;
    auto *self = static_cast<WiFiManager *>(arg);
    self->onWifiEvent(event_id, event_data);
}

void WiFiManager::ipEventHandler(void *arg, esp_event_base_t event_base, int32_t event_id,
                                 void *event_data)
{
    (void)event_base;
    auto *self = static_cast<WiFiManager *>(arg);
    self->onIPEvent(event_id, event_data);
}

// ===== Instance Event Handlers =====

void WiFiManager::onWifiEvent(int32_t event_id, void *event_data)
{
    switch (event_id)
    {
    case WIFI_EVENT_STA_START:
        ESP_LOGI(TAG, "WiFi STA started");
        break;

    case WIFI_EVENT_SCAN_DONE:
        scan_cache_.onScanDone(static_cast<const wifi_event_sta_scan_done_t *>(event_data));
        break;

    case WIFI_EVENT_STA_CONNECTED:
    {
        const auto *event = static_cast<const wifi_event_sta_connected_t *>(event_data);
        if (event != nullptr)
        {
            ESP_LOGI(TAG, "Associated to AP " MACSTR " on channel %u", MAC2STR(event->bssid),
                     static_cast<unsigned int>(event->channel));
            portENTER_CRITICAL(&roam_lock_);
            if (roam_awaiting_join_)
            {
                (void)std::memcpy(last_roam_.to, event->bssid, sizeof(last_roam_.to));
                last_roam_.has_to = true;
                roam_awaiting_join_ = false;
                roam_awaiting_rssi_ = true;
                (void)std::memcpy(roam_target_.bssid, event->bssid, sizeof(roam_target_.bssid));
                roam_target_.channel = event->channel;
                roam_joined_ms_ = nowMs();
            }
            portEXIT_CRITICAL(&roam_lock_);
        }
        else
        {
            ESP_LOGI(TAG, "Associated to AP");
        }
        if (!isStaAddressHeld())
        {
            notifyState(WiFiState::CONNECTED);
        }
        portENTER_CRITICAL(&policy_lock_);
        policy_.clearRetryBackoff();
        portEXIT_CRITICAL(&policy_lock_);
        cancelPendingReconnect();
        last_disconnect_reason_ = WIFI_REASON_UNSPECIFIED;
        if (!provisioning_ap_active_)
        {
            // DHCP has 30 s from here (the policy tick enforces it).
            portENTER_CRITICAL(&policy_lock_);
            policy_.onAssociated(nowMs());
            portEXIT_CRITICAL(&policy_lock_);
        }
        break;
    }

    case WIFI_EVENT_STA_DISCONNECTED:
    {
        const auto *event = static_cast<const wifi_event_sta_disconnected_t *>(event_data);
        wifi_err_reason_t reason = WIFI_REASON_UNSPECIFIED;
        if (event != nullptr)
        {
            reason = static_cast<wifi_err_reason_t>(event->reason);
        }

        if (provisioning_sta_test_active_)
        {
            if (event != nullptr)
            {
                ESP_LOGW(TAG, "Provisioning STA test disconnected (reason: %d, %s)",
                         static_cast<int>(event->reason), wifiReasonToString(reason));
            }
            handleProvisioningTestDisconnect(reason);
            break;
        }

        if (provisioning_ap_active_)
        {
            break;
        }

        if (event != nullptr)
        {
            ESP_LOGW(TAG, "Disconnected from AP " MACSTR " (reason: %d, %s, %d dBm)",
                     MAC2STR(event->bssid), static_cast<int>(event->reason),
                     wifiReasonToString(reason), static_cast<int>(event->rssi));
            if (reason == WIFI_REASON_BSS_TRANSITION_DISASSOC)
            {
                // The supplicant leaves for the access point the request named and joins it.
                ESP_LOGI(TAG, "Access point asked us to move (BSS transition)");
                portENTER_CRITICAL(&roam_lock_);
                roam_policy_.onRoamed(nowMs());
                recordRoamStartLocked(RoamKind::ACCESS_POINT, event->bssid, event->rssi);
                roam_target_ = ScannedNetwork{};
                portEXIT_CRITICAL(&roam_lock_);
            }
        }
        else
        {
            ESP_LOGW(TAG, "Disconnected from AP");
        }
        last_disconnect_reason_ = reason;

        // ESP-IDF's handler, and the hold in it, has run: a roam keeps the address and
        // nobody is told that the network went away.
        if (!isStaAddressHeld())
        {
            ip_address_ = 0;
            notifyState(WiFiState::DISCONNECTED);
        }

        // The policy decides what follows (wifi_recovery_policy.h); the action
        // runs on the reconnect timer, never on this event task.
        portENTER_CRITICAL(&policy_lock_);
        const uint32_t outages_before = policy_.outages();
        const bool was_roaming = policy_.roaming();
        const WifiPolicyDecision decision =
            policy_.onDisconnect(classifyDisconnect(reason), nowMs());
        const bool ended_a_connection = (policy_.outages() != outages_before);
        const bool roam_failed = was_roaming && !policy_.roaming();
        portEXIT_CRITICAL(&policy_lock_);
        if (ended_a_connection)
        {
            last_outage_reason_ = reason;
        }
        if (roam_failed)
        {
            onRoamFailed();
        }
        publishPolicyFaults();
        applyPolicyDecision(decision);
        break;
    }

    case WIFI_EVENT_AP_STACONNECTED:
    {
        if (!provisioning_ap_active_)
        {
            break;
        }

        if (provisioning_client_count_ < kProvisioningMaxConnections)
        {
            provisioning_client_count_++;
        }
        ESP_LOGI(TAG, "Provisioning AP station connected (%u active)",
                 static_cast<unsigned int>(provisioning_client_count_));
        break;
    }

    case WIFI_EVENT_AP_STADISCONNECTED:
    {
        if (!provisioning_ap_active_)
        {
            break;
        }

        if (provisioning_client_count_ > 0U)
        {
            provisioning_client_count_--;
        }
        ESP_LOGI(TAG, "Provisioning AP station disconnected (%u active)",
                 static_cast<unsigned int>(provisioning_client_count_));
        break;
    }

    default:
        break;
    }
}

void WiFiManager::onIPEvent(int32_t event_id, void *event_data)
{
    if (event_id == IP_EVENT_STA_LOST_IP)
    {
        if (provisioning_ap_active_ || (ip_address_ == 0U))
        {
            return;
        }
        // Still associated, but the lease is gone: the network is down for
        // everything above us, and DHCP gets its 30 s deadline again.
        ESP_LOGW(TAG, "Lost the IP address; waiting for DHCP");
        ip_address_ = 0;
        PMCore::ConnectivityNotifier::instance().publishNetworkState(
            PMCore::NetworkConnectivityState::DOWN);
        notifyState(WiFiState::CONNECTED);
        portENTER_CRITICAL(&policy_lock_);
        const uint32_t outages_before = policy_.outages();
        policy_.onLostIp(nowMs());
        const bool ended_a_connection = (policy_.outages() != outages_before);
        portEXIT_CRITICAL(&policy_lock_);
        if (ended_a_connection)
        {
            // A lost lease has no disconnect reason; don't leave an older one standing.
            last_outage_reason_ = WIFI_REASON_UNSPECIFIED;
        }
        return;
    }

    if (event_id == IP_EVENT_STA_GOT_IP)
    {
        auto *event = static_cast<ip_event_got_ip_t *>(event_data);
        const bool roamed = isStaAddressHeld();
        const bool kept = (ip_address_ == event->ip_info.ip.addr);
        endStaAddressHold();
        if (roamed)
        {
            portENTER_CRITICAL(&roam_lock_);
            const uint32_t gap_ms = roam_joined_ms_ - roam_started_ms_;
            portEXIT_CRITICAL(&roam_lock_);
            ESP_LOGI(TAG, "Roamed in %lu ms, address %s", static_cast<unsigned long>(gap_ms),
                     kept ? "kept" : "changed");
            if (!kept)
            {
                // lwIP has aborted the sockets of the old address: everyone starts over.
                PMCore::ConnectivityNotifier::instance().publishNetworkState(
                    PMCore::NetworkConnectivityState::DOWN);
            }
        }
        ip_address_ = event->ip_info.ip.addr;
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
        {
            portENTER_CRITICAL(&roam_lock_);
            roam_policy_.onAddress(ap.bssid);
            portEXIT_CRITICAL(&roam_lock_);
        }

        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Gateway: " IPSTR, IP2STR(&event->ip_info.gw));
        ESP_LOGI(TAG, "Netmask: " IPSTR, IP2STR(&event->ip_info.netmask));

        applyStaDnsFallbacks(sta_netif_);

        portENTER_CRITICAL(&policy_lock_);
        policy_.clearRetryBackoff();
        portEXIT_CRITICAL(&policy_lock_);
        cancelPendingReconnect();
        last_disconnect_reason_ = WIFI_REASON_UNSPECIFIED;

        if (provisioning_sta_test_active_)
        {
            finalizeProvisioningStaSuccess();
        }
        else
        {
            notifyState(WiFiState::GOT_IP);
        }

        portENTER_CRITICAL(&policy_lock_);
        policy_.onGotIp();
        portEXIT_CRITICAL(&policy_lock_);
        publishPolicyFaults();
        if (!areCredentialsVerified() || portal_credentials_pending_)
        {
            // These credentials work: the supervision tick records it (NVS, so
            // not on this event task).
            verification_pending_ = true;
        }

        // After finalizeProvisioningStaSuccess() so the SoftAP is already gone:
        // mDNS never runs in provisioning mode.
        mdns_.start(hostname_, &WiFiManager::mdnsHostnameChangedCallback, this);
    }
}

// ===== Internal Helpers =====

esp_err_t WiFiManager::loadCredentialsFromNVS()
{
    // The store resolves the set (saved, else board default, each validated).
    const CurrentCredentials loaded = loadCurrentCredentials(
        PMCore::ConfigManager::instance(), ssid_, sizeof(ssid_), password_, sizeof(password_));

    if (!loaded.has_ssid)
    {
        ESP_LOGW(TAG, "No valid WiFi SSID in NVS or board defaults");
        return ESP_OK;
    }

    if (!loaded.password_valid)
    {
        ESP_LOGW(TAG, "WiFi password invalid, using empty password");
    }

    if (loaded.board_default)
    {
        ESP_LOGI(TAG, "Using board-default credentials (SSID: %s)", ssid_);
    }

    ESP_LOGI(TAG, "Loaded credentials (SSID: %s)", ssid_);
    return ESP_OK;
}

esp_err_t WiFiManager::clearPersistedCredentials()
{
    ssid_[0] = '\0';
    password_[0] = '\0';

    const esp_err_t err = clearStoredCredentials(PMCore::ConfigManager::instance()); // commits
    if (err != ESP_OK)
    {
        return err;
    }

    portal_credentials_pending_ = false;
    portENTER_CRITICAL(&policy_lock_);
    policy_.setCredentialState(true, false);
    portEXIT_CRITICAL(&policy_lock_);
    return ESP_OK;
}

esp_err_t WiFiManager::configureStaConnection(const ScannedNetwork *target)
{
    if (ssid_[0] == '\0')
    {
        return ESP_ERR_INVALID_ARG;
    }

    wifi_config_t sta_cfg = {};
    {
        const size_t len = std::strlen(ssid_);
        const size_t max_len = sizeof(sta_cfg.sta.ssid) - 1U;
        std::memcpy(sta_cfg.sta.ssid, ssid_, (len < max_len) ? len : max_len);
    }
    {
        const size_t len = std::strlen(password_);
        const size_t max_len = sizeof(sta_cfg.sta.password) - 1U;
        std::memcpy(sta_cfg.sta.password, password_, (len < max_len) ? len : max_len);
    }
    sta_cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta_cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    sta_cfg.sta.threshold.authmode =
        (password_[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta_cfg.sta.pmf_cfg.capable = true;
    sta_cfg.sta.pmf_cfg.required = false;
    // 802.11k/v (CONFIG_ESP_WIFI_11KV_SUPPORT): answer the access points' radio measurements
    // and follow their BSS transition requests; the supplicant does both by itself.
    sta_cfg.sta.rm_enabled = 1U;
    sta_cfg.sta.btm_enabled = 1U;
    sta_cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    sta_cfg.sta.sae_pk_mode = WPA3_SAE_PK_MODE_AUTOMATIC;
    sta_cfg.sta.failure_retry_cnt = 2U;
    if (target != nullptr)
    {
        // Straight to its channel, no scan of the others. The next plain join writes the
        // config again (sta_directed_), so this pins nothing beyond the join.
        (void)std::memcpy(sta_cfg.sta.bssid, target->bssid, sizeof(sta_cfg.sta.bssid));
        sta_cfg.sta.bssid_set = true;
        sta_cfg.sta.channel = target->channel;
        sta_cfg.sta.scan_method = WIFI_FAST_SCAN;
    }

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set WiFi config: %s", esp_err_to_name(err));
        return err;
    }
    sta_directed_ = (target != nullptr);
    return ESP_OK;
}

bool WiFiManager::findJoinTarget(ScannedNetwork *out) const
{
    portENTER_CRITICAL(&roam_lock_);
    const AvoidedAccessPoints avoided = roam_policy_.avoided(nowMs());
    portEXIT_CRITICAL(&roam_lock_);
    if (avoided.count == 0U)
    {
        return false; // the driver picks the strongest itself
    }

    uint32_t age_ms = UINT32_MAX;
    bool scanning = false;
    return scan_cache_.findAccessPoint(ssid_, avoided, out, &age_ms, &scanning) &&
           (age_ms <= kJoinTargetMaxAgeMs);
}

esp_err_t WiFiManager::joinRoamTarget()
{
    portENTER_CRITICAL(&roam_lock_);
    const ScannedNetwork target = roam_target_;
    portEXIT_CRITICAL(&roam_lock_);
    const esp_err_t err = configureStaConnection(&target);
    return (err == ESP_OK) ? esp_wifi_connect() : err;
}

void WiFiManager::dropHeldAddress()
{
    if (isStaAddressHeld())
    {
        releaseStaAddress(sta_netif_);
        ip_address_ = 0;
        notifyState(WiFiState::DISCONNECTED);
    }
}

void WiFiManager::onRoamFailed()
{
    portENTER_CRITICAL(&roam_lock_);
    const ScannedNetwork target = roam_target_;
    if (target.channel != 0U)
    {
        roam_policy_.avoid(target.bssid, nowMs());
    }
    roam_awaiting_join_ = false;
    roam_awaiting_rssi_ = false;
    portEXIT_CRITICAL(&roam_lock_);
    ESP_LOGW(TAG, "The roam to " MACSTR " failed; joining another access point",
             MAC2STR(target.bssid));
    dropHeldAddress();
}

void WiFiManager::avoidCurrentAccessPoint(bool scan)
{
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK)
    {
        return;
    }
    ESP_LOGW(TAG, "No address from " MACSTR ": avoiding it for %lu min", MAC2STR(ap.bssid),
             static_cast<unsigned long>(kRoamAvoidMs / 60000U));
    portENTER_CRITICAL(&roam_lock_);
    roam_policy_.avoid(ap.bssid, nowMs());
    portEXIT_CRITICAL(&roam_lock_);
    if (scan)
    {
        (void)requestNetworkScan(); // refused within 10 s of the last: that result is used
    }
}

esp_err_t WiFiManager::connectToConfiguredNetwork()
{
    if (!wifi_started_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (ssid_[0] == '\0')
    {
        return ESP_ERR_INVALID_ARG;
    }

    const bool was_provisioning = provisioning_ap_active_;
    scan_cache_.abortNetworkScan();
    dropHeldAddress();

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set STA mode: %s", esp_err_to_name(err));
        provisioning_ap_active_ = was_provisioning;
        return err;
    }

    provisioning_sta_test_active_ = false;
    provisioning_test_failed_ = false;
    background_ap_retry_ = false;
    if (was_provisioning)
    {
        markProvisioningApDown();
    }

    ScannedNetwork target = {};
    err = configureStaConnection(findJoinTarget(&target) ? &target : nullptr);
    if (err != ESP_OK)
    {
        return err;
    }

    wifi_ap_record_t current_ap = {};
    if (esp_wifi_sta_get_ap_info(&current_ap) == ESP_OK)
    {
        // Still on the previous network (credentials changed while connected). esp_wifi_connect()
        // would refuse ("sta is connected, disconnect before connecting to new ap") and nothing
        // would retry, leaving the device on "Connecting" until a reboot. Leave first; the
        // disconnect event schedules the connect with the new config set above. That leave is ours,
        // so it does not count towards a stack restart.
        ESP_LOGI(TAG, "Leaving the current network to join %s", ssid_);
        notifyState(WiFiState::CONNECTING);
        portENTER_CRITICAL(&policy_lock_);
        policy_.expectOwnLeave();
        portEXIT_CRITICAL(&policy_lock_);
        err = esp_wifi_disconnect();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to leave the current network: %s", esp_err_to_name(err));
        }
        return err;
    }

    ESP_LOGI(TAG, "Connecting to SSID: %s", ssid_);
    notifyState(WiFiState::CONNECTING);

    err = esp_wifi_connect();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to start connection: %s", esp_err_to_name(err));
        return err;
    }

    return ESP_OK;
}

esp_err_t WiFiManager::connectFromProvisioningTest()
{
    if (!wifi_started_ || !provisioning_ap_active_ || ssid_[0] == '\0')
    {
        return ESP_ERR_INVALID_STATE;
    }

    cancelPendingReconnect();

    provisioning_sta_test_active_ = true;
    provisioning_test_failed_ = false;
    portENTER_CRITICAL(&policy_lock_);
    policy_.clearTestJoinAttempts();
    portEXIT_CRITICAL(&policy_lock_);
    dropHeldAddress();
    ip_address_ = 0;
    scan_cache_.abortNetworkScan(); // the test join needs the station interface to itself

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set APSTA mode for provisioning test: %s", esp_err_to_name(err));
        provisioning_sta_test_active_ = false;
        return err;
    }

    err = configureStaConnection(nullptr);
    if (err != ESP_OK)
    {
        provisioning_sta_test_active_ = false;
        return err;
    }

    ESP_LOGI(TAG, "%s connecting to SSID: %s",
             background_ap_retry_ ? "Setup hotspot retrying the saved network,"
                                  : "Provisioning STA test",
             ssid_);
    notifyState(WiFiState::CONNECTING);

    err = esp_wifi_connect();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to start provisioning STA test: %s", esp_err_to_name(err));
        provisioning_sta_test_active_ = false;
        return err;
    }

    scheduleProvisioningTestAction(ReconnectAction::PROVISIONING_TEST_TIMEOUT,
                                   kPolicyTestJoinTimeoutMs);
    return ESP_OK;
}

void WiFiManager::finalizeProvisioningStaSuccess()
{
    cancelPendingReconnect();

    provisioning_sta_test_active_ = false;
    provisioning_test_failed_ = false;
    portENTER_CRITICAL(&policy_lock_);
    policy_.clearTestJoinAttempts();
    portEXIT_CRITICAL(&policy_lock_);
    background_ap_retry_ = false;

    markProvisioningApDown();

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to switch to STA mode after provisioning test: %s",
                 esp_err_to_name(err));
    }

    notifyState(WiFiState::GOT_IP);
    ESP_LOGI(TAG, "Provisioning STA test succeeded, setup AP disabled");
}

void WiFiManager::abortProvisioningStaTest()
{
    cancelPendingReconnect();

    const bool background = background_ap_retry_;
    background_ap_retry_ = false;
    provisioning_sta_test_active_ = false;
    // The hotspot's own retry failing is not the user's test failing: no
    // "Couldn't join" on the setup screen for it.
    provisioning_test_failed_ = !background;
    portENTER_CRITICAL(&policy_lock_);
    policy_.clearTestJoinAttempts();
    portEXIT_CRITICAL(&policy_lock_);
    ip_address_ = 0;

    // The provisioning AP is still up, so the disconnect event this causes is
    // ignored by the station handler.
    (void)esp_wifi_disconnect();

    if (portal_credentials_pending_ && !background)
    {
        // The portal's new credentials did not work: back to what is saved.
        portal_credentials_pending_ = false;
        (void)loadCredentialsFromNVS();
    }

    notifyState(WiFiState::DISCONNECTED);
    if (background)
    {
        ESP_LOGI(TAG, "Saved network still unavailable; setup hotspot stays up");
    }
    else
    {
        ESP_LOGW(TAG, "Provisioning STA test failed, setup AP remains active");
    }
}

void WiFiManager::handleProvisioningTestDisconnect(wifi_err_reason_t reason)
{
    last_disconnect_reason_ = reason;
    ip_address_ = 0;
    notifyState(WiFiState::DISCONNECTED);

    portENTER_CRITICAL(&policy_lock_);
    const WifiPolicyDecision decision =
        policy_.onTestJoinDisconnect(isAuthCredentialFailureReason(reason));
    const uint8_t attempts = policy_.testJoinAttempts();
    portEXIT_CRITICAL(&policy_lock_);
    if (decision.action == WifiPolicyAction::CONNECT)
    {
        ESP_LOGW(TAG, "Provisioning STA test auth failure, retrying (%u/%u)",
                 static_cast<unsigned int>(attempts),
                 static_cast<unsigned int>(kPolicyAuthAttempts));
        scheduleProvisioningTestAction(ReconnectAction::PROVISIONING_TEST_RETRY,
                                       decision.min_delay_ms);
        return;
    }

    abortProvisioningStaTest();
}

void WiFiManager::scheduleProvisioningTestAction(ReconnectAction action, uint32_t delay_ms)
{
    if (!provisioning_sta_test_active_ || reconnect_timer_ == nullptr)
    {
        return;
    }

    portENTER_CRITICAL(&reconnect_lock_);
    reconnect_action_ = action;
    portEXIT_CRITICAL(&reconnect_lock_);
    armReconnectTimer(delay_ms);
}

void WiFiManager::queueTimerAction(ReconnectAction action, uint32_t delay_ms)
{
    if (reconnect_timer_ == nullptr)
    {
        return;
    }

    portENTER_CRITICAL(&reconnect_lock_);
    reconnect_action_ = action;
    portEXIT_CRITICAL(&reconnect_lock_);
    armReconnectTimer(delay_ms);
}

void WiFiManager::armReconnectTimer(uint32_t delay_ms)
{
    if (reconnect_timer_ == nullptr)
    {
        ESP_LOGE(TAG, "Reconnect timer not available");
        return;
    }

    (void)xTimerStop(reconnect_timer_, 0U);
    TickType_t delay_ticks = pdMS_TO_TICKS(delay_ms);
    if (delay_ticks == 0U)
    {
        delay_ticks = 1U;
    }
    BaseType_t timer_ok = xTimerChangePeriod(reconnect_timer_, delay_ticks, 0U);
    if (timer_ok == pdPASS)
    {
        timer_ok = xTimerStart(reconnect_timer_, 0U);
    }
    if (timer_ok != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to start reconnect timer");
    }
}

bool WiFiManager::isSetupRequestPendingLocked() const
{
    return (reconnect_action_ == ReconnectAction::OPEN_SETUP_ON_REQUEST) ||
           (reconnect_action_ == ReconnectAction::CLOSE_SETUP_ON_REQUEST);
}

void WiFiManager::cancelPendingReconnect()
{
    // A setup hotspot open/close the user asked for survives: only retries are
    // cancelled. Every write of reconnect_action_ holds the lock.
    portENTER_CRITICAL(&reconnect_lock_);
    const bool setup_pending = isSetupRequestPendingLocked();
    if (!setup_pending)
    {
        reconnect_action_ = ReconnectAction::NONE;
    }
    portEXIT_CRITICAL(&reconnect_lock_);

    if (!setup_pending && (reconnect_timer_ != nullptr))
    {
        (void)xTimerStop(reconnect_timer_, 0U);
    }
}

uint32_t WiFiManager::nowMs()
{
    return static_cast<uint32_t>(pdTICKS_TO_MS(xTaskGetTickCount()));
}

esp_err_t WiFiManager::startProvisioningAP(ProvisioningReason reason)
{
    if (!wifi_started_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    dropHeldAddress();
    buildProvisioningIdentity();
    buildProvisioningQrPayload();

    if (ap_netif_ == nullptr)
    {
        ap_netif_ = esp_netif_create_default_wifi_ap();
        if (ap_netif_ == nullptr)
        {
            ESP_LOGE(TAG, "Failed to create AP netif for provisioning");
            return ESP_FAIL;
        }
    }

    // No DHCP option 114 (RFC 8910): the RFC 8908 API it points to must be HTTPS with
    // a trusted certificate, which an offline hotspot cannot have, and every OS ignores
    // an http:// one. Phones find the portal through their HTTP probes instead.
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set APSTA mode: %s", esp_err_to_name(err));
        return err;
    }

    wifi_config_t ap_cfg = {};
    {
        const size_t len = std::strlen(provisioning_ssid_);
        const size_t max_len = sizeof(ap_cfg.ap.ssid) - 1U;
        std::memcpy(ap_cfg.ap.ssid, provisioning_ssid_, (len < max_len) ? len : max_len);
        ap_cfg.ap.ssid_len = static_cast<uint8_t>((len < max_len) ? len : max_len);
    }
    ap_cfg.ap.channel = kProvisioningApChannel;
    ap_cfg.ap.max_connection = kProvisioningMaxConnections;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.pmf_cfg.required = false;

    err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set provisioning AP config: %s", esp_err_to_name(err));
        return err;
    }

    // The policy holds the reason (getProvisioningReason()): record it before the
    // hotspot reads as up.
    portENTER_CRITICAL(&policy_lock_);
    policy_.onApState(reason, nowMs());
    portEXIT_CRITICAL(&policy_lock_);
    provisioning_ap_active_ = true;
    provisioning_client_count_ = 0U;
    ip_address_ = 0;

    cancelPendingReconnect();

    PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::WIFI_PROVISIONING_ACTIVE,
                                            provisioningReasonLabel(reason));

    notifyState(WiFiState::DISCONNECTED);

    // An on-request hotspot scans after its caller's esp_wifi_disconnect(), which
    // would cancel a scan started here.
    if (reason != ProvisioningReason::ON_REQUEST)
    {
        requestHotspotScan();
    }

    ESP_LOGW(TAG, "Provisioning AP active (%s): SSID=%s (open), URL=%s",
             provisioningReasonLabel(reason), provisioning_ssid_, kSetupSettingsUrl);

    if (setup_hotspot_listener_ != nullptr)
    {
        setup_hotspot_listener_(setup_hotspot_listener_ctx_);
    }
    return ESP_OK;
}

void WiFiManager::markProvisioningApDown()
{
    const bool was_active = provisioning_ap_active_;
    provisioning_ap_active_ = false;
    provisioning_client_count_ = 0U;
    if (!was_active)
    {
        return;
    }

    portENTER_CRITICAL(&policy_lock_);
    policy_.onApState(ProvisioningReason::NONE, nowMs());
    portEXIT_CRITICAL(&policy_lock_);
    PMCore::FaultRegistry::instance().clear(PMCore::FaultCode::WIFI_PROVISIONING_ACTIVE);
}

/// The last three STA MAC bytes as "XXXXXX", the suffix of the setup SSID, the BLE name and
/// the mDNS "mac" record; zeros when the MAC cannot be read.
esp_err_t formatStaMacSuffix(char *out, size_t out_len)
{
    uint8_t mac[6] = {};
    const esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK)
    {
        std::memset(mac, 0, sizeof(mac));
    }
    formatMacSuffix(mac, out, out_len);
    return err;
}

void formatProvisioningName(char *buf, size_t buf_len)
{
    if ((buf == nullptr) || (buf_len == 0U))
    {
        return;
    }

    char mac_suffix[kMacSuffixLength] = {};
    const esp_err_t err = formatStaMacSuffix(mac_suffix, sizeof(mac_suffix));
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to read STA MAC for provisioning SSID: %s", esp_err_to_name(err));
    }

    const BoardConfig::WiFiConfig *wifi_cfg = BoardConfig::getWiFiConfig();
    composeProvisioningName((wifi_cfg != nullptr) ? wifi_cfg->ap_ssid_prefix : nullptr, mac_suffix,
                            buf, buf_len);
}

void WiFiManager::buildProvisioningIdentity()
{
    formatProvisioningName(provisioning_ssid_, sizeof(provisioning_ssid_));
    provisioning_password_[0] = '\0';
}

void WiFiManager::mdnsHostnameChangedCallback(const char *hostname, void *arg)
{
    auto *self = static_cast<WiFiManager *>(arg);
    if ((self == nullptr) || (hostname == nullptr))
    {
        return;
    }

    self->mdns_.setAnnouncedHostname(hostname);

    if (std::strcmp(hostname, self->hostname_) != 0)
    {
        ESP_LOGW(TAG, "mDNS name %s.local is taken on this network, announcing as %s.local",
                 self->hostname_, hostname);
    }
}

void WiFiManager::buildProvisioningQrPayload()
{
    buildWifiQrPayload(provisioning_ssid_, provisioning_qr_payload_,
                       sizeof(provisioning_qr_payload_));
}

void WiFiManager::notifyState(WiFiState new_state)
{
    state_ = new_state;

    switch (new_state)
    {
    case WiFiState::GOT_IP:
        PMCore::ConnectivityNotifier::instance().publishNetworkState(
            PMCore::NetworkConnectivityState::UP);
        break;
    case WiFiState::DISCONNECTED:
    case WiFiState::ERROR:
        PMCore::ConnectivityNotifier::instance().publishNetworkState(
            PMCore::NetworkConnectivityState::DOWN);
        break;
    default:
        break;
    }
}

void WiFiManager::scheduleReconnect(ReconnectAction action, uint32_t min_delay_ms)
{
    if (action == ReconnectAction::NONE)
    {
        return;
    }

    if (!wifi_started_)
    {
        ESP_LOGI(TAG, "WiFi stopped, reconnect scheduling skipped");
        return;
    }

    if (provisioning_ap_active_)
    {
        return;
    }

    if (ssid_[0] == '\0' && action != ReconnectAction::ENTER_PROVISIONING)
    {
        ESP_LOGW(TAG, "No credentials configured, not reconnecting");
        return;
    }

    // Retries back off; the rest run after their own delay.
    const bool backs_off = (action == ReconnectAction::CONNECT) ||
                           (action == ReconnectAction::FULL_RECONFIGURE) ||
                           (action == ReconnectAction::WIFI_STACK_RESTART);
    uint32_t delay_ms = min_delay_ms;

    // A setup hotspot open/close the user asked for is not overwritten by a retry
    // scheduled in the same few ms; it runs first, and settles what happens next.
    portENTER_CRITICAL(&reconnect_lock_);
    const bool setup_pending = isSetupRequestPendingLocked();
    if (!setup_pending)
    {
        reconnect_action_ = action;
    }
    portEXIT_CRITICAL(&reconnect_lock_);
    if (setup_pending)
    {
        return;
    }

    if (backs_off)
    {
        // The policy counts the attempt and owns the backoff schedule.
        portENTER_CRITICAL(&policy_lock_);
        delay_ms = policy_.scheduleRetry(min_delay_ms);
        const uint8_t attempt = policy_.retryAttempts();
        portEXIT_CRITICAL(&policy_lock_);

        ESP_LOGI(TAG, "Reconnect attempt %d action=%d in %lu ms", static_cast<int>(attempt),
                 static_cast<int>(action), static_cast<unsigned long>(delay_ms));
        notifyState(WiFiState::CONNECTING);
    }
    else if ((action == ReconnectAction::ENTER_PROVISIONING) && (delay_ms == 0U))
    {
        delay_ms = kPolicyFallbackApDelayMs;
    }
    else
    {
        // Runs after the delay given.
    }

    // Use a one-shot timer to defer reconnect; never block the event handler task.
    armReconnectTimer(delay_ms);
}

void WiFiManager::applyPolicyDecision(const WifiPolicyDecision &decision)
{
    switch (decision.action)
    {
    case WifiPolicyAction::CONNECT:
        scheduleReconnect(ReconnectAction::CONNECT, decision.min_delay_ms);
        break;

    case WifiPolicyAction::FULL_RECONFIGURE:
        ESP_LOGW(TAG, "Security mismatch, forcing a full station reconfigure");
        scheduleReconnect(ReconnectAction::FULL_RECONFIGURE, decision.min_delay_ms);
        break;

    case WifiPolicyAction::STACK_RESTART:
        ESP_LOGW(TAG, "Unexplained disconnects persisted, restarting the Wi-Fi stack");
        scheduleReconnect(ReconnectAction::WIFI_STACK_RESTART, decision.min_delay_ms);
        break;

    case WifiPolicyAction::ROAM_JOIN:
        scheduleReconnect(ReconnectAction::ROAM_JOIN, decision.min_delay_ms);
        break;

    case WifiPolicyAction::DHCP_RETRY:
        scheduleReconnect(ReconnectAction::DHCP_RETRY, decision.min_delay_ms);
        break;

    case WifiPolicyAction::ENTER_FALLBACK_AP:
        ESP_LOGW(TAG, "Opening the setup hotspot: %s", provisioningReasonLabel(decision.reason));
        pending_provisioning_reason_ = decision.reason;
        scheduleReconnect(ReconnectAction::ENTER_PROVISIONING, decision.min_delay_ms);
        break;

    case WifiPolicyAction::REVERT_CREDENTIALS:
        scheduleReconnect(ReconnectAction::REVERT_CREDENTIALS, decision.min_delay_ms);
        break;

    case WifiPolicyAction::RETRY_FROM_AP:
        if (provisioning_ap_active_ && !provisioning_sta_test_active_)
        {
            queueTimerAction(ReconnectAction::RETRY_FROM_AP, 0U);
        }
        break;

    case WifiPolicyAction::CLOSE_ON_REQUEST:
        if (isSetupHotspotOnRequest() && !provisioning_sta_test_active_)
        {
            ESP_LOGI(TAG, "Setup hotspot closing: %s",
                     decision.closed_on_cap ? "open for 30 min" : "unused for 10 min");
            queueTimerAction(ReconnectAction::CLOSE_SETUP_ON_REQUEST, 0U);
        }
        break;

    case WifiPolicyAction::REBOOT:
        queueTimerAction(ReconnectAction::REBOOT, 0U);
        break;

    default: // NONE
        break;
    }
}

void WiFiManager::publishPolicyFaults()
{
    portENTER_CRITICAL(&policy_lock_);
    const WifiPolicyFaults faults = policy_.faults();
    portEXIT_CRITICAL(&policy_lock_);

    char reason_detail[PMCore::kFaultDetailMaxChars] = {};
    std::snprintf(reason_detail, sizeof(reason_detail), "last: %s",
                  wifiReasonToString(last_disconnect_reason_));

    auto &registry = PMCore::FaultRegistry::instance();
    registry.set(PMCore::FaultCode::WIFI_SSID_NOT_FOUND, faults.ssid_not_found, ssid_);
    registry.set(PMCore::FaultCode::WIFI_AUTH_FAILED, faults.auth_failed, ssid_);
    registry.set(PMCore::FaultCode::WIFI_SECURITY_MISMATCH, faults.security_mismatch, ssid_);
    registry.set(PMCore::FaultCode::WIFI_DHCP_TIMEOUT, faults.dhcp_timeout, ssid_);
    registry.set(PMCore::FaultCode::WIFI_DISCONNECTED, faults.disconnected, reason_detail);
    registry.set(PMCore::FaultCode::WIFI_STACK_FAILED, faults.stack_failed,
                 "the Wi-Fi driver did not restart");
}

void WiFiManager::onConnectStartFailed()
{
    portENTER_CRITICAL(&policy_lock_);
    const bool was_roaming = policy_.roaming();
    const WifiPolicyDecision decision = policy_.onConnectStartFailed(nowMs());
    portEXIT_CRITICAL(&policy_lock_);
    if (was_roaming)
    {
        last_outage_reason_ = last_disconnect_reason_;
        onRoamFailed();
    }
    publishPolicyFaults();
    applyPolicyDecision(decision);
}

void WiFiManager::revertToPreviousCredentials()
{
    char failed_ssid[kMaxSsidLength] = {};
    PMHelpers::copyBounded(failed_ssid, sizeof(failed_ssid), ssid_);

    const esp_err_t err = restorePreviousCredentials(PMCore::ConfigManager::instance(), ssid_,
                                                     sizeof(ssid_), password_, sizeof(password_));
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "No previous Wi-Fi to go back to (%s); opening the setup hotspot",
                 esp_err_to_name(err));
        pending_provisioning_reason_ = ProvisioningReason::UNVERIFIED_FAILED;
        scheduleReconnect(ReconnectAction::ENTER_PROVISIONING, 0U);
        return;
    }

    ESP_LOGW(TAG, "%s never connected; back to %s", failed_ssid, ssid_);
    // An event, not a condition: raised and cleared at once, it stays outstanding
    // (latched) until the user dismisses it.
    PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::WIFI_CREDENTIALS_REVERTED,
                                            failed_ssid);
    (void)PMCore::FaultRegistry::instance().clear(PMCore::FaultCode::WIFI_CREDENTIALS_REVERTED);
    portENTER_CRITICAL(&policy_lock_);
    policy_.setCredentialState(true, false);
    policy_.restartAttempts();
    policy_.clearRetryBackoff();
    portEXIT_CRITICAL(&policy_lock_);
    if (connectToConfiguredNetwork() != ESP_OK)
    {
        onConnectStartFailed();
    }
}

void WiFiManager::performStackRestart()
{
    ESP_LOGW(TAG, "Restarting the Wi-Fi stack");
    dropHeldAddress();

    // Stopping while associated posts an ASSOC_LEAVE of our own: not a failure,
    // and connectToConfiguredNetwork() below already starts the next join.
    wifi_ap_record_t current_ap = {};
    if (esp_wifi_sta_get_ap_info(&current_ap) == ESP_OK)
    {
        portENTER_CRITICAL(&policy_lock_);
        policy_.expectOwnLeave();
        portEXIT_CRITICAL(&policy_lock_);
    }

    const esp_err_t stop_err = esp_wifi_stop();
    if (stop_err != ESP_OK && stop_err != ESP_ERR_WIFI_NOT_STARTED)
    {
        ESP_LOGW(TAG, "esp_wifi_stop() failed during restart: %s", esp_err_to_name(stop_err));
    }
    else
    {
        wifi_started_ = false;
    }

    esp_err_t err = esp_wifi_start();
    if (err == ESP_ERR_INVALID_STATE)
    {
        err = ESP_OK;
    }

    if (err != ESP_OK)
    {
        // Before, nothing ever rescheduled this and Wi-Fi stayed dead, not even
        // reporting ERROR. Now: retried 10 s apart, then a reboot.
        ESP_LOGE(TAG, "esp_wifi_start() failed during restart: %s", esp_err_to_name(err));
        notifyState(WiFiState::ERROR);
        portENTER_CRITICAL(&policy_lock_);
        const WifiPolicyDecision decision = policy_.onStackRestartResult(false);
        portEXIT_CRITICAL(&policy_lock_);
        publishPolicyFaults();
        if (decision.action == WifiPolicyAction::STACK_RESTART)
        {
            // scheduleReconnect refuses while the stack is down: queue it directly.
            queueTimerAction(ReconnectAction::WIFI_STACK_RESTART, decision.min_delay_ms);
        }
        else
        {
            applyPolicyDecision(decision);
        }
        return;
    }

    wifi_started_ = true;
    portENTER_CRITICAL(&policy_lock_);
    (void)policy_.onStackRestartResult(true);
    portEXIT_CRITICAL(&policy_lock_);
    publishPolicyFaults();
    if (connectToConfiguredNetwork() != ESP_OK)
    {
        onConnectStartFailed();
    }
}

void WiFiManager::performVerification()
{
    if (!verification_pending_ || !hasIP())
    {
        return;
    }
    verification_pending_ = false;

    auto &config = PMCore::ConfigManager::instance();
    const esp_err_t err = portal_credentials_pending_
                              ? saveVerifiedCredentials(config, ssid_, password_)
                              : markStoredCredentialsVerified(config);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Recording the working Wi-Fi credentials failed: %s", esp_err_to_name(err));
        return;
    }

    portal_credentials_pending_ = false;
    portENTER_CRITICAL(&policy_lock_);
    policy_.setCredentialState(true, false);
    portEXIT_CRITICAL(&policy_lock_);
    ESP_LOGI(TAG, "Wi-Fi credentials for %s verified and saved", ssid_);
}

void WiFiManager::closeOnRequestHotspot()
{
    if (portal_credentials_pending_)
    {
        // Typed into the portal but never shown to work: what is saved stays.
        portal_credentials_pending_ = false;
        (void)loadCredentialsFromNVS();
    }
    last_disconnect_reason_ = WIFI_REASON_UNSPECIFIED;
    portENTER_CRITICAL(&policy_lock_);
    policy_.clearRetryBackoff();
    policy_.restartAttempts();
    portEXIT_CRITICAL(&policy_lock_);

    const esp_err_t err = connectToConfiguredNetwork();
    if ((err != ESP_OK) && !provisioning_ap_active_)
    {
        // The hotspot is down but the connect did not start: keep retrying.
        // (Still up means the mode switch failed: it stays cancellable.)
        scheduleReconnect(ReconnectAction::CONNECT, 1000U);
    }
}

void WiFiManager::supervisionTimerCallback(TimerHandle_t timer)
{
    auto *self = static_cast<WiFiManager *>(pvTimerGetTimerID(timer));
    if ((self == nullptr) || !self->wifi_started_)
    {
        return;
    }

    self->performVerification();

    bool peer = self->provisioning_ap_active_ && (self->provisioning_client_count_ > 0U);
    if (!peer && (self->setup_peer_query_ != nullptr))
    {
        peer = self->setup_peer_query_(self->setup_peer_query_ctx_);
    }

    confirmStaAddress(self->sta_netif_);
    portENTER_CRITICAL(&self->policy_lock_);
    const bool was_roaming = self->policy_.roaming();
    const WifiPolicyDecision decision = self->policy_.tick(nowMs(), peer);
    const bool roam_failed = was_roaming && !self->policy_.roaming();
    portEXIT_CRITICAL(&self->policy_lock_);
    if (decision.no_address)
    {
        self->avoidCurrentAccessPoint(!roam_failed);
    }
    if (roam_failed)
    {
        // No disconnect ended this link; don't leave an older reason standing.
        self->last_outage_reason_ = WIFI_REASON_UNSPECIFIED;
        self->onRoamFailed();
    }
    self->publishPolicyFaults();
    self->applyPolicyDecision(decision);
    self->superviseRoaming();
}

void WiFiManager::superviseRoaming()
{
    wifi_ap_record_t ap = {};
    const bool online = hasIP() && !provisioning_ap_active_ && !provisioning_sta_test_active_ &&
                        (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);
    const uint32_t now_ms = nowMs();

    portENTER_CRITICAL(&roam_lock_);
    if (!online)
    {
        roam_policy_.onOffline();
        portEXIT_CRITICAL(&roam_lock_);
        return;
    }
    if (roam_awaiting_rssi_ && !isStaAddressHeld() &&
        (std::memcmp(last_roam_.to, ap.bssid, sizeof(last_roam_.to)) == 0))
    {
        last_roam_.to_rssi = ap.rssi;
        roam_awaiting_rssi_ = false;
    }
    roam_policy_.sample(ap.rssi);
    const RoamAction action = roam_policy_.tick(now_ms);
    const bool scan_pending = roam_policy_.scanPending();
    const int8_t mean_rssi = roam_policy_.meanRssi();
    portEXIT_CRITICAL(&roam_lock_);

    if (action == RoamAction::SCAN)
    {
        ESP_LOGI(TAG, "Signal %d dBm on " MACSTR ": looking for a stronger access point",
                 static_cast<int>(mean_rssi), MAC2STR(ap.bssid));
        // Refused while a scan runs or within 10 s of the last: that result is used.
        const esp_err_t err = requestNetworkScan();
        if ((err != ESP_OK) && (err != ESP_ERR_NOT_FINISHED))
        {
            ESP_LOGW(TAG, "Roaming scan did not start: %s", esp_err_to_name(err));
        }
    }
    else if (scan_pending)
    {
        evaluateRoamScan(ap, now_ms);
    }
    else
    {
        // Nothing to do this second.
    }
}

void WiFiManager::evaluateRoamScan(const wifi_ap_record_t &ap, uint32_t now_ms)
{
    // A result this young is the scan asked for, or one the scan was refused for.
    static constexpr uint32_t kRoamResultMaxAgeMs = 15000U;

    ScannedNetwork best = {};
    uint32_t age_ms = UINT32_MAX;
    bool scanning = false;
    portENTER_CRITICAL(&roam_lock_);
    const AvoidedAccessPoints avoided = roam_policy_.avoided(now_ms);
    portEXIT_CRITICAL(&roam_lock_);
    const bool found = scan_cache_.findAccessPoint(ssid_, avoided, &best, &age_ms, &scanning);
    if (scanning || (age_ms > kRoamResultMaxAgeMs))
    {
        return; // not in yet; the policy gives up after kRoamScanTimeoutMs
    }

    const bool is_current = found && (std::memcmp(best.bssid, ap.bssid, sizeof(ap.bssid)) == 0);
    portENTER_CRITICAL(&roam_lock_);
    const int8_t mean_rssi = roam_policy_.meanRssi();
    const RoamAction action = roam_policy_.onScanResult(found, best.rssi, is_current, now_ms);
    if (action == RoamAction::ROAM)
    {
        recordRoamStartLocked(RoamKind::SIGNAL, ap.bssid, mean_rssi);
        roam_target_ = best;
    }
    portEXIT_CRITICAL(&roam_lock_);

    if (action == RoamAction::ROAM)
    {
        ESP_LOGI(TAG,
                 "Signal %d dBm on " MACSTR "; " MACSTR " is %d dBm on channel %u, %d dB "
                 "stronger: roaming",
                 static_cast<int>(mean_rssi), MAC2STR(ap.bssid), MAC2STR(best.bssid),
                 static_cast<int>(best.rssi), static_cast<unsigned int>(best.channel),
                 static_cast<int>(best.rssi) - static_cast<int>(mean_rssi));
        scheduleReconnect(ReconnectAction::ROAM, 0U);
    }
    else if (found)
    {
        ESP_LOGI(TAG, "No stronger access point for %s (best %d dBm%s)", ssid_,
                 static_cast<int>(best.rssi), is_current ? ", the current one" : "");
    }
    else
    {
        ESP_LOGI(TAG, "No access point for %s in the scan", ssid_);
    }
}

void WiFiManager::reconnectTimerCallback(TimerHandle_t timer)
{
    auto *self = static_cast<WiFiManager *>(pvTimerGetTimerID(timer));
    if (self == nullptr)
    {
        return;
    }

    portENTER_CRITICAL(&self->reconnect_lock_);
    const ReconnectAction action = self->reconnect_action_;
    self->reconnect_action_ = ReconnectAction::NONE;
    portEXIT_CRITICAL(&self->reconnect_lock_);

    self->runTimerAction(action);
}

// always_inline: out of line, its frame sat on top of the callback's in every action, the
// stack restart's included, on the shared timer service task (-fstack-usage, +48 B).
__attribute__((always_inline)) inline void WiFiManager::runTimerAction(ReconnectAction action)
{
    if (provisioning_ap_active_ &&
        action != ReconnectAction::PROVISIONING_TEST_RETRY &&
        action != ReconnectAction::PROVISIONING_TEST_TIMEOUT &&
        action != ReconnectAction::CLOSE_SETUP_ON_REQUEST &&
        action != ReconnectAction::RETRY_FROM_AP &&
        action != ReconnectAction::USER_RECONNECT &&
        action != ReconnectAction::REBOOT)
    {
        return;
    }

    esp_err_t err = ESP_OK;
    switch (action)
    {
    case ReconnectAction::NONE:
        return;

    case ReconnectAction::PROVISIONING_TEST_RETRY:
    case ReconnectAction::PROVISIONING_TEST_TIMEOUT:
        runProvisioningTestStep(action);
        return;

    case ReconnectAction::CONNECT:
    case ReconnectAction::FULL_RECONFIGURE:
    case ReconnectAction::DHCP_RETRY:
    case ReconnectAction::ROAM:
    case ReconnectAction::ROAM_JOIN:
        runStationRetry(action);
        return;

    case ReconnectAction::WIFI_STACK_RESTART:
        performStackRestart();
        return;

    case ReconnectAction::ENTER_PROVISIONING:
        ESP_LOGW(TAG, "Reconnect policy switching to provisioning mode");
        err = startProvisioningAP(pending_provisioning_reason_);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Setup hotspot failed to start (%s); retrying in %lu s",
                     esp_err_to_name(err),
                     static_cast<unsigned long>(kProvisioningStartRetryMs / 1000U));
            scheduleReconnect(ReconnectAction::ENTER_PROVISIONING, kProvisioningStartRetryMs);
        }
        return;

    case ReconnectAction::REVERT_CREDENTIALS:
        revertToPreviousCredentials();
        return;

    case ReconnectAction::OPEN_SETUP_ON_REQUEST:
    case ReconnectAction::CLOSE_SETUP_ON_REQUEST:
    case ReconnectAction::RETRY_FROM_AP:
        runSetupHotspotAction(action);
        return;

    case ReconnectAction::USER_RECONNECT:
        runUserReconnect();
        return;

    case ReconnectAction::REBOOT:
        ESP_LOGE(TAG, "The Wi-Fi stack would not restart; rebooting");
        // This is the timer service task: the quiesce (hundreds of ms, and stop()s
        // that may wait on timers) runs on the restart worker instead.
        if (!PMCore::FactoryReset::instance().requestRestart("wifi stack failed"))
        {
            PMCore::runCoordinatedQuiesce("wifi stack failed", 0U);
            esp_restart();
        }
        return;

    default:
        return;
    }
}

void WiFiManager::runProvisioningTestStep(ReconnectAction action)
{
    if (!provisioning_sta_test_active_)
    {
        return;
    }

    if (action == ReconnectAction::PROVISIONING_TEST_TIMEOUT)
    {
        ESP_LOGW(TAG, "Provisioning STA test timed out");
        abortProvisioningStaTest();
        return;
    }

    ESP_LOGI(TAG, "Provisioning STA test retry");
    notifyState(WiFiState::CONNECTING);
    const esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK)
    {
        // The retry replaced the test's timeout in the action slot: end the
        // test now, or it would never end.
        ESP_LOGW(TAG, "Provisioning STA test retry failed to start: %s", esp_err_to_name(err));
        abortProvisioningStaTest();
    }
}

void WiFiManager::runStationRetry(ReconnectAction action)
{
    esp_err_t err = ESP_OK;
    switch (action)
    {
    case ReconnectAction::CONNECT:
    {
        ESP_LOGI(TAG, "Reconnect timer fired, calling esp_wifi_connect()");
        // The config of the last join still stands, unless it named one access point or one
        // is avoided now.
        ScannedNetwork target = {};
        const bool directed = findJoinTarget(&target);
        if (directed || sta_directed_)
        {
            err = configureStaConnection(directed ? &target : nullptr);
        }
        err = (err == ESP_OK) ? esp_wifi_connect() : err;
        if ((err == ESP_ERR_WIFI_CONN) || (err == ESP_ERR_WIFI_STATE))
        {
            // A join is already under way (a reconfigure or stack restart just
            // started one): nothing failed, and its own events follow.
            ESP_LOGI(TAG, "Connect already in progress");
        }
        else if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Reconnect attempt failed to start: %s", esp_err_to_name(err));
            onConnectStartFailed();
        }
        return;
    }

    case ReconnectAction::FULL_RECONFIGURE:
        ESP_LOGI(TAG, "Reconnect timer fired, full STA reconfigure (last reason: %d)",
                 static_cast<int>(last_disconnect_reason_));
        err = connectToConfiguredNetwork();
        if (err != ESP_OK)
        {
            onConnectStartFailed();
        }
        return;

    case ReconnectAction::DHCP_RETRY:
        // Leave and rejoin: DHCP starts over on the next association. The leave is
        // ours, so its disconnect is not counted again.
        portENTER_CRITICAL(&policy_lock_);
        policy_.expectOwnLeave();
        portEXIT_CRITICAL(&policy_lock_);
        err = esp_wifi_disconnect();
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Leaving for a DHCP retry failed: %s", esp_err_to_name(err));
            onConnectStartFailed();
        }
        return;

    case ReconnectAction::ROAM:
        // Leave, keeping the address (sta_address_hold.h); the disconnect event brings
        // ROAM_JOIN.
        portENTER_CRITICAL(&policy_lock_);
        policy_.expectRoamLeave();
        portEXIT_CRITICAL(&policy_lock_);
        armStaAddressHold();
        err = esp_wifi_disconnect();
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Leaving for a roam failed: %s", esp_err_to_name(err));
            disarmStaAddressHold();
            onConnectStartFailed();
        }
        return;

    case ReconnectAction::ROAM_JOIN:
        // After the disconnect event: on a disconnect the supplicant clears a configured BSSID.
        err = joinRoamTarget();
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "The roam's join failed to start: %s", esp_err_to_name(err));
            onConnectStartFailed();
        }
        return;

    default:
        return;
    }
}

void WiFiManager::runSetupHotspotAction(ReconnectAction action)
{
    esp_err_t err = ESP_OK;
    switch (action)
    {
    case ReconnectAction::OPEN_SETUP_ON_REQUEST:
        err = startProvisioningAP(ProvisioningReason::ON_REQUEST);
        if (err == ESP_OK)
        {
            // Stop the attempt in flight, or leave the network when online; the
            // disconnect event is ignored now that the hotspot is up, so no
            // retry gets scheduled behind it.
            (void)esp_wifi_disconnect();
            requestHotspotScan();
        }
        else
        {
            // The hotspot did not come up: the action above replaced the pending
            // retry, so put one back or the device would sit offline until reboot.
            ESP_LOGW(TAG, "Setup hotspot failed to open (%s); retrying the saved network",
                     esp_err_to_name(err));
            setup_open_failures_ = static_cast<uint8_t>(setup_open_failures_ + 1U);
            markProvisioningApDown();
            (void)esp_wifi_set_mode(WIFI_MODE_STA);
            if (!hasIP())
            {
                scheduleReconnect(ReconnectAction::CONNECT, 1000U);
            }
        }
        return;

    case ReconnectAction::CLOSE_SETUP_ON_REQUEST:
        if (!isSetupHotspotOnRequest() || provisioning_sta_test_active_)
        {
            return;
        }
        closeOnRequestHotspot();
        return;

    case ReconnectAction::RETRY_FROM_AP:
        if (!provisioning_ap_active_ || isSetupHotspotOnRequest() ||
            provisioning_sta_test_active_ || (ssid_[0] == '\0'))
        {
            return;
        }
        background_ap_retry_ = true;
        err = connectFromProvisioningTest();
        if (err != ESP_OK)
        {
            background_ap_retry_ = false;
            ESP_LOGW(TAG, "Setup hotspot retry failed to start: %s", esp_err_to_name(err));
        }
        return;

    default:
        return;
    }
}

void WiFiManager::runUserReconnect()
{
    last_disconnect_reason_ = WIFI_REASON_UNSPECIFIED;
    portENTER_CRITICAL(&policy_lock_);
    policy_.clearRetryBackoff();
    policy_.restartAttempts();
    portEXIT_CRITICAL(&policy_lock_);
    portENTER_CRITICAL(&roam_lock_);
    roam_policy_.clearAvoided();
    portEXIT_CRITICAL(&roam_lock_);
    if (isSetupHotspotOnRequest())
    {
        if (!provisioning_sta_test_active_)
        {
            closeOnRequestHotspot();
        }
    }
    else if (provisioning_ap_active_)
    {
        if (!provisioning_sta_test_active_ && (ssid_[0] != '\0'))
        {
            background_ap_retry_ = false;
            (void)connectFromProvisioningTest();
        }
    }
    else if (connectToConfiguredNetwork() != ESP_OK)
    {
        onConnectStartFailed();
    }
    else
    {
        // Connecting.
    }
}
} // namespace PMWifi
