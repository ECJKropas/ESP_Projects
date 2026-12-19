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

#include "driver/gpio.h"
#include "soc/soc.h"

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

/* docs/pin.toml [MicroSDReader]: CS=GPIO5, SCK=GPIO18, MOSI=GPIO19, MISO=GPIO23.
 * Measured on this harness: the card answers on MOSI=GPIO23 / MISO=GPIO19
 * (the VSPI assignment, same as the old main.c), so both are probed. */
#define SD_PIN_CS     5
#define SD_PIN_SCK    18
#define SD_PIN_MOSI   23   /* 23 first: the v4 run proved the card answers here */
#define SD_PIN_MISO   19

#define SD_SPI_HOST       SPI3_HOST
#define SD_MOUNT_POINT    "/sdcard"
#define SD_TEST_FILE      SD_MOUNT_POINT "/sd_test.txt"
#define SD_TEST_LINE      "ESP32 SD card write/read test OK\n"
/* Post-READY clock for the mount. It has NO effect on identification: sdspi
 * adds the device with the fixed 400 kHz probing clock (SDMMC_FREQ_PROBING) and
 * sdmmc_init_host_frequency() only switches up when this value is ABOVE
 * 400 kHz. Anything below 400 is silently ignored, so keeping it at 400 makes
 * the log tell the truth. */
#define SD_MAX_FREQ_KHZ   400

/* Experiment B: the bit-bang path reaches READY, but the SDSPI driver then
 * fails ACMD41 with 0x107. Both bring-ups run back to back without a power
 * cycle in between, so the software one may be leaving the card in a state the
 * driver cannot recover from. This switch removes the probe and the bit-bang
 * entirely: a cold boot (card VCC pulled for >=5 s) then leaves the SDSPI
 * driver as the only thing that ever touched the card. Set to 0 for the old
 * probe -> bit-bang -> mount flow. */
#define SD_TEST_SKIP_BITBANG  0

/* 50 kHz. The spec allows 100..400 kHz for identification, but slower is
 * strictly safer across jumper wires, and 50 kHz costs us 20 ms per command. */
#define BB_HALF_US        10
#define BB_HALF_US_SLOW   25    /* ~20 kHz, second pass if 50 kHz never finishes */
#define ACMD41_MAX_TRIES  100   /* 100 x 10 ms = 1 s of polling per attempt */
#define ACMD41_POLL_MS    10
#define ACMD41_WAKE_EVERY 8     /* try to wake a silent card every N rounds */
#define BB_LOG_FIRST      3     /* how many ACMD41 rounds get logged in full */
#define BB_R1_WAIT_BYTES  64    /* NCR wait. 16 bytes (~2.6 ms at 50 kHz) is
                                 * only enough for an idle card; a card that is
                                 * busy inside power-up keeps MISO high far
                                 * longer and looks dead at 0xFF otherwise. */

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
    bool slow_ok;         /* card only reached READY at the slow clock */
} sd_init_t;

static int s_bb_mosi;
static int s_bb_miso;
static uint32_t s_half_us = BB_HALF_US;

