/* MicroSD (SDSPI) bring-up self test.
 *
 * Sequence: bit-bang CMD0 probe (both pin mappings) -> bit-bang CMD0/CMD8/
 * ACMD41 power-up -> SPI/SDSPI mount -> write/read check.
 *
 * The three-step split matters. A failure now points at exactly one layer:
 *   probe fails      -> wiring / card not seated / no clock at all
 *   init fails       -> card answers but never leaves idle (supply, card)
 *   mount fails only -> the wire is fine, the fault is in SPI/SDSPI
 *
 * Bit-bang rules learned the hard way on this board:
 *   - The 74+ power-up clocks must be sent with CS HIGH, before CMD0.
 *   - Every command gets its own CS low -> frame -> R1 -> CS high cycle.
 *     Jamming CMD0/CMD8/CMD55/CMD41 into one CS period makes real cards stop
 *     answering CMD55, which reads as 0xFF and looks exactly like a dead card.
 *   - MISO is read with the internal pull-up on: 0xFF = nobody drives the line,
 *     0x00 = line held low, 0x01 = healthy R1.
 */

#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <dirent.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sd_card_test.h"

#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_vfs_fat.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/sdspi_host.h"
#include "sdmmc_cmd.h"

static const char *TAG = "SD_TEST";

/* Active harness wiring, matching docs/pin.toml [MicroSDReader].
 * Verified by the bare-bus CMD0 probe: MOSI=GPIO23, MISO=GPIO19 (VSPI). */
#define SD_PIN_CS     5
#define SD_PIN_SCK    18
#define SD_PIN_MOSI   23
#define SD_PIN_MISO   19

#define SD_SPI_HOST       SPI3_HOST
#define SD_MOUNT_POINT    "/sdcard"
#define SD_TEST_FILE      SD_MOUNT_POINT "/sd_test.txt"
#define SD_TEST_LINE      "ESP32 SD card write/read test OK\n"
#define SD_MAX_FREQ_KHZ   50    /* match the bit-bang validation clock */

/* 50 kHz. The spec allows 100..400 kHz for identification, but slower is
 * strictly safer across jumper wires, and 50 kHz costs us 20 ms per command. */
#define BB_HALF_US        10
#define ACMD41_MAX_TRIES  600   /* 600 x 2 ms = 1.2 s of polling per attempt */
#define ACMD41_POLL_MS    10
#define BB_LOG_FIRST      3     /* how many ACMD41 rounds get logged in full */
#define SD_RUN_BB_DIAGNOSTIC 1  /* use the verified bit-bang protocol path */
#define SD_NATIVE_ONLY 1        /* use the mapping verified by the prior probe */
#define SD_RAW_SPI_DIAGNOSTIC 1 /* inspect the hardware SPI response directly */

typedef enum {
    SD_PROBE_OK = 0,      /* valid R1 0x01 received */
    SD_PROBE_NO_DRIVE,    /* MISO stayed 0xFF: nothing drove the line */
    SD_PROBE_HELD_LOW,    /* MISO read 0x00: line shorted/held low */
    SD_PROBE_ODD_R1,      /* card answered but not with 0x01 */
} sd_probe_state_t;

typedef struct {
    const char *name;
    int mosi;
    int miso;
    bool cs_ok;           /* CS level read back as written */
    int miso_idle;
    uint8_t first;
    sd_probe_state_t state;
} sd_probe_t;

typedef struct {
    sd_probe_state_t state;
    uint8_t cmd0;         /* R1 of CMD0 */
    uint8_t cmd8;         /* R1 of CMD8 */
    bool v2;              /* CMD8 echoed 0x1AA: SD v2 card */
    uint8_t acmd41_first; /* R1 of the first ACMD41 */
    uint8_t acmd41_last;  /* R1 of the final ACMD41 */
    uint8_t cmd55_last;   /* R1 of the final CMD55 that preceded it */
    int tries;            /* ACMD41 rounds spent */
    bool hcs_retry;       /* needed the HCS=0 retry */
    uint8_t live_cmd0;    /* R1 of a post-failure CMD0 (0xFF = card gone) */
    bool restart_ok;      /* full 74-clock + CMD0/CMD8 restart succeeded */
} sd_init_t;

static int s_bb_mosi;
static int s_bb_miso;

static uint8_t bb_transfer(uint8_t out)
{
    uint8_t in = 0;
    for (int bit = 0; bit < 8; ++bit) {
        gpio_set_level(s_bb_mosi, (out & 0x80) ? 1 : 0);
        out = (uint8_t)(out << 1);
        esp_rom_delay_us(BB_HALF_US);
        gpio_set_level(SD_PIN_SCK, 1);        /* mode 0: sample on rising edge */
        esp_rom_delay_us(1);
        in = (uint8_t)((in << 1) | (gpio_get_level(s_bb_miso) ? 1 : 0));
        esp_rom_delay_us(BB_HALF_US > 1 ? BB_HALF_US - 1 : 1);
        gpio_set_level(SD_PIN_SCK, 0);
    }
    return in;
}

static void bb_clock_bytes(int n)
{
    while (n-- > 0) bb_transfer(0xFF);
}

static void bb_pins_acquire(int mosi, int miso)
{
    gpio_reset_pin(SD_PIN_CS);
    gpio_reset_pin(SD_PIN_SCK);
    gpio_reset_pin(mosi);
    gpio_reset_pin(miso);

    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << SD_PIN_CS) | (1ULL << SD_PIN_SCK) | (1ULL << mosi),
        .mode = GPIO_MODE_INPUT_OUTPUT,   /* input mode so CS can be read back */
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&out_cfg);

    gpio_config_t in_cfg = {
        .pin_bit_mask = (1ULL << miso),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,  /* tells "no driver" from "held low" */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&in_cfg);

    s_bb_mosi = mosi;
    s_bb_miso = miso;

    gpio_set_level(SD_PIN_SCK, 0);
    gpio_set_level(s_bb_mosi, 1);   /* MOSI idles high */
    gpio_set_level(SD_PIN_CS, 1);   /* card deselected */
    vTaskDelay(pdMS_TO_TICKS(5));
}

