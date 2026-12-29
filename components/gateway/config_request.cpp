// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file config_request.cpp
 * @brief The answer, the shared field checks and the apply session (config_request.h)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/config_request.h"
#include "core/fault_registry.h"
#include "cJSON.h"
#include "esp_log.h"
#include <cmath>
#include <cstdio>

namespace PMGateway
{

namespace
{
const char *TAG = "DeviceGateway";
} // namespace

void setResultMessage(GatewayApplyResult *result, const char *message)
{
    if (result == nullptr || message == nullptr)
    {
        return;
    }

    std::snprintf(result->message, sizeof(result->message), "%s", message);
}

void setBadRequest(GatewayApplyResult *result, const char *message)
{
    if (result == nullptr)
    {
        return;
    }

    result->bad_request = true;
    setResultMessage(result, message);
}

bool validateOptionalBoolNode(cJSON *node, const char *field_name,
                              GatewayApplyResult *out_result)
{
    if (node == nullptr)
    {
        return true;
    }

    if (!cJSON_IsBool(node))
    {
        char message[128] = {};
        std::snprintf(message, sizeof(message), "%s must be a boolean", field_name);
        setBadRequest(out_result, message);
        return false;
    }

    return true;
}

bool validateSteppedInt32Node(cJSON *node, const char *field_name, int32_t minimum,
                              int32_t maximum, int32_t step, int32_t *out_value,
                              GatewayApplyResult *out_result)
{
    if (node == nullptr || out_value == nullptr || !cJSON_IsNumber(node) ||
        !std::isfinite(node->valuedouble) || node->valuedouble < static_cast<double>(minimum) ||
        node->valuedouble > static_cast<double>(maximum))
    {
        char message[160] = {};
        std::snprintf(message, sizeof(message), "%s must be a finite integer in range", field_name);
        setBadRequest(out_result, message);
        return false;
    }

    const int32_t value = static_cast<int32_t>(std::lround(node->valuedouble));
    if (std::fabs(node->valuedouble - static_cast<double>(value)) > 0.01 ||
        ((value % step) != 0))
    {
        char message[160] = {};
        std::snprintf(message, sizeof(message), "%s must use the supported integer step", field_name);
        setBadRequest(out_result, message);
        return false;
    }

    *out_value = value;
    return true;
}

void ApplySession::markApplied(const char *section)
{
    if (applied_section_count_ < kMaxSections)
    {
        applied_sections_[applied_section_count_] = section;
        applied_section_count_++;
    }
}

void ApplySession::markPersistFailure(const char *key, esp_err_t err)
{
    ESP_LOGE(TAG, "Failed to persist %s: %s", key, esp_err_to_name(err));
    if (!persist_failed_)
    {
        persist_failed_ = true;
        if (key != nullptr)
        {
            std::snprintf(persist_failed_key_, sizeof(persist_failed_key_), "%s", key);
            persist_failed_key_ptr_ = persist_failed_key_;
        }
        persist_failed_err_ = err;
    }
}

esp_err_t ApplySession::failRuntime(const char *what, esp_err_t err, const char *detail)
{
    const esp_err_t result_err = (err != ESP_OK) ? err : ESP_FAIL;
    char applied[96] = {};
    size_t used = 0U;
    for (size_t index = 0U; index < applied_section_count_; index++)
    {
        const int written = std::snprintf(&applied[used], sizeof(applied) - used, "%s%s",
                                          (used == 0U) ? "" : ", ", applied_sections_[index]);
        if ((written < 0) || (static_cast<size_t>(written) >= (sizeof(applied) - used)))
        {
            break;
        }
        used += static_cast<size_t>(written);
    }
    // The applied list comes before the detail, so a long hook message is what gets cut.
    const bool has_detail = (detail != nullptr) && (detail[0] != '\0');
    std::snprintf(out_result_->message, sizeof(out_result_->message), "%s failed: %s; %s%s%s%s",
                  what, esp_err_to_name(result_err),
                  (used > 0U) ? "already applied: " : "nothing applied", applied,
                  has_detail ? ". " : "", has_detail ? detail : "");
    ESP_LOGE(TAG, "%s", out_result_->message);
    out_result_->bad_request = false;
    cJSON_Delete(root_);
    root_ = nullptr;
    return result_err;
}

esp_err_t ApplySession::finish(bool power_domain_update_seen)
{
    cJSON_Delete(root_);
    root_ = nullptr;

    if (persist_failed_)
    {
        ESP_LOGE(TAG, "Config persistence failed at key %s: %s",
                 (persist_failed_key_ptr_ != nullptr) ? persist_failed_key_ptr_ : "unknown",
                 esp_err_to_name(persist_failed_err_));
        char nvs_detail[PMCore::kFaultDetailMaxChars] = {};
        std::snprintf(nvs_detail, sizeof(nvs_detail), "%s: %s",
                      (persist_failed_key_ptr_ != nullptr) ? persist_failed_key_ptr_ : "unknown",
                      esp_err_to_name(persist_failed_err_));
        (void)PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::SYSTEM_NVS_ERROR,
                                                      nvs_detail);
        setResultMessage(out_result_, "Failed to persist configuration");
        return ESP_FAIL;
    }
    // A save that went through ends the earlier write failure.
    (void)PMCore::FaultRegistry::instance().clear(PMCore::FaultCode::SYSTEM_NVS_ERROR);

    if (out_result_->need_pool_reconnect && !out_result_->need_wifi_reconnect)
    {
        setResultMessage(out_result_, "Pool config updated, reconnecting.");
    }
    else if (out_result_->need_wifi_reconnect)
    {
        setResultMessage(out_result_, "WiFi credentials updated, reconnecting.");
    }
    else if (power_domain_update_seen)
    {
        setResultMessage(out_result_,
                         "Settings saved. Power-domain changes take effect on next boot.");
    }
    else if (out_result_->message[0] == '\0')
    {
        setResultMessage(out_result_, "Settings applied.");
    }

    return ESP_OK;
}

} // namespace PMGateway
