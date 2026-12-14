/*
 * SPDX-FileCopyrightText: 2023-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include "bsp/esp-bsp.h"
#include "esp_brookesia.hpp"
#include "phone_common_net.hpp"
#include "phone_net.h"
#include "phone_locale.h"
#include "phone_fonts.h"
#include "phone_audio.h"
#include "phone_power.h"
#include "phone_storage.h"
#include "phone_lock.h"
#include "phone_wallpaper.h"
#include "phone_clock.h"
#include "phone_volume.h"
#include "phone_monitor.h"
#include "phone_sdlog.h"
#include "phone_crash.h"
#include "phone_quick.h"
#include "phone_cell.h"
#include "phone_boot_splash.h"
#include "phone_update.h"
#include "nvs_flash.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "boost/thread.hpp"
#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "ph.main"
#include "esp_lib_utils.h"

extern "C" const lv_image_dsc_t phone_icon_no_battery;

using namespace esp_brookesia;

constexpr int WIFI_ICON_SEARCHING = 4;  // added to the stock Wi-Fi icon: off 0, levels 1..3, searching 4
constexpr int BATTERY_ICON_ABSENT = 5;  // added to the stock battery icon: levels 0..3, charging 4, no battery 5
constexpr int CELL_ICON_ID = 1000;      // 4G signal on the status bar
constexpr int CELL_DATA_ICON_ID = 1001; // "4G" left of it while mobile data carries the traffic
extern "C" const lv_image_dsc_t phone_cell_nosim, phone_cell_bars0, phone_cell_bars1, phone_cell_bars2,
       phone_cell_bars3, phone_cell_bars4, phone_cell_4g;
using namespace esp_brookesia::gui;
using namespace esp_brookesia::systems::phone;

constexpr bool EXAMPLE_SHOW_MEM_INFO = false;

/* The launcher screen, whose background is the home wallpaper */
static lv_obj_t *s_home_screen;

/* Log levels of library TAGs, all in one place. Lines a library prints for every normal step
 * (each HLS segment, each codec open) bury the phone's own lines on the serial port and in the copy on the card. */
static void log_levels_init()
{
    static const struct {
        const char *tag;
        esp_log_level_t level;
    } levels[] = {
        /* GMF (radio): several lines per segment; "No more data" ends every HLS segment */
        {"ESP_GMF_TASK", ESP_LOG_WARN}, {"ESP_GMF_BLOCK", ESP_LOG_WARN}, {"ESP_GMF_PORT", ESP_LOG_WARN},
        {"NEW_DATA_BUS", ESP_LOG_WARN}, {"ESP_GMF_POOL", ESP_LOG_WARN}, {"ESP_GMF_EL", ESP_LOG_WARN},
        {"ESP_ES_PARSER", ESP_LOG_WARN}, {"AUD_SIMP_PLAYER", ESP_LOG_WARN}, {"HLS_Playlist", ESP_LOG_WARN},
        {"esp-x509-crt-bundle", ESP_LOG_WARN}, {"ESP_GMF_ADEC", ESP_LOG_WARN}, {"HTTP_CLIENT", ESP_LOG_WARN},
        {"ESP_GMF_HTTP", ESP_LOG_ERROR},
        {"HLS_IO", ESP_LOG_WARN},               /* "Reload <url>" for every segment */
        {"ESP_GMF_ASMP_DEC", ESP_LOG_ERROR},    /* "Not enough memory for out": it grows its buffer */
        /* guesses the codec from the URL extension and fails on every HLS stream; its only log line */
        {"ESP_GMF_AUDIO_HELPER", ESP_LOG_NONE},
        /* registering the default decoders again (music app, then the player) only replaces them */
        {"AUD_SDEC_REG", ESP_LOG_ERROR},
        /* esp_codec_dev: three lines for every codec open */
        {"I2S_IF", ESP_LOG_WARN}, {"Adev_Codec", ESP_LOG_WARN},
        {"i2s_common", ESP_LOG_ERROR},          /* "dma frame num is adjusted" for every open */
        /* AFE fetch() waits while nothing is fed (the assistant is not speaking): "Ringbuffer of AFE is empty" every 100 ms */
        {"AFE", ESP_LOG_ERROR},
        /* Brookesia: one "Install success" block per app at every start */
        {"BS:Core", ESP_LOG_WARN},
    };
    for (const auto &l : levels) {
        esp_log_level_set(l.tag, l.level);
    }
}

