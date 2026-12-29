// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file gateway_status_json.cpp
 * @brief The "status" object of GET /api/status and /api/gateway, and GET /api/faults
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "gateway/gateway_status_json.h"
#include "gateway/asic_temperature_resolver.h"
#include "gateway/asic_voltage_resolver.h"
#include "gateway/device_state.h"
#include "gateway/firmware_update_service.h"
#include "gateway/gateway_context.h"
#include "gateway/gateway_extension.h"
#include "gateway/gateway_metrics_sampler.h"
#include "gateway/timezone_service.h"
#include "asic/asic_interface.h"
#include "core/boot_record.h"
#include "core/config_manager.h"
#include "core/connectivity_notifier.h"
#include "core/fault_actions.h"
#include "core/fault_registry.h"
#include "core/generated/board_config.h"
#include "core/voltage_autotune_policy.h"
#include "core/fan_tune_policy.h"
#include "core/mining_mode_settings.h"
#include "helpers/format/ipv4_text.h"
#include "helpers/memory/heap_caps_helper.h"
#include "mining/dvfs_controller.h"
#include "mining/mining_coordinator.h"
#include "ota/ota_manager.h"
#include "pool/stratum_runtime.h"
#include "thermal/thermal_controller.h"
#include "voltage_regulator/vr_interface.h"
#include "wifi/wifi_manager.h"
#include "wifi/wifi_nvs_keys.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_flash.h"
#include "esp_system.h"
#include "esp_timer.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace PMGateway
{

namespace
{

using VrSpan = GatewayVrSpan;
using AsicSpan = GatewayAsicSpan;

static void appendGatewayTimeStatusJson(cJSON *root,
                                        const ClockState &time_status);
static void appendFaultHealthJson(cJSON *root);
static void appendBootRecordJson(cJSON *sys);

// Per-ASIC core voltage measured at the primary regulator, or NAN when no regulator
// reports a real one. Lives here rather than in asic_voltage_resolver.h so that header
// stays free of the bound components and voltage_regulator dependencies and remains host-testable
// -- the same split as asicZoneTemperatureC().
static float primaryVrPerAsicVolts(const PMGateway::GatewayContext &ctx)
{
    const PMVoltageRegulator::IVoltageRegulator *vr = ctx.primaryTelemetryVr();
    if (vr == nullptr)
    {
        return NAN;
    }

    // A regulator with no VOUT readback echoes its own setpoint, which must never be
    // presented as a measured "actual" voltage.
    if (!vr->hasOutputVoltageTelemetry())
    {
        return NAN;
    }

    // Validate before the series divide: the resolver's plausibility bound is a per-ASIC
    // bound, and a legitimate 3.6 V series rail is only 0.3 V per ASIC.
    const float rail_v = vr->getOutputVoltage();
    if (!std::isfinite(static_cast<double>(rail_v)) || rail_v <= 0.0f)
    {
        return NAN;
    }
    return PMMining::DvfsController::railVoltsToPerAsicVolts(rail_v);
}

static void derivePoolWorkerName(const char *username, char *out_worker, size_t out_worker_size)
{
    if (out_worker == nullptr || out_worker_size == 0U)
    {
        return;
    }

    out_worker[0] = '\0';
    if (username == nullptr)
    {
        return;
    }

    const char *worker = username;
    const char *separator = std::strchr(username, '.');
    if (separator != nullptr && separator[1] != '\0')
    {
        worker = separator + 1;
    }

    std::snprintf(out_worker, out_worker_size, "%s", worker);
}

static const char *asicStatusToString(PMAsic::AsicStatus status)
{
    switch (status)
    {
    case PMAsic::AsicStatus::UNINITIALIZED:
        return "uninitialized";
    case PMAsic::AsicStatus::INITIALIZING:
        return "initializing";
    case PMAsic::AsicStatus::IDLE:
        return "idle";
    case PMAsic::AsicStatus::MINING:
        return "mining";
    case PMAsic::AsicStatus::ERROR:
        return "error";
    case PMAsic::AsicStatus::OVERHEAT:
        return "overheat";
    default:
        return "unknown";
    }
}

static const char *wifiStateToString(PMWifi::WiFiState state)
{
    switch (state)
    {
    case PMWifi::WiFiState::NOT_INITIALIZED:
        return "not_initialized";
    case PMWifi::WiFiState::DISCONNECTED:
        return "disconnected";
    case PMWifi::WiFiState::CONNECTING:
        return "connecting";
    case PMWifi::WiFiState::CONNECTED:
        return "connected";
    case PMWifi::WiFiState::GOT_IP:
        return "got_ip";
    case PMWifi::WiFiState::ERROR:
        return "error";
    default:
        return "unknown";
    }
}

/// `status.wifi.provisioning_reason`; nullptr (JSON null) when not provisioning.
static const char *provisioningReasonToString(PMWifi::ProvisioningReason reason)
{
    switch (reason)
    {
    case PMWifi::ProvisioningReason::NO_CREDENTIALS:
        return "no_credentials";
    case PMWifi::ProvisioningReason::AUTH_FAILED:
        return "auth_failed";
    case PMWifi::ProvisioningReason::SECURITY_MISMATCH:
        return "security_mismatch";
    case PMWifi::ProvisioningReason::UNVERIFIED_FAILED:
        return "unverified_failed";
    case PMWifi::ProvisioningReason::ON_REQUEST:
        return "on_request";
    default:
        return nullptr;
    }
}

/**
 * @brief Map the active pool protocol to its status string
 *
 * @param protocol Protocol reported by the active client
 * @return Stable identifier for the API and UI
 */
static const char *poolProtocolToString(PMPool::PoolProtocol protocol)
{
    switch (protocol)
    {
    case PMPool::PoolProtocol::STRATUM_V1:
        return "stratum_v1";
    case PMPool::PoolProtocol::STRATUM_V2:
        return "stratum_v2";
    default:
        return "unknown";
    }
}

static const char *stratumStateToString(PMPool::PoolState state)
{
    switch (state)
    {
    case PMPool::PoolState::DISCONNECTED:
        return "disconnected";
    case PMPool::PoolState::CONNECTING:
        return "connecting";
    case PMPool::PoolState::CONNECTED:
        return "connected";
    case PMPool::PoolState::SUBSCRIBING:
        return "subscribing";
    case PMPool::PoolState::SUBSCRIBED:
        return "subscribed";
    case PMPool::PoolState::AUTHORIZING:
        return "authorizing";
    case PMPool::PoolState::AUTHORIZED:
        return "authorized";
    case PMPool::PoolState::ERROR:
        return "error";
    default:
        return "unknown";
    }
}

// The "status" object of GET /api/status and /api/gateway, one helper per section. Each emits its
// fields in a fixed order; populateStatusJson runs them in section order. The system, mining,
// thermal, pool and Wi-Fi sections are noinline: inlined, their locals would sit in the frame under
// appendSupplementalStatusJson, the deepest httpd chain of a GET (-fstack-usage).

static void appendBoardIdentityJson(cJSON *root)
{
    const BoardConfig::BoardInfo *board_info = BoardConfig::getBoardInfo();
    if (board_info != nullptr && board_info->name != nullptr)
    {
        // The public name when the board is shown as another; board_ota_id below stays the unique
        // token the OTA check needs.
        const bool has_public_name =
            (board_info->public_name != nullptr) && (board_info->public_name[0] != '\0');
        cJSON_AddStringToObject(root, "board",
                                has_public_name ? board_info->public_name : board_info->name);
        if (board_info->mcu != nullptr && board_info->mcu[0] != '\0')
        {
            cJSON_AddStringToObject(root, "board_mcu", board_info->mcu);
        }
        if (board_info->variant != nullptr && board_info->variant[0] != '\0')
        {
            cJSON_AddStringToObject(root, "board_variant", board_info->variant);
        }
        if (board_info->description != nullptr && board_info->description[0] != '\0')
        {
            cJSON_AddStringToObject(root, "board_short_description", board_info->description);
        }
        if (board_info->product_name != nullptr && board_info->product_name[0] != '\0')
        {
            // Name shown to people (web header), e.g. "Bitcube".
            cJSON_AddStringToObject(root, "board_product_name", board_info->product_name);
        }
        if (board_info->ota_id != nullptr && board_info->ota_id[0] != '\0')
        {
            // Short board identity token; the web UI compares this against the
            // token before '@' in a candidate image's esp_app_desc_t.version.
            cJSON_AddStringToObject(root, "board_ota_id", board_info->ota_id);
        }
    }
}

// free_heap is PSRAM-dominated on this hardware and cannot show internal DRAM
// exhaustion — it sat flat at 7.24 MB straight through an out-of-memory abort.
// Report the internal pool separately, plus the firmware-tracked floor so a dip
// between two polls is not missed.
static void appendInternalHeapStatusJson(cJSON *sys)
{
    const PMHelpers::HeapSnapshot heap = PMHelpers::captureHeapSnapshot();
    // Fold this sample in too: a UI polling at 10 s resolves the floor
    // three times finer than the 30 s stats task alone.
    PMHelpers::noteInternalHeapFloor(heap);
    cJSON_AddNumberToObject(sys, "internal_free", static_cast<double>(heap.internal_free));
    cJSON_AddNumberToObject(sys, "internal_largest",
                            static_cast<double>(heap.internal_largest));
    cJSON_AddNumberToObject(sys, "internal_dma_free",
                            static_cast<double>(heap.internal_dma_free));
    cJSON_AddNumberToObject(sys, "internal_dma_largest",
                            static_cast<double>(heap.internal_dma_largest));
    cJSON_AddNumberToObject(sys, "spiram_free", static_cast<double>(heap.spiram_free));

    const PMHelpers::InternalHeapFloor floor = PMHelpers::getInternalHeapFloor();
    if (floor.valid)
    {
        cJSON_AddNumberToObject(sys, "internal_free_min",
                                static_cast<double>(floor.free_min));
        cJSON_AddNumberToObject(sys, "internal_largest_min",
                                static_cast<double>(floor.largest_min));
    }
}

/// Firmware version and build date, then the OTA slots (from OtaManager).
static void appendFirmwareStatusJson(const PMGateway::GatewayContext &ctx, cJSON *sys)
{
    const esp_app_desc_t *app_desc = esp_app_get_description();
    if (app_desc != nullptr)
    {
        if (app_desc->version[0] != '\0')
        {
            cJSON_AddStringToObject(sys, "firmware_version", app_desc->version);
        }
        if (app_desc->date[0] != '\0' && app_desc->time[0] != '\0')
        {
            char build_date[48] = {};
            std::snprintf(build_date, sizeof(build_date), "%s %s", app_desc->date, app_desc->time);
            cJSON_AddStringToObject(sys, "build_date", build_date);
        }
    }

    if (ctx.ota() != nullptr)
    {
        const PMOta::OtaStatus ota = ctx.ota()->status();
        if (ota.running_partition != nullptr)
        {
            cJSON_AddStringToObject(sys, "running_partition", ota.running_partition);
            cJSON_AddStringToObject(sys, "ota_state", ota.ota_state);
        }
        if (ota.next_partition != nullptr)
        {
            cJSON_AddStringToObject(sys, "next_partition", ota.next_partition);
            cJSON_AddNumberToObject(sys, "next_partition_size",
                                    static_cast<double>(ota.next_partition_size));
        }
    }

    // Pulled updates (firmware_update_service.h); absent on boards that do not pull them.
    const PMGateway::FirmwareUpdateService &updates = PMGateway::FirmwareUpdateService::instance();
    if (updates.isSupported())
    {
        const PMGateway::FirmwareUpdateStatus update = updates.status();
        cJSON *update_json = cJSON_AddObjectToObject(sys, "update");
        cJSON_AddStringToObject(update_json, "state", PMGateway::firmwareUpdateStateName(update.state));
        cJSON_AddStringToObject(update_json, "version", update.version);
        cJSON_AddNumberToObject(update_json, "progress_pct", static_cast<double>(update.progress_pct));
        cJSON_AddStringToObject(update_json, "error", PMGateway::firmwareUpdateErrorName(update.error));
        cJSON_AddBoolToObject(update_json, "checking", update.checking);
        cJSON_AddStringToObject(update_json, "check_error", PMGateway::firmwareUpdateErrorName(update.check_error));
    }
}

static __attribute__((noinline)) void appendSystemStatusJson(const PMGateway::GatewayContext &ctx,
                                                             cJSON *root)
{
    cJSON *sys = cJSON_AddObjectToObject(root, "system");
    cJSON_AddNumberToObject(sys, "free_heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(sys, "min_free_heap", esp_get_minimum_free_heap_size());
    appendInternalHeapStatusJson(sys);

    cJSON_AddStringToObject(sys, "sdk_version", esp_get_idf_version());
    appendBootRecordJson(sys);
    appendFirmwareStatusJson(ctx, sys);

    uint32_t flash_size_bytes = 0U;
    if (esp_flash_get_size(nullptr, &flash_size_bytes) == ESP_OK && flash_size_bytes > 0U)
    {
        cJSON_AddNumberToObject(sys, "flash_size_mb",
                                static_cast<double>(flash_size_bytes) / (1024.0 * 1024.0));
    }

    const size_t psram_size_bytes = PMHelpers::getExternalRamSizeBytes();
    if (psram_size_bytes > 0U)
    {
        cJSON_AddNumberToObject(sys, "psram_size_mb",
                                static_cast<double>(psram_size_bytes) / (1024.0 * 1024.0));
    }
}

static void appendAvailabilityStatusJson(cJSON *root,
                                         const PMMining::MiningCoordinator *coordinator,
                                         const PMThermal::ThermalController *thermal,
                                         const PMPool::IPoolClient *stratum_client,
                                         const PMWifi::WiFiManager *wifi)
{
    cJSON *availability = cJSON_AddObjectToObject(root, "availability");
    cJSON_AddBoolToObject(availability, "mining", coordinator != nullptr);
    cJSON_AddBoolToObject(availability, "thermal", thermal != nullptr);
    cJSON_AddBoolToObject(availability, "pool",
                          boardHasPoolSupport() || stratum_client != nullptr);
    cJSON_AddBoolToObject(availability, "wifi",
                          boardHasWifiSupport() || wifi != nullptr);
    cJSON_AddBoolToObject(availability, "per_chip_share_counters", false);
    cJSON_AddBoolToObject(availability, "pool_stale_shares", true);
}

/// running, the hash-power gate, hashrate and the share counters.
static void appendMiningCountersJson(const PMGateway::GatewayMetricsSampler &metrics, cJSON *mining,
                                     const PMMining::MiningCoordinator *coordinator)
{
    cJSON_AddBoolToObject(mining, "running", coordinator->isRunning());

    // A client that sees running:true with hashrate:0 has to be told why,
    // or it renders a healthy pause as a dead miner.
    const bool hash_gated = coordinator->isHashPowerGated();
    cJSON_AddBoolToObject(mining, "hash_power_gated", hash_gated);
    // False also before the gate closes, while no pool work is out: hashrate reads 0 then.
    cJSON_AddBoolToObject(mining, "hashing", coordinator->isHashing());
    // Sampled by the coordinator's health tick, so a status poll costs no UART work.
    cJSON_AddNumberToObject(mining, "hardware_errors",
                            static_cast<double>(coordinator->getHardwareErrorCount()));
    // Re-inits because a chip stopped hashing with work out, since boot.
    cJSON_AddNumberToObject(mining, "chip_restarts",
                            static_cast<double>(coordinator->getStoppedChipRestarts()));
    const int32_t hw_pct = coordinator->getHardwareErrorPct();
    if (hw_pct >= 0)
    {
        cJSON_AddNumberToObject(mining, "hardware_error_pct", static_cast<double>(hw_pct));
    }
    else
    {
        cJSON_AddNullToObject(mining, "hardware_error_pct");
    }
    if (hash_gated)
    {
        const char *gate_reason = "network_unavailable";
        if (coordinator->isFaultHeld())
        {
            gate_reason = "fault_hold";
        }
        else if (coordinator->isHashGatedForNoWork())
        {
            gate_reason = "no_pool_work";
        }
        cJSON_AddStringToObject(mining, "hash_power_gate_reason", gate_reason);
        cJSON_AddNumberToObject(
            mining, "hash_power_gated_since_s",
            static_cast<double>(coordinator->getHashPowerGatedSinceMs() / 1000U));
    }
    // Raw: the last hash-counting window. hashrate_avg_hs is what people should read.
    cJSON_AddNumberToObject(mining, "hashrate",
                            static_cast<double>(coordinator->getTotalHashrate()));
    cJSON_AddNumberToObject(mining, "hashrate_avg_hs",
                            static_cast<double>(metrics.averagedHashrateHs(coordinator)));
    cJSON_AddNumberToObject(
        mining, "hashrate_avg_window_s",
        static_cast<double>(PMGateway::GatewayMetricsHistory::kDisplayAverageWindowS));
    cJSON_AddNumberToObject(mining, "shares_found", coordinator->getSharesFound());
    // Starvation telemetry. Hashrate cannot show a work-starved chip - its
    // counter tallies re-walked work - so these two are the signal: a
    // rising duplicate count means the host fell behind, and the rotation
    // interval shows whether the adaptive loop has already tightened in
    // response. Both are read-only; there is no cadence setting.
    cJSON_AddNumberToObject(mining, "duplicate_nonces",
                            static_cast<double>(coordinator->getDuplicateNonces()));
    cJSON_AddNumberToObject(mining, "work_rotation_ms",
                            coordinator->getWorkRotationIntervalMs());
    cJSON_AddNumberToObject(mining, "best_diff_session",
                            static_cast<double>(coordinator->getBestDifficultySession()));
    const uint32_t shares_accepted = coordinator->getSharesAccepted();
    const uint32_t shares_rejected = coordinator->getSharesRejected();
    cJSON_AddNumberToObject(mining, "shares_accepted", shares_accepted);
    cJSON_AddNumberToObject(mining, "shares_rejected", shares_rejected);
    const uint32_t shares_total = shares_accepted + shares_rejected;
    if (shares_total > 0U)
    {
        const double accept_rate_pct =
            (100.0 * static_cast<double>(shares_accepted)) / static_cast<double>(shares_total);
        cJSON_AddNumberToObject(mining, "accept_rate_pct", accept_rate_pct);
    }
    else
    {
        cJSON_AddNullToObject(mining, "accept_rate_pct");
    }
}

/// One "asics" entry: identity, queue occupancy and per-ASIC stats.
static void appendAsicStatusItem(cJSON *asic_arr, PMAsic::IAsicDriver *asic,
                                 const PMMining::MiningCoordinator *coordinator, size_t asic_count,
                                 float asic_zone_temp_c)
{
    cJSON *asic_item = cJSON_CreateObject();
    cJSON_AddStringToObject(asic_item, "name", asic->getName());
    cJSON_AddStringToObject(asic_item, "status", asicStatusToString(asic->getStatus()));
    cJSON_AddNumberToObject(asic_item, "frequency", asic->getFrequency());
    cJSON_AddNumberToObject(asic_item, "chip_count", asic->getChipCount());

    const char *chip_model = asic->getChipModel();
    if (chip_model != nullptr && chip_model[0] != '\0')
    {
        cJSON_AddStringToObject(asic_item, "chip_model", chip_model);
    }
    const char *driver_version = asic->getDriverVersion();
    if (driver_version != nullptr && driver_version[0] != '\0')
    {
        cJSON_AddStringToObject(asic_item, "driver_version", driver_version);
    }
    const char *hardware_revision = asic->getHardwareRevision();
    if (hardware_revision != nullptr && hardware_revision[0] != '\0')
    {
        cJSON_AddStringToObject(asic_item, "hardware_revision", hardware_revision);
    }

    cJSON_AddNumberToObject(asic_item, "result_queue_occupancy_pct",
                            asic->getResultQueueOccupancyPercent());

    cJSON *stats_json = cJSON_AddObjectToObject(asic_item, "stats");
    // The driver's estimate stops refreshing with no work out; it is not a reading then.
    const bool hashing = (coordinator == nullptr) || coordinator->isHashing();
    cJSON_AddNumberToObject(stats_json, "hashrate_hs",
                            hashing ? static_cast<double>(asic->getHashrate()) : 0.0);
    // The dashboards read stats.hardware_errors per ASIC. The coordinator
    // keeps one total, which is exact on single-ASIC boards (all BitCubes).
    if ((coordinator != nullptr) && (asic_count == 1U))
    {
        cJSON_AddNumberToObject(
            stats_json, "hardware_errors",
            static_cast<double>(coordinator->getHardwareErrorCount()));
    }

    float temp_sum = 0.0f;
    uint8_t temp_count = 0U;
    const uint8_t chip_count = asic->getChipCount();
    for (uint8_t chip = 0U; chip < chip_count; chip++)
    {
        const float chip_temp =
            PMGateway::resolveAsicTemperatureC(asic, chip, asic_zone_temp_c);
        if (!std::isnan(static_cast<double>(chip_temp)) && chip_temp >= 0.0f)
        {
            temp_sum += chip_temp;
            temp_count++;
        }
    }
    if (temp_count > 0U)
    {
        cJSON_AddNumberToObject(stats_json, "avg_chip_temp_c", temp_sum / temp_count);
    }

    cJSON_AddItemToArray(asic_arr, asic_item);
}

/// "frequencies" and "asics": one entry per bound ASIC driver in each.
static void appendAsicStatusArray(cJSON *mining, const AsicSpan &asic_comps,
                                  const PMMining::MiningCoordinator *coordinator,
                                  float asic_zone_temp_c)
{
    cJSON *freq_arr = cJSON_AddArrayToObject(mining, "frequencies");
    cJSON *asic_arr = cJSON_AddArrayToObject(mining, "asics");
    for (auto *asic : asic_comps)
    {
        cJSON *freq_item = cJSON_CreateObject();
        cJSON_AddStringToObject(freq_item, "name", asic->getName());
        cJSON_AddNumberToObject(freq_item, "frequency", asic->getFrequency());
        cJSON_AddItemToArray(freq_arr, freq_item);

        appendAsicStatusItem(asic_arr, asic, coordinator, asic_comps.size(), asic_zone_temp_c);
    }
}

/// Boot diagnostics, when the driver records them. The PLL pair is the decisive one: a
/// degraded boot that reads back an encoding other than pll_expected was left on an
/// intermediate ramp step.
static void appendChipBootDiagnosticsJson(cJSON *item, PMAsic::IAsicDriver *asic, uint8_t chip)
{
    PMAsic::IAsicDriver::BootDiagnostics diag = {};
    if (asic->getBootDiagnostics(chip, &diag))
    {
        if (diag.pll_valid)
        {
            cJSON_AddNumberToObject(item, "pll_readback",
                                    static_cast<double>(diag.pll_readback));
            // Compare configuration bits only: bit 31 is
            // status the chip owns, and comes back set on a
            // healthy boot even though we program it clear.
            cJSON_AddBoolToObject(
                item, "pll_match",
                (diag.pll_readback & 0x7FFFFFFFU) ==
                    (diag.pll_expected & 0x7FFFFFFFU));
            cJSON_AddBoolToObject(item, "pll_status_bit",
                                  (diag.pll_readback & 0x80000000U) != 0U);
        }
        cJSON_AddNumberToObject(item, "pll_expected",
                                static_cast<double>(diag.pll_expected));
        // The variant the driver actually ran, so a trial can be
        // attributed even if the NVS value changed since boot.
        cJSON_AddNumberToObject(item, "init_mask",
                                static_cast<double>(diag.init_mask));
        if (diag.core_valid)
        {
            cJSON_AddNumberToObject(item, "core_register",
                                    static_cast<double>(diag.core_register));
        }
        if (diag.domain_valid)
        {
            cJSON *domains = cJSON_AddArrayToObject(item, "domains");
            for (uint8_t d = 0U; d < 4U; d++)
            {
                cJSON_AddItemToArray(
                    domains,
                    cJSON_CreateNumber(static_cast<double>(diag.domain_delta[d])));
            }
            cJSON_AddNumberToObject(item, "domain_window_ms",
                                    static_cast<double>(diag.domain_window_ms));
        }
    }
}

/// One "chips" entry: quality, temperature, voltage and the boot diagnostics.
static void appendChipStatusItem(cJSON *chips_arr, PMAsic::IAsicDriver *asic, uint8_t chip,
                                 const char *chip_status, float asic_zone_temp_c,
                                 float asic_rail_per_asic_v)
{
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "asic", asic->getName());
    cJSON_AddNumberToObject(item, "chip", chip);

    float quality = asic->getChipQuality(chip);
    if (!std::isnan(static_cast<double>(quality)) && quality >= 0.0f)
    {
        cJSON_AddNumberToObject(item, "quality", quality);
    }

    // Core groups per clock lane, lowest lane first, on a chip that spreads them over PLLs.
    uint8_t lanes[8] = {};
    const uint8_t lane_count = asic->getChipLaneCounts(chip, lanes, 8U);
    if (lane_count > 0U)
    {
        cJSON *lanes_arr = cJSON_AddArrayToObject(item, "lanes");
        for (uint8_t lane = 0U; lane < lane_count; lane++)
        {
            cJSON_AddItemToArray(lanes_arr, cJSON_CreateNumber(static_cast<double>(lanes[lane])));
        }
    }

    float chip_temp =
        PMGateway::resolveAsicTemperatureC(asic, chip, asic_zone_temp_c);
    if (!std::isnan(static_cast<double>(chip_temp)) && chip_temp >= 0.0f)
    {
        cJSON_AddNumberToObject(item, "temperature_c", chip_temp);
    }

    // BM13xx has no on-die voltage register, so this falls back to the
    // regulator's measured VOUT. On a board with two independently
    // measured hash rails this would need a real ASIC->VR mapping; no
    // board config expresses one today.
    const float on_die_voltage_v = asic->getChipVoltage(chip);
    const float chip_voltage_v =
        PMGateway::resolveAsicVoltageV(asic, chip, asic_rail_per_asic_v);
    if (PMGateway::isPlausibleAsicVoltageV(chip_voltage_v))
    {
        cJSON_AddNumberToObject(item, "voltage_v", chip_voltage_v);
        cJSON_AddNumberToObject(item, "voltage_mv", chip_voltage_v * 1000.0f);
        cJSON_AddStringToObject(
            item, "voltage_source",
            PMGateway::isPlausibleAsicVoltageV(on_die_voltage_v) ? "asic" : "vr");
    }
    else
    {
        cJSON_AddNullToObject(item, "voltage_v");
        cJSON_AddNullToObject(item, "voltage_mv");
        cJSON_AddNullToObject(item, "voltage_source");
    }

    cJSON_AddNullToObject(item, "hashrate_hs");
    // Per-chip share attribution is not yet tracked in mining pipeline.
    cJSON_AddNullToObject(item, "accepted");
    cJSON_AddNullToObject(item, "rejected");
    if (!std::isnan(static_cast<double>(quality)) && quality >= 0.0f &&
        quality <= 1.0f)
    {
        const double error_pct =
            (1.0 - static_cast<double>(quality)) * 100.0;
        cJSON_AddNumberToObject(item, "error_pct", error_pct);
    }
    else
    {
        cJSON_AddNullToObject(item, "error_pct");
    }
    cJSON_AddStringToObject(item, "status", chip_status);

    appendChipBootDiagnosticsJson(item, asic, chip);

    cJSON_AddItemToArray(chips_arr, item);
}

/// "chips": one entry per chip of every bound ASIC driver.
static void appendChipStatusArray(cJSON *mining, const AsicSpan &asic_comps,
                                  float asic_zone_temp_c, float asic_rail_per_asic_v)
{
    cJSON *chips_arr = cJSON_AddArrayToObject(mining, "chips");
    for (auto *asic : asic_comps)
    {
        uint8_t chip_count = asic->getChipCount();
        const char *chip_status = asicStatusToString(asic->getStatus());
        for (uint8_t chip = 0; chip < chip_count; chip++)
        {
            appendChipStatusItem(chips_arr, asic, chip, chip_status, asic_zone_temp_c,
                                 asic_rail_per_asic_v);
        }
    }
}

/// "voltage_autotune": the autotune's state, on a board that has one.
static void appendVoltageAutotuneJson(cJSON *mining)
{
    const BoardConfig::VoltageAutotuneConfig *cfg = BoardConfig::getVoltageAutotuneConfig();
    if (cfg == nullptr)
    {
        return;
    }
    cJSON *item = cJSON_AddObjectToObject(mining, "voltage_autotune");
    if (item == nullptr)
    {
        return;
    }
    const PMCore::AutotuneStatus status = PMCore::autotuneStatus();
    cJSON_AddStringToObject(item, "state", PMCore::autotuneStateName(status.state));
    if (status.voltage_mv > 0U)
    {
        cJSON_AddNumberToObject(item, "voltage_mv", status.voltage_mv);
    }
    else
    {
        cJSON_AddNullToObject(item, "voltage_mv"); // no pass yet
    }
    cJSON_AddNumberToObject(item, "max_voltage_mv", cfg->max_voltage_mv);
    cJSON_AddNumberToObject(item, "min_quality", static_cast<double>(cfg->min_quality));
    if (status.quality_mean >= 0.0f)
    {
        cJSON_AddNumberToObject(item, "quality_mean", static_cast<double>(status.quality_mean));
    }
    else
    {
        cJSON_AddNullToObject(item, "quality_mean");
    }
    cJSON_AddNumberToObject(item, "held_s", status.held_s);
    cJSON_AddNumberToObject(item, "hold_s", cfg->hold_s);
}

/// "fan_tune": the point the running mode found under its fan-speed cap.
static void appendFanTuneJson(cJSON *mining)
{
    const PMCore::FanTuneStatus status = PMCore::fanTuneStatus();
    if (!status.enabled || (PMCore::activeModeFanCap().max_rpm == 0U))
    {
        return;
    }
    cJSON *item = cJSON_AddObjectToObject(mining, "fan_tune");
    if (item == nullptr)
    {
        return;
    }
    const PMCore::HeatSample heat = PMCore::heatSample();
    cJSON_AddStringToObject(item, "state", PMCore::fanTuneStateName(status.state));
    cJSON_AddStringToObject(item, "heat", PMCore::heatStateName(status.heat));
    cJSON_AddNumberToObject(item, "frequency_mhz", status.clock_mhz);
    cJSON_AddNumberToObject(item, "voltage_mv", status.voltage_mv);
    cJSON_AddNumberToObject(item, "fan_rpm", heat.rpm);
    cJSON_AddNumberToObject(item, "max_fan_rpm", heat.cap_rpm);
    cJSON_AddNumberToObject(item, "fan_pct", heat.fan_pct);
    cJSON_AddNumberToObject(item, "fan_limit_pct", heat.limit_pct);
    cJSON_AddNumberToObject(item, "target_c", static_cast<double>(heat.target_c));
    if (heat.valid)
    {
        cJSON_AddNumberToObject(item, "temperature_c", static_cast<double>(heat.temperature_c));
    }
}

static void appendAsicStatusJson(const PMGateway::GatewayContext &ctx, cJSON *mining,
                                 const PMMining::MiningCoordinator *coordinator,
                                 const PMThermal::ThermalController *thermal)
{
    const float asic_zone_temp_c = PMGateway::asicZoneTemperatureC(thermal);
    // Resolved once per status build rather than once per chip: it is the same
    // regulator for every chip, and the chips array is built before the "voltages"
    // block, so it cannot borrow that block's pointer.
    const float asic_rail_per_asic_v = primaryVrPerAsicVolts(ctx);
    const AsicSpan asic_comps = ctx.asics();
    if (!asic_comps.empty())
    {
        appendAsicStatusArray(mining, asic_comps, coordinator, asic_zone_temp_c);
        appendChipStatusArray(mining, asic_comps, asic_zone_temp_c, asic_rail_per_asic_v);
        appendVoltageAutotuneJson(mining);
        appendFanTuneJson(mining);

        auto *first_asic = asic_comps[0];
        cJSON_AddNumberToObject(mining, "frequency", first_asic->getFrequency());
    }
}

/// Bus health counters, so an I2C problem is visible from the dashboard instead of only in
/// the serial log.
static void appendVrBusStatsJson(cJSON *item, PMVoltageRegulator::IVoltageRegulator *vr)
{
    PMVoltageRegulator::VRTransportStats bus_stats = {};
    if (vr->getTransportStats(&bus_stats))
    {
        cJSON *bus = cJSON_CreateObject();
        cJSON_AddNumberToObject(bus, "transactions", bus_stats.transactions);
        cJSON_AddNumberToObject(bus, "retried", bus_stats.retried);
        cJSON_AddNumberToObject(bus, "recovered", bus_stats.recovered);
        cJSON_AddNumberToObject(bus, "failed", bus_stats.failed);
        cJSON_AddNumberToObject(bus, "contended", bus_stats.contended);
        cJSON_AddNumberToObject(bus, "reconnects", bus_stats.reconnects);
        cJSON_AddNumberToObject(bus, "bus_resets", bus_stats.bus_resets);
        cJSON_AddNumberToObject(bus, "implausible", bus_stats.implausible);
        cJSON_AddNumberToObject(bus, "status_cml", bus_stats.last_status_cml);
        cJSON_AddItemToObject(item, "bus", bus);
    }
}

/// One "voltages" entry: output and input side, temperature and bus counters.
static void appendVrStatusItem(cJSON *volt_arr, PMVoltageRegulator::IVoltageRegulator *vr)
{
    cJSON *item = cJSON_CreateObject();
    float vr_temp_c = vr->getTemperature();
    const float per_asic_v =
        PMMining::DvfsController::railVoltsToPerAsicVolts(vr->getOutputVoltage());
    cJSON_AddStringToObject(item, "name", vr->getName());
    cJSON_AddNumberToObject(item, "voltage", per_asic_v * 1000.0f);
    cJSON_AddNumberToObject(item, "output_voltage", per_asic_v);
    cJSON_AddNumberToObject(item, "output_current", vr->getOutputCurrent());
    cJSON_AddNumberToObject(item, "output_power", vr->getOutputPower());

    // Input side, which is what the USB-PD contract actually has to
    // cover: output power leaves out the regulator's own losses.
    // Drivers report -1 when the reading is unavailable.
    const float vin_v = vr->getInputVoltage();
    const float pin_w = vr->getInputPower();
    if (vin_v >= 0.0f && !std::isnan(static_cast<double>(vin_v)))
    {
        cJSON_AddNumberToObject(item, "input_voltage", vin_v);
    }
    if (pin_w >= 0.0f && !std::isnan(static_cast<double>(pin_w)))
    {
        cJSON_AddNumberToObject(item, "input_power", pin_w);
    }
    if (!std::isnan(static_cast<double>(vr_temp_c)) && vr_temp_c >= -40.0f &&
        vr_temp_c != -1.0f)
    {
        cJSON_AddNumberToObject(item, "temperature_c", vr_temp_c);
    }

    appendVrBusStatsJson(item, vr);

    cJSON_AddItemToArray(volt_arr, item);
}

/// The primary regulator's readings at the top of "mining", and J/TH from them.
static void appendPrimaryVrStatusJson(const PMGateway::GatewayMetricsSampler &metrics,
                                      cJSON *mining,
                                      PMVoltageRegulator::IVoltageRegulator *primary_vr,
                                      const PMMining::MiningCoordinator *coordinator)
{
    const float primary_v =
        PMMining::DvfsController::railVoltsToPerAsicVolts(primary_vr->getOutputVoltage());
    const float primary_i = primary_vr->getOutputCurrent();
    const float primary_p = primary_vr->getOutputPower();
    const float primary_t = primary_vr->getTemperature();

    if (!std::isnan(static_cast<double>(primary_v)) && primary_v >= 0.0f)
    {
        cJSON_AddNumberToObject(mining, "voltage", primary_v * 1000.0f);
    }
    if (!std::isnan(static_cast<double>(primary_i)) && primary_i >= 0.0f)
    {
        cJSON_AddNumberToObject(mining, "current", primary_i);
    }
    if (!std::isnan(static_cast<double>(primary_p)) && primary_p >= 0.0f)
    {
        cJSON_AddNumberToObject(mining, "power", primary_p);
        // Same averaged figure the hashrate readout shows, so J/TH matches it.
        const uint64_t total_hashrate_hs = metrics.averagedHashrateHs(coordinator);
        double efficiency_j_th = 0.0;
        if (PMGateway::efficiencyJth(static_cast<double>(primary_p), total_hashrate_hs,
                                     &efficiency_j_th))
        {
            cJSON_AddNumberToObject(mining, "efficiency_j_th", efficiency_j_th);
        }
    }
    if (!std::isnan(static_cast<double>(primary_t)) && primary_t >= -40.0f &&
        primary_t != -1.0f)
    {
        cJSON_AddNumberToObject(mining, "vr_temp_c", primary_t);
    }
}

static void appendVrStatusJson(const PMGateway::GatewayContext &ctx,
                               const PMGateway::GatewayMetricsSampler &metrics, cJSON *mining,
                               const PMMining::MiningCoordinator *coordinator)
{
    const VrSpan vr_comps = ctx.vrs();
    if (!vr_comps.empty())
    {
        cJSON *volt_arr = cJSON_AddArrayToObject(mining, "voltages");
        PMVoltageRegulator::IVoltageRegulator *primary_vr = ctx.primaryTelemetryVr();
        for (auto *vr : vr_comps)
        {
            appendVrStatusItem(volt_arr, vr);
        }

        appendPrimaryVrStatusJson(metrics, mining, primary_vr, coordinator);
    }
}

static __attribute__((noinline)) void
appendMiningStatusJson(const PMGateway::GatewayContext &ctx,
                       const PMGateway::GatewayMetricsSampler &metrics, cJSON *root,
                       const PMMining::MiningCoordinator *coordinator,
                       const PMThermal::ThermalController *thermal)
{
    cJSON *mining = cJSON_AddObjectToObject(root, "mining");
    appendMiningCountersJson(metrics, mining, coordinator);
    appendAsicStatusJson(ctx, mining, coordinator, thermal);
    appendVrStatusJson(ctx, metrics, mining, coordinator);
    if (cJSON_GetObjectItem(mining, "efficiency_j_th") == nullptr)
    {
        cJSON_AddNullToObject(mining, "efficiency_j_th");
    }
}

/// "zones": each configured thermal zone once, with its reading or null; dropped when empty.
static void appendThermalZoneStatusJson(cJSON *therm, const PMThermal::ThermalController *thermal)
{
    size_t configured_zone_count = BoardConfig::getThermalZoneThresholdCount();
    const BoardConfig::ThermalZoneThresholdConfig *configured_zones =
        BoardConfig::getThermalZoneThresholds();
    if (configured_zone_count > 0U && configured_zones != nullptr)
    {
        cJSON *zones_json = cJSON_AddArrayToObject(therm, "zones");
        for (size_t i = 0; i < configured_zone_count; i++)
        {
            const char *zone_name = configured_zones[i].zone;
            if (zone_name == nullptr || zone_name[0] == '\0')
            {
                continue;
            }

            bool already_added = false;
            for (size_t j = 0; j < i; j++)
            {
                const char *previous_zone = configured_zones[j].zone;
                if (previous_zone != nullptr && std::strcmp(previous_zone, zone_name) == 0)
                {
                    already_added = true;
                    break;
                }
            }
            if (already_added)
            {
                continue;
            }

            cJSON *zone_item = cJSON_CreateObject();
            cJSON_AddStringToObject(zone_item, "zone", zone_name);
            float zone_temp_c = thermal->getZoneTemperature(zone_name);
            if (std::isfinite(static_cast<double>(zone_temp_c)))
            {
                cJSON_AddNumberToObject(zone_item, "temperature_c", zone_temp_c);
            }
            else
            {
                cJSON_AddNullToObject(zone_item, "temperature_c");
            }
            cJSON_AddItemToArray(zones_json, zone_item);
        }

        if (cJSON_GetArraySize(zones_json) == 0)
        {
            cJSON_DeleteItemFromObject(therm, "zones");
        }
    }
}

static void appendFanStatusArray(cJSON *therm, const PMThermal::ThermalController *thermal)
{
    size_t fan_count = thermal->getFanCount();
    if (fan_count > 0U)
    {
        cJSON *fan_arr = cJSON_AddArrayToObject(therm, "fans");
        for (size_t i = 0; i < fan_count; i++)
        {
            PMThermal::FanStatus fan_status = {};
            const char *fan_name = "fan";
            if (thermal->getFanStatus(i, &fan_name, &fan_status) != ESP_OK)
            {
                continue;
            }
            if (fan_name == nullptr)
            {
                fan_name = "fan";
            }

            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", fan_name);
            cJSON_AddNumberToObject(item, "pwm_percent", fan_status.speed_percent);
            cJSON_AddNumberToObject(item, "rpm", fan_status.rpm);
            cJSON_AddBoolToObject(item, "stalled", fan_status.stalled);
            cJSON_AddBoolToObject(item, "present", fan_status.present);
            // false on a fan with no tach line (Bitcube pre-production): rpm stays 0 and
            // present stays true, so neither says anything about the fan.
            cJSON_AddBoolToObject(item, "tach", fan_status.has_tach);

            // Every fan is driven directly; the field stays for API clients.
            cJSON_AddStringToObject(item, "mode", "manual");

            cJSON_AddItemToArray(fan_arr, item);
        }
    }
}

static __attribute__((noinline)) void appendThermalStatusJson(
    cJSON *root, const PMThermal::ThermalController *thermal)
{
    cJSON *therm = cJSON_AddObjectToObject(root, "thermal");
    float max_temp = thermal->getMaxTemperature();
    float avg_temp = thermal->getAverageTemperature();

    if (!std::isnan(static_cast<double>(max_temp)))
    {
        cJSON_AddNumberToObject(therm, "max_temp_c", max_temp);
    }
    if (!std::isnan(static_cast<double>(avg_temp)))
    {
        cJSON_AddNumberToObject(therm, "avg_temp_c", avg_temp);
    }

    // Canonical ASIC die temperature, whatever its physical source: the on-die adapter on a chip
    // that has one, or the external sensor bound to the "asic" zone on BM13xx.
    // max_temp_c/avg_temp_c blend the ASIC and VR zones and are not ASIC-specific.
    const float asic_temp = PMGateway::asicZoneTemperatureC(thermal);
    if (std::isfinite(static_cast<double>(asic_temp)))
    {
        cJSON_AddNumberToObject(therm, "asic_temp_c", asic_temp);
    }

    const char *state_str = "normal";
    switch (thermal->getState())
    {
    case PMThermal::ThermalState::WARNING:
        state_str = "warning";
        break;
    case PMThermal::ThermalState::CRITICAL:
        state_str = "critical";
        break;
    case PMThermal::ThermalState::SHUTDOWN:
        state_str = "shutdown";
        break;
    default:
        break;
    }
    cJSON_AddStringToObject(therm, "state", state_str);

    cJSON_AddNumberToObject(therm, "zone_count", thermal->getZoneCount());
    const char *hottest_zone = thermal->getHottestZone();
    if (hottest_zone != nullptr && hottest_zone[0] != '\0')
    {
        cJSON_AddStringToObject(therm, "hottest_zone", hottest_zone);
    }

    appendThermalZoneStatusJson(therm, thermal);
    appendFanStatusArray(therm, thermal);
}

/// Pool supervisor: which pool, and when it tries again.
static void appendPoolSupervisorStatusJson(const PMGateway::GatewayContext &ctx, cJSON *pool_json)
{
    const PMPool::PoolRuntimeStatus pool_runtime = ctx.poolRuntimeStatus();
    if (pool_runtime.published && pool_runtime.supervisor.active)
    {
        cJSON_AddStringToObject(pool_json, "active",
                                (pool_runtime.supervisor.target == PMPool::PoolTarget::PRIMARY)
                                    ? "primary"
                                    : "fallback");
    }
    else
    {
        cJSON_AddNullToObject(pool_json, "active");
    }
    cJSON_AddNumberToObject(pool_json, "next_retry_s", pool_runtime.supervisor.next_retry_s);
    cJSON_AddNumberToObject(pool_json, "consecutive_failures",
                            pool_runtime.supervisor.consecutive_failures);
}

/// The pool the miner is on and the worker name derived from its username.
static void appendPoolIdentityStatusJson(const PMGateway::GatewayContext &ctx, cJSON *pool_json)
{
    char pool_url[128] = {};
    char pool_username[128] = {};
    char pool_worker[128] = {};
    resolveActivePoolIdentity(ctx, pool_url, sizeof(pool_url), pool_username,
                              sizeof(pool_username));
    derivePoolWorkerName(pool_username, pool_worker, sizeof(pool_worker));
    cJSON_AddStringToObject(pool_json, "url", pool_url);
    cJSON_AddStringToObject(pool_json, "username", pool_username);
    cJSON_AddStringToObject(pool_json, "worker", pool_worker);
}

/// Share counters, last share age and latency; null without a coordinator.
static void appendPoolShareStatusJson(cJSON *pool_json,
                                      const PMMining::MiningCoordinator *coordinator)
{
    if (coordinator != nullptr)
    {
        const uint32_t pool_shares_accepted = coordinator->getSharesAccepted();
        const uint32_t pool_shares_rejected = coordinator->getSharesRejected();
        // Stale is a subset of rejected: V1 error 21, or a V2 "stale-share".
        const uint32_t pool_shares_stale = coordinator->getSharesStale();
        cJSON_AddNumberToObject(pool_json, "shares_accepted", pool_shares_accepted);
        cJSON_AddNumberToObject(pool_json, "shares_rejected", pool_shares_rejected);
        cJSON_AddNumberToObject(pool_json, "shares_stale", pool_shares_stale);
    }
    else
    {
        cJSON_AddNullToObject(pool_json, "shares_accepted");
        cJSON_AddNullToObject(pool_json, "shares_rejected");
        cJSON_AddNullToObject(pool_json, "shares_stale");
    }

    uint32_t last_share_age_s = UINT32_MAX;
    if (coordinator != nullptr)
    {
        last_share_age_s = coordinator->getLastShareAgeSeconds();
    }
    if (last_share_age_s == UINT32_MAX)
    {
        cJSON_AddNullToObject(pool_json, "last_share_age_s");
    }
    else
    {
        cJSON_AddNumberToObject(pool_json, "last_share_age_s", last_share_age_s);
    }

    uint32_t pool_latency_ms = UINT32_MAX;
    if (coordinator != nullptr)
    {
        pool_latency_ms = coordinator->getPoolLatencyMs();
    }
    if (pool_latency_ms == UINT32_MAX)
    {
        cJSON_AddNullToObject(pool_json, "latency_ms");
    }
    else
    {
        cJSON_AddNumberToObject(pool_json, "latency_ms", pool_latency_ms);
    }
}

/// The session's link facts, or nulls when the client has no telemetry.
static void appendPoolTelemetryJson(cJSON *pool_json, bool have_telemetry,
                                    const PMPool::PoolTelemetry &telemetry)
{
    if (have_telemetry)
    {
        // Transport confidentiality: TLS for Stratum V1, Noise for V2.
        cJSON_AddBoolToObject(pool_json, "encrypted", telemetry.link_encrypted);
        cJSON_AddBoolToObject(pool_json, "use_tls", telemetry.link_encrypted);
        cJSON_AddBoolToObject(pool_json, "skip_cert_verify", telemetry.cert_verify_skipped);

        if (telemetry.has_version_mask)
        {
            cJSON_AddNumberToObject(pool_json, "version_mask", telemetry.version_mask);
        }
        else
        {
            cJSON_AddNullToObject(pool_json, "version_mask");
        }

        if (telemetry.has_extranonce)
        {
            cJSON_AddStringToObject(pool_json, "extranonce1", telemetry.extranonce1);
            cJSON_AddNumberToObject(pool_json, "extranonce2_size", telemetry.extranonce2_size);
        }
        else
        {
            cJSON_AddNullToObject(pool_json, "extranonce1");
            cJSON_AddNullToObject(pool_json, "extranonce2_size");
        }

        cJSON_AddBoolToObject(pool_json, "has_job", telemetry.has_job);
        if (telemetry.has_job)
        {
            cJSON_AddStringToObject(pool_json, "current_job", telemetry.job_id);
        }
        else
        {
            cJSON_AddNullToObject(pool_json, "current_job");
        }

        // Stratum V2 only; a V1 session has no channel concept.
        if (telemetry.has_channel)
        {
            cJSON_AddNumberToObject(pool_json, "channel_id", telemetry.channel_id);
        }
        else
        {
            cJSON_AddNullToObject(pool_json, "channel_id");
        }

        // The pool's last text message (Stratum V1 client.show_message).
        if (telemetry.has_message)
        {
            cJSON_AddStringToObject(pool_json, "last_message", telemetry.message);
            cJSON_AddNumberToObject(pool_json, "last_message_age_s", telemetry.message_age_s);
        }
        else
        {
            cJSON_AddNullToObject(pool_json, "last_message");
            cJSON_AddNullToObject(pool_json, "last_message_age_s");
        }
    }
    else
    {
        cJSON_AddNullToObject(pool_json, "encrypted");
        cJSON_AddNullToObject(pool_json, "use_tls");
        cJSON_AddNullToObject(pool_json, "skip_cert_verify");
        cJSON_AddNullToObject(pool_json, "version_mask");
        cJSON_AddNullToObject(pool_json, "extranonce1");
        cJSON_AddNullToObject(pool_json, "extranonce2_size");
        cJSON_AddNullToObject(pool_json, "has_job");
        cJSON_AddNullToObject(pool_json, "current_job");
        cJSON_AddNullToObject(pool_json, "channel_id");
        cJSON_AddNullToObject(pool_json, "last_message");
        cJSON_AddNullToObject(pool_json, "last_message_age_s");
    }
}

/// The session's traffic counters, or nulls when the client has no statistics.
static void appendPoolStatisticsJson(cJSON *pool_json, bool have_stats,
                                     const PMPool::PoolStats &pool_stats)
{
    if (have_stats)
    {
        cJSON_AddNumberToObject(pool_json, "shares_submitted", pool_stats.shares_submitted);
        cJSON_AddNumberToObject(pool_json, "connection_count", pool_stats.connection_count);
        cJSON_AddNumberToObject(pool_json, "bytes_sent",
                                static_cast<double>(pool_stats.bytes_sent));
        cJSON_AddNumberToObject(pool_json, "bytes_received",
                                static_cast<double>(pool_stats.bytes_received));
        cJSON_AddNumberToObject(pool_json, "uptime_ms",
                                static_cast<double>(pool_stats.uptime_ms));
    }
    else
    {
        cJSON_AddNullToObject(pool_json, "shares_submitted");
        cJSON_AddNullToObject(pool_json, "connection_count");
        cJSON_AddNullToObject(pool_json, "bytes_sent");
        cJSON_AddNullToObject(pool_json, "bytes_received");
        cJSON_AddNullToObject(pool_json, "uptime_ms");
    }
}

/// What the active client reports. Telemetry and statistics are both read before either is
/// written, as they always were.
static void appendPoolClientStatusJson(cJSON *pool_json, PMPool::IPoolClient *stratum_client)
{
    cJSON_AddStringToObject(pool_json, "state",
                            stratumStateToString(stratum_client->getState()));
    cJSON_AddStringToObject(pool_json, "protocol",
                            poolProtocolToString(stratum_client->protocol()));

    PMPool::PoolTelemetry telemetry = {};
    const bool have_telemetry = (stratum_client->getTelemetry(&telemetry) == ESP_OK);

    PMPool::PoolStats pool_stats = {};
    const bool have_stats = (stratum_client->getStatistics(&pool_stats) == ESP_OK);

    appendPoolTelemetryJson(pool_json, have_telemetry, telemetry);
    appendPoolStatisticsJson(pool_json, have_stats, pool_stats);
}

static __attribute__((noinline)) void
appendPoolStatusJson(const PMGateway::GatewayContext &ctx, cJSON *root,
                     const PMMining::MiningCoordinator *coordinator,
                     PMPool::IPoolClient *stratum_client)
{
    cJSON *pool_json = cJSON_AddObjectToObject(root, "pool");
    const bool pool_connected = PMCore::ConnectivityNotifier::instance().getPoolState() ==
                                PMCore::PoolConnectivityState::CONNECTED;
    cJSON_AddBoolToObject(pool_json, "connected", pool_connected);
    cJSON_AddBoolToObject(pool_json, "fallback_active",
                          PMCore::ConnectivityNotifier::instance().isPoolFallbackActive());

    appendPoolSupervisorStatusJson(ctx, pool_json);
    if (coordinator != nullptr)
    {
        const double pool_difficulty = coordinator->getCurrentDifficulty();
        if (std::isfinite(pool_difficulty) && pool_difficulty >= 0.0)
        {
            cJSON_AddNumberToObject(pool_json, "difficulty", pool_difficulty);
        }
        else
        {
            cJSON_AddNullToObject(pool_json, "difficulty");
        }
    }
    else
    {
        cJSON_AddNullToObject(pool_json, "difficulty");
    }

    appendPoolIdentityStatusJson(ctx, pool_json);
    appendPoolShareStatusJson(pool_json, coordinator);

    if (stratum_client != nullptr)
    {
        appendPoolClientStatusJson(pool_json, stratum_client);
    }
}

/// hostname (stored), mdns_hostname (announced) and the station MAC.
/// A MAC address or BSSID as "aa:bb:cc:dd:ee:ff".
static void addMacString(cJSON *object, const char *key, const uint8_t mac[6])
{
    char text[18] = {};
    (void)std::snprintf(text, sizeof(text), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1],
                        mac[2], mac[3], mac[4], mac[5]);
    cJSON_AddStringToObject(object, key, text);
}

static void appendWifiNamesJson(cJSON *wifi_json, PMWifi::WiFiManager *wifi)
{
    char hostname[PMWifi::kMaxHostnameLength] = {};
    const BoardConfig::WiFiConfig *wifi_cfg = BoardConfig::getWiFiConfig();
    const char *default_hostname = "";
    if (wifi_cfg != nullptr && wifi_cfg->hostname != nullptr)
    {
        default_hostname = wifi_cfg->hostname;
    }
    size_t hostname_len = sizeof(hostname);
    PMCore::ConfigManager::instance().getString(PMWifi::NVS_KEY_WIFI_HOST, hostname,
                                                &hostname_len, default_hostname);
    if (hostname[0] != '\0')
    {
        cJSON_AddStringToObject(wifi_json, "hostname", hostname);
    }
    // Name that actually resolves as <name>.local; differs from "hostname"
    // when another device already held it and mDNS renamed this one.
    char mdns_hostname[PMWifi::kMaxAnnouncedHostnameLength] = {};
    if ((wifi->getAnnouncedHostname(mdns_hostname, sizeof(mdns_hostname)) == ESP_OK) &&
        (mdns_hostname[0] != '\0'))
    {
        cJSON_AddStringToObject(wifi_json, "mdns_hostname", mdns_hostname);
    }
    uint8_t wifi_mac[6] = {};
    if (esp_wifi_get_mac(WIFI_IF_STA, wifi_mac) == ESP_OK)
    {
        addMacString(wifi_json, "mac", wifi_mac);
    }
}

/// Roaming between access points of the network (docs/ERROR_HANDLING.md "Roaming").
static void appendWifiRoamStatusJson(cJSON *wifi_json, PMWifi::WiFiManager *wifi)
{
    cJSON_AddNumberToObject(wifi_json, "roam_count", static_cast<double>(wifi->getRoamCount()));
    PMWifi::RoamRecord roam = {};
    if (!wifi->getLastRoam(&roam))
    {
        cJSON_AddNullToObject(wifi_json, "last_roam");
        return;
    }
    cJSON *last = cJSON_AddObjectToObject(wifi_json, "last_roam");
    cJSON_AddStringToObject(last, "by",
                            (roam.by == PMWifi::RoamKind::ACCESS_POINT) ? "access_point" : "signal");
    addMacString(last, "from", roam.from);
    cJSON_AddNumberToObject(last, "from_rssi", roam.from_rssi);
    if (roam.has_to)
    {
        addMacString(last, "to", roam.to);
    }
    else
    {
        cJSON_AddNullToObject(last, "to");
    }
    if (roam.to_rssi != 0)
    {
        cJSON_AddNumberToObject(last, "to_rssi", roam.to_rssi);
    }
    else
    {
        cJSON_AddNullToObject(last, "to_rssi");
    }
}

/// The saved network, online or not, and why the last attempt ended.
static void appendWifiLinkStatusJson(cJSON *wifi_json, PMWifi::WiFiManager *wifi)
{
    char ssid[PMWifi::kMaxSsidLength] = {};
    (void)wifi->getSSID(ssid, sizeof(ssid));
    cJSON_AddStringToObject(wifi_json, "ssid", ssid);
    cJSON_AddBoolToObject(wifi_json, "credentials_verified", wifi->areCredentialsVerified());
    const uint16_t reason_code = wifi->getLastDisconnectReasonCode();
    if (reason_code != 0U)
    {
        cJSON_AddStringToObject(wifi_json, "last_disconnect_reason",
                                wifi->getLastDisconnectReasonName());
        cJSON_AddNumberToObject(wifi_json, "last_disconnect_code", reason_code);
    }
    else
    {
        cJSON_AddNullToObject(wifi_json, "last_disconnect_reason");
        cJSON_AddNullToObject(wifi_json, "last_disconnect_code");
    }
    // History that a rejoin keeps (the two above and reconnect_count are cleared by it).
    cJSON_AddNumberToObject(wifi_json, "outage_count",
                            static_cast<double>(wifi->getOutageCount()));
    const uint16_t outage_code = wifi->getLastOutageReasonCode();
    if (outage_code != 0U)
    {
        cJSON_AddStringToObject(wifi_json, "last_outage_reason", wifi->getLastOutageReasonName());
        cJSON_AddNumberToObject(wifi_json, "last_outage_code", outage_code);
    }
    else
    {
        cJSON_AddNullToObject(wifi_json, "last_outage_reason");
        cJSON_AddNullToObject(wifi_json, "last_outage_code");
    }
    const char *provisioning_reason = provisioningReasonToString(wifi->getProvisioningReason());
    if (provisioning_reason != nullptr)
    {
        cJSON_AddStringToObject(wifi_json, "provisioning_reason", provisioning_reason);
    }
    else
    {
        cJSON_AddNullToObject(wifi_json, "provisioning_reason");
    }
}

static void appendSetupHotspotStatusJson(cJSON *wifi_json, PMWifi::WiFiManager *wifi)
{
    cJSON *hotspot_json = cJSON_AddObjectToObject(wifi_json, "setup_hotspot");
    cJSON_AddBoolToObject(hotspot_json, "active", wifi->isProvisioningAPActive());
    cJSON_AddBoolToObject(hotspot_json, "on_request", wifi->isSetupHotspotOnRequest());
    cJSON_AddNumberToObject(hotspot_json, "clients", wifi->getProvisioningClientCount());
    // Known while the hotspot is closed too, so the web UI can name the network to join.
    char hotspot_ssid[PMWifi::kProvisioningSsidLength] = {};
    PMWifi::formatProvisioningName(hotspot_ssid, sizeof(hotspot_ssid));
    cJSON_AddStringToObject(hotspot_json, "ssid", hotspot_ssid);
    if (wifi->isSetupHotspotOnRequest())
    {
        cJSON_AddNumberToObject(hotspot_json, "closes_in_s", wifi->getSetupHotspotClosesInS());
    }
    else
    {
        cJSON_AddNullToObject(hotspot_json, "closes_in_s");
    }
}

/// While the setup hotspot is up: how to join it and the connect-test state.
static void appendProvisioningApStatusJson(cJSON *wifi_json, PMWifi::WiFiManager *wifi)
{
    cJSON_AddStringToObject(wifi_json, "mode", "provisioning_ap");
    cJSON_AddBoolToObject(wifi_json, "client_connected",
                          wifi->isProvisioningClientConnected());

    char ap_ssid[PMWifi::kProvisioningSsidLength] = {};
    if (wifi->getProvisioningSSID(ap_ssid, sizeof(ap_ssid)) == ESP_OK)
    {
        cJSON_AddStringToObject(wifi_json, "ap_ssid", ap_ssid);
    }

    char ap_password[PMWifi::kProvisioningPasswordLength] = {};
    if (wifi->getProvisioningPassword(ap_password, sizeof(ap_password)) == ESP_OK)
    {
        cJSON_AddStringToObject(wifi_json, "ap_password", ap_password);
    }

    char settings_url[PMWifi::kProvisioningUrlLength] = {};
    if (wifi->getProvisioningSettingsUrl(settings_url, sizeof(settings_url)) == ESP_OK)
    {
        cJSON_AddStringToObject(wifi_json, "settings_url", settings_url);
    }

    cJSON_AddBoolToObject(wifi_json, "connect_test_active",
                          wifi->isProvisioningConnectTestActive());
    cJSON_AddBoolToObject(wifi_json, "connect_test_failed",
                          wifi->hadProvisioningConnectTestFailure());

    const uint32_t ap_ip = wifi->getProvisioningAPIPAddress();
    if (ap_ip != 0U)
    {
        char ap_ip_str[PMHelpers::kIpv4TextLength] = {};
        PMHelpers::formatIpv4(ap_ip_str, sizeof(ap_ip_str), ap_ip);
        cJSON_AddStringToObject(wifi_json, "ip", ap_ip_str);
    }
}

/// "dns": the station's IPv4 DNS servers; dropped when there is none.
static void appendDnsServersJson(cJSON *wifi_json, esp_netif_t *sta_netif)
{
    cJSON *dns_arr = cJSON_AddArrayToObject(wifi_json, "dns");
    bool dns_added = false;
    const esp_netif_dns_type_t dns_types[2] = {
        ESP_NETIF_DNS_MAIN,
        ESP_NETIF_DNS_BACKUP,
    };
    for (size_t i = 0; i < 2U; i++)
    {
        esp_netif_dns_info_t dns_info = {};
        if (esp_netif_get_dns_info(sta_netif, dns_types[i], &dns_info) != ESP_OK)
        {
            continue;
        }
        if (dns_info.ip.type != ESP_IPADDR_TYPE_V4)
        {
            continue;
        }
        uint32_t dns_ip = dns_info.ip.u_addr.ip4.addr;
        if (dns_ip == 0U)
        {
            continue;
        }

        char dns_str[PMHelpers::kIpv4TextLength] = {};
        PMHelpers::formatIpv4(dns_str, sizeof(dns_str), dns_ip);
        cJSON_AddItemToArray(dns_arr, cJSON_CreateString(dns_str));
        dns_added = true;
    }
    if (!dns_added)
    {
        cJSON_DeleteItemFromObject(wifi_json, "dns");
    }
}

/// On the network: address, signal, gateway and DNS.
static void appendStationAddressJson(cJSON *wifi_json, PMWifi::WiFiManager *wifi)
{
    uint32_t ip = wifi->getIPAddress();
    char ip_str[PMHelpers::kIpv4TextLength] = {};
    PMHelpers::formatIpv4(ip_str, sizeof(ip_str), ip);
    cJSON_AddStringToObject(wifi_json, "ip", ip_str);
    cJSON_AddNumberToObject(wifi_json, "rssi", wifi->getRSSI());
    uint8_t bssid[6] = {};
    uint8_t channel = 0U;
    if (wifi->getApInfo(bssid, &channel))
    {
        addMacString(wifi_json, "bssid", bssid);
        cJSON_AddNumberToObject(wifi_json, "channel", channel);
    }

    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta_netif != nullptr)
    {
        esp_netif_ip_info_t ip_info = {};
        if (esp_netif_get_ip_info(sta_netif, &ip_info) == ESP_OK)
        {
            uint32_t gateway_ip = ip_info.gw.addr;
            char gateway_str[PMHelpers::kIpv4TextLength] = {};
            PMHelpers::formatIpv4(gateway_str, sizeof(gateway_str), gateway_ip);
            cJSON_AddStringToObject(wifi_json, "gateway", gateway_str);
        }

        appendDnsServersJson(wifi_json, sta_netif);
    }
}