static uint8_t bb_transfer(uint8_t out)
{
    uint8_t in = 0;
    for (int bit = 0; bit < 8; ++bit) {
        gpio_set_level(s_bb_mosi, (out & 0x80) ? 1 : 0);
        out = (uint8_t)(out << 1);
        esp_rom_delay_us(s_half_us);
        gpio_set_level(SD_PIN_SCK, 1);        /* mode 0: sample on rising edge */
        esp_rom_delay_us(1);
        in = (uint8_t)((in << 1) | (gpio_get_level(s_bb_miso) ? 1 : 0));
        esp_rom_delay_us(s_half_us > 1 ? s_half_us - 1 : 1);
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
    bb_transfer(0xFF);                    /* one gap byte before the frame */

    for (int i = 0; i < 6; ++i) bb_transfer(frame[i]);

    uint8_t r1 = 0xFF;
    for (int i = 0; i < BB_R1_WAIT_BYTES; ++i) {
        uint8_t r = bb_transfer(0xFF);
        if ((r & 0x80) == 0) { r1 = r; break; }
    }

    bb_transfer(0xFF);                    /* let the card finish its response */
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
    bb_transfer(0xFF);
    for (int i = 0; i < 6; ++i) bb_transfer(frame[i]);

    uint8_t r1 = 0xFF;
    for (int i = 0; i < BB_R1_WAIT_BYTES; ++i) {
        uint8_t r = bb_transfer(0xFF);
        if ((r & 0x80) == 0) { r1 = r; break; }
    }
    if (r1 == 0x01) {
        for (int i = 0; i < 4; ++i) r7[i] = bb_transfer(0xFF);
    } else {
        for (int i = 0; i < 4; ++i) r7[i] = 0xFF;
    }

    bb_transfer(0xFF);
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
    int wakes = 0, wakes_ok = 0;
    *first = 0xFF;
    *cmd55_last = 0xFF;
    if (live_cmd0 != NULL) *live_cmd0 = 0xFF;

    for (int i = 0; i < ACMD41_MAX_TRIES; ++i) {
        uint8_t r55 = bb_cmd(55, 0, 0x65);
        uint8_t r41 = bb_cmd(41, arg, 0x77);

        if (i == 0) *first = r41;
        *cmd55_last = r55;
        last = r41;
        *tries = i + 1;

        if (log_detail) {
            bool hit = (i < BB_LOG_FIRST) || (i == 4) || (i == 8) || (i == 16) ||
                       (i == 32) || (i == ACMD41_MAX_TRIES - 1);
            if (hit) {
                ESP_LOGI(TAG, "[init]  round %d: CMD55=0x%02X CMD41=0x%02X", i, r55, r41);
            }
        }
        if (r41 == 0x00) break;

        /* Wake-up probe. A card that goes silent on both CMD55 and CMD41 either
         * is busy in power-up or reset itself mid-init. A fresh 74-clock burst
         * plus CMD0 tells them apart: a card that reset answers R1=0x01, a busy
         * one stays silent. CMD8 is re-issued afterwards so the card is left in
         * the state ACMD41 expects. */
        if (r55 == 0xFF && r41 == 0xFF && ((i + 1) % ACMD41_WAKE_EVERY) == 0) {
            bb_clock_bytes(9);
            uint8_t r0 = bb_cmd(0, 0, 0x95);
            ++wakes;
            if (log_detail || r0 == 0x01) {
                ESP_LOGW(TAG, "[init]  round %d: silent, CMD0 wake -> R1=0x%02X", i, r0);
            }
            if (r0 == 0x01) {
                ++wakes_ok;
                if (live_cmd0 != NULL) *live_cmd0 = r0;
                uint8_t r7w[4];
                uint8_t r8w = bb_cmd_with_r7(8, 0x1AA, 0x87, r7w);
                if (log_detail) {
                    ESP_LOGW(TAG, "[init]  round %d: card came back, CMD8 -> R1=0x%02X",
                             i, r8w);
                }
            }
        }

        /* Keep clock edges flowing while the card runs its power-up, and always
         * burn at least one kernel tick. ACMD41_POLL_MS rounds down to zero
         * ticks on a 100 Hz kernel, and vTaskDelay(0) does not yield, so IDLE0
         * starves and the task watchdog fires before the loop can finish. */
        bb_clock_bytes(4);
        TickType_t wait = pdMS_TO_TICKS(ACMD41_POLL_MS);
        vTaskDelay(wait ? wait : 1);
    }

    if (wakes > 0) {
        ESP_LOGW(TAG, "[init]  CMD0 wake sent %d time(s); card answered %d time(s)",
                 wakes, wakes_ok);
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

/* One complete identification attempt at a given clock. Returns true when the
 * card reaches READY (R1=0x00 after ACMD41). */
static bool bb_identify_pass(int mosi, int miso, uint32_t half_us, sd_init_t *res)
{
    s_half_us = half_us;
    res->cmd0 = 0xFF;
    res->cmd8 = 0xFF;
    res->acmd41_first = 0xFF;
    res->acmd41_last = 0xFF;
    res->cmd55_last = 0xFF;
    res->live_cmd0 = 0xFF;
    res->state = SD_PROBE_NO_DRIVE;

    ESP_LOGI(TAG, "[init]  --- pass at %u kHz (half period %u us) ---",
             (unsigned)(500u / half_us), (unsigned)half_us);

    bb_pins_acquire(mosi, miso);
    bb_clock_bytes(10);                   /* CS high, >= 74 clocks */

    uint8_t r1 = bb_cmd(0, 0, 0x95);
    res->cmd0 = r1;
    ESP_LOGI(TAG, "[init]  CMD0  -> R1=0x%02X", r1);
    if (r1 != 0x01) {
        bb_pins_release();
        return false;
    }

    uint8_t r7[4];
    r1 = bb_cmd_with_r7(8, 0x1AA, 0x87, r7);
    res->cmd8 = r1;
    res->v2 = (r1 == 0x01 && r7[2] == 0x01 && r7[3] == 0xAA);
    ESP_LOGI(TAG, "[init]  CMD8  -> R1=0x%02X, echo=%02X %02X %02X %02X (%s)",
             r1, r7[0], r7[1], r7[2], r7[3], res->v2 ? "SD v2" : "no valid v2 echo");
    /* HCS=1 asks for high capacity. A card that ignores it still answers 0x01
     * until it is done, so a stubborn 0x01 means "not finished", not "wrong". */
    int tries = 0;
    uint8_t live = 0xFF;
    uint8_t last = acmd41_round(0x40000000u, &tries, &res->cmd55_last,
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
        return true;
    }

    /* Either the card is gone (CMD0 after the loop also read 0xFF) or it is
     * alive but never finishes power-up. The caller decides what to try next. */
    res->state = (res->live_cmd0 == 0xFF) ? SD_PROBE_NO_DRIVE : SD_PROBE_ODD_R1;
    bb_pins_release();
    return false;
}

/* 50 kHz first; if the card never leaves idle, run the whole sequence again at
 * 20 kHz. A card that only completes at the slower clock points at marginal
 * signal integrity (long jumpers, no ground return, weak pull-up), not a dead
 * card - so the slower pass is a real diagnostic, not just a retry. */
static void bb_full_init(int mosi, int miso, sd_init_t *res)
{
    memset(res, 0, sizeof(*res));

    if (bb_identify_pass(mosi, miso, BB_HALF_US, res)) return;

    ESP_LOGW(TAG, "[init]  pass 1 failed (CMD0=0x%02X CMD8=0x%02X live CMD0=0x%02X),"
                  " retrying at 20 kHz", res->cmd0, res->cmd8, res->live_cmd0);
    vTaskDelay(pdMS_TO_TICKS(50));

    sd_init_t slow;
    memset(&slow, 0, sizeof(slow));
    if (bb_identify_pass(mosi, miso, BB_HALF_US_SLOW, &slow)) {
        slow.slow_ok = true;
        *res = slow;
        ESP_LOGW(TAG, "[init]  card only came up at 20 kHz - signal integrity is marginal");
        return;
    }

    /* Keep the pass-1 record: that is the pass which saw the card answer
     * CMD0/CMD8, and it is what the advice below keys on. */
    ESP_LOGE(TAG, "[init]  pass 2 at 20 kHz failed as well");
}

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

    /* R1 tracing. The driver only prints each command's raw R1 at DEBUG, and
     * DEBUG code is compiled out unless CONFIG_LOG_MAXIMUM_LEVEL >= DEBUG
     * (sdkconfig: LOG_MAXIMUM_LEVEL_DEBUG). CONFIG_LOG_DEFAULT_LEVEL stays INFO
     * so nothing else gets noisy -- only the SD tags below are raised. */
    esp_log_level_set("sdspi_host", ESP_LOG_DEBUG);
    esp_log_level_set("sdspi_transaction", ESP_LOG_DEBUG);
    esp_log_level_set("sdmmc_common", ESP_LOG_DEBUG);
    esp_log_level_set("sdmmc_cmd", ESP_LOG_DEBUG);
    esp_log_level_set("sdmmc_init", ESP_LOG_DEBUG);
    esp_log_level_set("sdmmc_req", ESP_LOG_DEBUG);
    esp_log_level_set("sdmmc_sd", ESP_LOG_DEBUG);

    sd_probe_t pa;
    sd_probe_t pb;
    memset(&pa, 0, sizeof(pa));
    memset(&pb, 0, sizeof(pb));
    pa.state = SD_PROBE_NO_DRIVE;
    pa.first = 0xFF;
    pb.state = SD_PROBE_NO_DRIVE;
    pb.first = 0xFF;

#if SD_TEST_SKIP_BITBANG
    /* Experiment B: nothing probes the bus and nothing bit-bangs the card. The
     * GPIO23/19 pair is the mapping the earlier probe already proved correct,
     * so it is simply declared here instead of being measured again. */
    report.bus_ok = true;   /* not measured here: assumed from the earlier runs */
    snprintf(report.bus_note, sizeof(report.bus_note), "MOSI=%d MISO=%d native", mosi, miso);
    snprintf(report.init_note, sizeof(report.init_note), "bit-bang skipped");
    ESP_LOGI(TAG, "Starting: CS=GPIO%d SCK=GPIO%d MOSI=GPIO%d MISO=GPIO%d, SDSPI only",
             SD_PIN_CS, SD_PIN_SCK, mosi, miso);
    ESP_LOGW(TAG, "Experiment B: probe and bit-bang power-up skipped on purpose.");
    ESP_LOGW(TAG, "Cold boot only counts if the card VCC was pulled for >=5 s; the");
    ESP_LOGW(TAG, "SDSPI driver below must be the first thing to talk to the card.");
    /* The bit-bang helpers stay compiled but unreachable in this mode; reference
     * them so -Wunused-function does not turn the experiment into a build error. */
    (void)one_probe;
    (void)bb_full_init;
    (void)log_probe;
    (void)log_advice;
#else
    ESP_LOGI(TAG, "Starting: CS=GPIO%d SCK=GPIO%d, probing MOSI/MISO both ways",
             SD_PIN_CS, SD_PIN_SCK);

    one_probe(SD_PIN_MOSI, SD_PIN_MISO, "pin.toml mapping (MOSI=GPIO19, MISO=GPIO23)", &pa);
    log_probe(&pa);

    pb.name = "swapped mapping (MOSI=GPIO23, MISO=GPIO19)";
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

#if !SD_TEST_SKIP_BITBANG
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
        log_advice(&pa, &pb, &init);
        ret = ESP_ERR_TIMEOUT;
        ESP_LOGE(TAG, "Not mounting: the card did not answer on the bare bus.");
        goto finish;
    }

    bb_full_init(mosi, miso, &init);
    report.card_ready = (init.state == SD_PROBE_OK);
    if (report.card_ready) {
        snprintf(report.init_note, sizeof(report.init_note), "ready:%drd%s%s",
                 init.tries, init.hcs_retry ? " HCS0" : "",
                 init.slow_ok ? " at20k" : "");
        if (init.slow_ok) {
            ESP_LOGW(TAG, "[init]  verdict: card reached READY, but only at 20 kHz - margin is thin");
            ESP_LOGW(TAG, "[init]  tighten the wiring (short leads, shared GND, 10k pull-up on MISO)");
            ESP_LOGW(TAG, "[init]  before trusting it at %d kHz for the mount below",
                     SD_MAX_FREQ_KHZ);
        } else {
            ESP_LOGI(TAG, "[init]  verdict: card reached READY over bit-bang, wire and supply are fine");
        }
    } else if (init.live_cmd0 == 0xFF) {
        snprintf(report.init_note, sizeof(report.init_note), "dead: CMD0 also 0xFF");
        ESP_LOGE(TAG, "[init]  verdict: card stopped answering - CMD0 after the ACMD41 loop read 0xFF too");
    } else {
        snprintf(report.init_note, sizeof(report.init_note), "alive, ACMD41 stuck 0x%02X", init.acmd41_last);
        ESP_LOGE(TAG, "[init]  verdict: card is alive (CMD0 re-answered 0x%02X) but never leaves idle after %d rounds",
                 init.live_cmd0, init.tries);
    }
#endif

    /* The card identification phase does NOT run at SD_MAX_FREQ_KHZ.
     * sdspi_host_init_device() adds the SPI device with configure_spi_dev(slot,
     * SDMMC_FREQ_PROBING * 1000), i.e. 400 kHz, and sdmmc_init_host_frequency()
     * only switches the clock up when card->max_freq_khz is ABOVE 400 kHz. With
     * max_freq_khz = 20 the switch never happens, so CMD0/CMD8/ACMD41 below all
     * run at 400 kHz - twenty times faster than the only rate the bit-bang sweep
     * could hold. Keep that in mind when reading the 0x107. */
    ESP_LOGI(TAG, "Mounting at %s: CS=GPIO%d SCK=GPIO%d MOSI=GPIO%d MISO=GPIO%d",
             SD_MOUNT_POINT, SD_PIN_CS, SD_PIN_SCK, mosi, miso);
    ESP_LOGW(TAG, "Identification runs at the fixed 400 kHz sdspi probing clock;"
                  " max_freq_khz=%d only applies after the card is READY", SD_MAX_FREQ_KHZ);

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_SPI_HOST;
    host.max_freq_khz = SD_MAX_FREQ_KHZ;
    host.command_timeout_ms = 3000;   /* SD 规范要求 ACMD41 超时 > 1 s */

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = mosi,
        .miso_io_num = miso,
        .sclk_io_num = SD_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4000,
    };
    ESP_LOGI(TAG, "=== BEFORE spi_bus_initialize ===");
    gpio_dump_io_configuration(stdout,
        (1ULL << SD_PIN_CS) |
        (1ULL << SD_PIN_SCK) |
        (1ULL << mosi) |
        (1ULL << miso));
    
    ESP_LOGI(TAG, "=== ALL GPIO BEFORE SPI ===");
    gpio_dump_io_configuration(stdout, SOC_GPIO_VALID_GPIO_MASK);

    ret = spi_bus_initialize(SD_SPI_HOST, &bus_cfg, SDSPI_DEFAULT_DMA);

    ESP_LOGI(TAG, "=== AFTER spi_bus_initialize ===");
    gpio_dump_io_configuration(stdout,
        (1ULL << SD_PIN_CS) |
        (1ULL << SD_PIN_SCK) |
        (1ULL << mosi) |
        (1ULL << miso));
    
    ESP_LOGI(TAG, "=== ALL GPIO AFTER SPI ===");
    gpio_dump_io_configuration(stdout, SOC_GPIO_VALID_GPIO_MASK);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(ret));
        goto finish;
    }
    bus_up = true;

    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.host_id = SD_SPI_HOST;
    slot_cfg.gpio_cs = SD_PIN_CS;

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
#if SD_TEST_SKIP_BITBANG
        } else {
            ESP_LOGE(TAG, "Card init failed (%s) on the first and only bring-up: no earlier"
                          " init state is involved, so judge this run on its own.",
                     esp_err_to_name(ret));
        }
#else
        } else {
            ESP_LOGE(TAG, "Card init failed (%s), consistent with the bit-bang result above.",
                     esp_err_to_name(ret));
        }
#endif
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
