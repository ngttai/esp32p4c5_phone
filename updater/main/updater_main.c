/*
 * KSDIY updater: lives in the `factory` partition, applies firmware staged on the SD card (PLAN_OTA.md 4.5-4.7).
 * This file only decides whether the user asked for the menu, brings up the screen and hands over to upd_flow.c.
 */
#include <stdbool.h>
#include <stdio.h>

#include "bootloader_common.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "upd_flash.h"
#include "upd_flow.h"
#include "upd_hw.h"
#include "upd_screen.h"
#include "update_core.h"

static const char *TAG = "upd";

void app_main(void)
{
    /* Sample the keys first, raw and without waiting: a key still held from power-on means "menu" */
    const bool key_held = upd_keys_raw_down();
    /* Why this boot happened and, after an unexpected reset, where the previous run stopped (RTC_NOINIT trace) */
    upd_trace_report();
    bool factory_key = false;
#if CONFIG_BOOTLOADER_RESERVE_RTC_MEM
    /* Set by the bootloader when GPIO0 was held for CONFIG_BOOTLOADER_HOLD_TIME_GPIO s and it erased otadata.
     * Reading it clears it. Needs the same RTC-retain-mem layout as the phone's bootloader (sdkconfig.defaults). */
    factory_key = bootloader_common_get_rtc_retain_mem_factory_reset_state();
#endif
    ESP_LOGI(TAG, "KSDIY updater v%s protocol %d, factory key %d, key held %d", esp_app_get_description()->version,
             UC_UPDATER_PROTOCOL, factory_key, key_held);

    upd_screen_init();
    char line[UPD_SCREEN_COLS + 1];
    snprintf(line, sizeof(line), "KSDIY updater v%.12s", esp_app_get_description()->version);
    upd_screen_text(0, line);
    upd_screen_text(2, "Checking...");

    upd_flow_run(factory_key || key_held);
}