static __attribute__((noinline)) void appendWifiStatusJson(cJSON *root,
                                                          PMWifi::WiFiManager *wifi)
{
    cJSON *wifi_json = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddBoolToObject(wifi_json, "connected", wifi->hasIP());
    cJSON_AddStringToObject(wifi_json, "state", wifiStateToString(wifi->getState()));
    cJSON_AddNumberToObject(wifi_json, "reconnect_count", wifi->getReconnectCount());
    appendWifiNamesJson(wifi_json, wifi);
    appendWifiLinkStatusJson(wifi_json, wifi);
    appendWifiRoamStatusJson(wifi_json, wifi);
    appendSetupHotspotStatusJson(wifi_json, wifi);

    if (wifi->isProvisioningAPActive())
    {
        appendProvisioningApStatusJson(wifi_json, wifi);
    }
    else if (wifi->hasIP())
    {
        appendStationAddressJson(wifi_json, wifi);
    }
}

/// Startup phase, mining modes and the Block Found latch, with what the product adds to "ui"
/// and beside it.
static void appendUiStatusJson(const GatewayContext &ctx, cJSON *root)
{
    PMMining::MiningCoordinator *coordinator = ctx.mining();
    cJSON *ui_json = cJSON_AddObjectToObject(root, "ui");
    cJSON_AddStringToObject(ui_json, "startup_phase",
                            startupPhaseName(resolveStartupPhase(ctx.wifi(), coordinator)));

    char mode_id[PMCore::kMiningModeIdMaxLength] = {};
    PMCore::loadCurrentMiningModeId(PMCore::ConfigManager::instance(), mode_id, sizeof(mode_id));
    cJSON_AddStringToObject(ui_json, "mining_mode_current", mode_id);
    cJSON *available_modes = cJSON_AddArrayToObject(ui_json, "mining_mode_available");
    const BoardConfig::MiningModeConfig *modes = BoardConfig::getMiningModeConfigs();
    for (size_t i = 0U; i < BoardConfig::getMiningModeCount(); i++)
    {
        cJSON_AddItemToArray(available_modes, cJSON_CreateString(modes[i].id));
    }
    cJSON_AddBoolToObject(ui_json, "mode_apply_busy", false);

    const bool block_found = (coordinator != nullptr) && coordinator->isBlockFoundActive();
    cJSON_AddBoolToObject(ui_json, "block_found_active", block_found);
    cJSON_AddNumberToObject(ui_json, "block_found_latched_ms",
                            (coordinator != nullptr)
                                ? static_cast<double>(coordinator->getBlockFoundLatchedMs())
                                : 0.0);
    cJSON_AddBoolToObject(ui_json, "block_found_dismissible", block_found);
    ctx.extension().appendStatus(ctx, root, ui_json);
}