/* Give the pins back untouched. Anything left configured here makes the SPI
 * driver log "gpio conflict" and, worse, can leave CS under GPIO control. */
static void bb_pins_release(void)
{
    gpio_reset_pin(SD_PIN_CS);
    gpio_reset_pin(SD_PIN_SCK);
    gpio_reset_pin(SD_PIN_MOSI);
    gpio_reset_pin(SD_PIN_MISO);
    vTaskDelay(pdMS_TO_TICKS(2));
}

#if SD_RAW_SPI_DIAGNOSTIC
static void raw_spi_cmd0_probe(spi_host_device_t host_id, uint8_t mode)
{
    spi_device_handle_t dev = NULL;
    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = 50000,
        .mode = mode,
        .spics_io_num = GPIO_NUM_NC,
        .queue_size = 1,
    };
    esp_err_t ret = spi_bus_add_device(host_id, &dev_cfg, &dev);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "[raw] spi_bus_add_device failed: %s", esp_err_to_name(ret));
        return;
    }

    gpio_config_t cs_cfg = {
        .pin_bit_mask = 1ULL << SD_PIN_CS,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cs_cfg);
    gpio_set_level(SD_PIN_CS, 1);

    uint8_t clocks[10];
    memset(clocks, 0xff, sizeof(clocks));
    spi_transaction_t clock_t = {
        .length = sizeof(clocks) * 8,
        .tx_buffer = clocks,
        .rx_buffer = clocks,
    };
    ret = spi_device_polling_transmit(dev, &clock_t);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "[raw] power-up clocks failed: %s", esp_err_to_name(ret));
        goto done;
    }

    /* The verified bit-bang path leaves CS high for a short settling window
     * after the power-up clocks.  Some cards otherwise sample the first
     * hardware-SPI command with a bad CRC (R1=0x09). */
    vTaskDelay(pdMS_TO_TICKS(5));

    uint8_t tx_frame[22];
    uint8_t rx_frame[22];
    memset(tx_frame, 0xff, sizeof(tx_frame));
    memset(rx_frame, 0, sizeof(rx_frame));
    tx_frame[0] = 0x40; /* CMD0 */
    tx_frame[5] = 0x95;
    gpio_set_level(SD_PIN_CS, 0);
    spi_transaction_t cmd_t = {
        .length = sizeof(tx_frame) * 8,
        .tx_buffer = tx_frame,
        .rx_buffer = rx_frame,
    };
    ret = spi_device_polling_transmit(dev, &cmd_t);
    gpio_set_level(SD_PIN_CS, 1);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "[raw] mode=%u CMD0 rx: %02X %02X %02X %02X %02X %02X | %02X %02X %02X %02X %02X %02X",
                 mode,
                 rx_frame[0], rx_frame[1], rx_frame[2], rx_frame[3], rx_frame[4], rx_frame[5],
                 rx_frame[6], rx_frame[7], rx_frame[8], rx_frame[9], rx_frame[10], rx_frame[11]);
    } else {
        ESP_LOGE(TAG, "[raw] mode=%u CMD0 transfer failed: %s", mode, esp_err_to_name(ret));
    }

done:
    gpio_reset_pin(SD_PIN_CS);
    spi_bus_remove_device(dev);
}

static void raw_spi_find_cmd0_crc(spi_host_device_t host_id)
{
    spi_device_handle_t dev = NULL;
    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = 50000,
        .mode = 0,
        .spics_io_num = GPIO_NUM_NC,
        .queue_size = 1,
    };
    esp_err_t ret = spi_bus_add_device(host_id, &dev_cfg, &dev);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "[raw] CRC search: spi_bus_add_device failed: %s", esp_err_to_name(ret));
        return;
    }

    gpio_set_level(SD_PIN_CS, 1);
    uint8_t clocks[10];
    memset(clocks, 0xff, sizeof(clocks));
    spi_transaction_t clock_t = {
        .length = sizeof(clocks) * 8,
        .tx_buffer = clocks,
        .rx_buffer = clocks,
    };
    spi_device_polling_transmit(dev, &clock_t);
    vTaskDelay(pdMS_TO_TICKS(5));

    uint8_t tx[22];
    uint8_t rx[22];
    const uint8_t candidates[] = {0x95, 0xBE, 0x95};
    bool found = false;
    for (size_t candidate = 0; candidate < sizeof(candidates); ++candidate) {
        int crc = candidates[candidate];
        memset(tx, 0xff, sizeof(tx));
        memset(rx, 0, sizeof(rx));
        tx[0] = 0x40;
        tx[5] = (uint8_t)crc;
        gpio_set_level(SD_PIN_CS, 0);
        spi_transaction_t t = {
            .length = sizeof(tx) * 8,
            .tx_buffer = tx,
            .rx_buffer = rx,
        };
        ret = spi_device_polling_transmit(dev, &t);
        gpio_set_level(SD_PIN_CS, 1);
        if (ret != ESP_OK) continue;
        for (int i = 6; i < (int)sizeof(rx); ++i) {
            if ((rx[i] & 0x80) == 0) {
                ESP_LOGI(TAG, "[raw] CRC search: tx_crc=0x%02X -> R1=0x%02X at rx[%d]",
                         crc, rx[i], i);
                if (rx[i] == 0x01) found = true;
                break;
            }
        }
    }
    if (!found) ESP_LOGE(TAG, "[raw] CRC probe: neither 0x95 nor 0xBE produced R1=0x01");
    gpio_reset_pin(SD_PIN_CS);
    spi_bus_remove_device(dev);
}

