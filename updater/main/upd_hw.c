#include "upd_hw.h"

#include <stdint.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdmmc_cmd.h"

#include "axp2101.h"

static const char *TAG = "upd";

/* ---------------------------------------------------------------------------------------------------------------
 * SD card. Source: managed_components/esp32p4c5_bsp/src/esp32p4c5_sdcard.c, bsp_sdcard_mount() and make_host().
 *  - SDMMC slot 0, 4-bit, fixed IO MUX pins (D0-3 = 39-42, CLK = 43, CMD = 44), so no pin numbers are set here
 *  - no card-detect, no write-protect
 *  - card power from on-chip LDO channel 4 (BSP_SD_LDO_CHAN), not from an IO expander or the PMIC
 *  - max_freq_khz = SDMMC_FREQ_HIGHSPEED; mount config: format_if_mount_failed = false, max_files = 5,
 *    allocation_unit_size = 64 KiB
 * The updater never touches slot 1 (the SDIO link to the C5) and does not reset the C5.
 * ------------------------------------------------------------------------------------------------------------- */
#define SD_LDO_CHAN 4
static bool s_sd_mounted;
static sdmmc_card_t *s_sd_card;
static sd_pwr_ctrl_handle_t s_sd_pwr;

bool upd_sd_mount(void)
{
    if (s_sd_mounted) {
        if (sdmmc_get_status(s_sd_card) == ESP_OK) {
            return true;
        }
        ESP_LOGW(TAG, "SD card does not answer: remount");
        upd_sd_unmount();  /* handles are gone either way; a still-registered path makes the mount below fail */
    }
    sd_pwr_ctrl_handle_t pwr = NULL;
    const sd_pwr_ctrl_ldo_config_t ldo_config = {.ldo_chan_id = SD_LDO_CHAN};
    esp_err_t ret = sd_pwr_ctrl_new_on_chip_ldo(&ldo_config, &pwr);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD LDO: %s", esp_err_to_name(ret));
        return false;
    }

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    host.pwr_ctrl_handle = pwr;
    sdmmc_slot_config_t slot = {0};
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.width = 4;

    const esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false, /* never format the user's card */
        .max_files = 5,
        .allocation_unit_size = 64 * 1024,
    };
    /* Same as the phone (phone_storage.cpp, components/esp_driver_sdmmc/README_LOCAL.md): CMD23 + CMD25 instead of
     * the automatic CMD12, which reaches the card with a CRC error on this board and leaves it stuck in the receive
     * state (R1 0x800d00 / 0x400d00). Without it the backup failed after ~1.4 MB on every try (board test 2026-12-07). */
    sdmmc_host_set_counted_writes(SDMMC_HOST_SLOT_0, true);
    sdmmc_card_t *card = NULL;
    ret = esp_vfs_fat_sdmmc_mount(UPD_SD_MOUNT_POINT, &host, &slot, &mount_config, &card);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD mount: %s", esp_err_to_name(ret));
        sd_pwr_ctrl_del_on_chip_ldo(pwr);
        return false;
    }
    s_sd_mounted = true;
    s_sd_card = card;
    s_sd_pwr = pwr;
    ESP_LOGI(TAG, "SD mounted at %s", UPD_SD_MOUNT_POINT);
    return true;
}

bool upd_sd_unmount(void)
{
    if (!s_sd_mounted) {
        return true;
    }
    /* IDF 6.1 frees the context and the card inside esp_vfs_fat_sdcard_unmount() even when it then reports an error,
     * so the handles are dropped in every case (keeping them would be a use-after-free in sdmmc_get_status). */
    esp_err_t err = esp_vfs_fat_sdcard_unmount(UPD_SD_MOUNT_POINT, s_sd_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD unmount: %s", esp_err_to_name(err));
    }
    sd_pwr_ctrl_del_on_chip_ldo(s_sd_pwr);
    s_sd_card = NULL;
    s_sd_pwr = NULL;
    s_sd_mounted = false;
    ESP_LOGI(TAG, "SD unmounted");
    return err == ESP_OK;
}