static void appendSupplementalStatusJson(const GatewayContext &ctx, cJSON *root)
{
    appendUiStatusJson(ctx, root);
    appendFaultHealthJson(root);

    if (boardHasWifiSupport())
    {
        ClockState clock = {};
        readClockState(&clock);
        appendGatewayTimeStatusJson(root, clock);
    }
}

static void appendGatewayTimeStatusJson(cJSON *root,
                                        const ClockState &time_status)
{
    if (root == nullptr)
    {
        return;
    }

    cJSON *time_json = cJSON_GetObjectItem(root, "time");
    if (time_json == nullptr)
    {
        time_json = cJSON_AddObjectToObject(root, "time");
    }

    cJSON_AddBoolToObject(time_json, "local_valid", time_status.local_valid);
    cJSON_AddNumberToObject(time_json, "epoch_s", static_cast<double>(time_status.epoch_s));
    cJSON_AddNumberToObject(time_json, "subsecond_ms", time_status.subsecond_ms);
    cJSON_AddNumberToObject(time_json, "utc_offset_min", time_status.utc_offset_min);
    cJSON_AddStringToObject(time_json, "tz_label", time_status.tz_label);

    PMGateway::TimezonePersistedConfig tz = {};
    (void)PMGateway::timezoneLoadPersisted(&tz);
    cJSON_AddStringToObject(time_json, "iana", (tz.iana[0] != '\0') ? tz.iana : "UTC");

    PMGateway::TimezoneSuggestionState suggestion = {};
    PMGateway::timezoneGetSuggestionState(&suggestion);
    const bool suggestion_pending =
        (suggestion.status == PMGateway::TimezoneSuggestStatus::DETECTING);
    cJSON_AddBoolToObject(time_json, "suggestion_pending", suggestion_pending);
    if (suggestion.status == PMGateway::TimezoneSuggestStatus::READY &&
        suggestion.suggestion_differs && suggestion.suggested_iana[0] != '\0')
    {
        cJSON_AddStringToObject(time_json, "suggested_iana", suggestion.suggested_iana);
    }
}

