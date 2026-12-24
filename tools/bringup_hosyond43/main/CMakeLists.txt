idf_component_register(SRCS "main.c" REQUIRES esp_lcd esp_driver_i2c esp_driver_gpio esp_driver_ledc esp_driver_sdspi
                       esp_driver_spi sdmmc fatfs vfs esp_psram esp_timer)