static uint8_t raw_spi_cmd(spi_device_handle_t dev, uint8_t cmd, uint32_t arg,
                           uint8_t crc, uint8_t *extra, size_t extra_len)
{
    uint8_t tx[32];
    uint8_t rx[32];
    size_t length = 6 + 16 + extra_len;
    if (length > sizeof(tx)) return 0xff;
    memset(tx, 0xff, sizeof(tx));
    memset(rx, 0, sizeof(rx));
    tx[0] = (uint8_t)(0x40 | cmd);
    tx[1] = (uint8_t)(arg >> 24);
    tx[2] = (uint8_t)(arg >> 16);
    tx[3] = (uint8_t)(arg >> 8);
    tx[4] = (uint8_t)arg;
    tx[5] = crc;
    gpio_set_level(SD_PIN_CS, 0);
    spi_transaction_t t = {
        .length = length * 8,
        .tx_buffer = tx,
        .rx_buffer = rx,
    };
    esp_err_t ret = spi_device_polling_transmit(dev, &t);
    gpio_set_level(SD_PIN_CS, 1);
    if (ret != ESP_OK) return 0xff;

    /* Give the card the same trailing clocks as bb_cmd() and the ESP-IDF
     * SDSPI driver after CS is released. */
    uint8_t release_byte = 0xff;
    spi_transaction_t release_t = {
        .length = 8,
        .tx_buffer = &release_byte,
        .rx_buffer = &release_byte,
    };
    spi_device_polling_transmit(dev, &release_t);

    int response_index = -1;
    for (int i = 6; i < 22; ++i) {
        if ((rx[i] & 0x80) == 0) {
            response_index = i;
            break;
        }
    }
    if (response_index >= 0 && extra != NULL && extra_len > 0) {
        for (size_t i = 0; i < extra_len; ++i) {
            int source = response_index + 1 + (int)i;
            extra[i] = source < (int)length ? rx[source] : 0xff;
        }
    }
    return response_index >= 0 ? rx[response_index] : 0xff;
}