// ---------------------------------------------------------------------------
// Fault reporting (status.health, status.faults, GET /api/faults)
// ---------------------------------------------------------------------------

/// Outstanding faults listed in status.faults; the full history is GET /api/faults.
static constexpr size_t kFaultJsonMaxEntries = 12U;

// Collection scratch for the fault JSON. Only the httpd task builds gateway JSON,
// one request at a time, so a single PSRAM buffer serves both writers and keeps
// ~5 KB off the 10 KB httpd stack.
EXT_RAM_BSS_ATTR static PMCore::FaultRecord s_fault_json_scratch[PMCore::kFaultCodeCount];

static bool faultCanBeAcknowledgedNow(const PMCore::FaultRecord &record)
{
    return (record.active || record.latched) &&
           PMCore::faultAcknowledgeableNow(record.code, record.active);
}

static void appendFaultActionsJson(cJSON *obj, const PMCore::FaultInfo &info)
{
    cJSON *actions = cJSON_AddArrayToObject(obj, "actions");
    for (size_t i = 0U; i < PMCore::kFaultMaxActions; i++)
    {
        const PMCore::FaultAction action = info.actions[i];
        if ((action != PMCore::FaultAction::NONE) && PMCore::isFaultActionAvailable(action))
        {
            cJSON_AddItemToArray(actions, cJSON_CreateString(PMCore::faultActionId(action)));
        }
    }
}

