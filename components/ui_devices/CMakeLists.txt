# SPDX-License-Identifier: GPL-3.0-only
idf_component_register(
    SRCS "display/display_registry.cpp"
         "display/ssd1306/ssd1306_driver.cpp"
         "display/st7789/st7789_driver.cpp"
         "input/button_input_router.cpp"
         "input/gpio_button/gpio_button_input_device.cpp"
         "pixel_led/pixel_led_registry.cpp"
         "pixel_led/ws2812b/ws2812b_driver.cpp"
    INCLUDE_DIRS ".."
    REQUIRES core pm_hal helpers freertos esp_lcd esp_driver_gpio esp_driver_spi
             esp_driver_ledc esp_driver_rmt esp_timer esp_hw_support
    WHOLE_ARCHIVE)
