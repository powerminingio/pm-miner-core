# SPDX-License-Identifier: GPL-3.0-only
# PM-Miner - Bitcoin Miner Controller
# ESP-IDF Project Configuration

cmake_minimum_required(VERSION 3.22)

# Board selection: -DPM_BOARD=name or PM_BOARD env var (default: bitaxe_gamma)
# Usage: idf.py -DPM_BOARD=pm_bitcube build   OR   PM_BOARD=pm_bitcube idf.py build
if(DEFINED PM_BOARD)
    # Already set via -D cache variable — use it
elseif(DEFINED ENV{PM_BOARD})
    set(PM_BOARD "$ENV{PM_BOARD}" CACHE STRING "Board name")
else()
    set(PM_BOARD "bitaxe_gamma" CACHE STRING "Board name")
endif()

set(GENERATED_DIR "${CMAKE_SOURCE_DIR}/components/core/generated")
set(NVS_DEFAULTS_CSV "${GENERATED_DIR}/nvs_defaults.csv")
set(GENERATED_SDKCONFIG_DEFAULTS "${GENERATED_DIR}/sdkconfig.generated.defaults")
set(SDKCONFIG_DEFAULTS "${CMAKE_SOURCE_DIR}/sdkconfig.defaults")

# Use build-directory sdkconfig by default to avoid cross-board contamination
# from a shared workspace-root sdkconfig. CLI -DSDKCONFIG=... still overrides.
if(NOT DEFINED SDKCONFIG)
    set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")
endif()

# Source roots laid over this repo (tools/build_pipeline.py --extra-root): each adds its
# boards and components, and the firmware version describes the last one.
set(PM_EXTRA_ROOTS "" CACHE STRING "Extra source roots")
set(PM_MARK_DIRTY OFF CACHE BOOL "End the firmware version in -dirty whatever git says")
set(PM_VERSION_ROOT "${CMAKE_SOURCE_DIR}")
set(PM_GENERATE_EXTRA_ARGS "")
foreach(root IN LISTS PM_EXTRA_ROOTS)
    list(APPEND PM_GENERATE_EXTRA_ARGS "--extra-root" "${root}")
    if(EXISTS "${root}/components")
        list(APPEND EXTRA_COMPONENT_DIRS "${root}/components")
    endif()
    set(PM_VERSION_ROOT "${root}")
endforeach()

# Image kind: "release" (default), "qc" (tools/build_pipeline.py --production-test) or
# "burnin" (--burn-in). A QC image carries "qc-" after the board token in its version, so a
# boot log or the link's sys.info can never be mistaken for a release, and its generated
# sdkconfig defaults put the console on native USB (--production-test to generate). A
# burn-in image carries "burnin-": the release firmware that trusts the burn-in station, with the
# board's burn_in driver params (--burn-in to generate).
if(NOT DEFINED PM_IMAGE_KIND OR PM_IMAGE_KIND STREQUAL "")
    set(PM_IMAGE_KIND "release" CACHE STRING "Image kind: release, qc or burnin")
endif()
if(PM_IMAGE_KIND STREQUAL "qc")
    set(PM_IMAGE_TAG "qc-")
    list(APPEND PM_GENERATE_EXTRA_ARGS "--production-test")
elseif(PM_IMAGE_KIND STREQUAL "burnin")
    set(PM_IMAGE_TAG "burnin-")
    list(APPEND PM_GENERATE_EXTRA_ARGS "--burn-in")
elseif(PM_IMAGE_KIND STREQUAL "release")
    set(PM_IMAGE_TAG "")
else()
    message(FATAL_ERROR "PM_IMAGE_KIND must be release, qc or burnin, got '${PM_IMAGE_KIND}'")
endif()

# Run build pipeline at configure time to generate board_config, manifests, etc.
message(STATUS "Running build pipeline for board: ${PM_BOARD} (${PM_IMAGE_KIND} image)")
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_SOURCE_DIR}/tools/build_pipeline.py"
            generate
            --board "${PM_BOARD}"
            --output "${GENERATED_DIR}"
            ${PM_GENERATE_EXTRA_ARGS}
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    RESULT_VARIABLE PIPELINE_RESULT
    OUTPUT_VARIABLE PIPELINE_OUTPUT
    ERROR_VARIABLE PIPELINE_ERROR
)

if(NOT PIPELINE_RESULT EQUAL 0)
    message(FATAL_ERROR "Build pipeline failed:\n${PIPELINE_ERROR}")
endif()

message(STATUS "${PIPELINE_OUTPUT}")

# Board identity, generated from the board YAML by the pipeline. Its PM_WEB_UI_* values are for
# a component that embeds a dashboard.
include("${GENERATED_DIR}/board_identity.cmake")

if(EXISTS "${GENERATED_SDKCONFIG_DEFAULTS}")
    list(APPEND SDKCONFIG_DEFAULTS "${GENERATED_SDKCONFIG_DEFAULTS}")
    message(STATUS "Using generated sdkconfig defaults: ${GENERATED_SDKCONFIG_DEFAULTS}")
endif()