static void appendFaultRecordJson(cJSON *array, const PMCore::FaultRecord &record)
{
    const PMCore::FaultInfo &info = PMCore::getFaultInfo(record.code);
    cJSON *obj = cJSON_CreateObject();
    if (obj == nullptr)
    {
        return;
    }
    cJSON_AddStringToObject(obj, "code", info.id);
    cJSON_AddStringToObject(obj, "title", info.title);
    cJSON_AddStringToObject(obj, "message", info.message);
    cJSON_AddStringToObject(obj, "hint", info.hint);
    cJSON_AddStringToObject(obj, "detail", record.detail);
    cJSON_AddStringToObject(obj, "severity", PMCore::faultSeverityId(info.severity));
    cJSON_AddStringToObject(obj, "source", PMCore::faultSourceId(info.source));
    cJSON_AddBoolToObject(obj, "active", record.active);
    cJSON_AddBoolToObject(obj, "latched", record.latched);
    cJSON_AddBoolToObject(obj, "acknowledged", record.acknowledged);
    cJSON_AddBoolToObject(obj, "acknowledgeable", faultCanBeAcknowledgedNow(record));
    cJSON_AddBoolToObject(obj, "halts_mining", info.halts_mining);
    cJSON_AddNumberToObject(obj, "count", static_cast<double>(record.count));
    cJSON_AddNumberToObject(obj, "first_s", static_cast<double>(record.first_raised_s));
    cJSON_AddNumberToObject(obj, "last_s", static_cast<double>(record.last_raised_s));
    cJSON_AddNumberToObject(obj, "cleared_s", static_cast<double>(record.cleared_s));
    appendFaultActionsJson(obj, info);
    cJSON_AddItemToArray(array, obj);
}