static void raw_spi_full_init(spi_host_device_t host_id)
{
    spi_device_handle_t dev = NULL;
    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = 50000,
        .mode = 0,
        .spics_io_num = GPIO_NUM_NC,
        .queue_size = 1,
    };
    esp_err_t ret = spi_bus_add_device(host_id, &dev_cfg, &dev);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "[raw] full init: spi_bus_add_device failed: %s", esp_err_to_name(ret));
        return;
    }

    uint8_t clocks[10];
    memset(clocks, 0xff, sizeof(clocks));
    gpio_set_level(SD_PIN_CS, 1);
    spi_transaction_t clock_t = {
        .length = sizeof(clocks) * 8,
        .tx_buffer = clocks,
        .rx_buffer = clocks,
    };
    spi_device_polling_transmit(dev, &clock_t);
    vTaskDelay(pdMS_TO_TICKS(5));

    uint8_t r7[4] = {0};
    uint8_t r0 = raw_spi_cmd(dev, 0, 0, 0x95, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    uint8_t r0_retry = raw_spi_cmd(dev, 0, 0, 0x95, NULL, 0);
    uint8_t r8 = raw_spi_cmd(dev, 8, 0x1AA, 0x87, r7, sizeof(r7));
    ESP_LOGI(TAG, "[raw] full init: CMD0=0x%02X retry=0x%02X CMD8=0x%02X echo=%02X %02X %02X %02X",
             r0, r0_retry, r8, r7[0], r7[1], r7[2], r7[3]);

    uint8_t last55 = 0xff;
    uint8_t last41 = 0xff;
    for (int round = 0; round < 100; ++round) {
        last55 = raw_spi_cmd(dev, 55, 0, 0x65, NULL, 0);
        last41 = raw_spi_cmd(dev, 41, 0, 0xE5, NULL, 0);
        if (round < 3 || (round % 10) == 0 || last41 == 0x00) {
            ESP_LOGI(TAG, "[raw] full init round %d: CMD55=0x%02X CMD41=0x%02X",
                     round, last55, last41);
        }
        if (last41 == 0x00) break;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    ESP_LOGI(TAG, "[raw] full init result: CMD55=0x%02X CMD41=0x%02X", last55, last41);
    gpio_reset_pin(SD_PIN_CS);
    spi_bus_remove_device(dev);
}
#endif

/* One command, one CS cycle. Returns the R1 byte, or 0xFF when the card did
 * not answer within 16 bytes (the spec allows an 8-byte worst case, 16 gives
 * margin for slow cards). The caller must not touch the bus in between. */
static uint8_t bb_cmd(uint8_t cmd, uint32_t arg, uint8_t crc)
{
    uint8_t frame[6];
    frame[0] = (uint8_t)(0x40 | cmd);
    frame[1] = (uint8_t)(arg >> 24);
    frame[2] = (uint8_t)(arg >> 16);
    frame[3] = (uint8_t)(arg >> 8);
    frame[4] = (uint8_t)arg;
    frame[5] = crc;

    gpio_set_level(SD_PIN_CS, 0);
    /* One 0xFF lead-in byte after CS goes low gives the card a clock window
     * to sync its SPI receiver before the command frame.  This was the only
     * bit-bang timing that reached ACMD41 READY (5d7b7de); removing it in
     * 436939b regressed both bit-bang and hardware SPI (CMD0 R1=0x09). */
    bb_transfer(0xFF);

    for (int i = 0; i < 6; ++i) bb_transfer(frame[i]);

    uint8_t r1 = 0xFF;
    for (int i = 0; i < 16; ++i) {
        uint8_t r = bb_transfer(0xFF);
        if ((r & 0x80) == 0) { r1 = r; break; }
    }

    /* Keep CS low for the remaining NCR clocks, matching the ESP-IDF SDSPI
     * transaction (it clocks out up to the 8-byte response wait window before
     * releasing CS). */
    bb_clock_bytes(7);
    gpio_set_level(SD_PIN_CS, 1);
    bb_transfer(0xFF);                    /* 8 trailing clocks release the bus */
    return r1;
}

/* Same, but also collects the 4 trailing R7/R3 bytes when r1 == 0x01. */
static uint8_t bb_cmd_with_r7(uint8_t cmd, uint32_t arg, uint8_t crc, uint8_t r7[4])
{
    uint8_t frame[6];
    frame[0] = (uint8_t)(0x40 | cmd);
    frame[1] = (uint8_t)(arg >> 24);
    frame[2] = (uint8_t)(arg >> 16);
    frame[3] = (uint8_t)(arg >> 8);
    frame[4] = (uint8_t)arg;
    frame[5] = crc;

    gpio_set_level(SD_PIN_CS, 0);
    bb_transfer(0xFF);                    /* CS-low lead-in clocks */
    for (int i = 0; i < 6; ++i) bb_transfer(frame[i]);

    uint8_t r1 = 0xFF;
    for (int i = 0; i < 16; ++i) {
        uint8_t r = bb_transfer(0xFF);
        if ((r & 0x80) == 0) { r1 = r; break; }
    }
    if (r1 == 0x01) {
        for (int i = 0; i < 4; ++i) r7[i] = bb_transfer(0xFF);
    } else {
        for (int i = 0; i < 4; ++i) r7[i] = 0xFF;
    }

    bb_clock_bytes(7);
    gpio_set_level(SD_PIN_CS, 1);
    bb_transfer(0xFF);
    return r1;
}

static void one_probe(int mosi, int miso, const char *name, sd_probe_t *res)
{
    memset(res, 0, sizeof(*res));
    res->name = name;
    res->mosi = mosi;
    res->miso = miso;
    res->state = SD_PROBE_NO_DRIVE;

    bb_pins_acquire(mosi, miso);

    res->cs_ok = (gpio_get_level(SD_PIN_CS) == 1);
    res->miso_idle = gpio_get_level(miso);

    /* CS high, >= 74 clocks: this is what actually puts the card into native
     * SPI mode. Sending them with CS low is a very common mistake. */
    bb_clock_bytes(10);

    res->first = bb_cmd(0, 0, 0x95);

    if (res->first == 0xFF) {
        res->state = SD_PROBE_NO_DRIVE;
    } else if (res->first == 0x01) {
        res->state = SD_PROBE_OK;
    } else if (res->first == 0x00) {
        res->state = SD_PROBE_HELD_LOW;
    } else {
        res->state = SD_PROBE_ODD_R1;
    }

    bb_pins_release();
}

static void log_probe(const sd_probe_t *r)
{
    ESP_LOGI(TAG, "[probe] %s", r->name);
    ESP_LOGI(TAG, "[probe]   CS=GPIO%d readback=%d, MISO=GPIO%d idle=%d, MOSI=GPIO%d",
             SD_PIN_CS, r->cs_ok ? 1 : 0, r->miso, r->miso_idle, r->mosi);
    if (!r->cs_ok) {
        ESP_LOGW(TAG, "[probe]   CS read back 0 while driven high: GPIO%d is held low by something else",
                 SD_PIN_CS);
    }
    ESP_LOGI(TAG, "[probe]   CMD0 -> R1=0x%02X", r->first);

    switch (r->state) {
    case SD_PROBE_OK:
        ESP_LOGI(TAG, "[probe]   verdict: R1=0x01 (idle) - card is alive on this mapping");
        break;
    case SD_PROBE_NO_DRIVE:
        ESP_LOGW(TAG, "[probe]   verdict: MISO stayed 0xFF - no card is driving the line");
        break;
    case SD_PROBE_HELD_LOW:
        ESP_LOGW(TAG, "[probe]   verdict: MISO read 0x00 - the line is being pulled/held low");
        break;
    case SD_PROBE_ODD_R1:
        ESP_LOGW(TAG, "[probe]   verdict: got 0x%02X instead of R1=0x01 - bus alive, answer wrong",
                 r->first);
        break;
    }
}

/* Run ACMD41 until the card reports ready, or until the timeout. Returns the
 * last R1 and, through cmd55_last, whether the card was still listening. */
static uint8_t acmd41_round(uint32_t arg, int *tries, uint8_t *cmd55_last,
                            uint8_t *first, uint8_t *live_cmd0, bool log_detail)
{
    uint8_t last = 0xFF;
    *first = 0xFF;
    *cmd55_last = 0xFF;
    if (live_cmd0 != NULL) *live_cmd0 = 0xFF;

    for (int i = 0; i < ACMD41_MAX_TRIES; ++i) {
        uint8_t r55 = bb_cmd(55, 0, 0x65);
        /* CRC is ignored after CMD0, but keep the fixed CRC correct for both
         * variants so this also works with cards that keep CRC checking on. */
        uint8_t r41 = bb_cmd(41, arg, arg == 0 ? 0xE5 : 0x77);

        if (i == 0) *first = r41;
        *cmd55_last = r55;
        last = r41;
        *tries = i + 1;

        if (log_detail) {
            bool hit = (i < 3) || (i == 10) || (i == 50) || (i == 150) ||
                       (i == 300) || (i == ACMD41_MAX_TRIES - 1);
            if (hit) {
                ESP_LOGI(TAG, "[init]  round %d: CMD55=0x%02X CMD41=0x%02X", i, r55, r41);
            }
        }
        if (r41 == 0x00) break;

        /* v3 waited 10 ms with a dead bus between rounds. A card that is still
         * running its power-up sequence wants clock edges, so keep feeding
         * them: every round now ends with clocks instead of silence. */
        bb_clock_bytes(4);
        vTaskDelay(pdMS_TO_TICKS(ACMD41_POLL_MS));
        if ((i & 0x1F) == 0x1F) bb_clock_bytes(4);
    }

    /* Liveness check. "card browned out and reset" and "card is busy inside
     * its power-up" both show up as 0xFF on every command. CMD0 separates them:
     * a card that is merely busy still ignores it, but a card that finished or
     * never started power-up answers R1=0x01. */
    if (live_cmd0 != NULL && last != 0x00) {
        bb_clock_bytes(8);
        *live_cmd0 = bb_cmd(0, 0, 0x95);
        ESP_LOGI(TAG, "[init]  liveness: CMD0 after ACMD41(arg=0x%08X) -> R1=0x%02X",
                 (unsigned)arg, *live_cmd0);
    }
    return last;
}

static uint8_t cmd1_round(int *tries)
{
    uint8_t last = 0xFF;
    *tries = 0;
    for (int i = 0; i < 100; ++i) {
        last = bb_cmd(1, 0, 0xFF);
        *tries = i + 1;
        if (i < 3 || (i % 20) == 0 || last == 0x00) {
            ESP_LOGI(TAG, "[init]  CMD1 round %d: R1=0x%02X", i, last);
        }
        if (last == 0x00) break;
        vTaskDelay(pdMS_TO_TICKS(ACMD41_POLL_MS));
    }
    return last;
}

#if SD_RUN_BB_DIAGNOSTIC
static void bb_full_init(int mosi, int miso, sd_init_t *res)
{
    memset(res, 0, sizeof(*res));
    res->cmd0 = 0xFF;
    res->cmd8 = 0xFF;
    res->acmd41_first = 0xFF;
    res->acmd41_last = 0xFF;
    res->cmd55_last = 0xFF;

    bb_pins_acquire(mosi, miso);
    bb_clock_bytes(10);                   /* CS high, >= 74 clocks */

    uint8_t r1 = bb_cmd(0, 0, 0x95);
    res->cmd0 = r1;
    ESP_LOGI(TAG, "[init]  CMD0  -> R1=0x%02X", r1);
    if (r1 != 0x01) {
        res->state = SD_PROBE_NO_DRIVE;
        bb_pins_release();
        return;
    }

    /* ESP-IDF sends CMD0 twice when entering SPI mode.  The first command can
     * leave a card in native-mode reset; the second is the SPI entry command.
     */
    vTaskDelay(pdMS_TO_TICKS(20));
    r1 = bb_cmd(0, 0, 0x95);
    ESP_LOGI(TAG, "[init]  CMD0 (SPI entry retry) -> R1=0x%02X", r1);
    if (r1 != 0x01) {
        res->state = SD_PROBE_ODD_R1;
        bb_pins_release();
        return;
    }

    uint8_t r7[4];
    r1 = bb_cmd_with_r7(8, 0x1AA, 0x87, r7);
    res->cmd8 = r1;
    res->v2 = (r1 == 0x01 && r7[2] == 0x01 && r7[3] == 0xAA);
    ESP_LOGI(TAG, "[init]  CMD8  -> R1=0x%02X, echo=%02X %02X %02X %02X (%s)",
             r1, r7[0], r7[1], r7[2], r7[3], res->v2 ? "SD v2" : "no valid v2 echo");

    /* Give the card a short settling interval after the interface-condition
     * exchange before starting the application-command polling loop. */
    vTaskDelay(pdMS_TO_TICKS(2));

    /* HCS=1 asks for high capacity. A card that ignores it still answers 0x01
     * until it is done, so a stubborn 0x01 means "not finished", not "wrong". */
    int tries = 0;
    uint8_t live = 0xFF;
    uint8_t last = acmd41_round(0x40FF8000u, &tries, &res->cmd55_last,
                                &res->acmd41_first, &live, true);
    res->acmd41_last = last;
    res->tries = tries;
    res->live_cmd0 = live;
    ESP_LOGI(TAG, "[init]  ACMD41(HCS=1) -> last CMD55=0x%02X CMD41=0x%02X after %d round",
             res->cmd55_last, last, tries);

    if (last != 0x00) {
        /* Some SDSC cards refuse HCS outright. Retry with OCR argument 0. */
        int tries2 = 0;
        uint8_t l55 = 0xFF, lfirst = 0xFF, live2 = 0xFF;
        uint8_t l2 = acmd41_round(0u, &tries2, &l55, &lfirst, &live2, false);
        ESP_LOGI(TAG, "[init]  ACMD41(HCS=0) -> last CMD55=0x%02X CMD41=0x%02X after %d round",
                 l55, l2, tries2);
        res->tries += tries2;
        if (live2 != 0xFF) res->live_cmd0 = live2;
        res->cmd55_last = l55;
        res->acmd41_last = l2;
        if (l2 == 0x00) {
            res->hcs_retry = true;
            last = l2;
        }
    }

    if (last == 0x00) {
        res->state = SD_PROBE_OK;
        bb_pins_release();
        return;
    }

    int cmd1_tries = 0;
    uint8_t cmd1 = cmd1_round(&cmd1_tries);
    ESP_LOGI(TAG, "[init]  CMD1 probe -> R1=0x%02X after %d rounds (diagnostic only)",
             cmd1, cmd1_tries);

    /* Still not ready. Restart the whole sequence: a card that glitched during
     * power-up only recovers on a fresh CMD0, and a second full cycle also
     * shows whether the card survives being selected twice. */
    ESP_LOGW(TAG, "[init]  ACMD41 never completed; restarting 74 clocks + CMD0 + CMD8");
    bb_pins_release();
    vTaskDelay(pdMS_TO_TICKS(20));
    bb_pins_acquire(mosi, miso);
    bb_clock_bytes(10);

    uint8_t r0r = bb_cmd(0, 0, 0x95);
    ESP_LOGI(TAG, "[init]  restart CMD0 -> R1=0x%02X", r0r);
    if (r0r == 0x01) {
        uint8_t r7r[4];
        uint8_t r8r = bb_cmd_with_r7(8, 0x1AA, 0x87, r7r);
        ESP_LOGI(TAG, "[init]  restart CMD8 -> R1=0x%02X echo=%02X %02X %02X %02X",
                 r8r, r7r[0], r7r[1], r7r[2], r7r[3]);
        if (r8r == 0x01) {
            int tries3 = 0;
            uint8_t l55 = 0xFF, lfirst = 0xFF, live3 = 0xFF;
            uint8_t l3 = acmd41_round(0x40FF8000u, &tries3, &l55, &lfirst, &live3, true);
            res->tries += tries3;
            res->cmd55_last = l55;
            res->acmd41_last = l3;
            if (live3 != 0xFF) res->live_cmd0 = live3;
            ESP_LOGI(TAG, "[init]  restart ACMD41 -> CMD55=0x%02X CMD41=0x%02X after %d round%s",
                     l55, l3, tries3, l3 == 0x00 ? " (ready)" : "");
            if (l3 == 0x00) {
                res->restart_ok = true;
                res->state = SD_PROBE_OK;
                bb_pins_release();
                return;
            }
        }
    }

    /* Two failed passes. live_cmd0 separates the two causes: 0x01 means the
     * card is alive and simply never finishes power-up (supply sag or timing),
     * 0xFF means it stopped answering after CMD8 (brown-out / wiring). */
    if (res->live_cmd0 == 0xFF) {
        res->state = SD_PROBE_NO_DRIVE;
    } else {
        res->state = SD_PROBE_ODD_R1;
    }

    bb_pins_release();
}

static bool bb_read_sector(int mosi, int miso, uint32_t sector, uint8_t data[512])
{
    bb_pins_acquire(mosi, miso);

    uint8_t frame[6] = {0x51, (uint8_t)(sector >> 24), (uint8_t)(sector >> 16),
                        (uint8_t)(sector >> 8), (uint8_t)sector, 0x01};
    gpio_set_level(SD_PIN_CS, 0);
    for (size_t i = 0; i < sizeof(frame); ++i) bb_transfer(frame[i]);

    uint8_t r1 = 0xff;
    for (int i = 0; i < 16; ++i) {
        uint8_t response = bb_transfer(0xff);
        if ((response & 0x80) == 0) {
            r1 = response;
            break;
        }
    }
    if (r1 != 0x00) {
        gpio_set_level(SD_PIN_CS, 1);
        bb_transfer(0xff);
        bb_pins_release();
        ESP_LOGE(TAG, "[bb] CMD17 sector=%lu returned R1=0x%02X", (unsigned long)sector, r1);
        return false;
    }

    uint8_t token = 0xff;
    for (int i = 0; i < 1000; ++i) {
        token = bb_transfer(0xff);
        if (token != 0xff) break;
    }
    if (token != 0xfe) {
        gpio_set_level(SD_PIN_CS, 1);
        bb_transfer(0xff);
        bb_pins_release();
        ESP_LOGE(TAG, "[bb] CMD17 sector=%lu data token=0x%02X", (unsigned long)sector, token);
        return false;
    }

    for (size_t i = 0; i < 512; ++i) data[i] = bb_transfer(0xff);
    bb_transfer(0xff); /* data CRC16, ignored while CRC is disabled */
    bb_transfer(0xff);
    gpio_set_level(SD_PIN_CS, 1);
    bb_transfer(0xff);
    bb_pins_release();
    return true;
}
#endif

static void log_advice(const sd_probe_t *a, const sd_probe_t *b, const sd_init_t *init)
{
    if (a->state == SD_PROBE_NO_DRIVE && b->state == SD_PROBE_NO_DRIVE) {
        ESP_LOGE(TAG, "[diag] Both pin mappings left MISO at 0xFF: the card never answered.");
        ESP_LOGE(TAG, "[diag] Check the module supply (5V if it carries an AMS1117), GND,");
        ESP_LOGE(TAG, "[diag] CS on GPIO%d, SCK on GPIO%d, and that the card is seated.",
                 SD_PIN_CS, SD_PIN_SCK);
        return;
    }

    if (init->live_cmd0 == 0xFF) {
        ESP_LOGE(TAG, "[diag] CMD0 and CMD8 were answered, then the card stopped responding.");
        ESP_LOGE(TAG, "[diag] A CMD0 sent after the ACMD41 loop also read 0xFF, and a full");
        ESP_LOGE(TAG, "[diag] 74-clock + CMD0 restart did not bring it back: the card resets");
        ESP_LOGE(TAG, "[diag] itself, most likely browning out on the current peak at power-up.");
        ESP_LOGE(TAG, "[diag] First: confirm module VCC. AMS1117 boards need 5V in, not 3V3.");
        ESP_LOGE(TAG, "[diag] Second: add 10uF + 100nF right at the card's VCC/GND.");
        return;
    }

    ESP_LOGE(TAG, "[diag] The card answers CMD0 even after %d ACMD41 rounds, so it is alive;",
             init->tries);
    ESP_LOGE(TAG, "[diag] it just never finishes power-up. Suspects: supply sag under load,");
    ESP_LOGE(TAG, "[diag] a card that wants a slower clock than 50 kHz, or a card that needs");
    ESP_LOGE(TAG, "[diag] a real power cycle (unplug/replug VCC) rather than a CMD0 restart).");
}

static int list_root_dir(void)
{
    DIR *dir = opendir(SD_MOUNT_POINT);
    if (dir == NULL) {
        ESP_LOGW(TAG, "Cannot list %s (opendir failed)", SD_MOUNT_POINT);
        return -1;
    }

    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        ESP_LOGI(TAG, "  /sdcard/%s", ent->d_name);
        ++count;
    }
    closedir(dir);
    ESP_LOGI(TAG, "Root directory entries: %d", count);
    return count;
}