# -----------------------------------------------------------------------------
# Board-locked firmware version: "<board ota_id>@<git describe>"
#
# This lands in esp_app_desc_t.version and is what lets the OTA endpoint (and the
# web UI) reject an image built for a different board. Two hard constraints:
#   * The field is char[32] (31 usable chars) and ESP-IDF SILENTLY TRUNCATES an
#     over-long PROJECT_VER (esp_app_format/CMakeLists.txt does string(SUBSTRING)
#     before its own static assert), so we budget the length ourselves.
#   * The board token goes FIRST so any truncation can only ever eat git
#     characters, never the safety-critical board id.
# Must be set before project.cmake, whose git_describe() fallback only applies
# when PROJECT_VER is not already defined.
# -----------------------------------------------------------------------------
if(NOT DEFINED PM_BOARD_OTA_ID OR PM_BOARD_OTA_ID STREQUAL "")
    message(FATAL_ERROR "board_identity.cmake did not define PM_BOARD_OTA_ID "
                        "(regenerate with tools/build_pipeline.py generate)")
endif()

string(LENGTH "${PM_BOARD_OTA_ID}" PM_BOARD_OTA_ID_LENGTH)
if(PM_BOARD_OTA_ID_LENGTH GREATER PM_BOARD_OTA_ID_MAX_LENGTH)
    message(FATAL_ERROR
        "board ota_id '${PM_BOARD_OTA_ID}' is ${PM_BOARD_OTA_ID_LENGTH} characters, "
        "max is ${PM_BOARD_OTA_ID_MAX_LENGTH}. Set a shorter board.ota_id in "
        "boards/${PM_BOARD}.yaml.")
endif()

execute_process(
    COMMAND git describe --always --tags --dirty
    WORKING_DIRECTORY "${PM_VERSION_ROOT}"
    RESULT_VARIABLE PM_GIT_DESCRIBE_RESULT
    OUTPUT_VARIABLE PM_GIT_DESCRIBE
    ERROR_QUIET
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(NOT PM_GIT_DESCRIBE_RESULT EQUAL 0 OR PM_GIT_DESCRIBE STREQUAL "")
    set(PM_GIT_DESCRIBE "nogit")
endif()

# The dirty mark is kept apart from the description, so that a cut never takes it.
set(PM_VERSION_SUFFIX "")
if(PM_MARK_DIRTY OR PM_GIT_DESCRIBE MATCHES "-dirty$")
    string(REGEX REPLACE "-dirty$" "" PM_GIT_DESCRIBE "${PM_GIT_DESCRIBE}")
    set(PM_VERSION_SUFFIX "-dirty")
endif()

# 31 usable chars total, minus the ota_id, the '@' separator, the image tag and the dirty mark.
string(LENGTH "${PM_IMAGE_TAG}${PM_VERSION_SUFFIX}" PM_IMAGE_TAG_LENGTH)
math(EXPR PM_GIT_DESCRIBE_BUDGET "31 - ${PM_BOARD_OTA_ID_LENGTH} - 1 - ${PM_IMAGE_TAG_LENGTH}")
string(LENGTH "${PM_GIT_DESCRIBE}" PM_GIT_DESCRIBE_LENGTH)
if(PM_GIT_DESCRIBE_LENGTH GREATER PM_GIT_DESCRIBE_BUDGET)
    string(SUBSTRING "${PM_GIT_DESCRIBE}" 0 ${PM_GIT_DESCRIBE_BUDGET} PM_GIT_DESCRIBE)
    message(WARNING
        "Firmware version truncated to fit esp_app_desc_t.version (31 chars): "
        "git description cut to '${PM_GIT_DESCRIBE}'. The board token is preserved.")
endif()

set(PROJECT_VER "${PM_BOARD_OTA_ID}@${PM_IMAGE_TAG}${PM_GIT_DESCRIBE}${PM_VERSION_SUFFIX}")
message(STATUS "Firmware version: ${PROJECT_VER}")

# Third-party code lives one level down so the MISRA audit can exclude the whole
# tree by path; ESP-IDF only scans components/ itself, so point it here too.
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/components/vendor")

# Include ESP-IDF build system
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# ESP-IDF shortens __FILE__ below this directory only. Without this an image would carry the
# absolute path of every other root, and with it the builder's home directory.
foreach(root IN LISTS PM_EXTRA_ROOTS)
    idf_build_set_property(COMPILE_OPTIONS "-fmacro-prefix-map=${root}/=./" APPEND)
endforeach()

# Define project
project(pm-miner)

# Build-time NVS defaults image (board YAML defaults).
# Runtime always uses NVS values first; this image seeds the NVS partition.
if(EXISTS "${NVS_DEFAULTS_CSV}")
    set(NVS_IMAGE_BIN "${CMAKE_BINARY_DIR}/nvs.bin")
    nvs_create_partition_image(nvs "${NVS_DEFAULTS_CSV}" FLASH_IN_PROJECT)

    # Force regeneration of nvs.bin on every build without deleting outputs.
    # This keeps the image always present while still using ESP-IDF flash wiring.
    idf_build_get_property(idf_path IDF_PATH)
    set(NVS_PARTITION_GEN
        ${PYTHON}
        ${idf_path}/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py
    )
    partition_table_get_partition_info(nvs_partition_size "--partition-name nvs" "size")
    if(NOT "${nvs_partition_size}")
        message(FATAL_ERROR "NVS partition not found in partition table")
    endif()

    add_custom_target(pm_nvs_force_rebuild ALL
        COMMAND ${NVS_PARTITION_GEN} generate --version 2
                "${NVS_DEFAULTS_CSV}" "${NVS_IMAGE_BIN}" "${nvs_partition_size}"
        DEPENDS "${NVS_DEFAULTS_CSV}" nvs_nvs_bin
        COMMENT "Regenerating NVS partition image on every build"
        VERBATIM
    )
    add_dependencies(flash pm_nvs_force_rebuild)
    add_dependencies(encrypted-flash pm_nvs_force_rebuild)
endif()
