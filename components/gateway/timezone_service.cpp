// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file timezone_service.cpp
 * @brief Timezone detection, DST refresh, and POSIX TZ application
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/timezone_service.h"
#include "gateway/gateway_context.h"
#include "gateway/firmware_update_service.h"
#include "gateway/gateway_http_get.h"
#include "gateway/timezone_service_parse.h"
#include "core/config_manager.h"
#include "core/connectivity_notifier.h"
#include "core/generated/timezone_catalog_generated.h"
#include "helpers/format/bounded_copy.h"
#include "helpers/memory/heap_caps_helper.h"
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cstdio>
#include <sys/time.h>

namespace PMGateway
{

namespace
{

static const char *TAG = "TimezoneService";

static constexpr const char *kTimeApiBaseUrl = "https://timeapi.io";
static constexpr const char *kIpApiGeoUrl = "http://ip-api.com/json/?fields=status,timezone,lat,lon,city";
/// The last GeoIP place (GeoIpLocation), a suggested location for a product's own settings.
static constexpr const char *kNvsKeyGeoLocation = "geo_loc";
static constexpr const char *kNvsKeyTzIana = "tz_iana";
static constexpr const char *kNvsKeyTzPosix = "tz_posix";
static constexpr const char *kNvsKeyTzHasDst = "tz_has_dst";
static constexpr const char *kNvsKeyTzStdOfs = "tz_std_ofs";
static constexpr const char *kNvsKeyTzDstOfs = "tz_dst_ofs";
static constexpr const char *kNvsKeyTzDstFrom = "tz_dst_from";
static constexpr const char *kNvsKeyTzDstUntil = "tz_dst_until";
static constexpr const char *kNvsKeyTzLastFetch = "tz_last_fetch";
static constexpr const char *kNvsKeyTzGuessDone = "tz_guess_done";
static constexpr const char *kNvsKeyTzSource = "tz_source";
static constexpr const char *kDefaultPosix = "UTC0";
static constexpr uint32_t kHttpTimeoutMs = 15000U;
static constexpr HttpGetClientOptions kHttpGetOptions = {kTimeApiBaseUrl, kHttpTimeoutMs, false};
static constexpr uint32_t kTaskStackBytes = 16384U;
static constexpr uint32_t kMonthlyRefreshSeconds = 30U * 24U * 3600U;
static constexpr uint32_t kPreDstRefreshWindowSeconds = 7U * 24U * 3600U;
static constexpr uint32_t kConfigDetectDebounceMs = 60000U;
static constexpr uint32_t kPollIntervalMs = 2000U;
static constexpr size_t kCatalogSearchMax = 25U;
static constexpr UBaseType_t kTaskPriority = 1U;

static HttpGetBody s_http_buffer = {};
static StaticSemaphore_t s_state_mutex_storage = {};
static SemaphoreHandle_t state_mutex_ = nullptr;

/// Holds state_mutex_ for its scope; holds nothing before timezoneServiceInit() created it.
/// always_inline: out of line, it grew its callers' frames by 16 B (-fstack-usage).
class StateLock
{
  public:
    __attribute__((always_inline)) StateLock() : mutex_(state_mutex_)
    {
        if (mutex_ != nullptr)
        {
            (void)xSemaphoreTake(mutex_, portMAX_DELAY);
        }
    }
    __attribute__((always_inline)) ~StateLock()
    {
        if (mutex_ != nullptr)
        {
            (void)xSemaphoreGive(mutex_);
        }
    }
    StateLock(const StateLock &) = delete;
    StateLock &operator=(const StateLock &) = delete;

