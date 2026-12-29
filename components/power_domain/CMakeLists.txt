# SPDX-License-Identifier: GPL-3.0-only
# Power-domain component
# Framework + USB PD negotiation drivers

idf_component_register(
    SRCS
        "power_domain_registry.cpp"
        "husb238a/husb238a_driver.cpp"
    INCLUDE_DIRS
        ".."
    REQUIRES
        core
        pm_hal
        freertos
    WHOLE_ARCHIVE
)