static const char *faultCodeIdOrNull(PMCore::FaultCode code)
{
    return (code == PMCore::FaultCode::COUNT) ? nullptr : PMCore::getFaultInfo(code).id;
}

static void addOptionalString(cJSON *obj, const char *key, const char *value)
{
    if (value == nullptr)
    {
        cJSON_AddNullToObject(obj, key);
    }
    else
    {
        cJSON_AddStringToObject(obj, key, value);
    }
}

static void appendFaultHealthJson(cJSON *root)
{
    if (root == nullptr)
    {
        return;
    }

    PMCore::FaultRegistry &faults = PMCore::FaultRegistry::instance();
    const PMCore::FaultSummary summary = faults.getSummary();

    cJSON *health = cJSON_AddObjectToObject(root, "health");
    cJSON_AddStringToObject(health, "state",
                            summary.any_outstanding ? PMCore::faultSeverityId(summary.worst_severity)
                                                    : "ok");
    cJSON_AddNumberToObject(health, "outstanding_count",
                            static_cast<double>(summary.outstanding_count));
    cJSON_AddNumberToObject(health, "active_count", static_cast<double>(summary.active_count));
    cJSON_AddNumberToObject(health, "unacknowledged_count",
                            static_cast<double>(summary.unacknowledged_count));
    cJSON_AddBoolToObject(health, "mining_halted", summary.mining_halted);
    addOptionalString(health, "halt_code", faultCodeIdOrNull(summary.halt_code));
    addOptionalString(health, "top_code", faultCodeIdOrNull(summary.top_code));
    cJSON_AddNumberToObject(health, "generation", static_cast<double>(summary.generation));

    cJSON *available = cJSON_AddArrayToObject(health, "available_actions");
    for (size_t i = 1U; i < PMCore::kFaultActionCount; i++)
    {
        const PMCore::FaultAction action = static_cast<PMCore::FaultAction>(i);
        if (!PMCore::isFaultActionWebOnly(action) && PMCore::isFaultActionAvailable(action))
        {
            cJSON_AddItemToArray(available, cJSON_CreateString(PMCore::faultActionId(action)));
        }
    }

    cJSON *list = cJSON_AddArrayToObject(root, "faults");
    const size_t count = faults.collect(PMCore::FaultCollectFilter::OUTSTANDING,
                                        s_fault_json_scratch, kFaultJsonMaxEntries);
    for (size_t i = 0U; i < count; i++)
    {
        appendFaultRecordJson(list, s_fault_json_scratch[i]);
    }
}