  private:
    SemaphoreHandle_t mutex_;
};
/// Cleared by the task itself as it exits, so Init can start a new one.
static volatile TaskHandle_t service_task_ = nullptr;
static PMCore::ConnectivityNotifier::ListenerId network_listener_id_ = 0U;
static volatile bool network_up_ = false;
static volatile bool shutdown_requested_ = false;
static volatile bool work_pending_ = false;
static TimezoneDetectContext pending_context_ = TimezoneDetectContext::BOOT;
static TimezoneSuggestionState suggestion_state_ = {};
static GeoLocationHook s_geo_location_hook = nullptr;
static void *s_geo_location_hook_ctx = nullptr;
static uint64_t last_config_detect_ms_ = 0U;
static char active_posix_[72] = {};

static void appendUrlEncoded(char *dest, size_t dest_size, const char *text)
{
    if (dest == nullptr || dest_size == 0U || text == nullptr)
    {
        return;
    }

    size_t written = std::strlen(dest);
    for (size_t i = 0U; text[i] != '\0' && (written + 4U) < dest_size; ++i)
    {
        const char ch = text[i];
        if (ch == '/')
        {
            written += static_cast<size_t>(
                snprintf(dest + written, dest_size - written, "%%2F"));
        }
        else
        {
            dest[written++] = ch;
            dest[written] = '\0';
        }
    }
}

static bool applyPosixTz(const char *posix)
{
    const char *value = (posix != nullptr && posix[0] != '\0') ? posix : kDefaultPosix;
    PMHelpers::copyBounded(active_posix_, sizeof(active_posix_), value);

    if (setenv("TZ", active_posix_, 1) != 0)
    {
        ESP_LOGW(TAG, "setenv(TZ) failed");
        return false;
    }

    tzset();
    return true;
}

static esp_err_t loadPersistedLocked(TimezonePersistedConfig *out_config)
{
    if (out_config == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out_config = TimezonePersistedConfig{};
    auto &cfg = PMCore::ConfigManager::instance();

    size_t iana_len = sizeof(out_config->iana);
    (void)cfg.getString(kNvsKeyTzIana, out_config->iana, &iana_len, "");
    size_t posix_len = sizeof(out_config->posix);
    (void)cfg.getString(kNvsKeyTzPosix, out_config->posix, &posix_len, "");
    size_t source_len = sizeof(out_config->source);
    (void)cfg.getString(kNvsKeyTzSource, out_config->source, &source_len, "");
    (void)cfg.getBool(kNvsKeyTzGuessDone, &out_config->guess_done, false);
    (void)cfg.getBool(kNvsKeyTzHasDst, &out_config->has_dst, false);
    (void)cfg.getInt32(kNvsKeyTzStdOfs, &out_config->std_ofs_seconds, 0);
    (void)cfg.getInt32(kNvsKeyTzDstOfs, &out_config->dst_ofs_seconds, 0);
    (void)cfg.getInt64(kNvsKeyTzDstFrom, &out_config->dst_from_epoch_s, 0);
    (void)cfg.getInt64(kNvsKeyTzDstUntil, &out_config->dst_until_epoch_s, 0);
    (void)cfg.getInt64(kNvsKeyTzLastFetch, &out_config->last_fetch_epoch_s, 0);

    if (out_config->posix[0] == '\0')
    {
        PMHelpers::copyBounded(out_config->posix, sizeof(out_config->posix), kDefaultPosix);
    }

    return ESP_OK;
}

static esp_err_t persistConfigLocked(const TimezonePersistedConfig &config)
{
    auto &cfg = PMCore::ConfigManager::instance();
    esp_err_t err = cfg.setString(kNvsKeyTzIana, config.iana);
    if (err != ESP_OK)
    {
        return err;
    }
    err = cfg.setString(kNvsKeyTzPosix, config.posix);
    if (err != ESP_OK)
    {
        return err;
    }
    err = cfg.setString(kNvsKeyTzSource, config.source);
    if (err != ESP_OK)
    {
        return err;
    }
    err = cfg.setBool(kNvsKeyTzGuessDone, config.guess_done);
    if (err != ESP_OK)
    {
        return err;
    }
    err = cfg.setBool(kNvsKeyTzHasDst, config.has_dst);
    if (err != ESP_OK)
    {
        return err;
    }
    err = cfg.setInt32(kNvsKeyTzStdOfs, config.std_ofs_seconds);
    if (err != ESP_OK)
    {
        return err;
    }
    err = cfg.setInt32(kNvsKeyTzDstOfs, config.dst_ofs_seconds);
    if (err != ESP_OK)
    {
        return err;
    }
    err = cfg.setInt64(kNvsKeyTzDstFrom, config.dst_from_epoch_s);
    if (err != ESP_OK)
    {
        return err;
    }
    err = cfg.setInt64(kNvsKeyTzDstUntil, config.dst_until_epoch_s);
    if (err != ESP_OK)
    {
        return err;
    }
    err = cfg.setInt64(kNvsKeyTzLastFetch, config.last_fetch_epoch_s);
    return err;
}

static bool shouldRefreshMetadata(const TimezonePersistedConfig &config, time_t now_s)
{
    if (config.iana[0] == '\0')
    {
        return false;
    }

    if (config.last_fetch_epoch_s <= 0)
    {
        return true;
    }

    const int64_t age_s = static_cast<int64_t>(now_s) - config.last_fetch_epoch_s;
    if (age_s >= static_cast<int64_t>(kMonthlyRefreshSeconds))
    {
        return true;
    }

    if (config.has_dst)
    {
        const int64_t now64 = static_cast<int64_t>(now_s);
        if (config.dst_from_epoch_s > 0 &&
            (config.dst_from_epoch_s - now64) <= static_cast<int64_t>(kPreDstRefreshWindowSeconds) &&
            (config.dst_from_epoch_s - now64) >= 0)
        {
            return true;
        }
        if (config.dst_until_epoch_s > 0 &&
            (config.dst_until_epoch_s - now64) <=
                static_cast<int64_t>(kPreDstRefreshWindowSeconds) &&
            (config.dst_until_epoch_s - now64) >= 0)
        {
            return true;
        }
    }

    return false;
}

static bool fetchTimeApiZone(esp_http_client_handle_t client, const char *iana,
                             TimeApiZoneParseResult *out_zone)
{
    if (client == nullptr || iana == nullptr || out_zone == nullptr)
    {
        return false;
    }

    char url[160] = {};
    snprintf(url, sizeof(url), "%s/api/v1/timezone/zone?timeZone=", kTimeApiBaseUrl);
    appendUrlEncoded(url, sizeof(url), iana);

    if (!httpGet(client, url, &s_http_buffer, TAG, false))
    {
        return false;
    }

    cJSON *root = cJSON_Parse(s_http_buffer.data);
    if (root == nullptr)
    {
        return false;
    }

    const bool ok = parseTimeApiZoneJson(root, out_zone);
    cJSON_Delete(root);
    return ok;
}

static bool detectIanaFromGeo(char *out_iana, size_t out_iana_size)
{
    if (out_iana == nullptr || out_iana_size == 0U)
    {
        return false;
    }

    esp_http_client_handle_t client = createHttpGetClient(kHttpGetOptions, &s_http_buffer);
    if (client == nullptr)
    {
        return false;
    }

    const bool ok_http = httpGet(client, kIpApiGeoUrl, &s_http_buffer, TAG, false);
    esp_http_client_cleanup(client);
    if (!ok_http)
    {
        return false;
    }

    cJSON *root = cJSON_Parse(s_http_buffer.data);
    if (root == nullptr)
    {
        return false;
    }

    const bool parsed = parseIpApiGeoJson(root, out_iana, out_iana_size);
    GeoIpLocation location;
    if (parseIpApiLocationJson(root, &location))
    {
        // A suggestion for a product's location settings; kept across reboots.
        (void)PMCore::ConfigManager::instance().setBlob(kNvsKeyGeoLocation, &location, sizeof(location));
        if (s_geo_location_hook != nullptr)
        {
            s_geo_location_hook(location, s_geo_location_hook_ctx);
        }
    }
    cJSON_Delete(root);
    return parsed;
}

static bool buildConfigFromIana(const char *iana, const char *source, bool mark_guess_done,
                                 TimezonePersistedConfig *out_config)
{
    if (iana == nullptr || out_config == nullptr)
    {
        return false;
    }

    const char *posix = PMCore::timezoneCatalogLookupPosix(iana);
    if (posix == nullptr)
    {
        ESP_LOGW(TAG, "Unknown IANA timezone: %s", iana);
        return false;
    }

    esp_http_client_handle_t client = createHttpGetClient(kHttpGetOptions, &s_http_buffer);
    if (client == nullptr)
    {
        return false;
    }

    TimeApiZoneParseResult zone = {};
    const bool zone_ok = fetchTimeApiZone(client, iana, &zone);
    esp_http_client_cleanup(client);

    *out_config = TimezonePersistedConfig{};
    PMHelpers::copyBounded(out_config->iana, sizeof(out_config->iana), iana);
    PMHelpers::copyBounded(out_config->posix, sizeof(out_config->posix), posix);
    PMHelpers::copyBounded(out_config->source, sizeof(out_config->source),
                           (source != nullptr) ? source : "auto");
    out_config->guess_done = mark_guess_done;
    out_config->last_fetch_epoch_s = static_cast<int64_t>(time(nullptr));

    if (!zone_ok)
    {
        ESP_LOGW(TAG, "timeapi.io validation failed for %s, using catalog POSIX only", iana);
        out_config->has_dst = (std::strstr(posix, ",") != nullptr);
        return true;
    }

    out_config->has_dst = zone.has_dst;
    out_config->std_ofs_seconds = zone.standard_utc_offset_seconds;
    out_config->dst_ofs_seconds = zone.dst_utc_offset_seconds;
    out_config->dst_from_epoch_s = zone.dst_from_epoch_s;
    out_config->dst_until_epoch_s = zone.dst_until_epoch_s;
    return true;
}

static void setSuggestionStatus(TimezoneSuggestStatus status)
{
    const StateLock lock;
    suggestion_state_.status = status;
    if (status != TimezoneSuggestStatus::READY)
    {
        suggestion_state_.suggested_iana[0] = '\0';
        suggestion_state_.suggestion_differs = false;
    }
}

static void runDetection(TimezoneDetectContext context)
{
    if (!network_up_)
    {
        setSuggestionStatus(TimezoneSuggestStatus::FAILED);
        return;
    }

    setSuggestionStatus(TimezoneSuggestStatus::DETECTING);

    TimezonePersistedConfig current = {};
    {
        const StateLock lock;
        (void)loadPersistedLocked(&current);
    }

    char detected_iana[48] = {};
    if (!detectIanaFromGeo(detected_iana, sizeof(detected_iana)))
    {
        ESP_LOGW(TAG, "Geo timezone detection failed");
        setSuggestionStatus(TimezoneSuggestStatus::FAILED);
        return;
    }

    if (!PMCore::timezoneCatalogIsKnown(detected_iana))
    {
        ESP_LOGW(TAG, "Detected timezone not in catalog: %s", detected_iana);
        setSuggestionStatus(TimezoneSuggestStatus::FAILED);
        return;
    }

    const bool auto_apply =
        (context == TimezoneDetectContext::BOOT) && !current.guess_done;
    if (!auto_apply)
    {
        const bool differs = (current.iana[0] == '\0') ||
                             (std::strcmp(current.iana, detected_iana) != 0);
        const StateLock lock;
        suggestion_state_.status = TimezoneSuggestStatus::READY;
        PMHelpers::copyBounded(suggestion_state_.suggested_iana,
                               sizeof(suggestion_state_.suggested_iana), detected_iana);
        suggestion_state_.suggestion_differs = differs;
        return;
    }

    TimezonePersistedConfig next = {};
    if (!buildConfigFromIana(detected_iana, "geo", true, &next))
    {
        setSuggestionStatus(TimezoneSuggestStatus::FAILED);
        return;
    }

    esp_err_t persist_err = ESP_FAIL;
    {
        const StateLock lock;
        persist_err = persistConfigLocked(next);
        if (persist_err == ESP_OK)
        {
            (void)applyPosixTz(next.posix);
        }
    }

    if (persist_err != ESP_OK)
    {
        setSuggestionStatus(TimezoneSuggestStatus::FAILED);
        return;
    }

    ESP_LOGI(TAG, "Auto-applied timezone %s (%s)", next.iana, next.posix);
    setSuggestionStatus(TimezoneSuggestStatus::READY);
}

static void refreshActiveZoneIfNeeded()
{
    TimezonePersistedConfig current = {};
    {
        const StateLock lock;
        (void)loadPersistedLocked(&current);
    }

    if (current.iana[0] == '\0')
    {
        return;
    }

    const time_t now_s = time(nullptr);
    if (!shouldRefreshMetadata(current, now_s))
    {
        return;
    }

    esp_http_client_handle_t client = createHttpGetClient(kHttpGetOptions, &s_http_buffer);
    if (client == nullptr)
    {
        return;
    }

    TimeApiZoneParseResult zone = {};
    const bool zone_ok = fetchTimeApiZone(client, current.iana, &zone);
    esp_http_client_cleanup(client);
    if (!zone_ok)
    {
        return;
    }

    current.has_dst = zone.has_dst;
    current.std_ofs_seconds = zone.standard_utc_offset_seconds;
    current.dst_ofs_seconds = zone.dst_utc_offset_seconds;
    current.dst_from_epoch_s = zone.dst_from_epoch_s;
    current.dst_until_epoch_s = zone.dst_until_epoch_s;
    current.last_fetch_epoch_s = static_cast<int64_t>(now_s);

    const StateLock lock;
    (void)persistConfigLocked(current);
}

static void timezoneServiceTask(void * /*arg*/)
{
    while (!shutdown_requested_)
    {
        if (work_pending_)
        {
            work_pending_ = false;
            const TimezoneDetectContext context = pending_context_;
            runDetection(context);
        }
        else if (network_up_)
        {
            refreshActiveZoneIfNeeded();
            // Pulled firmware updates share this task's internal stack (firmware_update_service.h).
            FirmwareUpdateService::instance().poll();
        }

        vTaskDelay(pdMS_TO_TICKS(kPollIntervalMs));
    }

    // Cleared first, so timezoneServiceInit() after a shutdown starts a new
    // task instead of trusting this one. Caps-allocated stack: must go through
    // vTaskDeleteWithCaps or it leaks.
    service_task_ = nullptr;
    PMHelpers::deleteTaskWithDomain(xTaskGetCurrentTaskHandle());
}

static void onNetworkState(PMCore::NetworkConnectivityState state, void *ctx)
{
    (void)ctx;

    network_up_ = (state == PMCore::NetworkConnectivityState::UP);
    if (!network_up_)
    {
        return;
    }

    TimezonePersistedConfig current = {};
    {
        const StateLock lock;
        (void)loadPersistedLocked(&current);
    }

    if (!current.guess_done)
    {
        pending_context_ = TimezoneDetectContext::BOOT;
        work_pending_ = true;
    }
    else if (!timezoneGeoLocation(nullptr))
    {
        // No place stored yet: ask once more, leaving the zone.
        pending_context_ = TimezoneDetectContext::CONFIG;
        work_pending_ = true;
    }
}

} // namespace

void timezoneSetGeoLocationHook(GeoLocationHook hook, void *ctx)
{
    s_geo_location_hook_ctx = ctx;
    s_geo_location_hook = hook;
}

bool timezoneGeoLocation(GeoIpLocation *out_location)
{
    GeoIpLocation location;
    size_t length = sizeof(location);
    const bool ok = (PMCore::ConfigManager::instance().getBlob(kNvsKeyGeoLocation, &location, &length) == ESP_OK) &&
                    (length == sizeof(location)) && location.valid;
    if (ok && (out_location != nullptr))
    {
        location.city[sizeof(location.city) - 1U] = '\0';
        *out_location = location;
    }
    return ok;
}

esp_err_t timezoneApplyPersisted()
{
    if (!boardHasWifiSupport())
    {
        return ESP_OK;
    }

    TimezonePersistedConfig config = {};
    const StateLock lock;
    const esp_err_t err = loadPersistedLocked(&config);
    if (err == ESP_OK && config.iana[0] != '\0')
    {
        const char *catalog_posix = PMCore::timezoneCatalogLookupPosix(config.iana);
        if (catalog_posix != nullptr && catalog_posix[0] != '\0' &&
            std::strcmp(config.posix, catalog_posix) != 0)
        {
            PMHelpers::copyBounded(config.posix, sizeof(config.posix), catalog_posix);
            (void)persistConfigLocked(config);
        }
    }
    if (err == ESP_OK)
    {
        (void)applyPosixTz(config.posix);
    }
    return err;
}

esp_err_t timezoneLoadPersisted(TimezonePersistedConfig *out_config)
{
    if (out_config == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const StateLock lock;
    return loadPersistedLocked(out_config);
}

esp_err_t timezoneApplyIana(const char *iana, const char *source)
{
    if (iana == nullptr || iana[0] == '\0')
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (!PMCore::timezoneCatalogIsKnown(iana))
    {
        return ESP_ERR_INVALID_ARG;
    }

    TimezonePersistedConfig next = {};
    if (!buildConfigFromIana(iana, source, true, &next))
    {
        return ESP_FAIL;
    }

    const StateLock lock;
    esp_err_t err = persistConfigLocked(next);
    if (err == ESP_OK)
    {
        (void)applyPosixTz(next.posix);
        suggestion_state_.status = TimezoneSuggestStatus::READY;
        suggestion_state_.suggested_iana[0] = '\0';
        suggestion_state_.suggestion_differs = false;
    }

    return err;
}

void timezoneRequestDetection(TimezoneDetectContext context)
{
    if (!network_up_)
    {
        return;
    }

    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000LL);
    if (context == TimezoneDetectContext::CONFIG)
    {
        if (last_config_detect_ms_ != 0U &&
            (now_ms - last_config_detect_ms_) < static_cast<uint64_t>(kConfigDetectDebounceMs))
        {
            return;
        }
        last_config_detect_ms_ = now_ms;
    }

    pending_context_ = context;
    work_pending_ = true;
}

void timezoneGetSuggestionState(TimezoneSuggestionState *out_state)
{
    if (out_state == nullptr)
    {
        return;
    }

    const StateLock lock;
    *out_state = suggestion_state_;
}

esp_err_t timezoneBuildSuggestJson(char **out_json)
{
    if (out_json == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = nullptr;

    TimezonePersistedConfig current = {};
    TimezoneSuggestionState suggestion = {};
    (void)timezoneLoadPersisted(&current);
    timezoneGetSuggestionState(&suggestion);

    cJSON *root = cJSON_CreateObject();
    if (root == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }

    const char *status_text = "idle";
    switch (suggestion.status)
    {
    case TimezoneSuggestStatus::DETECTING:
        status_text = "detecting";
        break;
    case TimezoneSuggestStatus::READY:
        status_text = "ready";
        break;
    case TimezoneSuggestStatus::FAILED:
        status_text = "failed";
        break;
    default:
        status_text = "idle";
        break;
    }
    cJSON_AddStringToObject(root, "status", status_text);

    cJSON *configured = cJSON_AddObjectToObject(root, "configured");
    cJSON_AddStringToObject(configured, "iana",
                            current.iana[0] != '\0' ? current.iana : "UTC");
    cJSON_AddStringToObject(configured, "source", current.source);
    cJSON_AddBoolToObject(configured, "guess_done", current.guess_done);

    if (suggestion.status == TimezoneSuggestStatus::READY && suggestion.suggestion_differs &&
        suggestion.suggested_iana[0] != '\0')
    {
        cJSON *suggested = cJSON_AddObjectToObject(root, "suggested");
        cJSON_AddStringToObject(suggested, "iana", suggestion.suggested_iana);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }

    *out_json = json;
    return ESP_OK;
}

esp_err_t timezoneBuildCatalogJson(const char *query, size_t offset, size_t limit,
                                   char **out_json)
{
    if (out_json == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = nullptr;

    if (limit == 0U || limit > kCatalogSearchMax)
    {
        limit = kCatalogSearchMax;
    }

    const char *matches[kCatalogSearchMax] = {};
    const size_t match_count = PMCore::timezoneCatalogSearch(query, offset, limit, matches,
                                                             kCatalogSearchMax);

    cJSON *root = cJSON_CreateObject();
    if (root == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }

    cJSON *items = cJSON_AddArrayToObject(root, "items");
    for (size_t i = 0U; i < match_count; ++i)
    {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "iana", matches[i]);
        const char *posix = PMCore::timezoneCatalogLookupPosix(matches[i]);
        cJSON_AddStringToObject(item, "posix", (posix != nullptr) ? posix : "");
        cJSON_AddItemToArray(items, item);
    }
    cJSON_AddNumberToObject(root, "count", static_cast<double>(match_count));
    cJSON_AddNumberToObject(root, "offset", static_cast<double>(offset));
    cJSON_AddNumberToObject(root, "limit", static_cast<double>(limit));

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }

    *out_json = json;
    return ESP_OK;
}

esp_err_t timezoneServiceInit()
{
    if (!boardHasWifiSupport())
    {
        return ESP_OK;
    }

    if (state_mutex_ == nullptr)
    {
        state_mutex_ = xSemaphoreCreateMutexStatic(&s_state_mutex_storage);
    }

    // Shut down (a setup hotspot opened) but the task has not exited yet: let
    // the caller's retry come back rather than reviving a task on its way out.
    if ((service_task_ != nullptr) && shutdown_requested_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    shutdown_requested_ = false;

    if (service_task_ == nullptr)
    {
        /* Caps-allocated rather than a static array, and reached only once the
         * network is up (see network_services_starter.cpp). This
         * service cannot do anything without internet, so a static stack held
         * through SoftAP provisioning -- the tightest internal-DRAM window in
         * the product -- costs 16 KB the provisioning path needs. The size is
         * still a compile-time constant; see docs/MISRA_DEVIATIONS.md.
         *
         * CacheSafe: runDetection() reaches persistConfigLocked(), which writes
         * NVS, so this stack must stay in internal DRAM. */
        esp_err_t task_err = ESP_OK;
        service_task_ = PMHelpers::createTaskWithDomain(timezoneServiceTask, "timezone_svc",
                                                        kTaskStackBytes, nullptr, kTaskPriority,
                                                        PMHelpers::TaskMemoryDomain::CacheSafe,
                                                        &task_err);
        if (service_task_ == nullptr)
        {
            ESP_LOGE(TAG, "Failed to start timezone service task: %s", esp_err_to_name(task_err));
            return (task_err != ESP_OK) ? task_err : ESP_ERR_NO_MEM;
        }
    }

    if (network_listener_id_ == 0U)
    {
        network_listener_id_ =
            PMCore::ConnectivityNotifier::instance().subscribeNetwork(onNetworkState, nullptr);
    }

    network_up_ = (PMCore::ConnectivityNotifier::instance().getNetworkState() ==
                   PMCore::NetworkConnectivityState::UP);

    if (network_up_)
    {
        TimezonePersistedConfig current = {};
        (void)loadPersistedLocked(&current);
        if (!current.guess_done)
        {
            pending_context_ = TimezoneDetectContext::BOOT;
            work_pending_ = true;
        }
        else if (!timezoneGeoLocation(nullptr))
        {
            pending_context_ = TimezoneDetectContext::CONFIG;
            work_pending_ = true;
        }
    }

    return ESP_OK;
}

esp_err_t timezoneServiceShutdown()
{
    // Non-blocking: the task sees the flag within kPollIntervalMs, exits and
    // frees its 16 KB stack. Init starts it again on the next network-up.
    shutdown_requested_ = true;
    if (network_listener_id_ != 0U)
    {
        PMCore::ConnectivityNotifier::instance().unsubscribeNetwork(network_listener_id_);
        network_listener_id_ = 0U;
    }
    return ESP_OK;
}

} // namespace PMGateway
