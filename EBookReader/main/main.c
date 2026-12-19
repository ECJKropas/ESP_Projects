#include <stdio.h>

#include "esp_log.h"

#include "sd_card_test.h"

static const char *TAG = "SD_APP";

void app_main(void)
{
    ESP_LOGI(TAG, "MicroSD bring-up test (branch sd-test, no e-paper code)");

    sd_card_report_t rep;
    esp_err_t err = sd_card_selftest(&rep);

    ESP_LOGI(TAG, "Summary: bus_ok=%d card_ready=%d mounted=%d write_read=%d files=%d capacity=%lu MiB",
             rep.bus_ok, rep.card_ready, rep.mounted, rep.write_read_ok, rep.file_count,
             (unsigned long)rep.capacity_mb);
    ESP_LOGI(TAG, "Summary: mapping=[%s] init=[%s] err=%s",
             rep.bus_note, rep.init_note, esp_err_to_name(err));
}
