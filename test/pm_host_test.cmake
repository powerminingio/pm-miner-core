# SPDX-License-Identifier: GPL-3.0-only
# What every host test project shares: the stubs, the generated board config, cJSON and the
# functions that add a suite. test/CMakeLists.txt includes it. A repository that lays its own
# source root over this one sets PM_EXTRA_ROOTS and includes it too, for suites of its own.

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

enable_testing()
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(PM_HOST_TEST_DIR ${CMAKE_CURRENT_LIST_DIR})
set(STUB_DIR ${PM_HOST_TEST_DIR}/stubs)
get_filename_component(COMP_DIR ${PM_HOST_TEST_DIR}/../components ABSOLUTE)

# Lets production code expose test-only hooks (e.g. FaultRegistry::resetForTest).
add_compile_definitions(PM_HOST_TEST=1)

set(PM_HOST_COMPONENT_DIRS ${COMP_DIR})
set(PM_HOST_GENERATE_ARGS "")
foreach(root IN LISTS PM_EXTRA_ROOTS)
    list(APPEND PM_HOST_COMPONENT_DIRS ${root}/components)
    list(APPEND PM_HOST_GENERATE_ARGS --extra-root ${root})
endforeach()

execute_process(
    COMMAND ${Python3_EXECUTABLE} ${PM_HOST_TEST_DIR}/../tools/build_pipeline.py
            generate --board bitaxe_gamma --output ${COMP_DIR}/core/generated ${PM_HOST_GENERATE_ARGS}
    RESULT_VARIABLE PM_TEST_GENERATE_RESULT
    ERROR_VARIABLE PM_TEST_GENERATE_ERROR
)
if(NOT PM_TEST_GENERATE_RESULT EQUAL 0)
    message(FATAL_ERROR "Failed to generate host-test board config:\n${PM_TEST_GENERATE_ERROR}")
endif()

# SHA-256 for the suites that hash (firmware includes only psa/crypto.h, stubbed in
# STUB_DIR): always the local implementation, so every host runs the same code path
# against the stub's own declarations.
set(PM_HOST_SHA256_SOURCES
    ${STUB_DIR}/mbedtls/sha256_stub.cpp
    ${COMP_DIR}/helpers/crypto/sha256d.cpp
)

# The firmware's cJSON nesting limit, from sdkconfig.defaults, so the host suites parse as
# the firmware does.
file(STRINGS "${PM_HOST_TEST_DIR}/../sdkconfig.defaults" PM_CJSON_NESTING_LIMIT
     REGEX "^CONFIG_CJSON_NESTING_LIMIT=[0-9]+$")
string(REGEX REPLACE "^CONFIG_CJSON_NESTING_LIMIT=" "" PM_CJSON_NESTING_LIMIT "${PM_CJSON_NESTING_LIMIT}")
if(NOT PM_CJSON_NESTING_LIMIT MATCHES "^[0-9]+$")
    message(FATAL_ERROR "sdkconfig.defaults sets no CONFIG_CJSON_NESTING_LIMIT")
endif()
add_compile_definitions(CJSON_NESTING_LIMIT=${PM_CJSON_NESTING_LIMIT})

set(CJSON_SOURCES "")
set(CJSON_INCLUDES "")
set(CJSON_CANDIDATE_DIRS "")
list(APPEND CJSON_CANDIDATE_DIRS "${PM_HOST_TEST_DIR}/../managed_components/espressif__cjson/cJSON")

foreach(_CJSON_DIR IN LISTS CJSON_CANDIDATE_DIRS)
    if(EXISTS "${_CJSON_DIR}/cJSON.c")
        set(CJSON_SOURCES "${_CJSON_DIR}/cJSON.c")
        set(CJSON_INCLUDES "${_CJSON_DIR}")
        message(STATUS "Using cJSON for host tests: ${_CJSON_DIR}")
        break()
    endif()
endforeach()

# One name per suite: the target is test_<stem>, the ctest name <stem>_tests. Build the target
# (`cmake --build test/build --target test_<stem>`), filter ctest with `-R <stem>_tests`.
function(pm_add_host_test target_name)
    if(NOT target_name MATCHES "^test_")
        message(FATAL_ERROR "pm_add_host_test: target '${target_name}' must start with test_")
    endif()
    string(REGEX REPLACE "^test_" "" test_stem "${target_name}")
    set(test_name "${test_stem}_tests")
    set(options PRIVATE_ACCESS SHA256)
    set(one_value_args)
    set(multi_value_args SOURCES INCLUDES LIBS)
    cmake_parse_arguments(PM_TEST "${options}" "${one_value_args}" "${multi_value_args}" ${ARGN})
    if(PM_TEST_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "pm_add_host_test(${target_name}): unexpected '${PM_TEST_UNPARSED_ARGUMENTS}'")
    endif()

    set(sources ${PM_TEST_SOURCES})
    if(PM_TEST_SHA256)
        list(APPEND sources ${PM_HOST_SHA256_SOURCES})
    endif()
    add_executable(${target_name} ${sources}
                   ${PM_HOST_TEST_DIR}/support/no_crash_dialogs.cpp)
    # Every suite sees the stubs first, then the component trees, then its own INCLUDES.
    target_include_directories(${target_name} PRIVATE ${STUB_DIR} ${PM_HOST_COMPONENT_DIRS} ${PM_TEST_INCLUDES}
                               ${PM_HOST_TEST_DIR})
    if(PM_TEST_PRIVATE_ACCESS)
        target_compile_definitions(${target_name} PRIVATE PM_TEST_ACCESS_PRIVATE=1)
    endif()
    if(PM_TEST_LIBS)
        target_link_libraries(${target_name} PRIVATE ${PM_TEST_LIBS})
    endif()
    add_test(NAME ${test_name} COMMAND ${target_name})
endfunction()

# A Python suite run by ctest (the static tier runs the same files; tools/run_tests.py).
function(pm_add_python_test test_name script)
    cmake_parse_arguments(PM_PY "" "TIMEOUT" "" ${ARGN})
    add_test(NAME ${test_name} COMMAND ${Python3_EXECUTABLE} ${script})
    if(PM_PY_TIMEOUT)
        set_tests_properties(${test_name} PROPERTIES TIMEOUT ${PM_PY_TIMEOUT})
    endif()
endfunction()
