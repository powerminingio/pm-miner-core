// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file self_test.h
 * @brief Boot-time Hardware Self-Test
 *
 * POST-style validation of all hardware components after initialization.
 * Critical failures halt startup; warnings are logged and boot continues.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include <cstddef>

namespace PMVoltageRegulator
{
class IVoltageRegulator;
}
namespace PMAsic
{
class IAsicDriver;
}
namespace PMThermal
{
class ThermalController;
}
namespace PMDisplay
{
class IDisplayDriver;
}

namespace PMMain
{

/**
 * @brief The parts the self-test checks, handed over by the composition root
 *
 * The same lists the boot bound DVFS and the gateway with. Empty or nullptr is a
 * part this board does not have: its checks are skipped.
 */
struct SelfTestDeps
{
    PMVoltageRegulator::IVoltageRegulator *const *vrs = nullptr; ///< hash-engine role
    size_t vr_count = 0U;
    PMAsic::IAsicDriver *const *asics = nullptr;
    size_t asic_count = 0U;
    PMThermal::ThermalController *thermal = nullptr;
    PMDisplay::IDisplayDriver *display = nullptr; ///< the first display
};

/**
 * @brief Self-test severity level
 */
enum class TestSeverity
{
    CRITICAL, ///< Failure halts boot
    WARNING   ///< Failure logged, boot continues
};

/**
 * @brief Self-test result for a single check
 */
enum class TestResult
{
    PASS, ///< Check passed
    FAIL, ///< Check failed
    SKIP  ///< Check skipped (component not present)
};

/**
 * @brief Single self-test check entry
 */
struct SelfTestEntry
{
    const char *component; ///< Component name (e.g., "main_vr")
    const char *check;     ///< Check description (e.g., "no_faults")
    TestResult result;     ///< Test result
    TestSeverity severity; ///< Severity if failed
    const char *detail;    ///< Optional failure detail (nullptr if none)
};

/// Maximum number of self-test entries (fixed array, no heap)
static constexpr size_t kMaxSelfTestEntries = 24;

/**
 * @brief Self-test report
 *
 * Fixed-size report structure. No heap allocation.
 */
struct SelfTestReport
{
    SelfTestEntry entries[kMaxSelfTestEntries];
    size_t count;          ///< Number of populated entries
    bool critical_failure; ///< True if any CRITICAL test failed
};

/**
 * @brief Run all self-test checks
 *
 * Validates voltage regulators, ASICs, thermal subsystem, and display.
 * Populates the report with results of each check.
 *
 * @param deps The parts to check
 * @param report Pointer to report structure (function zero-initializes it)
 * @return ESP_OK if all critical checks pass, ESP_FAIL if any critical check fails
 */
esp_err_t runSelfTest(const SelfTestDeps &deps, SelfTestReport *report);

/**
 * @brief Log self-test report to ESP_LOG
 *
 * Logs each entry as ESP_LOGI (PASS/SKIP) or ESP_LOGE (FAIL).
 *
 * @param report Self-test report to log
 */
void logSelfTestReport(const SelfTestReport &report);

/**
 * @brief Display self-test results on screen
 *
 * If a display is available, renders self-test results and pauses
 * for 3 seconds so the user can read them. No-op if no display.
 *
 * @param display The first display (SelfTestDeps::display); nullptr: none
 * @param report Self-test report to display
 */
void displaySelfTestReport(PMDisplay::IDisplayDriver *display, const SelfTestReport &report);

/**
 * @brief Run, log and display the self-test on its own short-lived task, and wait for it
 *
 * runSelfTest(), logSelfTestReport() and displaySelfTestReport() run on a task with a PSRAM stack:
 * on the main task (3,584 B) the checks overflowed its stack and the device reset-looped into safe
 * mode. The wait is unbounded, as the inline call it replaces was.
 *
 * @param deps The parts to check
 * @param report Filled by runSelfTest(); zeroed when the task cannot be created
 * @return runSelfTest()'s result, or the task-creation error
 */
esp_err_t runSelfTestOnOwnTask(const SelfTestDeps &deps, SelfTestReport *report);

} // namespace PMMain