static void appendBootRecordJson(cJSON *sys)
{
    if (sys == nullptr)
    {
        return;
    }

    const PMCore::BootRecordInfo boot = PMCore::bootRecordGetInfo();
    cJSON_AddStringToObject(sys, "reset_reason", PMCore::resetReasonName(boot.reset_reason));
    cJSON_AddNumberToObject(sys, "reset_reason_code", static_cast<double>(boot.reset_reason));
    cJSON_AddNumberToObject(sys, "boot_count", static_cast<double>(boot.boot_count));
    cJSON_AddNumberToObject(sys, "boot_seq", static_cast<double>(boot.boot_seq));
    cJSON_AddNumberToObject(sys, "consecutive_abnormal_resets",
                            static_cast<double>(boot.consecutive_abnormal));
    cJSON_AddBoolToObject(sys, "safe_mode",
                          PMCore::FaultRegistry::instance().isActive(
                              PMCore::FaultCode::SYSTEM_SAFE_MODE));
    // Raised once at boot; true for the whole boot even after it is acknowledged.
    PMCore::FaultRecord rollback = {};
    cJSON_AddBoolToObject(sys, "ota_rolled_back",
                          PMCore::FaultRegistry::instance().getRecord(
                              PMCore::FaultCode::SYSTEM_OTA_ROLLED_BACK, &rollback));
}

} // namespace

