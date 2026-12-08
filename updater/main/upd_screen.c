/*
 * Updater status screen. Hardware facts are copied from the board BSP so the panel comes up the same way,
 * minus LVGL, touch, the PMIC and everything else:
 *   managed_components/esp32p4c5_bsp/include/bsp/display.h    (resolution, DSI lanes/bitrate, PHY LDO channel)
 *   managed_components/esp32p4c5_bsp/include/bsp/esp32p4c5_bsp.h (BSP_LCD_BACKLIGHT, BSP_LCD_RST)
 *   managed_components/esp32p4c5_bsp/src/esp32p4c5_bsp.c      (bsp_dsi_phy_power_on, bsp_lcd_reset_release,
 *                                                              bsp_display_brightness_init/_apply,
 *                                                              bsp_display_new_with_handles, bsp_display_start)
 *   managed_components/esp32p4c5_bsp/priv_include/st7102_init_cmds.h (vendor init sequence, copied below)
 * DPI timings and the clock come from kevincoooool__esp_lcd_st7102: ST7102_MIPI_480_800_PANEL_60HZ_DPI_CONFIG().
 */
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_cache.h"
#include "esp_check.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st7102.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_system.h"

#include "font8x16.h"
#include "upd_screen.h"

static const char *TAG = "upd";

/* esp32p4c5_bsp display.h: RGB565 (BSP_LCD_COLOR_FORMAT_RGB565 default), little-endian, RGB element order */
#define LCD_H_RES            480
#define LCD_V_RES            800
#define LCD_BITS_PER_PIXEL   16
/* esp32p4c5_bsp display.h: 2 data lanes, 820 Mbps per lane; PHY powered from LDO channel 3 at 2.5 V (VDD_MIPI_DPHY) */
#define LCD_DSI_LANE_NUM     2
#define LCD_DSI_LANE_MBPS    820
#define DSI_PHY_LDO_CHAN     3
#define DSI_PHY_LDO_MV       2500
/* esp32p4c5_bsp.h: BSP_LCD_BACKLIGHT, BSP_LCD_RST (reset is shared with touch, external pull-up, released high) */
#define LCD_BACKLIGHT_GPIO   GPIO_NUM_6
#define LCD_RST_GPIO         GPIO_NUM_22
/* esp32p4c5_bsp.c backlight: SY7200 LED driver, active high, LEDC timer 1, low speed, 10 bit, 10 kHz;
 * channel from CONFIG_BSP_DISPLAY_BRIGHTNESS_LEDC_CH (Kconfig default 1). Duty = max * percent / 100. */
#define BL_LEDC_TIMER        LEDC_TIMER_1
#define BL_LEDC_MODE         LEDC_LOW_SPEED_MODE
#define BL_LEDC_CHANNEL      LEDC_CHANNEL_1
#define BL_LEDC_RES          LEDC_TIMER_10_BIT
#define BL_LEDC_DUTY_MAX     ((1U << 10) - 1U)
#define BL_PWM_FREQ_HZ       10000
#define BL_PERCENT           100
/* BSP waits ~40 ms after the first frame so the DPI scans the new picture out before the backlight turns on */
#define BL_FIRST_FRAME_US    (40 * 1000)

/* Text grid: font 8x16 scaled 2x */
#define SCALE                2
#define CELL_W               (8 * SCALE)
#define CELL_H               (16 * SCALE)
_Static_assert(LCD_H_RES / CELL_W == UPD_SCREEN_COLS, "cols");
_Static_assert(LCD_V_RES / CELL_H == UPD_SCREEN_ROWS, "rows");

#define COLOR_BG             0x0000
#define COLOR_FG             0xFFFF
#define COLOR_BAR            0x07E0

/* Panel vendor init: copied unchanged from esp32p4c5_bsp priv_include/st7102_init_cmds.h
 * (itself from kevincoooool/ksdiy_p4c5_bsp v1.3.3). Entry: {command, data, data length, delay after in ms}. */