static esp_err_t write_read_check(void)
{
    FILE *f = fopen(SD_TEST_FILE, "w");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open %s for writing", SD_TEST_FILE);
        return ESP_FAIL;
    }
    fputs(SD_TEST_LINE, f);
    fclose(f);
    ESP_LOGI(TAG, "Wrote %s", SD_TEST_FILE);

    char line[64] = {0};
    f = fopen(SD_TEST_FILE, "r");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open %s for reading", SD_TEST_FILE);
        return ESP_FAIL;
    }
    bool got_line = (fgets(line, sizeof(line), f) != NULL);
    fclose(f);

    if (!got_line) {
        ESP_LOGE(TAG, "Read back nothing from %s", SD_TEST_FILE);
        return ESP_FAIL;
    }
    if (strcmp(line, SD_TEST_LINE) != 0) {
        ESP_LOGE(TAG, "Read-back mismatch: \"%s\"", line);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Read back OK: %s", line);

    remove(SD_TEST_FILE);
    return ESP_OK;
}

esp_err_t sd_card_selftest(sd_card_report_t *out)
{
    sd_card_report_t report = {
        .mounted = false,
        .write_read_ok = false,
        .file_count = -1,
        .capacity_mb = 0,
        .bus_ok = false,
        .card_ready = false,
        .bus_note = "no probe",
        .init_note = "not run",
        .err = ESP_OK,
    };
    sdmmc_card_t *card = NULL;
    bool bus_up = false;
    esp_err_t ret = ESP_OK;
    int mosi = SD_PIN_MOSI;
    int miso = SD_PIN_MISO;

    ESP_LOGI(TAG, "Starting: CS=GPIO%d SCK=GPIO%d",
             SD_PIN_CS, SD_PIN_SCK);

#if SD_NATIVE_ONLY
    /* docs/pin.toml now records the verified VSPI mapping, so no swap is
     * needed.  Do not probe first: the native driver must own CS and the
     * clock from the first transaction. */
    report.bus_ok = true;
    snprintf(report.bus_note, sizeof(report.bus_note), "MOSI=%d MISO=%d (verified VSPI mapping)", mosi, miso);
    ESP_LOGI(TAG, "[bus] native-only path: MOSI=GPIO%d MISO=GPIO%d (verified VSPI mapping)", mosi, miso);
#else
    ESP_LOGI(TAG, "[bus] probing MOSI/MISO both ways");
    sd_probe_t pa;
    sd_probe_t pb;
    one_probe(SD_PIN_MOSI, SD_PIN_MISO, "verified mapping (MOSI=GPIO23, MISO=GPIO19)", &pa);
    log_probe(&pa);

    memset(&pb, 0, sizeof(pb));
    pb.name = "reversed mapping (MOSI=GPIO19, MISO=GPIO23)";
    pb.state = SD_PROBE_NO_DRIVE;
    pb.first = 0xFF;
    if (pa.state != SD_PROBE_OK) {
        one_probe(SD_PIN_MISO, SD_PIN_MOSI, pb.name, &pb);
        log_probe(&pb);
    }

    if (pa.state == SD_PROBE_OK) {
        report.bus_ok = true;
        snprintf(report.bus_note, sizeof(report.bus_note), "MOSI=%d MISO=%d", mosi, miso);
    } else if (pb.state == SD_PROBE_OK) {
        mosi = SD_PIN_MISO;
        miso = SD_PIN_MOSI;
        report.bus_ok = true;
        snprintf(report.bus_note, sizeof(report.bus_note), "MOSI=%d MISO=%d (swapped)", mosi, miso);
        ESP_LOGW(TAG, "MOSI and MISO are swapped relative to docs/pin.toml; continuing with MOSI=GPIO%d MISO=GPIO%d",
                 mosi, miso);
    }
#endif

    sd_init_t init;
    memset(&init, 0, sizeof(init));
    init.state = SD_PROBE_NO_DRIVE;
    init.cmd0 = 0xFF;
    init.cmd8 = 0xFF;
    init.acmd41_first = 0xFF;
    init.acmd41_last = 0xFF;
    init.cmd55_last = 0xFF;
    init.live_cmd0 = 0xFF;

    if (!report.bus_ok) {
#if SD_NATIVE_ONLY
        ESP_LOGE(TAG, "Native-only path has no usable bus mapping");
#else
        log_advice(&pa, &pb, &init);
#endif
        ret = ESP_ERR_TIMEOUT;
        ESP_LOGE(TAG, "Not mounting: the card did not answer on the bare bus.");
        goto finish;
    }

#if SD_RUN_BB_DIAGNOSTIC
    bb_full_init(mosi, miso, &init);
    report.card_ready = (init.state == SD_PROBE_OK);
    if (report.card_ready) {
        snprintf(report.init_note, sizeof(report.init_note), "ready:%drd%s%s",
                 init.tries, init.hcs_retry ? " HCS0" : "",
                 init.restart_ok ? " after restart" : "");
        ESP_LOGI(TAG, "[init]  verdict: card reached READY over bit-bang, wire and supply are fine%s",
                 init.restart_ok ? " (only after a full restart: marginal supply or timing)" : "");
#if SD_RUN_BB_DIAGNOSTIC
        uint8_t sector_zero[512];
        if (bb_read_sector(mosi, miso, 0, sector_zero)) {
            ESP_LOGI(TAG, "[bb] CMD17 sector 0 OK: %02X %02X %02X %02X %02X %02X %02X %02X",
                     sector_zero[0], sector_zero[1], sector_zero[2], sector_zero[3],
                     sector_zero[4], sector_zero[5], sector_zero[6], sector_zero[7]);
        }
#endif
    } else if (init.live_cmd0 == 0xFF) {
        snprintf(report.init_note, sizeof(report.init_note), "dead: CMD0 also 0xFF");
        ESP_LOGE(TAG, "[init]  verdict: card stopped answering - CMD0 after the ACMD41 loop read 0xFF too");
    } else {
        snprintf(report.init_note, sizeof(report.init_note), "alive, ACMD41 stuck 0x%02X", init.acmd41_last);
        ESP_LOGE(TAG, "[init]  verdict: card is alive (CMD0 re-answered 0x%02X) but never leaves idle after %d rounds",
                 init.live_cmd0, init.tries);
    }
#else
    snprintf(report.init_note, sizeof(report.init_note), "native SDSPI init");
    ESP_LOGI(TAG, "[init]  using native ESP-IDF SDSPI initialization (bit-bang only probes pins)");
#endif

    ESP_LOGI(TAG, "Mounting at %s: CS=GPIO%d SCK=GPIO%d MOSI=GPIO%d MISO=GPIO%d, SPI3 @ %d kHz",
             SD_MOUNT_POINT, SD_PIN_CS, SD_PIN_SCK, mosi, miso, SD_MAX_FREQ_KHZ);

    /* Keep the lower-layer reason visible while this bring-up test is active. */
    esp_log_level_set("sdmmc_init", ESP_LOG_DEBUG);
    esp_log_level_set("sdmmc_cmd", ESP_LOG_DEBUG);
    esp_log_level_set("sdmmc_common", ESP_LOG_DEBUG);
    esp_log_level_set("sdspi_host", ESP_LOG_DEBUG);
    esp_log_level_set("sdspi_transaction", ESP_LOG_DEBUG);

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_SPI_HOST;
    host.max_freq_khz = SD_MAX_FREQ_KHZ;

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = mosi,
        .miso_io_num = miso,
        .sclk_io_num = SD_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4000,
    };

    /* Reproduce the known-good idle state before the SPI matrix is attached.
     * SD requires CS high and MOSI high during the power-up clocks; relying
     * on reset-time GPIO defaults makes that sequence fragile. */
    gpio_reset_pin(SD_PIN_CS);
    gpio_reset_pin(SD_PIN_SCK);
    gpio_reset_pin(mosi);
    gpio_reset_pin(miso);
    gpio_config_t idle_out = {
        .pin_bit_mask = (1ULL << SD_PIN_CS) | (1ULL << SD_PIN_SCK) | (1ULL << mosi),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&idle_out);
    gpio_config_t idle_in = {
        .pin_bit_mask = 1ULL << miso,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&idle_in);
    gpio_set_level(SD_PIN_CS, 1);
    gpio_set_level(SD_PIN_SCK, 0);
    gpio_set_level(mosi, 1);
    vTaskDelay(pdMS_TO_TICKS(5));

    /* Enable DMA: with SPI_DMA_DISABLED the bus max_transfer_sz is capped at
     * SOC_SPI_MAXIMUM_BUFFER_SIZE (64 bytes on ESP32), so CMD17/CMD24 reading
     * or writing a 512-byte sector fails with ESP_ERR_INVALID_ARG (0x102) in
     * spi_device_transmit.  DMA is only relevant to data blocks, not to the
     * short identification commands. */
    ret = spi_bus_initialize(SD_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(ret));
        goto finish;
    }
    bus_up = true;

    /* The working bit-bang path explicitly biases every SD signal high while
     * idle.  Keep that electrical invariant when handing the same pins to the
     * hardware SPI matrix; the SDSPI driver itself only configures CS. */
    gpio_pullup_en(SD_PIN_CS);
    gpio_pullup_en(SD_PIN_SCK);
    gpio_pullup_en(mosi);
    gpio_pullup_en(miso);
    ESP_LOGI(TAG, "[bus] enabled internal pull-ups on CS/SCK/MOSI/MISO");