/* ---------------------------------------------------------------------------------------------------------------
 * AXP2101, read only. Sources:
 *  - I2C port 0 (CONFIG_BSP_I2C_NUM default 0, managed_components/esp32p4c5_bsp/Kconfig), SDA = GPIO7, SCL = GPIO8
 *    (BSP_I2C_SDA / BSP_I2C_SCL in include/bsp/esp32p4c5_bsp.h), glitch_ignore_cnt 7, internal pull-up on
 *    (bsp_i2c_init() in src/esp32p4c5_bsp.c). Bus speed: the BSP default is 400 kHz (BSP_I2C_CLK_SPEED_HZ) but the
 *    AXP2101 component adds its device at 100 kHz (axp2101_init(), axp2101.c), which is what is used here.
 *  - Address 0x34 (AXP2101_SLAVE_ADDRESS, component axp2101_registers.h). The other devices on this bus
 *    (touch 0x55, codecs, IMU, camera) are never addressed.
 *  - VBUS present = PMU_STATUS_1 (reg 0x00) bit 5 (PMU_STATUS1_VBUS_GOOD, esp32p4c5_pmic.c, bsp_battery_get_info()).
 *  - Battery present = PMU_STATUS_1 bit 3 (axp2101.h, comment of axp2101_get_battery_status()).
 *  - Battery percent = register 0xA4 (AXP2101_REG_BATTERY_PERCENTAGE), read with axp2101_get_battery_percentage().
 *  - Reads are retried 3 times because the PMIC sometimes NACKs (PMIC_READ in esp32p4c5_pmic.c).
 * axp2101_init() only adds the I2C device and configures GPIO21 (PMIC IRQ) as an input with pull-up: it writes no
 * PMIC register. Only axp2101_get_* functions are called, so no PMIC register is ever written.
 * The 3.3 V DCDC1 rail (also the I2C pull-up supply) is NOT enabled here; the BSP enables it
 * (bsp_pmic_init()), the updater relies on the PMIC default / the phone having left it on.
 * ------------------------------------------------------------------------------------------------------------- */
#define PMIC_I2C_PORT        0
#define PMIC_I2C_SDA         GPIO_NUM_7
#define PMIC_I2C_SCL         GPIO_NUM_8
#define PMIC_READ_RETRIES    3
#define PMIC_READ_RETRY_MS   20
#define PMU_STATUS1_VBUS_GOOD (1u << 5)
#define PMU_STATUS1_BATT_PRESENT (1u << 3)

static i2c_master_bus_handle_t s_i2c;
static bool s_pmic_ok;

static bool pmic_open(void)
{
    if (s_pmic_ok) {
        return true;
    }
    if (s_i2c == NULL) {
        const i2c_master_bus_config_t cfg = {
            .i2c_port = PMIC_I2C_PORT,
            .sda_io_num = PMIC_I2C_SDA,
            .scl_io_num = PMIC_I2C_SCL,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        esp_err_t ret = i2c_new_master_bus(&cfg, &s_i2c);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "I2C bus: %s", esp_err_to_name(ret));
            s_i2c = NULL;
            return false;
        }
    }
    if (axp2101_init(s_i2c) != ESP_OK || axp2101_check_chip_id() != ESP_OK) {
        ESP_LOGE(TAG, "AXP2101 not found");
        axp2101_deinit();
        return false;
    }
    s_pmic_ok = true;
    return true;
}

static bool pmic_status1(uint8_t *st1)
{
    if (!pmic_open()) {
        return false;
    }
    for (int i = 0; i < PMIC_READ_RETRIES; i++) {
        if (i) {
            vTaskDelay(pdMS_TO_TICKS(PMIC_READ_RETRY_MS));
        }
        if (axp2101_get_pmu_status_1(st1) == ESP_OK) {
            return true;
        }
    }
    return false;
}

