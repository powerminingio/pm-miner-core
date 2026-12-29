# SPDX-License-Identifier: GPL-3.0-only
#Thermal Component
#Temperature monitoring, fan control, and overheat protection

idf_component_register(SRCS "thermal_controller.cpp"
                            "fan_pid.cpp"
                            "fan_rpm_limiter.cpp"
                            "zone_state_filter.cpp"
                            "thermal_settings.cpp"
                            "emc2101/emc2101_driver.cpp"
                            "emc2302/emc2302_driver.cpp"
                            "tmp1075/tmp1075_driver.cpp"
                            "pwm_fan/pwm_fan_driver.cpp" INCLUDE_DIRS
                            ".." REQUIRES core pm_hal freertos
                            esp_driver_ledc
                            esp_driver_pcnt
                            PRIV_REQUIRES esp_timer
                            # Keeps the ThermalRegistry registrars' static
                            # initializers through linking.
                            WHOLE_ARCHIVE)