#if SD_RAW_SPI_DIAGNOSTIC
    raw_spi_full_init(SD_SPI_HOST);
#endif

    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.host_id = SD_SPI_HOST;
    slot_cfg.gpio_cs = SD_PIN_CS;
    /* The card is already released high at reset; avoid an extra busy-poll
     * transaction before each command while diagnosing the command boundary. */
    slot_cfg.wait_for_miso = -1;

    esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,  /* never touch user data */
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };

    ret = esp_vfs_fat_sdspi_mount(SD_MOUNT_POINT, &host, &slot_cfg, &mount_cfg, &card);
    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            ESP_LOGE(TAG, "Mount failed (%s): card is not FAT/FAT32, or has no partition table. exFAT/NTFS are unsupported.",
                     esp_err_to_name(ret));
        } else if (report.card_ready) {
            ESP_LOGE(TAG, "Card init failed (%s) although bit-bang reached READY: the fault is in"
                          " the SPI/SDSPI layer, not on the wire.", esp_err_to_name(ret));
        } else {
            ESP_LOGE(TAG, "Card init failed (%s), consistent with the bit-bang result above.",
                     esp_err_to_name(ret));
        }
        goto finish;
    }

    report.mounted = true;
    ESP_LOGI(TAG, "Filesystem mounted at %s", SD_MOUNT_POINT);
    sdmmc_card_print_info(stdout, card);
    ESP_LOGI(TAG, "Card name: %.8s, capacity: %llu MiB",
             card->cid.name, (unsigned long long)(card->csd.capacity / (1024ULL * 1024ULL)));
    report.capacity_mb = (uint32_t)(card->csd.capacity / (1024ULL * 1024ULL));
    report.file_count = list_root_dir();

    ret = write_read_check();
    if (ret != ESP_OK) goto unmount;
    report.write_read_ok = true;

unmount:
    esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, card);
    ESP_LOGI(TAG, "Card unmounted");

finish:
    if (bus_up) spi_bus_free(SD_SPI_HOST);
    if (ret != ESP_OK && report.err == ESP_OK) report.err = ret;

    if (report.err == ESP_OK) {
        ESP_LOGI(TAG, "SD self test PASSED: %llu MiB, %d root entries, write/read OK [%s]",
                 (unsigned long long)report.capacity_mb, report.file_count, report.bus_note);
    } else {
        ESP_LOGE(TAG, "SD self test FAILED: %s [%s | %s]",
                 esp_err_to_name(report.err), report.bus_note, report.init_note);
    }

    if (out) *out = report;
    return report.err;
}
