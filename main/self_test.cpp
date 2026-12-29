// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file self_test.cpp
 * @brief Boot-time Hardware Self-Test Implementation
 *
 * Validates all hardware subsystems after initialization:
 *   - Voltage regulators: status, faults, output voltage
 *   - ASICs: self-test, status
 *   - Thermal: controller state, temperature range
 *   - Display: clear + refresh
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "self_test.h"
#include "voltage_regulator/vr_interface.h"
#include "asic/asic_interface.h"
#include "asic/known_work_probe.h"
#include "helpers/memory/heap_caps_helper.h"
#include "thermal/thermal_controller.h"
#include "ui_devices/display/display_interface.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cmath>
#include <cstdio>
#include <cstring>

static const char *TAG = "SelfTest";

namespace PMMain
{

// ===== Report Helper =====

/**
 * @brief Add an entry to the self-test report
 *
 * @return true if entry was added, false if report is full
 */
static bool addEntry(SelfTestReport *report, const char *component, const char *check,
                     TestResult result, TestSeverity severity, const char *detail)
{
    if (report->count >= kMaxSelfTestEntries)
    {
        return false;
    }
    SelfTestEntry &entry = report->entries[report->count];
    entry.component = component;
    entry.check = check;
    entry.result = result;
    entry.severity = severity;
    entry.detail = detail;
    report->count++;

    if (result == TestResult::FAIL && severity == TestSeverity::CRITICAL)
    {
        report->critical_failure = true;
    }
    return true;
}

// ===== Subsystem Tests =====

static void testVoltageRegulators(const SelfTestDeps &deps, SelfTestReport *report)
{
    if ((deps.vrs == nullptr) || (deps.vr_count == 0U))
    {
        addEntry(report, "vr", "present", TestResult::SKIP, TestSeverity::WARNING,
                 "no VR registered");
        return;
    }

    for (size_t i = 0U; i < deps.vr_count; i++)
    {
        PMVoltageRegulator::IVoltageRegulator *vr = deps.vrs[i];
        if (vr == nullptr)
        {
            continue;
        }
        const char *name = vr->getName();

        // Check status is ENABLED (not FAULTED/ERROR)
        PMVoltageRegulator::VRStatus status = vr->getStatus();
        if (status == PMVoltageRegulator::VRStatus::ENABLED)
        {
            addEntry(report, name, "status", TestResult::PASS, TestSeverity::CRITICAL, nullptr);
        }
        else if (status == PMVoltageRegulator::VRStatus::FAULTED)
        {
            addEntry(report, name, "status", TestResult::FAIL, TestSeverity::CRITICAL, "FAULTED");
        }
        else if (status == PMVoltageRegulator::VRStatus::ERROR)
        {
            addEntry(report, name, "status", TestResult::FAIL, TestSeverity::CRITICAL, "ERROR");
        }
        else
        {
            addEntry(report, name, "status", TestResult::FAIL, TestSeverity::CRITICAL,
                     "not ENABLED");
        }

        // Check no active faults
        if (vr->isFaulted())
        {
            addEntry(report, name, "faults", TestResult::FAIL, TestSeverity::CRITICAL,
                     "active faults");
        }
        else
        {
            addEntry(report, name, "faults", TestResult::PASS, TestSeverity::CRITICAL, nullptr);
        }

        // Check output voltage readable (>0V)
        float voltage = vr->getOutputVoltage();
        if (voltage > 0.0f)
        {
            addEntry(report, name, "voltage", TestResult::PASS, TestSeverity::WARNING, nullptr);
        }
        else
        {
            addEntry(report, name, "voltage", TestResult::FAIL, TestSeverity::WARNING,
                     "output 0V or unreadable");
        }
    }
}

static void testASICs(const SelfTestDeps &deps, SelfTestReport *report)
{
    if ((deps.asics == nullptr) || (deps.asic_count == 0U))
    {
        addEntry(report, "asic", "present", TestResult::SKIP, TestSeverity::CRITICAL,
                 "no ASIC registered");
        return;
    }

    for (size_t i = 0U; i < deps.asic_count; i++)
    {
        PMAsic::IAsicDriver *asic = deps.asics[i];
        if (asic == nullptr)
        {
            continue;
        }
        const char *name = asic->getName();

        // Run ASIC self-test (chip ID verification)
        esp_err_t st_err = asic->selfTest();
        if (st_err == ESP_OK)
        {
            addEntry(report, name, "self_test", TestResult::PASS, TestSeverity::CRITICAL, nullptr);
        }
        else
        {
            addEntry(report, name, "self_test", TestResult::FAIL, TestSeverity::CRITICAL,
                     "selfTest() failed");
        }

        // Check status is not ERROR
        PMAsic::AsicStatus status = asic->getStatus();
        if (status != PMAsic::AsicStatus::ERROR)
        {
            addEntry(report, name, "status", TestResult::PASS, TestSeverity::CRITICAL, nullptr);
        }
        else
        {
            addEntry(report, name, "status", TestResult::FAIL, TestSeverity::CRITICAL,
                     "ERROR state");
        }

        PMAsic::KnownWorkProbeResult probe = {};
        const esp_err_t submit_err =
            PMAsic::runKnownWorkProbe(asic, PMAsic::kKnownWorkProbeWindowMs, false, &probe);
        if (submit_err == ESP_ERR_INVALID_STATE)
        {
            addEntry(report, name, "known_work_sample", TestResult::FAIL, TestSeverity::CRITICAL,
                     "submitWork invalid state");
            continue;
        }
        if (submit_err != ESP_OK)
        {
            addEntry(report, name, "known_work_sample", TestResult::FAIL, TestSeverity::CRITICAL,
                     "submitWork failed");
            continue;
        }

        // The probe (asic/known_work_probe.h) maps a hit by job id, bounds the window by time and
        // resubmits the work every kKnownWorkResubmitMs.
        const bool saw_known_mapped = probe.mapped;
        const bool saw_known_en2 = probe.extranonce2_seen;
        if (saw_known_mapped)
        {
            addEntry(report, name, "known_work_sample", TestResult::PASS, TestSeverity::CRITICAL,
                     nullptr);
        }
        else if (saw_known_en2)
        {
            addEntry(report, name, "known_work_sample", TestResult::FAIL, TestSeverity::CRITICAL,
                     "result seen but context mismatch");
        }
        else
        {
            // Not a verdict on the chip: an A3197 may give no hit before the coordinator runs.
            // Reported, but it does not fail the self-test.
            addEntry(report, name, "known_work_sample", TestResult::SKIP, TestSeverity::WARNING,
                     "no hit in probe window");
        }
    }
}

/**
 * @brief Test thermal subsystem via ThermalController
 *
 * Uses ThermalController (non-virtual inheritance, safe for static_cast)
 * rather than individual EMC2101 sensors (virtual inheritance, unsafe).
 */
static void testThermal(const SelfTestDeps &deps, SelfTestReport *report)
{
    PMThermal::ThermalController *controller = deps.thermal;
    if (controller == nullptr)
    {
        addEntry(report, "thermal", "present", TestResult::SKIP, TestSeverity::CRITICAL,
                 "no thermal controller");
        return;
    }

    const char *name = controller->getName();

    // Check thermal state is not SHUTDOWN at boot
    PMThermal::ThermalState state = controller->getState();
    if (state == PMThermal::ThermalState::SHUTDOWN)
    {
        addEntry(report, name, "state", TestResult::FAIL, TestSeverity::CRITICAL,
                 "SHUTDOWN at boot");
    }
    else
    {
        addEntry(report, name, "state", TestResult::PASS, TestSeverity::CRITICAL, nullptr);
    }

    // Check temperature is readable and in sane range (-20C to 120C)
    float max_temp = controller->getMaxTemperature();
    if (std::isnan(max_temp))
    {
        addEntry(report, name, "temperature", TestResult::FAIL, TestSeverity::CRITICAL,
                 "no sensor reading (NaN)");
    }
    else if (max_temp < -20.0f || max_temp > 120.0f)
    {
        addEntry(report, name, "temp_range", TestResult::FAIL, TestSeverity::WARNING,
                 "outside -20..120C range");
    }
    else
    {
        addEntry(report, name, "temperature", TestResult::PASS, TestSeverity::CRITICAL, nullptr);
    }
}

static void testDisplay(const SelfTestDeps &deps, SelfTestReport *report)
{
    PMDisplay::IDisplayDriver *display = deps.display;
    if (display == nullptr)
    {
        addEntry(report, "display", "present", TestResult::SKIP, TestSeverity::WARNING,
                 "no display configured");
        return;
    }

    const char *name = display->getName();
    if (!display->isRunning())
    {
        // Left down at boot (peripheral_init_failed); drawing on it is unsafe.
        addEntry(report, "display", "present", TestResult::FAIL, TestSeverity::WARNING,
                 "display did not start");
        return;
    }

    // Test clear + refresh
    esp_err_t clear_err = display->clear();
    esp_err_t refresh_err = display->refresh();

    if (clear_err == ESP_OK && refresh_err == ESP_OK)
    {
        addEntry(report, name, "clear_refresh", TestResult::PASS, TestSeverity::WARNING, nullptr);
    }
    else
    {
        addEntry(report, name, "clear_refresh", TestResult::FAIL, TestSeverity::WARNING,
                 "clear or refresh failed");
    }
}

// ===== Public API =====

esp_err_t runSelfTest(const SelfTestDeps &deps, SelfTestReport *report)
{
    if (report == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    std::memset(report, 0, sizeof(*report));

    ESP_LOGI(TAG, "Running hardware self-test...");

    testVoltageRegulators(deps, report);
    testASICs(deps, report);
    testThermal(deps, report);
    testDisplay(deps, report);

    ESP_LOGI(TAG, "Self-test complete: %zu checks, %s", report->count,
             report->critical_failure ? "CRITICAL FAILURE" : "all critical passed");

    return report->critical_failure ? ESP_FAIL : ESP_OK;
}

void logSelfTestReport(const SelfTestReport &report)
{
    ESP_LOGI(TAG, "=== Self-Test Report (%zu checks) ===", report.count);

    for (size_t i = 0; i < report.count; i++)
    {
        const SelfTestEntry &entry = report.entries[i];
        const char *result_str = "UNKNOWN";
        switch (entry.result)
        {
        case TestResult::PASS:
            result_str = "PASS";
            break;
        case TestResult::FAIL:
            result_str = "FAIL";
            break;
        case TestResult::SKIP:
            result_str = "SKIP";
            break;
        }

        const char *severity_str = (entry.severity == TestSeverity::CRITICAL) ? "CRIT" : "WARN";

        if (entry.result == TestResult::FAIL)
        {
            ESP_LOGE(TAG, "  [%s] %s.%s: %s%s%s", severity_str, entry.component, entry.check,
                     result_str, entry.detail ? " — " : "", entry.detail ? entry.detail : "");
        }
        else
        {
            ESP_LOGI(TAG, "  [%s] %s.%s: %s%s%s", severity_str, entry.component, entry.check,
                     result_str, entry.detail ? " — " : "", entry.detail ? entry.detail : "");
        }
    }

    if (report.critical_failure)
    {
        ESP_LOGE(TAG, "=== CRITICAL FAILURE(S) DETECTED ===");
    }
    else
    {
        ESP_LOGI(TAG, "=== All critical checks passed ===");
    }
}

void displaySelfTestReport(PMDisplay::IDisplayDriver *display, const SelfTestReport &report)
{
    if ((display == nullptr) || !display->isRunning())
    {
        return;
    }
    display->clear();

    const size_t framebuffer_size = display->getFramebufferSize();
    const uint16_t framebuffer_stride = display->getFramebufferStride();
    const PMDisplay::DisplayFramebufferFormat framebuffer_format = display->getFramebufferFormat();

    uint8_t *framebuffer = static_cast<uint8_t *>(
        PMHelpers::heapCapsMallocPreferExternal(framebuffer_size, false));
    if (framebuffer != nullptr)
    {
        if (framebuffer_format == PMDisplay::DisplayFramebufferFormat::RGB565_BE)
        {
            const uint16_t color = report.critical_failure ? 0xF800U : 0x07E0U;
            const uint8_t msb = static_cast<uint8_t>(color >> 8);
            const uint8_t lsb = static_cast<uint8_t>(color & 0xFFU);
            for (size_t i = 0U; (i + 1U) < framebuffer_size; i += 2U)
            {
                framebuffer[i] = msb;
                framebuffer[i + 1U] = lsb;
            }
        }
        else if (framebuffer_format == PMDisplay::DisplayFramebufferFormat::MONO_VLSB)
        {
            const uint8_t fill = report.critical_failure ? 0x00U : 0xFFU;
            std::memset(framebuffer, fill, framebuffer_size);
        }
        else
        {
            std::memset(framebuffer, 0, framebuffer_size);
        }

        PMDisplay::DisplayRenderFrame frame = {};
        frame.framebuffer_format = framebuffer_format;
        frame.framebuffer = framebuffer;
        frame.framebuffer_size = framebuffer_size;
        frame.framebuffer_stride = framebuffer_stride;

        const esp_err_t show_err = display->showFrame(frame);
        if (show_err != ESP_OK)
        {
            ESP_LOGW(TAG, "display->showFrame failed during self-test: %s", esp_err_to_name(show_err));
        }
        heap_caps_free(framebuffer);
    }

    display->refresh();
    vTaskDelay(pdMS_TO_TICKS(3000));
}

namespace
{
/// PSRAM, freed when the task ends; the checks use about half of it.
constexpr uint32_t kSelfTestTaskStackBytes = 8192U;

struct SelfTestTaskContext
{
    const SelfTestDeps *deps;
    SelfTestReport *report;
    esp_err_t result;
    TaskHandle_t waiter;
};

void selfTestTask(void *arg)
{
    SelfTestTaskContext *ctx = static_cast<SelfTestTaskContext *>(arg);
    ctx->result = runSelfTest(*ctx->deps, ctx->report);
    logSelfTestReport(*ctx->report);
    displaySelfTestReport(ctx->deps->display, *ctx->report);
    ESP_LOGI(TAG, "self_test stack low-water: %lu bytes free of %lu bytes",
             static_cast<unsigned long>(uxTaskGetStackHighWaterMark(nullptr)),
             static_cast<unsigned long>(kSelfTestTaskStackBytes));
    // Last touch of ctx: it lives in the waiter's frame.
    (void)xTaskNotifyGive(ctx->waiter);
    PMHelpers::deleteTaskWithDomain(xTaskGetCurrentTaskHandle());
}
} // namespace

esp_err_t runSelfTestOnOwnTask(const SelfTestDeps &deps, SelfTestReport *report)
{
    if (report == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    std::memset(report, 0, sizeof(*report));

    // Lives in this frame: the wait below outlasts the task.
    SelfTestTaskContext ctx = {&deps, report, ESP_FAIL, xTaskGetCurrentTaskHandle()};
    esp_err_t create_err = ESP_OK;
    const TaskHandle_t task = PMHelpers::createTaskWithDomain(
        selfTestTask, "self_test", kSelfTestTaskStackBytes, &ctx, uxTaskPriorityGet(nullptr),
        PMHelpers::TaskMemoryDomain::Ui, &create_err);
    if (task == nullptr)
    {
        ESP_LOGE(TAG, "Self-test task not created: %s", esp_err_to_name(create_err));
        return (create_err != ESP_OK) ? create_err : ESP_ERR_NO_MEM;
    }

    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return ctx.result;
}

} // namespace PMMain