int upd_battery_percent(void)
{
    uint8_t st1 = 0;
    if (!pmic_status1(&st1) || !(st1 & PMU_STATUS1_BATT_PRESENT)) {
        return -1;
    }
    for (int i = 0; i < PMIC_READ_RETRIES; i++) {
        uint8_t pct = 0;
        if (axp2101_get_battery_percentage(&pct) == ESP_OK) {
            return pct > 100 ? 100 : pct;
        }
        vTaskDelay(pdMS_TO_TICKS(PMIC_READ_RETRY_MS));
    }
    return -1;
}

bool upd_usb_present(void)
{
    uint8_t st1 = 0;
    return pmic_status1(&st1) && (st1 & PMU_STATUS1_VBUS_GOOD);
}

/* ---------------------------------------------------------------------------------------------------------------
 * Keys. Source: include/bsp/esp32p4c5_bsp.h: BSP_BUTTON_IO0_IO = GPIO0 (volume up), BSP_BUTTON_BOOT_IO = GPIO35
 * (volume down, also the boot strap), active low with external 10 kOhm pull-ups (no internal pull enabled).
 * Polled every 10 ms; a level change is accepted after 4 equal samples (40 ms). No interrupts.
 * Short press is returned on RELEASE so that a hold can be told apart from it.
 * ------------------------------------------------------------------------------------------------------------- */
#define KEY_UP_IO        GPIO_NUM_0
#define KEY_DOWN_IO      GPIO_NUM_35
#define KEY_POLL_MS      10
#define KEY_DEBOUNCE_N   4

typedef struct {
    gpio_num_t io;
    bool down;       /* debounced state */
    uint8_t same;    /* consecutive samples that differ from `down` */
} key_t_;

static key_t_ s_keys[2] = {{KEY_UP_IO, false, 0}, {KEY_DOWN_IO, false, 0}};
static bool s_keys_init;
/* After a hold event (and on the first call) wait until both keys are up before reporting anything */
static bool s_need_release = true;

static void keys_poll(void)
{
    for (int i = 0; i < 2; i++) {
        bool raw = gpio_get_level(s_keys[i].io) == 0;
        if (raw == s_keys[i].down) {
            s_keys[i].same = 0;
        } else if (++s_keys[i].same >= KEY_DEBOUNCE_N) {
            s_keys[i].down = raw;
            s_keys[i].same = 0;
        }
    }
}

static bool keys_init(void)
{
    if (!s_keys_init) {
        const gpio_config_t cfg = {
            .pin_bit_mask = (1ULL << KEY_UP_IO) | (1ULL << KEY_DOWN_IO),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        if (gpio_config(&cfg) != ESP_OK) {
            return false;
        }
        s_keys_init = true;
    }
    return true;
}

bool upd_keys_raw_down(void)
{
    return keys_init() && (gpio_get_level(KEY_UP_IO) == 0 || gpio_get_level(KEY_DOWN_IO) == 0);
}

int upd_key_wait(int timeout_ms)
{
    if (!keys_init()) {
        return 0;
    }

    const int64_t start = esp_timer_get_time();
    int active = -1;          /* index of the key being pressed, -1 when none */
    int64_t pressed_at = 0;
    for (;;) {
        keys_poll();
        const int64_t now = esp_timer_get_time();
        if (s_need_release) {
            if (!s_keys[0].down && !s_keys[1].down) {
                s_need_release = false;
            }
        } else if (active < 0) {
            if (s_keys[0].down || s_keys[1].down) {
                active = s_keys[0].down ? 0 : 1;
                pressed_at = now;
            } else if (timeout_ms >= 0 && now - start >= (int64_t)timeout_ms * 1000) {
                return 0;
            }
        } else if (!s_keys[active].down) {
            return active == 0 ? UPD_KEY_UP : UPD_KEY_DOWN;
        } else if (now - pressed_at >= (int64_t)UPD_KEY_HOLD_MS * 1000) {
            s_need_release = true;
            return active == 0 ? UPD_KEY_HOLD_UP : UPD_KEY_HOLD_DOWN;
        }
        vTaskDelay(pdMS_TO_TICKS(KEY_POLL_MS));
    }
}
