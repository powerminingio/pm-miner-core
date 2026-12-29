# SPDX-License-Identifier: GPL-3.0-only
idf_component_register(
    SRCS "driver_bringup.cpp"
         "optional_bringup.cpp"
         "product_module.cpp"
    INCLUDE_DIRS ".."
    REQUIRES core pm_hal asic voltage_regulator power_domain thermal wifi bluetooth ui_devices)