static const st7102_lcd_init_cmd_t s_init_cmds[] = {
    {0x99, (uint8_t []){0x71, 0x02, 0xa2}, 3, 0},
    {0x99, (uint8_t []){0x71, 0x02, 0xa3}, 3, 0},
    {0x99, (uint8_t []){0x71, 0x02, 0xa4}, 3, 0},
    {0xB0, (uint8_t []){0x22, 0x57, 0x1E, 0x61, 0x2F, 0x57, 0x61}, 7, 0},
    {0xB7, (uint8_t []){0x64, 0x64}, 2, 0},
    {0xBF, (uint8_t []){0xB4, 0xB4}, 2, 0},
    {0xC8, (uint8_t []){0x00, 0x00, 0x13, 0x24, 0x44, 0x00, 0x74, 0x03, 0xB8, 0x04,
                        0x11, 0x16, 0x08, 0x86, 0x04, 0x21, 0xD3, 0x02, 0x10, 0x0F,
                        0x22, 0x4D, 0x0E, 0x90, 0x09, 0x32, 0xF0, 0x0B, 0x40, 0x0E,
                        0xF3, 0x7D, 0x0E, 0xA9, 0xBF, 0x03, 0xC4}, 37, 0},
    {0xC9, (uint8_t []){0x00, 0x00, 0x13, 0x24, 0x44, 0x00, 0x74, 0x03, 0xB8, 0x04,
                        0x11, 0x16, 0x08, 0x86, 0x04, 0x21, 0xD3, 0x02, 0x10, 0x0F,
                        0x22, 0x4D, 0x0E, 0x90, 0x09, 0x32, 0xF0, 0x0B, 0x40, 0x0E,
                        0xF3, 0x7D, 0x0E, 0xA9, 0xBF, 0x03, 0xC4}, 37, 0},
    {0xD7, (uint8_t []){0x10, 0x0C, 0x36, 0x19, 0x90, 0x90}, 6, 0},
    {0xA3, (uint8_t []){0x51, 0x03, 0x80, 0xCF, 0x44, 0x00, 0x00, 0x00, 0x00, 0x04,
                        0x78, 0x78, 0x00, 0x1A, 0x00, 0x45, 0x05, 0x00, 0x00, 0x00,
                        0x00, 0x46, 0x00, 0x00, 0x02, 0x20, 0x52, 0x00, 0x05, 0x00,
                        0x00, 0xFF}, 32, 0},
    {0xA6, (uint8_t []){0x02, 0x00, 0x24, 0x55, 0x35, 0x00, 0x38, 0x00, 0x78, 0x78,
                        0x00, 0x24, 0x55, 0x36, 0x00, 0x37, 0x00, 0x78, 0x78, 0x02,
                        0xAC, 0x51, 0x3A, 0x00, 0x00, 0x00, 0x78, 0x78, 0x03, 0xAC,
                        0x21, 0x00, 0x04, 0x00, 0x00, 0x78, 0x78, 0x3e, 0x00, 0x06,
                        0x00, 0x00, 0x00, 0x00}, 44, 0},
    {0xA7, (uint8_t []){0x19, 0x19, 0x00, 0x64, 0x40, 0x07, 0x16, 0x40, 0x00, 0x04,
                        0x03, 0x78, 0x78, 0x00, 0x64, 0x40, 0x25, 0x34, 0x00, 0x00,
                        0x02, 0x01, 0x78, 0x78, 0x00, 0x64, 0x40, 0x4B, 0x5A, 0x00,
                        0x00, 0x02, 0x01, 0x78, 0x78, 0x00, 0x24, 0x40, 0x69, 0x78,
                        0x00, 0x00, 0x00, 0x00, 0x78, 0x78, 0x00, 0x44}, 48, 0},
    {0xAC, (uint8_t []){0x08, 0x0A, 0x11, 0x00, 0x13, 0x03, 0x1B, 0x18, 0x06, 0x1A,
                        0x19, 0x1B, 0x1B, 0x1B, 0x18, 0x1B, 0x09, 0x0B, 0x10, 0x02,
                        0x12, 0x01, 0x1B, 0x18, 0x06, 0x1A, 0x19, 0x1B, 0x1B, 0x1B,
                        0x18, 0x1B, 0xFF, 0x67, 0xFF, 0x67, 0x00}, 37, 0},
    {0xAD, (uint8_t []){0xCC, 0x40, 0x46, 0x11, 0x04, 0x78, 0x78}, 7, 0},
    {0xE8, (uint8_t []){0x30, 0x07, 0x00, 0x94, 0x94, 0x9C, 0x00, 0xE2, 0x04, 0x00,
                        0x00, 0x00, 0x00, 0xEF}, 14, 0},
    {0xE7, (uint8_t []){0x8B, 0x3C, 0x00, 0x0C, 0xF0, 0x5D, 0x00, 0x5D, 0x00, 0x5D,
                        0x00, 0x5D, 0x00, 0xFF, 0x00, 0x08, 0x7B, 0x00, 0x00, 0xC8,
                        0x6A, 0x5A, 0x08, 0x1A, 0x3C, 0x00, 0x81, 0x01, 0xCC, 0x01,
                        0x7F, 0xF0, 0x22}, 33, 0},
    {0x11, (uint8_t []){0x00}, 0, 600},
    {0x29, (uint8_t []){0x00}, 0, 120},
};