void GatewayStatusJson::populateStatusJson(cJSON *root) const
{
    const GatewayContext &ctx = context_;
    const GatewayMetricsSampler &metrics = metrics_;
    if (root == nullptr)
    {
        return;
    }

    appendBoardIdentityJson(root);

    uint64_t uptime_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    cJSON_AddNumberToObject(root, "uptime_s", static_cast<double>(uptime_ms / 1000));

    appendSystemStatusJson(ctx, root);

    auto *coordinator = ctx.mining();
    auto *thermal = ctx.thermal();
    PMPool::IPoolClient *stratum_client = ctx.activePoolClient();
    PMWifi::WiFiManager *wifi = ctx.wifi();

    appendAvailabilityStatusJson(root, coordinator, thermal, stratum_client, wifi);
    if (coordinator != nullptr)
    {
        appendMiningStatusJson(ctx, metrics, root, coordinator, thermal);
    }
    if (thermal != nullptr)
    {
        appendThermalStatusJson(root, thermal);
    }
    appendPoolStatusJson(ctx, root, coordinator, stratum_client);
    if (wifi != nullptr)
    {
        appendWifiStatusJson(root, wifi);
    }
    appendSupplementalStatusJson(ctx, root);
}

esp_err_t GatewayStatusJson::buildFaultsJson(char **out_json) const
{
    if (out_json == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = nullptr;

    cJSON *root = cJSON_CreateObject();
    if (root == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }

    cJSON_AddNumberToObject(root, "uptime_s",
                            static_cast<double>(esp_timer_get_time() / 1000000LL));
    cJSON *boot = cJSON_AddObjectToObject(root, "boot");
    appendBootRecordJson(boot);

    // health + outstanding faults, exactly as in status, then the full history.
    appendFaultHealthJson(root);
    cJSON *history = cJSON_AddArrayToObject(root, "history");
    const size_t count = PMCore::FaultRegistry::instance().collect(
        PMCore::FaultCollectFilter::HISTORY, s_fault_json_scratch, PMCore::kFaultCodeCount);
    for (size_t i = 0U; i < count; i++)
    {
        appendFaultRecordJson(history, s_fault_json_scratch[i]);
    }

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json_str == nullptr)
    {
        return ESP_ERR_NO_MEM;
    }
    *out_json = json_str;
    return ESP_OK;
}

} // namespace PMGateway
