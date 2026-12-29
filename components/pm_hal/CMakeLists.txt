# SPDX-License-Identifier: GPL-3.0-only
#HAL(Hardware Abstraction Layer) Component
#Provides shared hardware access(I2C, UART, GPIO)

idf_component_register(SRCS "i2c_bus.cpp"
                            "i2c_register_device.cpp"
                            "uart_bus.cpp"
                            "gpio_manager.cpp" INCLUDE_DIRS ".." REQUIRES
                            esp_driver_gpio
                            esp_driver_i2c
                            esp_driver_uart
                            freertos)