static uint16_t *s_fb;          /* DPI framebuffer, 480x800 RGB565, in PSRAM */
static bool s_inited;

/* Write the CPU cache of rows [y0, y0+h) back to the framebuffer in PSRAM so the DPI DMA sees it.
 * y0 and h are multiples of CELL_H here, so the range is aligned to the 128-byte cache line. */
static void fb_sync(int y0, int h)
{
    esp_err_t ret = esp_cache_msync(s_fb + (size_t)y0 * LCD_H_RES, (size_t)h * LCD_H_RES * sizeof(uint16_t),
                                    ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "cache sync failed: %s", esp_err_to_name(ret));
    }
}

/* Blank the backlight before esp_restart(): the DSI controller stops refreshing and the panel would show a solid colour.
 * Same as bsp_backlight_shutdown_handler() in esp32p4c5_bsp.c. */
static void backlight_shutdown_handler(void)
{
    (void)ledc_set_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL, 0);
    (void)ledc_update_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL);
}

/* Backlight as in the BSP (bsp_display_brightness_init / bsp_backlight_apply) */
static esp_err_t backlight_init(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = BL_LEDC_MODE,
        .duty_resolution = BL_LEDC_RES,
        .timer_num = BL_LEDC_TIMER,
        .freq_hz = BL_PWM_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t channel = {
        .gpio_num = LCD_BACKLIGHT_GPIO,
        .speed_mode = BL_LEDC_MODE,
        .channel = BL_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = BL_LEDC_TIMER,
        .duty = 0,          /* dark until the first frame is drawn */
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer");
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), TAG, "backlight channel");
    return esp_register_shutdown_handler(backlight_shutdown_handler);
}

static esp_err_t backlight_set(int percent)
{
    const uint32_t duty = (BL_LEDC_DUTY_MAX * (uint32_t)percent) / 100U;
    ESP_RETURN_ON_ERROR(ledc_set_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL, duty), TAG, "backlight duty");
    return ledc_update_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL);
}

/* bsp_lcd_reset_release: the reset line only needs to be released high, the panel is reset by command */
static esp_err_t lcd_reset_release(void)
{
    const gpio_config_t rst = {
        .pin_bit_mask = BIT64(LCD_RST_GPIO),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&rst), TAG, "rst cfg");
    return gpio_set_level(LCD_RST_GPIO, 1);
}

static esp_err_t panel_bring_up(esp_lcd_panel_handle_t *out)
{
    /* bsp_dsi_phy_power_on() */
    esp_ldo_channel_handle_t phy_ldo = NULL;
    const esp_ldo_channel_config_t ldo = {.chan_id = DSI_PHY_LDO_CHAN, .voltage_mv = DSI_PHY_LDO_MV};
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo, &phy_ldo), TAG, "DSI PHY power");

    /* bsp_display_new_with_handles() */
    esp_lcd_dsi_bus_handle_t bus = NULL;
    const esp_lcd_dsi_bus_config_t bus_cfg = {
        .bus_id = 0,
        .num_data_lanes = LCD_DSI_LANE_NUM,
        .phy_clk_src = 0,       /* 0 = let esp_lcd pick (the BSP default; MIPI_DSI_PHY_CLK_SRC_DEFAULT aborts on rev 3) */
        .lane_bit_rate_mbps = LCD_DSI_LANE_MBPS,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_cfg, &bus), TAG, "DSI bus");

    esp_lcd_panel_io_handle_t io = NULL;
    const esp_lcd_dbi_io_config_t dbi_cfg = ST7102_MIPI_PANEL_IO_DBI_CONFIG();
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(bus, &dbi_cfg, &io), TAG, "panel io");

    /* 480x800, 60 Hz timings from the ST7102 component; RGB565, one framebuffer */
    esp_lcd_dpi_panel_config_t dpi_cfg = ST7102_MIPI_480_800_PANEL_60HZ_DPI_CONFIG(LCD_COLOR_FMT_RGB565);
    dpi_cfg.num_fbs = 1;

    const st7102_vendor_config_t vendor = {
        .init_cmds = s_init_cmds,
        .init_cmds_size = sizeof(s_init_cmds) / sizeof(s_init_cmds[0]),
        .flags.use_mipi_interface = 1,
        .mipi_config = {
            .dsi_bus = bus,
            .dpi_config = &dpi_cfg,
        },
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = GPIO_NUM_NC,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = LCD_BITS_PER_PIXEL,
        .vendor_config = (void *)&vendor,
    };
    esp_lcd_panel_handle_t panel = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7102(io, &panel_cfg, &panel), TAG, "new panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel), TAG, "panel reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "panel init");
    /* bsp_display_start() turns the display on right after bsp_display_new_with_handles() */
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), TAG, "panel on");
    *out = panel;
    return ESP_OK;
}

