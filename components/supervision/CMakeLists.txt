# SPDX-License-Identifier: GPL-3.0-only
# Supervision component
# The 1 Hz power/thermal/USB-PD supervisor; it legitimately depends on the
# subsystems it supervises, none of which may depend on each other this way.

idf_component_register(SRCS "power_supervisor.cpp"
                       INCLUDE_DIRS ".."
                       REQUIRES core thermal voltage_regulator power_domain mining asic
                                freertos
                       PRIV_REQUIRES esp_timer)
