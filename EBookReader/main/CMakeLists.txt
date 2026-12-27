idf_component_register(
    SRCS
        "main.c"
        "epd_il0376f.c"
        "storage.c"
        "sd_card_test.c"
        "reader.c"
        "input.c"
        "input_hall.c"
    INCLUDE_DIRS
        "."
    REQUIRES
        freertos
        esp_timer
        esp_driver_gpio
        esp_driver_spi
        esp_driver_sdspi
        sdmmc
        fatfs
        vfs
        esp_rom
)

# Prebuilt 16x16 Chinese glyph blob (247 KiB), generated offline by
#   python tools/cbm2header.py <font>.cbm main/zh_cn_font.h --no-ascii --blob main/zh_cn_font.bin
# It is embedded verbatim into .rodata as a flash-resident array, so neither the
# compiler nor the IDE ever parses a multi-megabyte C header. Symbols provided:
#   _binary_zh_cn_font_bin_start / _binary_zh_cn_font_bin_end / zh_cn_font_bin_length
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/zh_cn_font.bin")
    message(FATAL_ERROR
        "zh_cn_font.bin is missing. Regenerate it with:\n"
        "  python tools/cbm2header.py <font>.cbm main/zh_cn_font.h --no-ascii --blob main/zh_cn_font.bin")
endif()
target_add_binary_data(${COMPONENT_LIB} "zh_cn_font.bin" BIN ALIGN 4)