void upd_screen_clear(void)
{
    if (!s_inited) {
        return;
    }
    memset(s_fb, 0, (size_t)LCD_H_RES * LCD_V_RES * sizeof(uint16_t));    /* COLOR_BG == 0 */
    fb_sync(0, LCD_V_RES);
}

void upd_screen_init(void)
{
    if (s_inited) {
        return;
    }
    esp_lcd_panel_handle_t panel = NULL;
    if (backlight_init() != ESP_OK || lcd_reset_release() != ESP_OK || panel_bring_up(&panel) != ESP_OK) {
        ESP_LOGE(TAG, "display init failed, continuing without a screen");
        return;
    }
    void *fb = NULL;
    if (esp_lcd_dpi_panel_get_frame_buffer(panel, 1, &fb) != ESP_OK || fb == NULL) {
        ESP_LOGE(TAG, "no framebuffer");
        return;
    }
    s_fb = fb;
    s_inited = true;
    upd_screen_clear();
    esp_rom_delay_us(BL_FIRST_FRAME_US);
    (void)backlight_set(BL_PERCENT);
    ESP_LOGI(TAG, "display %dx%d ready", LCD_H_RES, LCD_V_RES);
}

void upd_screen_text(int row, const char *ascii)
{
    if (!s_inited || ascii == NULL || row < 0 || row >= UPD_SCREEN_ROWS) {
        return;
    }
    const int y0 = row * CELL_H;
    for (int y = y0; y < y0 + CELL_H; y++) {
        uint16_t *line = s_fb + (size_t)y * LCD_H_RES;
        for (int x = 0; x < LCD_H_RES; x++) {
            line[x] = COLOR_BG;
        }
    }
    for (int col = 0; col < UPD_SCREEN_COLS && ascii[col] != '\0'; col++) {
        unsigned char c = (unsigned char)ascii[col];
        if (c < FONT8X16_FIRST || c > FONT8X16_LAST) {
            c = '?';
        }
        const uint8_t *glyph = &font8x16[(c - FONT8X16_FIRST) * 16];
        for (int gy = 0; gy < 16; gy++) {
            const uint8_t bits = glyph[gy];
            for (int sy = 0; sy < SCALE; sy++) {
                uint16_t *line = s_fb + (size_t)(y0 + gy * SCALE + sy) * LCD_H_RES + col * CELL_W;
                for (int gx = 0; gx < 8; gx++) {
                    const uint16_t px = (bits & (0x80 >> gx)) ? COLOR_FG : COLOR_BG;
                    for (int sx = 0; sx < SCALE; sx++) {
                        line[gx * SCALE + sx] = px;
                    }
                }
            }
        }
    }
    fb_sync(y0, CELL_H);
}

void upd_screen_progress(int percent)
{
    if (!s_inited) {
        return;
    }
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }
    const int y0 = UPD_SCREEN_PROGRESS_ROW * CELL_H;
    const int bx0 = 16, bx1 = LCD_H_RES - 16;           /* bar frame, 448 px wide */
    const int by0 = y0 + 6, by1 = y0 + CELL_H - 6;      /* 20 px high */
    const int fill_x1 = bx0 + 2 + ((bx1 - bx0 - 4) * percent) / 100;
    for (int y = y0; y < y0 + CELL_H; y++) {
        uint16_t *line = s_fb + (size_t)y * LCD_H_RES;
        for (int x = 0; x < LCD_H_RES; x++) {
            uint16_t px = COLOR_BG;
            if (y >= by0 && y < by1 && x >= bx0 && x < bx1) {
                const bool frame = (y < by0 + 2) || (y >= by1 - 2) || (x < bx0 + 2) || (x >= bx1 - 2);
                px = frame ? COLOR_FG : (x < fill_x1 ? COLOR_BAR : COLOR_BG);
            }
            line[x] = px;
        }
    }
    fb_sync(y0, CELL_H);
}
