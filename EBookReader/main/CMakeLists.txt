idf_component_register(SRCS "main.c" "sd_card_test.c"
                    INCLUDE_DIRS "."
                    REQUIRES esp_driver_spi esp_driver_sdspi esp_driver_gpio sdmmc fatfs vfs)