/* LVGL lines through esp_log instead of printf: level, timestamp, level filter, and the copy on the card.
 * buf is "[Warn] func: message file:line\n" */
static void lvgl_log_cb(lv_log_level_t level, const char *buf)
{
    const char *p = strchr(buf, ']');
    p = p ? p + 1 : buf;
    while (*p == ' ') {
        p++;
    }
    int n = static_cast<int>(strlen(p));
    while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r')) {
        n--;
    }
    switch (level) {
    case LV_LOG_LEVEL_ERROR:
        ESP_LOGE("LVGL", "%.*s", n, p);
        break;
    case LV_LOG_LEVEL_WARN:
        ESP_LOGW("LVGL", "%.*s", n, p);
        break;
    case LV_LOG_LEVEL_TRACE:
        ESP_LOGD("LVGL", "%.*s", n, p);
        break;
    default:
        ESP_LOGI("LVGL", "%.*s", n, p);
        break;
    }
}

extern "C" void app_main(void)
{
    log_levels_init();
    ESP_UTILS_LOGI("ESP32-P4 phone, firmware %s", esp_app_get_description()->version);
    /* count this boot; a crash loop goes to the updater (OTA) */
    phone_update_boot_early();

    /* NVS holds the settings app preferences (language, time zone, brightness, saved Wi-Fi) */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    phone_locale_init();
    /* SNTP / manual time / 12-24 h (SNTP itself starts when a link gets an IP) */
    phone_clock_init();
    /* Settings > Debug: copy of the log on the memory card, from here on (kept in PSRAM until the card is mounted) */
    phone_sdlog_init();
    /* where the previous run crashed or hung (RTC memory), into that log */
    phone_crash_boot();
    phone_audio_set_volume(phone_pref_get("mute", 0) ? 0 : phone_pref_get("vol", 60));

    phone_common_net_boot();

    /* Start display (LVGL adapter + panel + touch) */
    ESP_UTILS_CHECK_NULL_EXIT(bsp_display_start(), "Start display failed");
    /* Frame tasks (camera, video, gallery, second screen) take the LVGL lock with a short timeout and skip a
     * frame when it is busy; the adapter logs each such timeout as an error. Its other lines are start-up ones. */
    esp_log_level_set("esp_lvgl:adapter", ESP_LOG_NONE);
    lv_log_register_print_cb(lvgl_log_cb);     /* after lv_init(), which clears it */
    /* Animated logo while the phone starts */
    if (bsp_display_lock(0)) {
        phone_boot_splash_show();
        bsp_display_unlock();
        /* the LVGL task draws the first frame before the backlight comes on, instead of the blank
         * frame buffer (lv_refr_now() here overflows the main task stack) */
        vTaskDelay(pdMS_TO_TICKS(80));
    }
    ESP_UTILS_CHECK_ERROR_EXIT(bsp_display_brightness_set(phone_pref_get("bri", 100)), "Turn on display backlight failed");

    /* Configure GUI lock */
    LvLock::registerCallbacks([](int timeout_ms) {
        if (timeout_ms < 0) {
            timeout_ms = 0;
        } else if (timeout_ms == 0) {
            timeout_ms = 1;
        }
        ESP_UTILS_CHECK_FALSE_RETURN(bsp_display_lock(timeout_ms), false, "Lock failed");

        return true;
    }, []() {
        bsp_display_unlock();

        return true;
    });

    /* Create a phone object */
    Phone *phone = new (std::nothrow) Phone();
    ESP_UTILS_CHECK_NULL_EXIT(phone, "Create phone failed");

    /* Try using a stylesheet that corresponds to the resolution */
    Stylesheet *stylesheet = nullptr;
    if ((BSP_LCD_H_RES == 480) && (BSP_LCD_V_RES == 800)) {
        stylesheet = new (std::nothrow) Stylesheet(STYLESHEET_480_800_DARK);
        ESP_UTILS_CHECK_NULL_EXIT(stylesheet, "Create stylesheet failed");
    }
    if (stylesheet) {
        /* The stock system fonts have no Vietnamese glyphs (app names, recents titles): swap the
         * sizes covered by the settings app fonts, which are the same typeface */
        auto &text = stylesheet->core.display.text;
        for (int i = 0; i < text.default_fonts_num; i++) {
            if (text.default_fonts[i].size_px >= 12 && text.default_fonts[i].size_px <= 28) {
                text.default_fonts[i].font_resource = phone_font_by_size(text.default_fonts[i].size_px);
            }
        }
        /* Wi-Fi icon: a 5th image, the full fan in the grey of the unlit 4G bars (white at 0x50 over the 0x38393A bar), for "on but not connected"
         * (connecting, or no saved network in range); "off" keeps the stock crossed icon */
        auto &wifi_icon = stylesheet->display.status_bar.data.wifi.icon_data.icon;
        if (wifi_icon.image_num == 4) {
            wifi_icon.images[WIFI_ICON_SEARCHING] = gui::StyleImage::IMAGE_RECOLOR(wifi_icon.images[3].resource, 0x767778);
            wifi_icon.image_num = 5;
        }
        /* Battery icon: a 6th image, the empty battery slashed, grey like the searching Wi-Fi, when the board runs
         * without a battery (from USB) */
        auto &bat_icon = stylesheet->display.status_bar.data.battery.icon_data.icon;
        if (bat_icon.image_num == 5) {
            bat_icon.images[BATTERY_ICON_ABSENT] = gui::StyleImage::IMAGE_RECOLOR(&phone_icon_no_battery, 0x767778);
            bat_icon.image_num = 6;
        }
        /* Navigation (Settings > System): the three-key bar shown by a swipe up, without the bottom hint bar; or
         * gestures: back from the left / right edge, home and recents from the bottom edge, with their hint bars */
        auto &gesture = stylesheet->manager.gesture;
        using IndicatorBar = Gesture::IndicatorBarType;
        const bool keys = phone_nav_bar();
        gesture.flags.enable_indicator_bars[static_cast<int>(IndicatorBar::LEFT)] = keys ? 0 : 1;
        gesture.flags.enable_indicator_bars[static_cast<int>(IndicatorBar::RIGHT)] = keys ? 0 : 1;
        gesture.flags.enable_indicator_bars[static_cast<int>(IndicatorBar::BOTTOM)] = keys ? 0 : 1;
        stylesheet->manager.flags.enable_gesture_navigation_back = keys ? 0 : 1;
        if (!keys) {
            /* back needs 100 px across instead of 50 (the edge bar grows with it), so a short edge touch does not close a page */
            gesture.threshold.direction_horizon = 100;
        }
        /* the launcher too shows the three keys on a swipe up (the stylesheet hides them there: recents by gesture) */
        stylesheet->display.navigation_bar.visual_mode = keys ? NavigationBar::VisualMode::SHOW_FLEX :
                                                        NavigationBar::VisualMode::HIDE;
        ESP_UTILS_LOGI("Navigation: %s", keys ? "three keys" : "gestures");
        ESP_UTILS_LOGI("Using stylesheet (%s)", stylesheet->core.name);
        ESP_UTILS_CHECK_FALSE_EXIT(phone->addStylesheet(stylesheet), "Add stylesheet failed");
        ESP_UTILS_CHECK_FALSE_EXIT(phone->activateStylesheet(stylesheet), "Activate stylesheet failed");
        delete stylesheet;
    }

    {
        // When operating on non-GUI tasks, should acquire a lock before operating on LVGL
        LvLockGuard gui_guard;

        /* Begin the phone */
        ESP_UTILS_CHECK_FALSE_EXIT(phone->begin(), "Begin failed");
        /* Brookesia has put its own system layer in place: the splash moves onto it */
        phone_boot_splash_raise();
        // assert(phone->getDisplay().showContainerBorder() && "Show container border failed");

        /* Init and install apps from registry */
        std::vector<systems::base::Manager::RegistryAppInfo> inited_apps;
        ESP_UTILS_CHECK_FALSE_EXIT(phone->initAppFromRegistry(inited_apps), "Init app registry failed");
        ESP_UTILS_CHECK_FALSE_EXIT(phone->installAppFromRegistry(inited_apps), "Install app registry failed");

        /* Wi-Fi service: brings the ESP32-C5 up in the background and reconnects to saved networks */
        phone_net_start();
        /* Battery polling and power key (AXP2101) */
        phone_power_start();
        /* 4G modem (ML307C, from the battery) when 4G was left on */
        phone_cell_start();
        /* microSD card in the background (never formatted) */
        phone_storage_start();
        /* Home wallpaper: the chosen picture (480x800, phone_wallpaper) replaces the stylesheet one once it is
         * ready, and again whenever it changes; called with the LVGL lock held */
        s_home_screen = phone->getDisplay().getMainScreenObject();
        phone_wallpaper_on_change([](phone_wall_target_t t) {
            const lv_image_dsc_t *img = t == PHONE_WALL_HOME ? phone_wallpaper_image(PHONE_WALL_HOME) : nullptr;
            if (img && s_home_screen) {
                lv_obj_set_style_bg_image_src(s_home_screen, img, 0);
                lv_obj_invalidate(s_home_screen);
            }
        });
        /* Dim / lock screen / screen off on inactivity and on the power key (starts phone_wallpaper too) */
        phone_lock_start();
        /* BOOT / IO0 as volume up / down */
        phone_volume_start();
        /* CPU / RAM monitor over every screen when turned on in Settings > Debug */
        phone_monitor_init();
        /* Quick settings: pull down from the top edge */
        phone_quick_start(phone);
        /* 4G signal on the status bar, before the Wi-Fi icon; hidden while 4G is off */
        {
            static const systems::phone::StatusBarIcon::Data cell_icon = {
                .size = gui::StyleSize::SQUARE(24),
                .icon = {
                    .image_num = 6,
                    .images = {
                        gui::StyleImage::IMAGE_RECOLOR_WHITE(&phone_cell_nosim),
                        gui::StyleImage::IMAGE_RECOLOR_WHITE(&phone_cell_bars0),
                        gui::StyleImage::IMAGE_RECOLOR_WHITE(&phone_cell_bars1),
                        gui::StyleImage::IMAGE_RECOLOR_WHITE(&phone_cell_bars2),
                        gui::StyleImage::IMAGE_RECOLOR_WHITE(&phone_cell_bars3),
                        gui::StyleImage::IMAGE_RECOLOR_WHITE(&phone_cell_bars4),
                    },
                },
            };
            static const systems::phone::StatusBarIcon::Data data_icon = {
                .size = gui::StyleSize::RECT(phone_cell_4g.header.w, 24),
                .icon = {
                    .image_num = 1,
                    .images = {
                        gui::StyleImage::IMAGE_RECOLOR_WHITE(&phone_cell_4g),
                    },
                },
            };
            auto *bar = phone->getDisplay().getStatusBar();
            if (bar->addIcon(cell_icon, 1, CELL_ICON_ID)) {
                bar->moveIcon(CELL_ICON_ID, 0);
                bar->setIconState(CELL_ICON_ID, -1);
            }
            if (bar->addIcon(data_icon, 1, CELL_DATA_ICON_ID)) {
                bar->moveIcon(CELL_DATA_ICON_ID, 0);    /* "4G" | bars | Wi-Fi */
                bar->setIconState(CELL_DATA_ICON_ID, -1);
            }
        }
        /* Everything is up: the splash fades out after its animation */
        phone_boot_splash_ready();
        /* launcher is up: the 60 s timer that confirms a new image starts */
        phone_update_boot_ui_ready();

        /* Create a timer to update the clock and the Wi-Fi icon */
        lv_timer_create([](lv_timer_t *t) {
            static int s_wifi = -1;
            time_t now;
            struct tm timeinfo;
            Phone *phone = (Phone *)t->user_data;

            ESP_UTILS_CHECK_NULL_EXIT(phone, "Invalid phone");

            time(&now);
            localtime_r(&now, &timeinfo);

            /* 12/24 h (Settings > Date & time): the bar redraws the hour only when it changes, so a new format
             * is drawn by passing another hour first */
            static int s_12h = -1;
            const int h12 = phone_clock_is_12h() ? 1 : 0;
            if (h12 != s_12h) {
                s_12h = h12;
                phone->getDisplay().getStatusBar()->setClockFormat(
                    h12 ? systems::phone::StatusBar::ClockFormat::FORMAT_12H : systems::phone::StatusBar::ClockFormat::FORMAT_24H);
                phone->getDisplay().getStatusBar()->setClock((timeinfo.tm_hour + 1) % 24, timeinfo.tm_min);
            }
            ESP_UTILS_CHECK_FALSE_EXIT(
                phone->getDisplay().getStatusBar()->setClock(timeinfo.tm_hour, timeinfo.tm_min),
                "Refresh status bar failed"
            );

            phone_net_status_t st = {};
            phone_net_get_status(&st);
            int wifi = 0;
            if (st.wifi_connected) {
                wifi = st.rssi >= -60 ? 3 : (st.rssi >= -72 ? 2 : 1);
            } else if (phone_net_is_enabled()) {
                wifi = WIFI_ICON_SEARCHING;
            }
            if (wifi != s_wifi) {
                s_wifi = wifi;
                phone->getDisplay().getStatusBar()->setWifiIconState(wifi);
            }

            /* 4G: hidden when off, a cross without SIM or answer, dim bars without service, then 1 to 4 bars */
            static int s_cell = -2;
            bool data_up = false;
            const int cell = phone_cell_icon_level(&data_up);
            if (cell != s_cell) {
                s_cell = cell;
                phone->getDisplay().getStatusBar()->setIconState(CELL_ICON_ID, cell);
            }
            /* "4G" while mobile data carries the traffic */
            static int s_cell_data = -2;
            const int cell_data = data_up ? 0 : -1;
            if (cell_data != s_cell_data) {
                s_cell_data = cell_data;
                phone->getDisplay().getStatusBar()->setIconState(CELL_DATA_ICON_ID, cell_data);
            }

            static int s_bat = -2;
            static bool s_chg;
            bsp_battery_info_t b;
            if (phone_power_get_battery(&b)) {
                auto *bar = phone->getDisplay().getStatusBar();
                int pct = b.state == BSP_BATTERY_ABSENT ? -1 : b.percent;
                bool chg = b.state == BSP_BATTERY_CHARGING;
                if (pct != s_bat || chg != s_chg) {
                    if (pct < 0) {
                        /* no battery: the slashed icon, no percent */
                        bar->showBatteryIcon();
                        bar->hideBatteryPercent();
                        bar->setBatteryIconState(BATTERY_ICON_ABSENT);
                    } else {
                        if (s_bat < 0) {
                            bar->showBatteryIcon();
                            bar->showBatteryPercent();
                        }
                        bar->setBatteryPercent(chg, pct);
                    }
                    s_bat = pct;
                    s_chg = chg;
                }
            }
        }, 1000, phone);
    }

    if constexpr (EXAMPLE_SHOW_MEM_INFO) {
        esp_utils::thread_config_guard thread_config({
            .name = "mem_info",
            .stack_size = 4096,
        });
        boost::thread([ = ]() {
            char buffer[128];    /* Make sure buffer is enough for `sprintf` */
            size_t internal_free = 0;
            size_t internal_total = 0;
            size_t external_free = 0;
            size_t external_total = 0;

            while (1) {
                internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                internal_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
                external_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
                external_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
                sprintf(buffer,
                        "\t           Biggest /     Free /    Total\n"
                        "\t  SRAM : [%8d / %8d / %8d]\n"
                        "\t PSRAM : [%8d / %8d / %8d]",
                        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), internal_free, internal_total,
                        heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM), external_free, external_total);
                ESP_UTILS_LOGI("\n%s", buffer);

                {
                    LvLockGuard gui_guard;
                    ESP_UTILS_CHECK_FALSE_EXIT(
                        phone->getDisplay().getRecentsScreen()->setMemoryLabel(
                            internal_free / 1024, internal_total / 1024, external_free / 1024, external_total / 1024
                        ), "Set memory label failed"
                    );
                }

                boost::this_thread::sleep_for(boost::chrono::seconds(5));
            }
        }).detach();
    }
}
