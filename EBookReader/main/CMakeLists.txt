
idf_component_register(
    SRCS
        "main.c"
        "epd_il0376f.c"
        "sd_card_test.c"
    INCLUDE_DIRS
        "."
    REQUIRES
        freertos
        esp_driver_gpio
        esp_driver_spi
        esp_driver_sdspi
        sdmmc
        fatfs
        vfs
        esp_rom
)
