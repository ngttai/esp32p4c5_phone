#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_chip_info.h"
#include "esp_app_desc.h"
#include "esp_hosted_host_fw_ver.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "esp_brookesia.hpp"
#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "ph.settings"
#include "esp_lib_utils.h"
#include "phone_fonts.h"
#include "phone_keyboard.h"
#include "phone_net.h"
#include "phone_power.h"
#include "phone_locale.h"
#include "phone_audio.h"
#include "phone_storage.h"
#include "phone_monitor.h"
#include "phone_sdlog.h"
#include "phone_speedtest.h"
#include "phone_membench.h"
#include "phone_sdbench.h"
#include "phone_celltest.h"
#include "phone_cell.h"
#include "phone_update.h"
#include "esp_flash.h"
#include "esp_psram.h"
#include "phone_lock.h"
#include "phone_wall_picker.h"
#include "phone_clock.h"
#include "phone_clock_fmt.h"
#include "phone_wallpaper.h"

/* "def:0" before its picture is built (wallpaper page previews) */
LV_IMAGE_DECLARE(esp_brookesia_image_middle_wallpaper_dark_480_480);
#include "phone_app_settings.hpp"

#define APP_NAME "Cài đặt"
#define TAG "ph.settings"
#define T(vi, en) phone_tr(vi, en)

extern "C" const lv_image_dsc_t phone_settings_icon;

using namespace esp_brookesia::systems;

namespace {

enum Page {
    PAGE_MAIN,
    PAGE_WIFI,
    PAGE_PASS,
    PAGE_DISPLAY,
    PAGE_SOUND,
    PAGE_LANG,
    PAGE_TZ,
    PAGE_POWER,
    PAGE_ABOUT,
    PAGE_SPEED,
    PAGE_MEM,
    PAGE_CELL,
    PAGE_CELLULAR,
    PAGE_NAV,
    PAGE_UPDATE,
    PAGE_WALL,
    PAGE_WALL_PICK,
    PAGE_DATETIME,
    PAGE_SETTIME,
    PAGE_COUNT,
};

enum WifiState {
    WIFI_IDLE,
    WIFI_CONNECTING,
    WIFI_CONNECTED,
    WIFI_FAILED,
};

constexpr uint32_t COLOR_BG = 0x101418;
constexpr uint32_t COLOR_ROW = 0x1E252C;
constexpr uint32_t COLOR_ACCENT = 0x2F80ED;
constexpr uint32_t COLOR_TEXT = 0xFFFFFF;
constexpr uint32_t COLOR_SUB = 0x9AA5B1;
constexpr int NAV_STRIP_H = 36;     // bottom strip where the swipe-up for the navigation bar starts

lv_obj_t *s_pages[PAGE_COUNT];
int s_cur_page = PAGE_MAIN;

lv_obj_t *s_wifi_status;
lv_obj_t *s_wifi_list;
lv_obj_t *s_wifi_body;
lv_obj_t *s_wifi_list_cap;
lv_obj_t *s_pass_title;
lv_obj_t *s_pass_ta;
lv_obj_t *s_about_vals[5];
lv_obj_t *s_c5_ver_val;
lv_obj_t *s_sd_val;
lv_obj_t *s_to_check[8];
lv_obj_t *s_batt_vals[6];
lv_obj_t *s_nav_check[2];       // System > Navigation: three keys, gestures
lv_obj_t *s_nav_val;            // value of the Navigation row on the main page
lv_obj_t *s_bri_val;
lv_obj_t *s_bri_slider;
lv_obj_t *s_vol_val;
lv_obj_t *s_vol_slider;
lv_obj_t *s_mute_sw;
bool s_muted;
lv_obj_t *s_wifi_sw;
bool s_wifi_on = true;
bool s_open_wifi;          // show the Wi-Fi page on the next run or resume
bool s_open_cell;          // show the Mobile network page on the next run or resume
lv_obj_t *s_kb;

bool s_wifi_inited;
std::atomic<int> s_wifi_state{WIFI_IDLE};
std::atomic<bool> s_scan_done{false};
lv_obj_t *s_scan_icon = nullptr;

void scan_spin_exec(void *obj, int32_t v)
{
    lv_obj_set_style_transform_rotation(static_cast<lv_obj_t *>(obj), v, 0);
}

void scan_spin_start()
{
    if (!s_scan_icon) {
        return;
    }
    lv_obj_update_layout(s_scan_icon);
    lv_obj_set_style_transform_pivot_x(s_scan_icon, lv_obj_get_width(s_scan_icon) / 2, 0);
    lv_obj_set_style_transform_pivot_y(s_scan_icon, lv_obj_get_height(s_scan_icon) / 2, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_scan_icon);
    lv_anim_set_exec_cb(&a, scan_spin_exec);
    lv_anim_set_values(&a, 0, 3600);
    lv_anim_set_duration(&a, 900);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
}

void scan_spin_stop()
{
    if (!s_scan_icon) {
        return;
    }
    lv_anim_delete(s_scan_icon, scan_spin_exec);
    lv_obj_set_style_transform_rotation(s_scan_icon, 0, 0);
}
char s_ip[16];
char s_ssid[33];
std::vector<wifi_ap_record_t> s_aps;
char s_sel_ssid[33];
bool s_sel_open;
bool s_connect_requested = false;

void wifi_event_cb(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_SCAN_DONE) {
            s_scan_done = true;
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            s_wifi_state = (s_wifi_state == WIFI_CONNECTING && s_connect_requested) ? WIFI_FAILED : WIFI_IDLE;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto *ev = static_cast<ip_event_got_ip_t *>(data);
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_wifi_state = WIFI_CONNECTED;
    }
}

void wifi_sync_state()
{
    phone_net_status_t st;
    phone_net_get_status(&st);
    strlcpy(s_ssid, st.ssid, sizeof(s_ssid));
    strlcpy(s_ip, st.ip, sizeof(s_ip));
    s_wifi_state = st.wifi_connected ? WIFI_CONNECTED : (st.wifi_connecting ? WIFI_CONNECTING : WIFI_IDLE);
}

void wifi_init_once()
{
    if (s_wifi_inited) {
        return;
    }
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_cb, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_cb, nullptr);
    s_wifi_inited = true;
}

void set_list_empty(bool empty)
{
    if (s_wifi_list) {
        lv_obj_set_height(s_wifi_list, empty ? 14 : LV_SIZE_CONTENT);
    }
}

void wifi_scan()
{
    if (!s_wifi_on) {
        return;
    }
    lv_obj_clean(s_wifi_list);
    set_list_empty(true);
    if (!phone_net_radio_on()) {
        lv_label_set_text(s_wifi_status, T("Wi-Fi đang khởi tạo…", "Wi-Fi is starting…"));
        return;
    }
    wifi_init_once();
    wifi_sync_state();
    if (esp_wifi_scan_start(nullptr, false) == ESP_OK) {
        scan_spin_start();
    }
}

void wifi_connect(const char *ssid, const char *pass)
{
    s_connect_requested = true;
    s_wifi_state = WIFI_CONNECTING;
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    phone_net_connect(ssid, pass);
}

bool is_connected_ssid(const char *ssid)
{
    return s_wifi_state.load() == WIFI_CONNECTED && strcmp(ssid, s_ssid) == 0;
}

void connect_saved(int idx)
{
    char ssid[33] = {};
    if (!phone_net_saved_at(idx, ssid, sizeof(ssid)) || is_connected_ssid(ssid)) {
        return;
    }
    s_connect_requested = true;
    s_wifi_state = WIFI_CONNECTING;
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    phone_net_connect_saved(idx);
}

lv_obj_t *s_eye_lbl = nullptr;
lv_obj_t *s_saved_caption = nullptr;
lv_obj_t *s_saved_card = nullptr;
lv_obj_t *s_saved_list = nullptr;
char s_saved_sig[256] = {};
lv_obj_t *s_confirm = nullptr;
int s_confirm_idx = -1;
bool s_pass_visible = false;

void set_pass_visible(bool visible)
{
    s_pass_visible = visible;
    lv_textarea_set_password_mode(s_pass_ta, !visible);
    lv_label_set_text(s_eye_lbl, visible ? LV_SYMBOL_EYE_CLOSE : LV_SYMBOL_EYE_OPEN);
}

void on_eye_toggle(lv_event_t *e)
{
    set_pass_visible(!s_pass_visible);
}

void on_kb_cancel(lv_event_t *e)
{
    lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
}

void on_pass_click(lv_event_t *e)
{
    lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
}

void secrets_hide();

void ensure_page(int page);
void upd_page_enter();

void wall_refresh();
void dt_refresh();
void settime_load();
void disp_wall_refresh();

void show_page(int page)
{
    if (page != PAGE_WALL_PICK) {
        phone_wall_picker_close();     // its thumbnails are freed as soon as it is left
    }
    ensure_page(page);
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (s_pages[i]) {
            if (i == page) {
                lv_obj_remove_flag(s_pages[i], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_pages[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
    if (s_kb) {
        if (page == PAGE_PASS) {
            phone_keyboard_reset(s_kb);
            lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
        }
    }
    s_cur_page = page;
    if (page == PAGE_UPDATE) {
        upd_page_enter();
    }
    if (page == PAGE_WALL) {
        wall_refresh();
    }
    if (page == PAGE_DATETIME) {
        dt_refresh();
    }
    if (page == PAGE_DISPLAY) {
        disp_wall_refresh();
    }
    if (page == PAGE_SETTIME) {
        settime_load();
    }
    secrets_hide();
    phone_cell_set_detail(page == PAGE_CELLULAR);
}

lv_obj_t *make_page(lv_obj_t *root, const char *title, int page)
{
    lv_obj_t *p = lv_obj_create(root);
    lv_obj_remove_style_all(p);
    lv_obj_set_size(p, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(p, 16, 0);
    lv_obj_set_style_pad_bottom(p, 16 + NAV_STRIP_H, 0);    /* the last row scrolls clear of the strip */
    lv_obj_set_style_pad_row(p, 12, 0);
    /* vertical scrolling with a thin bar on the right that shows while the page moves */
    lv_obj_set_scroll_dir(p, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(p, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_width(p, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(p, 2, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(p, lv_color_hex(COLOR_TEXT), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(p, LV_OPA_40, LV_PART_SCROLLBAR);
    lv_obj_set_style_pad_right(p, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_pad_ver(p, 8, LV_PART_SCROLLBAR);
    lv_obj_add_flag(p, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *t = lv_label_create(p);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_font(t, phone_font_by_size(28), 0);
    lv_obj_set_style_text_color(t, lv_color_hex(COLOR_TEXT), 0);
    s_pages[page] = p;
    return p;
}

lv_obj_t *make_row(lv_obj_t *parent, const char *text, const char *sub, lv_event_cb_t cb, void *user)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 64);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(COLOR_ROW), 0);
    lv_obj_set_style_radius(row, 14, 0);
    lv_obj_set_style_pad_hor(row, 16, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_TEXT), 0);
    if (sub) {
        lv_obj_t *r = lv_label_create(row);
        lv_label_set_text(r, sub);
        lv_obj_set_style_text_color(r, lv_color_hex(COLOR_SUB), 0);
    }
    if (cb) {
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(row, lv_color_hex(COLOR_ACCENT), LV_STATE_PRESSED);
        lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user);
    }
    return row;
}

lv_obj_t *make_text(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_width(l, LV_PCT(100));
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    return l;
}

void on_open_page(lv_event_t *e);

lv_obj_t *make_card(lv_obj_t *parent)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_width(card, LV_PCT(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(COLOR_ROW), 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_clip_corner(card, true, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    return card;
}

lv_obj_t *make_caption(lv_obj_t *parent, const char *caption)
{
    lv_obj_t *cap = lv_label_create(parent);
    lv_label_set_text(cap, caption);
    lv_obj_set_style_text_color(cap, lv_color_hex(COLOR_SUB), 0);
    lv_obj_set_style_pad_left(cap, 12, 0);
    lv_obj_set_style_margin_top(cap, 8, 0);
    return cap;
}

lv_obj_t *make_group(lv_obj_t *parent, const char *caption)
{
    make_caption(parent, caption);
    return make_card(parent);
}

lv_obj_t *grouped_row(lv_obj_t *card, const char *text, lv_event_cb_t cb, void *user)
{
    lv_obj_t *row = make_row(card, text, nullptr, cb, user);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(COLOR_BG), 0);
    return row;
}

const char kIconInfo[] = "@info";
const char kIconGlobe[] = "@globe";
const char kIconBug[] = "@bug";
const char kIconChart[] = "@chart";
const char kIconClock[] = "@clock";

lv_obj_t *glyph_part(lv_obj_t *parent, int x, int y, int w, int h, int radius, int border, bool fill)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, radius, 0);
    if (fill) {
        lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(o, lv_color_hex(COLOR_TEXT), 0);
    } else {
        lv_obj_set_style_border_width(o, border, 0);
        lv_obj_set_style_border_color(o, lv_color_hex(COLOR_TEXT), 0);
    }
    return o;
}

void draw_info_glyph(lv_obj_t *tile)
{
    glyph_part(tile, 6, 6, 32, 32, LV_RADIUS_CIRCLE, 3, false);
    glyph_part(tile, 19, 11, 4, 4, 2, 0, true);
    glyph_part(tile, 19, 18, 4, 12, 2, 0, true);
}

void draw_globe_glyph(lv_obj_t *tile)
{
    glyph_part(tile, 7, 7, 30, 30, LV_RADIUS_CIRCLE, 2, false);
    glyph_part(tile, 16, 7, 12, 30, LV_RADIUS_CIRCLE, 2, false);
    glyph_part(tile, 7, 21, 30, 2, 0, 0, true);
}

/* A bug: head, body with a split down the back, three legs a side, two antennae */
void draw_bug_glyph(lv_obj_t *tile, uint32_t tile_color)
{
    glyph_part(tile, 17, 9, 10, 8, LV_RADIUS_CIRCLE, 0, true);          // head
    glyph_part(tile, 14, 15, 16, 21, LV_RADIUS_CIRCLE, 0, true);        // body
    lv_obj_t *split = glyph_part(tile, 21, 18, 2, 16, 0, 0, true);
    lv_obj_set_style_bg_color(split, lv_color_hex(tile_color), 0);
    for (int y : {18, 24, 30}) {
        glyph_part(tile, 8, y, 7, 2, 1, 0, true);
        glyph_part(tile, 29, y, 7, 2, 1, 0, true);
    }
    glyph_part(tile, 15, 5, 2, 6, 1, 0, true);                          // antennae
    glyph_part(tile, 27, 5, 2, 6, 1, 0, true);
}

/* Three bars of a chart, for the system monitor */
void draw_chart_glyph(lv_obj_t *tile)
{
    glyph_part(tile, 9, 24, 7, 12, 2, 0, true);
    glyph_part(tile, 18, 12, 7, 24, 2, 0, true);
    glyph_part(tile, 28, 19, 7, 17, 2, 0, true);
}

/* A clock face, hands at twelve and three */
void draw_clock_glyph(lv_obj_t *tile)
{
    glyph_part(tile, 7, 7, 30, 30, LV_RADIUS_CIRCLE, 3, false);
    glyph_part(tile, 21, 12, 3, 11, 1, 0, true);
    glyph_part(tile, 21, 21, 9, 3, 1, 0, true);
}

/* Moves the label of a grouped row next to a colored icon tile on the left */
void add_tile(lv_obj_t *row, const char *symbol, uint32_t tile_color)
{
    lv_obj_t *label = lv_obj_get_child(row, 0);
    lv_obj_t *left = lv_obj_create(row);
    lv_obj_remove_style_all(left);
    lv_obj_set_size(left, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_remove_flag(left, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(left, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(left, 14, 0);
    lv_obj_set_parent(label, left);
    lv_obj_t *tile = lv_obj_create(left);
    lv_obj_remove_style_all(tile);
    lv_obj_set_size(tile, 44, 44);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(tile, lv_color_hex(tile_color), 0);
    lv_obj_set_style_radius(tile, 12, 0);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_CLICKABLE);
    if (strcmp(symbol, kIconInfo) == 0) {
        draw_info_glyph(tile);
    } else if (strcmp(symbol, kIconGlobe) == 0) {
        draw_globe_glyph(tile);
    } else if (strcmp(symbol, kIconBug) == 0) {
        draw_bug_glyph(tile, tile_color);
    } else if (strcmp(symbol, kIconChart) == 0) {
        draw_chart_glyph(tile);
    } else if (strcmp(symbol, kIconClock) == 0) {
        draw_clock_glyph(tile);
    } else {
        lv_obj_t *ic = lv_label_create(tile);
        lv_label_set_text(ic, symbol);
        lv_obj_set_style_text_color(ic, lv_color_hex(COLOR_TEXT), 0);
        lv_obj_center(ic);
    }
    lv_obj_move_to_index(tile, 0);
    lv_obj_move_to_index(left, 0);
}

const char *nav_mode_name()
{
    return phone_nav_bar() ? phone_tr("3 phím", "Three keys") : phone_tr("Cử chỉ", "Gestures");
}

lv_obj_t *group_row(lv_obj_t *card, const char *symbol, uint32_t tile_color, const char *text, const char *value, int page)
{
    lv_obj_t *row = grouped_row(card, text, on_open_page, reinterpret_cast<void *>(static_cast<intptr_t>(page)));
    add_tile(row, symbol, tile_color);
    lv_obj_t *r = lv_label_create(row);
    lv_label_set_text_fmt(r, "%s  " LV_SYMBOL_RIGHT, value ? value : "");
    lv_obj_set_style_text_color(r, lv_color_hex(COLOR_SUB), 0);
    return r;
}

lv_obj_t *kv_row(lv_obj_t *card, const char *key)
{
    lv_obj_t *row = grouped_row(card, key, nullptr, nullptr);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *v = lv_label_create(row);
    lv_obj_set_style_text_color(v, lv_color_hex(COLOR_SUB), 0);
    return v;
}

/* IMEI, ICCID, IMSI and MAC: only the last 4 characters shown ("•••• 5842"), a tap on the row shows the whole
 * value until the page is left. The bullet comes from the Montserrat fallback (LV_SYMBOL_BULLET). */
enum Secret { SEC_IMEI, SEC_ICCID, SEC_IMSI, SEC_MAC, SEC_COUNT };
struct SecretRow {
    lv_obj_t *label;
    char value[48];
    bool shown;
};
SecretRow s_secrets[SEC_COUNT];

void secret_render(SecretRow &r)
{
    if (!r.label) {
        return;
    }
    const size_t n = strlen(r.value);
    char buf[64];
    if (r.shown || n <= 4) {
        strlcpy(buf, n ? r.value : "--", sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), LV_SYMBOL_BULLET LV_SYMBOL_BULLET LV_SYMBOL_BULLET LV_SYMBOL_BULLET " %s",
                 r.value + n - 4);
    }
    if (strcmp(lv_label_get_text(r.label), buf) != 0) {
        lv_label_set_text(r.label, buf);
    }
}

void secret_set(Secret id, const char *value)
{
    SecretRow &r = s_secrets[id];
    if (strcmp(r.value, value) != 0) {
        strlcpy(r.value, value, sizeof(r.value));
    }
    secret_render(r);
}

/* hidden again (on leaving a page) */
void secrets_hide()
{
    for (auto &r : s_secrets) {
        r.shown = false;
        secret_render(r);
    }
}

void secret_attach(Secret id, lv_obj_t *label)
{
    s_secrets[id] = {};
    s_secrets[id].label = label;
    lv_obj_t *row = lv_obj_get_parent(label);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, [](lv_event_t *e) {
        SecretRow &r = s_secrets[reinterpret_cast<intptr_t>(lv_event_get_user_data(e))];
        r.shown = !r.shown;
        secret_render(r);
    }, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<intptr_t>(id)));
    secret_render(s_secrets[id]);
}

lv_obj_t *switch_row(lv_obj_t *card, const char *text, bool on, lv_event_cb_t cb)
{
    lv_obj_t *row = grouped_row(card, text, nullptr, nullptr);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *sw = lv_switch_create(row);
    lv_obj_set_style_bg_color(sw, lv_color_hex(COLOR_ACCENT), static_cast<lv_style_selector_t>(LV_PART_INDICATOR) | static_cast<lv_style_selector_t>(LV_STATE_CHECKED));
    /* disabled while on: grey instead of the accent, so a choice that waits for something still shows */
    lv_obj_set_style_bg_color(sw, lv_color_hex(0x5A5A5E), static_cast<lv_style_selector_t>(LV_PART_INDICATOR) |
                              static_cast<lv_style_selector_t>(LV_STATE_CHECKED) | static_cast<lv_style_selector_t>(LV_STATE_DISABLED));
    if (on) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, nullptr);
    return sw;
}

void group_end(lv_obj_t *card)
{
    uint32_t n = lv_obj_get_child_count(card);
    if (n) {
        lv_obj_set_style_border_width(lv_obj_get_child(card, n - 1), 0, 0);
    }
}

void stop_auto_connect()
{
    /* The app's own state is stale until the Wi-Fi page has been open: ask the service first,
     * otherwise an established link would be dropped here */
    wifi_sync_state();
    if (s_wifi_state.load() == WIFI_CONNECTED) {
        return;
    }
    s_connect_requested = false;
    s_wifi_state = WIFI_IDLE;
    phone_net_pause_auto();     /* only the attempt: Wi-Fi stays on (phone_net_disconnect() is the switch) */
}

void refresh_wifi_status();

void refresh_wifi_status();

void close_confirm()
{
    if (s_confirm) {
        lv_obj_delete(s_confirm);
        s_confirm = nullptr;
    }
}

void forget_ssid_now(const char *ssid)
{
    auto st = s_wifi_state.load();
    bool active = (st == WIFI_CONNECTED || st == WIFI_CONNECTING) && strcmp(ssid, s_ssid) == 0;
    phone_net_forget_ssid(ssid);
    if (active) {
        s_connect_requested = false;
        s_wifi_state = WIFI_IDLE;
        s_ssid[0] = '\0';
    }
    refresh_wifi_status();
}

void on_confirm_cancel(lv_event_t *e)
{
    close_confirm();
}

void on_confirm_ok(lv_event_t *e)
{
    char ssid[33] = {};
    if (s_confirm_idx >= 0 && phone_net_saved_at(s_confirm_idx, ssid, sizeof(ssid))) {
        forget_ssid_now(ssid);
    }
    close_confirm();
}

lv_obj_t *make_menu_btn(lv_obj_t *parent, const char *text, uint32_t bg, uint32_t color, lv_event_cb_t cb);

void show_forget_confirm(int idx)
{
    close_confirm();
    s_confirm_idx = idx;
    char ssid[33] = {};
    if (!phone_net_saved_at(idx, ssid, sizeof(ssid))) {
        return;
    }

    s_confirm = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_confirm);
    lv_obj_set_style_text_font(s_confirm, phone_font_by_size(20), 0);
    lv_obj_set_size(s_confirm, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_confirm, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_confirm, LV_OPA_60, 0);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *box = lv_obj_create(s_confirm);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, LV_PCT(88));
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(box, lv_color_hex(COLOR_ROW), 0);
    lv_obj_set_style_radius(box, 28, 0);
    lv_obj_set_style_pad_all(box, 24, 0);
    lv_obj_set_style_pad_row(box, 14, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(box);

    lv_obj_t *title = lv_label_create(box);
    lv_label_set_text(title, T("Quên mạng này?", "Forget this network?"));
    lv_obj_set_style_text_font(title, phone_font_by_size(24), 0);
    lv_obj_set_style_text_color(title, lv_color_hex(COLOR_TEXT), 0);

    lv_obj_t *name = lv_label_create(box);
    lv_obj_set_width(name, LV_PCT(100));
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_label_set_text(name, ssid);
    lv_obj_set_style_text_font(name, phone_font_by_size(20), 0);
    lv_obj_set_style_text_color(name, lv_color_hex(COLOR_SUB), 0);

    make_menu_btn(box, T("Quên mạng", "Forget network"), 0x2A333C, 0xFF453A, on_confirm_ok);
    make_menu_btn(box, T("Hủy", "Cancel"), 0x2A333C, COLOR_SUB, on_confirm_cancel);
}

void on_menu_connect(lv_event_t *e)
{
    int idx = s_confirm_idx;
    close_confirm();
    connect_saved(idx);
}

void on_menu_forget(lv_event_t *e)
{
    show_forget_confirm(s_confirm_idx);
}

lv_obj_t *make_menu_btn(lv_obj_t *parent, const char *text, uint32_t bg, uint32_t color, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, LV_PCT(100), 56);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(btn, 28, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x3A444E), LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), LV_STATE_FOCUSED);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), LV_STATE_CHECKED);
    lv_obj_set_style_outline_width(btn, 0, 0);
    lv_obj_set_style_outline_width(btn, 0, LV_STATE_FOCUSED | LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_center(l);
    return btn;
}

void show_saved_menu(int idx)
{
    close_confirm();
    s_confirm_idx = idx;
    char ssid[33] = {};
    if (!phone_net_saved_at(idx, ssid, sizeof(ssid))) {
        return;
    }

    s_confirm = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_confirm);
    lv_obj_set_style_text_font(s_confirm, phone_font_by_size(20), 0);
    lv_obj_set_size(s_confirm, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_confirm, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_confirm, LV_OPA_60, 0);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *box = lv_obj_create(s_confirm);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, LV_PCT(88));
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(box, lv_color_hex(COLOR_ROW), 0);
    lv_obj_set_style_radius(box, 28, 0);
    lv_obj_set_style_pad_all(box, 24, 0);
    lv_obj_set_style_pad_row(box, 14, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(box);

    lv_obj_t *name = lv_label_create(box);
    lv_obj_set_width(name, LV_PCT(100));
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_label_set_text(name, ssid);
    lv_obj_set_style_text_font(name, phone_font_by_size(20), 0);
    lv_obj_set_style_text_color(name, lv_color_hex(COLOR_SUB), 0);

    lv_obj_t *conn = make_menu_btn(box, T("Kết nối", "Connect"), 0x2A333C, COLOR_TEXT, on_menu_connect);
    if (is_connected_ssid(ssid)) {
        lv_obj_remove_flag(conn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_opa(conn, LV_OPA_40, 0);
    }
    make_menu_btn(box, T("Quên mạng", "Forget network"), 0x2A333C, 0xFF453A, on_menu_forget);
    make_menu_btn(box, T("Hủy", "Cancel"), 0x2A333C, COLOR_SUB, on_confirm_cancel);
}

void on_saved_menu(lv_event_t *e)
{
    show_saved_menu(static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e))));
}

void on_saved_pick(lv_event_t *e);

void add_saved_row(const char *ssid, bool current, int idx)
{
    lv_obj_t *row = lv_obj_create(s_saved_list);
    lv_obj_remove_style_all(row);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(row, 16, 0);
    lv_obj_set_style_pad_right(row, 8, 0);
    lv_obj_set_style_pad_ver(row, 14, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(0x2A333C), 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(row);
    lv_obj_set_flex_grow(lbl, 1);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_label_set_text(lbl, ssid);
    lv_obj_set_style_text_color(lbl, lv_color_hex(current ? 0x34C759 : COLOR_SUB), 0);
    lv_obj_set_style_text_font(lbl, phone_font_by_size(20), 0);
    lv_obj_add_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(lbl, on_saved_pick, LV_EVENT_CLICKED,
                        reinterpret_cast<void *>(static_cast<intptr_t>(idx)));


    lv_obj_t *btn = lv_obj_create(row);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, 64, 48);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(btn, 24, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COLOR_ROW), LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, on_saved_menu, LV_EVENT_CLICKED,
                        reinterpret_cast<void *>(static_cast<intptr_t>(idx)));
    lv_obj_t *fl = lv_label_create(btn);
    lv_label_set_text(fl, LV_SYMBOL_SETTINGS);
    lv_obj_set_style_text_color(fl, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_center(fl);
}

void refresh_saved()
{
    int count = phone_net_saved_count();
    if (!s_wifi_on || !s_saved_list) {
        lv_obj_add_flag(s_saved_caption, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_saved_card, LV_OBJ_FLAG_HIDDEN);
        s_saved_sig[0] = '\0';
        return;
    }
    if (count < 0) {
        count = 0;
    }
    lv_obj_remove_flag(s_saved_caption, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_saved_card, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_height(s_saved_card, count > 0 ? LV_SIZE_CONTENT : 14);
    lv_obj_set_style_radius(s_saved_card, 8, 0);

    bool connected = s_wifi_state.load() == WIFI_CONNECTED;
    char sig[sizeof(s_saved_sig)] = {};
    for (int i = 0; i < count; i++) {
        char ssid[33] = {};
        if (!phone_net_saved_at(i, ssid, sizeof(ssid))) {
            continue;
        }
        bool current = connected && strcmp(ssid, s_ssid) == 0;
        size_t used = strlen(sig);
        snprintf(sig + used, sizeof(sig) - used, "%s%s%s;", ssid, current ? "*" : "", current ? s_ip : "");
    }
    if (strcmp(sig, s_saved_sig) == 0) {
        return;
    }
    strlcpy(s_saved_sig, sig, sizeof(s_saved_sig));
    lv_obj_clean(s_saved_list);
    for (int i = 0; i < count; i++) {
        char ssid[33] = {};
        if (!phone_net_saved_at(i, ssid, sizeof(ssid))) {
            continue;
        }
        add_saved_row(ssid, connected && strcmp(ssid, s_ssid) == 0, i);
    }
    uint32_t n = lv_obj_get_child_count(s_saved_list);
    if (n) {
        lv_obj_set_style_border_width(lv_obj_get_child(s_saved_list, n - 1), 0, 0);
    }
}

void on_open_page(lv_event_t *e)
{
    int page = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (page == PAGE_WIFI) {
        stop_auto_connect();
        wifi_scan();
    }
    show_page(page);
}

void on_scan(lv_event_t *e)
{
    stop_auto_connect();
    wifi_scan();
}

void on_pick_ap(lv_event_t *e)
{
    size_t idx = static_cast<size_t>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (idx >= s_aps.size()) {
        return;
    }
    const wifi_ap_record_t &ap = s_aps[idx];
    strlcpy(s_sel_ssid, reinterpret_cast<const char *>(ap.ssid), sizeof(s_sel_ssid));
    s_sel_open = (ap.authmode == WIFI_AUTH_OPEN);
    if (s_sel_open) {
        wifi_connect(s_sel_ssid, "");
        return;
    }
    ensure_page(PAGE_PASS);
    lv_label_set_text(s_pass_title, s_sel_ssid);
    lv_textarea_set_text(s_pass_ta, "");
    set_pass_visible(false);
    show_page(PAGE_PASS);
}

void on_pass_ready(lv_event_t *e)
{
    wifi_connect(s_sel_ssid, lv_textarea_get_text(s_pass_ta));
    show_page(PAGE_WIFI);
}

void on_saved_pick(lv_event_t *e)
{
    connect_saved(static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e))));
}

void on_power_pick(lv_event_t *e)
{
    phone_power_confirm(static_cast<phone_power_action_t>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e))));
}

void to_update_checks()
{
    int cur = phone_lock_timeout_get();
    for (int i = 0; i < phone_lock_timeout_count(); i++) {
        lv_label_set_text(s_to_check[i], i == cur ? LV_SYMBOL_OK : "");
    }
}

void on_timeout_pick(lv_event_t *e)
{
    phone_lock_timeout_set(static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e))));
    to_update_checks();
}

void on_brightness(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target_obj(e));
    bsp_display_brightness_set(v);
    if (s_bri_val) {
        lv_label_set_text_fmt(s_bri_val, "%d%%", v);
    }
}

void on_volume(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target_obj(e));
    if (s_muted) {
        s_muted = false;
        lv_obj_remove_state(s_mute_sw, LV_STATE_CHECKED);
        phone_pref_set("mute", 0);
    }
    phone_audio_set_volume(v);
    lv_label_set_text_fmt(s_vol_val, "%d%%", v);
}

void on_volume_done(lv_event_t *e)
{
    phone_pref_set("vol", lv_slider_get_value(lv_event_get_target_obj(e)));
    phone_audio_beep();
}

void on_mute_toggle(lv_event_t *e)
{
    s_muted = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
    phone_pref_set("mute", s_muted ? 1 : 0);
    if (s_muted) {
        phone_audio_set_volume(0);
        lv_slider_set_value(s_vol_slider, 0, LV_ANIM_ON);   /* the last volume stays in "vol" for unmuting */
        lv_label_set_text(s_vol_val, T("Tắt tiếng", "Muted"));
    } else {
        int v = phone_pref_get("vol", 60);
        phone_audio_set_volume(v);
        lv_slider_set_value(s_vol_slider, v, LV_ANIM_ON);
        lv_label_set_text_fmt(s_vol_val, "%d%%", v);
        phone_audio_beep();
    }
}

void refresh_wifi_status();

void on_wifi_toggle(lv_event_t *e)
{
    s_wifi_on = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
    if (s_wifi_body) {
        if (s_wifi_on) {
            lv_obj_remove_flag(s_wifi_body, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_wifi_body, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_wifi_on) {
        phone_net_set_enabled(true);
        s_wifi_state = WIFI_IDLE;
        wifi_scan();
    } else {
        phone_net_set_enabled(false);
        set_list_empty(true);
        s_wifi_state = WIFI_IDLE;
    }
    refresh_wifi_status();
}

void on_brightness_done(lv_event_t *e)
{
    phone_pref_set("bri", lv_slider_get_value(lv_event_get_target_obj(e)));
}

void refresh_wifi_list()
{
    /* Fetch every record (the C5 frees its list on this call), then keep the strongest 20 */
    uint16_t n = 0;
    if (phone_net_radio_on()) {     /* Wi-Fi switched off while the scan ran: the C5 has no list */
        esp_wifi_scan_get_ap_num(&n);
    }
    s_aps.assign(n, wifi_ap_record_t{});
    if (n == 0 || esp_wifi_scan_get_ap_records(&n, s_aps.data()) != ESP_OK) {
        n = 0;
    }
    s_aps.resize(n > 20 ? 20 : n);

    lv_obj_clean(s_wifi_list);
    for (size_t i = 0; i < s_aps.size(); i++) {
        char sub[24];
        snprintf(sub, sizeof(sub), "%d dBm", s_aps[i].rssi);
        const char *name = reinterpret_cast<const char *>(s_aps[i].ssid);
        lv_obj_t *row = grouped_row(s_wifi_list, name[0] ? name : T("(ẩn)", "(hidden)"), on_pick_ap, reinterpret_cast<void *>(i));
        lv_obj_t *r = lv_label_create(row);
        lv_label_set_text(r, sub);
        lv_obj_set_style_text_color(r, lv_color_hex(COLOR_SUB), 0);
    }
    if (!s_aps.empty()) {
        group_end(s_wifi_list);
    }
    set_list_empty(s_aps.empty());
}

void refresh_wifi_status()
{
    char buf[96];
    if (!s_wifi_on) {
        lv_label_set_text(s_wifi_status, T("Wi-Fi đã tắt", "Wi-Fi is off"));
        return;
    }
    // Follow the Wi-Fi service for auto connect/disconnect; a user connect in progress keeps its own state.
    if (s_wifi_state.load() != WIFI_CONNECTING) {
        phone_net_status_t st;
        phone_net_get_status(&st);
        if (st.wifi_connected) {
            strlcpy(s_ssid, st.ssid, sizeof(s_ssid));
            strlcpy(s_ip, st.ip, sizeof(s_ip));
            s_wifi_state = WIFI_CONNECTED;
        } else if (s_wifi_state.load() == WIFI_CONNECTED) {
            s_ssid[0] = '\0';
            s_ip[0] = '\0';
            s_wifi_state = WIFI_IDLE;
        }
    }
    switch (s_wifi_state.load()) {
    case WIFI_CONNECTING:
        snprintf(buf, sizeof(buf), "%s", T("Đang kết nối…", "Connecting…"));
        break;
    case WIFI_CONNECTED:
        snprintf(buf, sizeof(buf), "%s: %s  (%s)", T("Đã kết nối", "Connected"), s_ssid, s_ip);
        break;
    case WIFI_FAILED:
        snprintf(buf, sizeof(buf), "%s", T("Kết nối thất bại", "Connection failed"));
        break;
    default:
        snprintf(buf, sizeof(buf), "%s", T("Chưa kết nối", "Not connected"));
        break;
    }
    lv_label_set_text(s_wifi_status, buf);
}

/* One I2C address probe on the BSP bus; the bus is shared with touch, the driver serializes it. */
bool i2c_present(uint16_t addr)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    return bus && i2c_master_probe(bus, addr, 50) == ESP_OK;
}

void hw_row(lv_obj_t *card, const char *name, const char *chip, uint16_t addr)
{
    lv_obj_t *v = kv_row(card, name);
    char buf[48];
    if (addr) {
        snprintf(buf, sizeof(buf), "%s  %s", chip, i2c_present(addr) ? LV_SYMBOL_OK : T("không thấy", "not found"));
    } else {
        snprintf(buf, sizeof(buf), "%s", chip);
    }
    lv_label_set_text(v, buf);
}

void sw_row(lv_obj_t *card, const char *name, const char *value)
{
    lv_label_set_text(kv_row(card, name), value);
}

void refresh_about()
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint8_t mac[6] = {};
    esp_efuse_mac_get_default(mac);
    char buf[32];
    snprintf(buf, sizeof(buf), "P4 rev v%d.%d", chip.revision / 100, chip.revision % 100);
    lv_label_set_text(s_about_vals[0], buf);
    /* Hardware sizes; the free and usable amounts are in the system monitor (Debug).
     * ESP-IDF has no call for the physical SRAM: 768 KB HP L2MEM of the ESP32-P4 datasheet */
    lv_label_set_text(s_about_vals[1], "768 KB");
    snprintf(buf, sizeof(buf), "%u MB", static_cast<unsigned>(esp_psram_get_size() / (1024 * 1024)));
    lv_label_set_text(s_about_vals[2], buf);
    uint32_t flash = 0;
    if (esp_flash_get_size(nullptr, &flash) == ESP_OK) {
        snprintf(buf, sizeof(buf), "%u MB", static_cast<unsigned>(flash / (1024 * 1024)));
    } else {
        strlcpy(buf, "--", sizeof(buf));
    }
    lv_label_set_text(s_about_vals[3], buf);
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    secret_set(SEC_MAC, buf);
    if (!phone_net_c5_version(buf, sizeof(buf))) {
        strlcpy(buf, "--", sizeof(buf));
    }
    lv_label_set_text(s_c5_ver_val, buf);

    uint64_t sd_total = 0, sd_free = 0;
    switch (phone_storage_get(&sd_total, &sd_free)) {
    case PHONE_STORAGE_MOUNTED:
        snprintf(buf, sizeof(buf), "%.1f / %.1f GB", (sd_total - sd_free) / 1e9, sd_total / 1e9);
        break;
    case PHONE_STORAGE_CHECKING:
        snprintf(buf, sizeof(buf), "%s", T("Đang kiểm tra…", "Checking…"));
        break;
    case PHONE_STORAGE_NO_CARD:
        snprintf(buf, sizeof(buf), "%s", T("Không có thẻ", "No card"));
        break;
    case PHONE_STORAGE_USB:
        snprintf(buf, sizeof(buf), "%s", T("Đang dùng qua USB", "In use over USB"));
        break;
    default:
        snprintf(buf, sizeof(buf), "%s", T("Tắt", "Disabled"));
        break;
    }
    lv_label_set_text(s_sd_val, buf);

    bsp_battery_info_t b;
    if (!phone_power_get_battery(&b)) {
        for (auto *v : s_batt_vals) {
            lv_label_set_text(v, "--");
        }
        return;
    }
    const char *state = T("Không có pin", "No battery");
    if (b.state == BSP_BATTERY_CHARGING) {
        state = T("Đang sạc", "Charging");
    } else if (b.state == BSP_BATTERY_FULL) {
        state = T("Đã sạc đầy", "Fully charged");
    } else if (b.state == BSP_BATTERY_DISCHARGING) {
        state = T("Đang dùng pin", "On battery");
    }
    lv_label_set_text(s_batt_vals[0], state);
    if (b.state == BSP_BATTERY_ABSENT) {
        lv_label_set_text(s_batt_vals[1], "--");
    } else {
        snprintf(buf, sizeof(buf), "%d%%  (%.2f V)", b.percent, b.voltage_mv / 1000.0);
        lv_label_set_text(s_batt_vals[1], buf);
    }
    if (b.vbus_present) {
        snprintf(buf, sizeof(buf), "%.2f V", b.vbus_mv / 1000.0);
    } else {
        snprintf(buf, sizeof(buf), "%s", T("Không cắm", "Not connected"));
    }
    lv_label_set_text(s_batt_vals[2], buf);
    snprintf(buf, sizeof(buf), "%.2f V", b.vsys_mv / 1000.0);
    lv_label_set_text(s_batt_vals[3], buf);
    snprintf(buf, sizeof(buf), "%u mA, %.2f V", b.charge_current_ma, b.charge_voltage_mv / 1000.0);
    lv_label_set_text(s_batt_vals[4], buf);
    snprintf(buf, sizeof(buf), "%.1f °C", b.die_temp_c);
    lv_label_set_text(s_batt_vals[5], buf);
}

/* Follow volume changes made with the volume keys while the Sound page is open */
void sync_sound_page()
{
    if (lv_obj_has_state(s_vol_slider, LV_STATE_PRESSED)) {
        return;                 // the user is dragging the slider
    }
    const int level = phone_audio_get_volume();
    const bool muted = level == 0;
    if (muted != s_muted) {
        s_muted = muted;
        if (muted) {
            lv_obj_add_state(s_mute_sw, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(s_mute_sw, LV_STATE_CHECKED);
        }
    }
    if (lv_slider_get_value(s_vol_slider) != level) {
        lv_slider_set_value(s_vol_slider, level, LV_ANIM_OFF);     /* muted: the lowest */
    }
    if (muted) {
        lv_label_set_text(s_vol_val, T("Tắt tiếng", "Muted"));
    } else {
        lv_label_set_text_fmt(s_vol_val, "%d%%", level);
    }
}

/* Network speed test page (Settings > Debug): Wi-Fi now, the 4G modem later */
lv_obj_t *s_speed_check[2];
lv_obj_t *s_speed_text;
lv_obj_t *s_speed_result[2];        /* last finished download / upload, with its server */
phone_speed_target_t s_speed_target = PHONE_SPEED_LAN;

void speed_update_checks()
{
    for (int i = 0; i < 2; i++) {
        if (s_speed_check[i]) {
            lv_label_set_text(s_speed_check[i], i == s_speed_target ? LV_SYMBOL_OK : "");
        }
    }
}

void speed_refresh()
{
    if (!s_speed_text) {
        return;
    }
    phone_speed_state_t st;
    phone_speedtest_get(&st);
    if (!st.running && !st.failed && st.ms > 0 && s_speed_result[st.upload ? 1 : 0]) {
        char v[96];
        snprintf(v, sizeof(v), "%u.%02u Mbps  (%s)", static_cast<unsigned>(st.kbps / 1000),
                 static_cast<unsigned>(st.kbps % 1000 / 10), st.host);
        lv_obj_t *res = s_speed_result[st.upload ? 1 : 0];
        if (strcmp(lv_label_get_text(res), v) != 0) {
            lv_label_set_text(res, v);
        }
    }
    if (!st.running && !st.failed && st.ms == 0) {
        lv_label_set_text(s_speed_text, T("Chọn máy chủ rồi bấm Tải xuống hoặc Tải lên (10 giây).\n"
                                          "Máy tính: chạy tools/speed_server.py, cùng mạng với board.",
                                          "Pick a server, then Download or Upload (10 s).\n"
                                          "PC: run tools/speed_server.py on the board's network."));
        return;
    }
    const char *dir = st.upload ? T("Tải lên", "Upload") : T("Tải xuống", "Download");
    const char *state = st.running ? T("đang đo", "running") : st.failed ? T("lỗi", "failed") : T("xong", "done");
    lv_label_set_text_fmt(s_speed_text,
                          "%s %s: %s\n"
                          "%u.%02u Mbps\n"
                          "%u.%u MB / %u.%u s\n"
                          "SRAM min %uK   DMA min %uK",
                          dir, st.host, state,
                          static_cast<unsigned>(st.kbps / 1000), static_cast<unsigned>(st.kbps % 1000 / 10),
                          static_cast<unsigned>(st.bytes / 1000000), static_cast<unsigned>(st.bytes % 1000000 / 100000),
                          static_cast<unsigned>(st.ms / 1000), static_cast<unsigned>(st.ms % 1000 / 100),
                          static_cast<unsigned>(st.sram_min == UINT32_MAX ? 0 : st.sram_min / 1024),
                          static_cast<unsigned>(st.dma_min == UINT32_MAX ? 0 : st.dma_min / 1024));
}

void on_speed_target(lv_event_t *e)
{
    s_speed_target = static_cast<phone_speed_target_t>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    speed_update_checks();
}

void on_speed_start(lv_event_t *e)
{
    const bool upload = lv_event_get_user_data(e) != nullptr;
    phone_speedtest_start(s_speed_target, upload);
    speed_refresh();
}

void build_speed_page(lv_obj_t *root)
{
    lv_obj_t *p = make_page(root, T("Tốc độ mạng", "Network speed"), PAGE_SPEED);
    lv_obj_t *g = make_group(p, T("Máy chủ", "Server"));
    const char *names[2] = {T("Máy tính (speed_server.py)", "PC (speed_server.py)"), "Internet (Cloudflare)"};
    for (int i = 0; i < 2; i++) {
        lv_obj_t *row = grouped_row(g, names[i], on_speed_target, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        s_speed_check[i] = lv_label_create(row);
        lv_obj_set_style_text_color(s_speed_check[i], lv_color_hex(COLOR_ACCENT), 0);
    }
    group_end(g);
    speed_update_checks();

    g = make_group(p, T("Đo", "Test"));
    grouped_row(g, T(LV_SYMBOL_DOWNLOAD "  Tải xuống", LV_SYMBOL_DOWNLOAD "  Download"), on_speed_start, nullptr);
    grouped_row(g, T(LV_SYMBOL_UPLOAD "  Tải lên", LV_SYMBOL_UPLOAD "  Upload"), on_speed_start, reinterpret_cast<void *>(1));
    group_end(g);

    g = make_group(p, T("Trạng thái", "Status"));
    lv_obj_set_style_pad_all(g, 16, 0);
    s_speed_text = make_text(g, "", COLOR_TEXT);

    g = make_group(p, T("Kết quả", "Results"));
    const char *dirs[2] = {T("Tải xuống", "Download"), T("Tải lên", "Upload")};
    for (int i = 0; i < 2; i++) {
        s_speed_result[i] = kv_row(g, dirs[i]);
        lv_obj_set_style_max_width(s_speed_result[i], 300, 0);
        lv_label_set_long_mode(s_speed_result[i], LV_LABEL_LONG_MODE_DOTS);
        lv_label_set_text(s_speed_result[i], "--");
    }
    group_end(g);
    speed_refresh();
}

/* Mobile network page (Settings > Mobile network): 4G on/off and what the modem reports (stage 1 of
 * PLAN_4G.md: no data over 4G yet) */
enum CellRow { CR_STATE, CR_OPER, CR_SIGNAL, CR_NET, CR_DATA, CR_DATA_IP, CR_LINK, CR_USAGE, CR_APN, CR_IP, CR_BAND, CR_CELL,
               CR_QUAL, CR_ICCID, CR_IMSI,
               CR_IMEI, CR_MODEL, CR_COUNT };
lv_obj_t *s_cellular_sw;
lv_obj_t *s_cdata_sw;
lv_obj_t *s_cellular_vals[CR_COUNT];
lv_obj_t *s_cellular_hint;
lv_obj_t *s_usage_since;            /* "since dd/mm", second line of the Used row; hidden without a date */          /* what to do about a problem, under the status rows; hidden without one */

void set_text_if_changed(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

void cellular_refresh()
{
    if (!s_cellular_sw) {
        return;
    }
    const bool on = phone_cell_is_enabled();
    if (lv_obj_has_state(s_cellular_sw, LV_STATE_CHECKED) != on) {
        if (on) {
            lv_obj_add_state(s_cellular_sw, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(s_cellular_sw, LV_STATE_CHECKED);
        }
    }
    phone_cell_info_t ci;
    phone_cell_get(&ci);
    /* until 4G is ready (registered) the switch is disabled: the saved choice stays shown, greyed */
    const bool usable = on && phone_cell_ready(&ci);
    const bool data = phone_cell_data_enabled();
    if (lv_obj_has_state(s_cdata_sw, LV_STATE_CHECKED) != data) {
        if (data) {
            lv_obj_add_state(s_cdata_sw, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(s_cdata_sw, LV_STATE_CHECKED);
        }
    }
    if (lv_obj_has_state(s_cdata_sw, LV_STATE_DISABLED) == usable) {
        if (usable) {
            lv_obj_remove_state(s_cdata_sw, LV_STATE_DISABLED);
        } else {
            lv_obj_add_state(s_cdata_sw, LV_STATE_DISABLED);
        }
    }
    char buf[96];
    set_text_if_changed(s_cellular_vals[CR_DATA], on ? phone_cell_data_text(ci.data) : phone_cell_data_text(PHONE_CELL_DATA_OFF));
    set_text_if_changed(s_cellular_vals[CR_DATA_IP], ci.data_ip[0] ? ci.data_ip : "--");
    set_text_if_changed(s_cellular_vals[CR_LINK], ci.link[0] ? ci.link : "--");
    {
        const char *hint = nullptr;
        if (on) {
            switch (ci.state) {
            case PHONE_CELL_NO_ANSWER:
                hint = T("Module 4G không trả lời. Module chạy bằng pin: hãy lắp pin, máy tự thử lại sau 1 phút.",
                         "The 4G module does not answer. It runs from the battery: put the battery in, it tries again in a minute.");
                break;
            case PHONE_CELL_NO_SIM:
                hint = T("Không thấy SIM. Tắt 4G, lắp lại SIM (đúng chiều) rồi bật lại.",
                         "No SIM found. Turn 4G off, put the SIM back in (the right way round), then turn it on.");
                break;
            case PHONE_CELL_SIM_LOCKED:
                hint = T("SIM đang khoá mã PIN. Gỡ mã PIN bằng một điện thoại khác rồi lắp lại.",
                         "The SIM is locked with a PIN. Remove the PIN in another phone, then put it back.");
                break;
            case PHONE_CELL_DENIED:
                hint = T("Nhà mạng từ chối SIM: SIM hết hạn, chưa kích hoạt hoặc không được chuyển vùng.",
                         "The network refuses the SIM: expired, not activated, or no roaming.");
                break;
            case PHONE_CELL_REGISTERED:
                if (phone_cell_data_enabled() && ci.data == PHONE_CELL_DATA_FAILED) {
                    hint = T("Không nối được Internet qua 4G: kiểm tra gói cước dữ liệu và APN. Máy tự thử lại sau 20 giây.",
                             "No Internet over 4G: check the data plan and the APN. It tries again in 20 s.");
                }
                break;
            default:
                break;
            }
        }
        if (hint) {
            set_text_if_changed(s_cellular_hint, hint);
            lv_obj_remove_flag(s_cellular_hint, LV_OBJ_FLAG_HIDDEN);
        } else if (!lv_obj_has_flag(s_cellular_hint, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(s_cellular_hint, LV_OBJ_FLAG_HIDDEN);
        }
    }
    {
        unsigned long long rx, tx;
        long long since;
        phone_cell_data_usage(&rx, &tx, &since);
        auto mb = [](unsigned long long b, char *out, size_t len) {
            const unsigned long long k = b / 1024;
            if (k < 1024) {
                snprintf(out, len, "%llu KB", k);
            } else {
                snprintf(out, len, "%llu.%llu MB", k / 1024, k % 1024 * 10 / 1024);
            }
        };
        char d[24], u[24], from[24] = "";
        mb(rx, d, sizeof(d));
        mb(tx, u, sizeof(u));
        if (since > 0) {
            const time_t t = static_cast<time_t>(since);
            struct tm tmv;
            localtime_r(&t, &tmv);
            snprintf(from, sizeof(from), T("từ %02d/%02d", "since %02d/%02d"), tmv.tm_mday, tmv.tm_mon + 1);
        }
        snprintf(buf, sizeof(buf), LV_SYMBOL_DOWN " %s   " LV_SYMBOL_UP " %s", d, u);
        set_text_if_changed(s_cellular_vals[CR_USAGE], buf);
        if (s_usage_since) {
            set_text_if_changed(s_usage_since, from);
            if (from[0]) {
                lv_obj_remove_flag(s_usage_since, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_usage_since, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
    set_text_if_changed(s_cellular_vals[CR_STATE], phone_cell_state_text(on ? ci.state : PHONE_CELL_OFF));
    if (ci.oper[0]) {
        snprintf(buf, sizeof(buf), "%s%s", ci.oper, ci.roaming ? T(" (chuyển vùng)", " (roaming)") : "");
    } else {
        strlcpy(buf, "--", sizeof(buf));
    }
    set_text_if_changed(s_cellular_vals[CR_OPER], buf);
    if (ci.rssi_dbm) {
        snprintf(buf, sizeof(buf), "%d dBm  ·  %d/4", ci.rssi_dbm, ci.bars);
    } else {
        strlcpy(buf, "--", sizeof(buf));
    }
    set_text_if_changed(s_cellular_vals[CR_SIGNAL], buf);
    set_text_if_changed(s_cellular_vals[CR_NET], ci.act[0] ? ci.act : "--");
    set_text_if_changed(s_cellular_vals[CR_APN], ci.apn[0] ? ci.apn : "--");
    set_text_if_changed(s_cellular_vals[CR_IP], ci.ip[0] ? ci.ip : "--");
    /* serving cell: "B3 · 1800 MHz", "PCI 68 · EARFCN 1300", "RSRQ -7.5 dB · SINR 11.0 dB" */
    const bool cell = on && ci.state == PHONE_CELL_REGISTERED && ci.earfcn >= 0;
    if (cell) {
        static const struct {
            int band;
            const char *mhz;
        } names[] = {{1, "2100"}, {3, "1800"}, {5, "850"}, {8, "900"}, {34, "2000 TDD"}, {38, "2600 TDD"},
                     {39, "1900 TDD"}, {40, "2300 TDD"}, {41, "2500 TDD"}};
        const char *mhz = nullptr;
        for (const auto &n : names) {
            if (n.band == ci.band) {
                mhz = n.mhz;
            }
        }
        if (mhz) {
            snprintf(buf, sizeof(buf), "B%d  ·  %s MHz", ci.band, mhz);
        } else {
            strlcpy(buf, "?", sizeof(buf));
        }
    } else {
        strlcpy(buf, "--", sizeof(buf));
    }
    set_text_if_changed(s_cellular_vals[CR_BAND], buf);
    if (cell && ci.pci >= 0) {
        snprintf(buf, sizeof(buf), "PCI %d  ·  EARFCN %d", ci.pci, ci.earfcn);
    } else if (cell) {
        snprintf(buf, sizeof(buf), "EARFCN %d", ci.earfcn);
    } else {
        strlcpy(buf, "--", sizeof(buf));
    }
    set_text_if_changed(s_cellular_vals[CR_CELL], buf);
    if (cell) {
        const auto tenths = [](char *out, size_t len, int v) {
            snprintf(out, len, "%s%d.%d", v < 0 ? "-" : "", abs(v) / 10, abs(v) % 10);
        };
        char q[16], n[16];
        tenths(q, sizeof(q), ci.rsrq_x10);
        tenths(n, sizeof(n), ci.sinr_x10);
        snprintf(buf, sizeof(buf), "RSRQ %s dB  ·  SINR %s dB", q, n);
    } else {
        strlcpy(buf, "--", sizeof(buf));
    }
    set_text_if_changed(s_cellular_vals[CR_QUAL], buf);
    secret_set(SEC_ICCID, ci.iccid);
    secret_set(SEC_IMSI, ci.imsi);
    secret_set(SEC_IMEI, ci.imei);
    if (ci.model[0]) {
        snprintf(buf, sizeof(buf), "%s %s", ci.model, ci.firmware);
    } else {
        strlcpy(buf, "--", sizeof(buf));
    }
    set_text_if_changed(s_cellular_vals[CR_MODEL], buf);
}

void build_cellular_page(lv_obj_t *root)
{
    lv_obj_t *p = make_page(root, T("Mạng di động", "Mobile network"), PAGE_CELLULAR);
    lv_obj_t *card = make_card(p);
    s_cellular_sw = switch_row(card, "4G", phone_cell_is_enabled(), [](lv_event_t *e) {
        phone_cell_set_enabled(lv_obj_has_state(static_cast<lv_obj_t *>(lv_event_get_target(e)), LV_STATE_CHECKED));
        cellular_refresh();
    });
    s_cdata_sw = switch_row(card, T("Dữ liệu di động", "Mobile data"), phone_cell_data_enabled(), [](lv_event_t *e) {
        phone_cell_set_data(lv_obj_has_state(static_cast<lv_obj_t *>(lv_event_get_target(e)), LV_STATE_CHECKED));
        cellular_refresh();
    });
    group_end(card);
    static const struct {
        CellRow row;
        const char *vi, *en;
    } rows[] = {
        {CR_STATE, "Trạng thái", "Status"}, {CR_OPER, "Nhà mạng", "Operator"}, {CR_SIGNAL, "Sóng", "Signal"},
        {CR_NET, "Mạng", "Network"}, {CR_DATA, "Internet qua 4G", "Internet over 4G"}, {CR_DATA_IP, "IP (PPP)", "IP (PPP)"},
        {CR_LINK, "Kênh UART", "UART link"}, {CR_USAGE, "Đã dùng", "Used"}, {CR_APN, "APN", "APN"}, {CR_IP, "IP", "IP"},
        {CR_BAND, "Băng tần", "Band"}, {CR_CELL, "Trạm", "Cell"}, {CR_QUAL, "Chất lượng", "Quality"}, {CR_ICCID, "ICCID", "ICCID"},
        {CR_IMSI, "IMSI", "IMSI"}, {CR_IMEI, "IMEI", "IMEI"}, {CR_MODEL, "Module", "Module"},
    };
    const char *groups[] = {T("Trạng thái", "Status"), T("Dữ liệu (Wi-Fi được ưu tiên)", "Data (Wi-Fi comes first)"),
                            T("Mạng cấp", "From the network"), T("Trạm phục vụ", "Serving cell"), "SIM",
                            T("Module", "Module")};
    const int first[] = {CR_STATE, CR_DATA, CR_APN, CR_BAND, CR_ICCID, CR_IMEI, CR_COUNT};
    for (int gi = 0; gi < 6; gi++) {
        lv_obj_t *g = make_group(p, groups[gi]);
        for (int r = first[gi]; r < first[gi + 1]; r++) {
            lv_obj_t *v = kv_row(g, T(rows[r].vi, rows[r].en));
            /* the value takes all the room after the key, right-aligned: a long APN or IPv6 stays on one line */
            lv_obj_set_flex_grow(v, 1);
            lv_obj_set_style_pad_left(v, 16, 0);
            lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
            lv_label_set_text(v, "--");
            s_cellular_vals[rows[r].row] = v;
            if (rows[r].row == CR_ICCID || rows[r].row == CR_IMSI || rows[r].row == CR_IMEI) {
                secret_attach(rows[r].row == CR_ICCID ? SEC_ICCID : rows[r].row == CR_IMSI ? SEC_IMSI : SEC_IMEI, v);
            }
            /* the row grows with a value on several lines instead of spilling over the next one */
            lv_obj_t *row = lv_obj_get_parent(v);
            lv_obj_set_height(row, LV_SIZE_CONTENT);
            lv_obj_set_style_min_height(row, 64, 0);
            lv_obj_set_style_pad_ver(row, 12, 0);
            if (rows[r].row == CR_USAGE) {
                /* two lines: the counts, then "since dd/mm" small under them */
                lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
                s_usage_since = lv_label_create(row);
                lv_obj_add_flag(s_usage_since, LV_OBJ_FLAG_FLEX_IN_NEW_TRACK);
                lv_obj_set_width(s_usage_since, LV_PCT(100));
                lv_obj_set_style_text_align(s_usage_since, LV_TEXT_ALIGN_RIGHT, 0);
                lv_obj_set_style_text_font(s_usage_since, phone_font_by_size(16), 0);
                lv_obj_set_style_text_color(s_usage_since, lv_color_hex(COLOR_SUB), 0);
                lv_obj_set_style_text_opa(s_usage_since, LV_OPA_70, 0);
                lv_label_set_text(s_usage_since, "");
                lv_obj_add_flag(s_usage_since, LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (first[gi] == CR_STATE) {
            s_cellular_hint = make_text(g, "", 0xF2994A);
            lv_obj_set_style_pad_all(s_cellular_hint, 12, 0);
            lv_obj_add_flag(s_cellular_hint, LV_OBJ_FLAG_HIDDEN);
        }
        if (first[gi] == CR_DATA) {
            grouped_row(g, T(LV_SYMBOL_REFRESH "  Đặt lại bộ đếm", LV_SYMBOL_REFRESH "  Reset the counter"), [](lv_event_t *) {
                phone_cell_data_usage_reset();
                cellular_refresh();
            }, nullptr);
        }
        group_end(g);
    }
    cellular_refresh();
}

/* 4G page (Settings > Debug): stage 0 of PLAN_4G.md, the probe of phone_celltest */
lv_obj_t *s_cell_text;
size_t s_cell_shown = SIZE_MAX;

void cell_refresh()
{
    if (!s_cell_text) {
        return;
    }
    constexpr size_t TEXT_SIZE = 3072;
    static char *text = static_cast<char *>(heap_caps_malloc(TEXT_SIZE, MALLOC_CAP_SPIRAM));   // not in SRAM
    if (!text) {
        return;
    }
    phone_celltest_text(text, TEXT_SIZE);
    const size_t len = strlen(text) + (phone_celltest_running() ? 0 : 1);
    if (len == s_cell_shown) {
        return;                     /* unchanged: no relayout of the long label */
    }
    s_cell_shown = len;
    if (!text[0]) {
        lv_label_set_text(s_cell_text, T("Bấm Đo: bật module 4G (cần pin), đọc model, SIM, mạng, thử baud 230400 / 460800 / 921600, "
                                         "CMUX và quay số PPP (ATD*99#). Khoảng 1-3 phút; module tắt khi xong. Log tag CELL.",
                                         "Tap Run: powers the 4G module (needs the battery), reads model, SIM, network, tries 230400 / "
                                         "460800 / 921600 baud, CMUX and a PPP dial (ATD*99#). About 1-3 min; the module is off "
                                         "afterwards. Log tag CELL."));
    } else {
        lv_label_set_text(s_cell_text, text);
    }
}

void build_cell_page(lv_obj_t *root)
{
    lv_obj_t *p = make_page(root, T("Kiểm tra module 4G", "4G module test"), PAGE_CELL);
    lv_obj_t *g = make_card(p);
    grouped_row(g, T(LV_SYMBOL_PLAY "  Bắt đầu kiểm tra", LV_SYMBOL_PLAY "  Run test"), [](lv_event_t *) {
        if (!phone_celltest_start() && phone_cell_busy()) {
            lv_label_set_text(s_cell_text, T("4G đang bật: tắt 4G (Cài đặt > Mạng di động) rồi kiểm tra lại.",
                                             "4G is on: turn it off (Settings > Mobile network), then run the test again."));
            s_cell_shown = SIZE_MAX - 1;
            return;
        }
        cell_refresh();
    }, nullptr);
    group_end(g);
    g = make_group(p, T("Kết quả", "Result"));
    lv_obj_set_style_pad_all(g, 12, 0);
    s_cell_text = make_text(g, "", COLOR_TEXT);
    lv_obj_set_style_text_font(s_cell_text, phone_font_by_size(12), 0);
    cell_refresh();
}

/* Memory speed page (Settings > Debug): PSRAM and SRAM, then the microSD card */
lv_obj_t *s_mem_text;
lv_obj_t *s_sd_text;

void sd_refresh()
{
    if (!s_sd_text) {
        return;
    }
    phone_sdbench_t r;
    phone_sdbench_get(&r);
    if (r.running) {
        lv_label_set_text(s_sd_text, T("Đang đo… (khoảng 10–20 giây)", "Running… (about 10-20 s)"));
    } else if (r.failed) {
        lv_label_set_text_fmt(s_sd_text, "%s: %s", T("Lỗi", "Failed"), r.error);
    } else if (!r.done) {
        lv_label_set_text(s_sd_text, T("Bấm Đo: ghi rồi đọc một tệp 8 MB trên thẻ (xóa sau khi đo), bộ đệm ở SRAM và ở PSRAM, đơn vị KB/s.",
                                       "Tap Run: writes then reads an 8 MB file on the card (deleted after), buffer in SRAM and in PSRAM, in KB/s."));
    } else {
        lv_label_set_text_fmt(s_sd_text, "%s SRAM\n  %s %u   %s %u\n%s PSRAM\n  %s %u   %s %u",
                              T("Bộ đệm", "Buffer in"),
                              T("ghi", "write"), static_cast<unsigned>(r.sram_write),
                              T("đọc", "read"), static_cast<unsigned>(r.sram_read),
                              T("Bộ đệm", "Buffer in"),
                              T("ghi", "write"), static_cast<unsigned>(r.psram_write),
                              T("đọc", "read"), static_cast<unsigned>(r.psram_read));
    }
}

void mem_refresh()
{
    if (!s_mem_text) {
        return;
    }
    phone_membench_t r;
    phone_membench_get(&r);
    if (r.running) {
        lv_label_set_text(s_mem_text, T("Đang đo… (vài giây)", "Running… (a few seconds)"));
    } else if (r.failed) {
        lv_label_set_text(s_mem_text, T("Lỗi: không đủ bộ nhớ để đo", "Failed: not enough memory"));
    } else if (!r.done) {
        lv_label_set_text(s_mem_text, T("Bấm Đo: ghi, đọc và chép trên PSRAM (bộ đệm 1 MB, lớn hơn cache L2) và SRAM, đơn vị MB/s.",
                                        "Tap Run: write, read and copy on PSRAM (1 MB buffers, larger than the L2 cache) and SRAM, in MB/s."));
    } else {
        lv_label_set_text_fmt(s_mem_text,
                              "PSRAM %u MHz\n  %s %u   %s %u   %s %u\n"
                              "SRAM\n  %s %u   %s %u   %s %u",
                              static_cast<unsigned>(r.psram_mhz),
                              T("ghi", "write"), static_cast<unsigned>(r.psram_write),
                              T("đọc", "read"), static_cast<unsigned>(r.psram_read),
                              T("chép", "copy"), static_cast<unsigned>(r.psram_copy),
                              T("ghi", "write"), static_cast<unsigned>(r.sram_write),
                              T("đọc", "read"), static_cast<unsigned>(r.sram_read),
                              T("chép", "copy"), static_cast<unsigned>(r.sram_copy));
    }
}

void build_mem_page(lv_obj_t *root)
{
    lv_obj_t *p = make_page(root, T("Tốc độ bộ nhớ", "Memory speed"), PAGE_MEM);
    lv_obj_t *g = make_card(p);
    grouped_row(g, T(LV_SYMBOL_PLAY "  Đo SRAM/PSRAM", LV_SYMBOL_PLAY "  Run on SRAM/PSRAM"), [](lv_event_t *) {
        phone_membench_start();
        mem_refresh();
    }, nullptr);
    group_end(g);
    g = make_group(p, T("Kết quả (MB/s)", "Result (MB/s)"));
    lv_obj_set_style_pad_all(g, 16, 0);
    s_mem_text = make_text(g, "", COLOR_TEXT);
    mem_refresh();

    g = make_group(p, T("Thẻ nhớ", "microSD card"));
    grouped_row(g, T(LV_SYMBOL_SD_CARD "  Đo thẻ nhớ", LV_SYMBOL_SD_CARD "  Run on the card"), [](lv_event_t *) {
        phone_sdbench_start();
        sd_refresh();
    }, nullptr);
    group_end(g);
    g = make_group(p, T("Kết quả thẻ nhớ (KB/s)", "Card result (KB/s)"));
    lv_obj_set_style_pad_all(g, 16, 0);
    s_sd_text = make_text(g, "", COLOR_TEXT);
    sd_refresh();
}

/* ---- Software update page (Settings > Info > Software update): PLAN_OTA.md 4.8. The work is in phone_update.cpp
 * (background tasks); this page only starts it and shows what the timer reads back (no LVGL call from a task). ---- */
enum UpdConfirm { UCF_NONE, UCF_DL_4G, UCF_INSTALL, UCF_FILE, UCF_RESTORE };

lv_obj_t *s_upd_row_val;            // value of the row on the main page (dot when something is new)
lv_obj_t *s_upd_notice;
lv_obj_t *s_upd_status;             // details under the rows: progress, notes, download errors (hidden when empty)
lv_obj_t *s_upd_net_val, *s_upd_card_val;   // "Trên mạng" / "Trên thẻ nhớ" values
lv_obj_t *s_upd_bar;
lv_obj_t *s_upd_btn_check, *s_upd_btn_dl, *s_upd_btn_cancel, *s_upd_btn_inst, *s_upd_btn_prev;
lv_obj_t *s_upd_list_cap, *s_upd_list_card;
uc_channel_t s_upd_ch;              // the last check result (NEWER / BLOCKED / CURRENT)
int s_upd_verdict;                  // PHONE_UPD_CHECK_*, 0 = no check yet
bool s_upd_checking;
bool s_upd_recheck;                 // the channel changed during a check: check again when it ends
phone_update_scan_t s_upd_scan;
bool s_upd_scan_have;
bool s_upd_want_scan;
bool s_upd_dl_was_busy;
int s_upd_op_err;                   // last download / install / restore error
UpdConfirm s_upd_confirm_kind;
char s_upd_file[48];
bool s_upd_verify_shown;            // the notice line shows the 60 s trial countdown
int s_upd_dot = -1;                 // phone_update_ind_t the main page row shows now (-1 = not drawn yet)

void upd_show(lv_obj_t *o, bool show)
{
    if (!o) {
        return;
    }
    if (show) {
        lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
}

lv_obj_t *upd_button(lv_obj_t *parent, const char *text, uint32_t bg, lv_event_cb_t cb);

/* Install / Restore-previous: the action on the first line (page font), the version on a second line in a
 * smaller dimmed font, so a long dev version fits without shrinking the action text */
lv_obj_t *upd_version_button(lv_obj_t *parent, const char *text, uint32_t bg, lv_event_cb_t cb)
{
    lv_obj_t *b = upd_button(parent, text, bg, cb);
    lv_obj_set_height(b, 76);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(b, 2, 0);
    lv_obj_t *v = lv_label_create(b);
    lv_label_set_text(v, "");
    lv_obj_set_style_text_font(v, phone_font_by_size(16), 0);
    lv_obj_set_style_text_color(v, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_set_style_text_opa(v, LV_OPA_80, 0);   // dimmed white: readable on the green and on the dark button
    return b;
}

void upd_btn_version(lv_obj_t *btn, const char *version)
{
    if (btn) {
        set_text_if_changed(lv_obj_get_child(btn, 1), version);
    }
}

/* main page row: a red dot while a new version or a notice waits */
void upd_row_sync()
{
    if (!s_upd_row_val) {
        return;
    }
    const int kind = phone_update_indicator_kind();
    if (kind == s_upd_dot) {
        return;
    }
    s_upd_dot = kind;
    const char *text = "";
    uint32_t color = COLOR_SUB;
    switch (kind) {
    case PHONE_UPD_IND_VERIFYING:
        text = T("Đang thử", "On trial");
        color = 0x0A84FF;
        break;
    case PHONE_UPD_IND_NEW:
        text = T("Có mới", "New");
        color = 0xFF453A;
        break;
    case PHONE_UPD_IND_INSTALLED:
        text = T("Đã cập nhật", "Updated");
        color = 0x30D158;
        break;
    case PHONE_UPD_IND_RESTORED:
        text = T("Đã về bản cũ", "Restored");
        color = 0xFFD60A;
        break;
    case PHONE_UPD_IND_FAILED:
        text = T("Cập nhật lỗi", "Update failed");
        color = 0xFF453A;
        break;
    default:
        break;
    }
    lv_label_set_text_fmt(s_upd_row_val, "%s%s  " LV_SYMBOL_RIGHT, text[0] ? LV_SYMBOL_BULLET " " : "", text);
    lv_obj_set_style_text_color(s_upd_row_val, lv_color_hex(color), 0);
}

void upd_start_download()
{
    s_upd_op_err = 0;
    if (phone_update_download_start(&s_upd_ch)) {
        s_upd_dl_was_busy = true;
    } else {
        s_upd_op_err = PHONE_UPD_E_BUSY;
    }
}

void upd_start_check()
{
    if (s_upd_checking || phone_update_download_busy()) {
        return;
    }
    s_upd_op_err = 0;
    s_upd_verdict = 0;
    s_upd_checking = phone_update_check_start(phone_update_beta());
}

void upd_dialog(const char *title, const char *body, const char *ok_text);

void upd_do_confirmed()
{
    const UpdConfirm kind = s_upd_confirm_kind;
    close_confirm();
    s_upd_confirm_kind = UCF_NONE;
    switch (kind) {
    case UCF_DL_4G:
        upd_start_download();
        break;
    case UCF_INSTALL:
        s_upd_op_err = phone_update_install();          // restarts when it works
        break;
    case UCF_FILE:
        s_upd_op_err = phone_update_install_file(s_upd_file);
        break;
    case UCF_RESTORE:
        s_upd_op_err = phone_update_restore();
        break;
    default:
        return;
    }
    if (s_upd_op_err) {
        /* refused before the restart: say why where the user is looking */
        upd_dialog(T("Chưa thể thực hiện", "Cannot do it now"), phone_update_err_text(s_upd_op_err), nullptr);
        s_upd_op_err = 0;
    }
}

/* Modal box on the top layer: title, body, then the ok button (when ok_text) and Cancel / Close.
 * ok runs upd_do_confirmed() for s_upd_confirm_kind. */
void upd_dialog(const char *title, const char *body, const char *ok_text)
{
    close_confirm();
    s_confirm = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_confirm);
    lv_obj_set_style_text_font(s_confirm, phone_font_by_size(20), 0);
    lv_obj_set_size(s_confirm, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_confirm, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_confirm, LV_OPA_60, 0);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *box = lv_obj_create(s_confirm);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, LV_PCT(88));
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(box, lv_color_hex(COLOR_ROW), 0);
    lv_obj_set_style_radius(box, 28, 0);
    lv_obj_set_style_pad_all(box, 24, 0);
    lv_obj_set_style_pad_row(box, 14, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(box);

    lv_obj_t *t = lv_label_create(box);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_font(t, phone_font_by_size(24), 0);
    lv_obj_set_style_text_color(t, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_t *b = lv_label_create(box);
    lv_obj_set_width(b, LV_PCT(100));
    lv_label_set_text(b, body);
    lv_obj_set_style_text_color(b, lv_color_hex(COLOR_SUB), 0);
    if (ok_text) {
        make_menu_btn(box, ok_text, COLOR_ACCENT, COLOR_TEXT, [](lv_event_t *) { upd_do_confirmed(); });
    }
    make_menu_btn(box, ok_text ? T("Hủy", "Cancel") : T("Đóng", "Close"), 0x2A333C, COLOR_SUB, [](lv_event_t *) {
        close_confirm();
        s_upd_confirm_kind = UCF_NONE;
    });
}

void upd_confirm(UpdConfirm kind, const char *title, const char *body, const char *ok_text)
{
    upd_dialog(title, body, ok_text);
    s_upd_confirm_kind = kind;
}

void on_upd_file(lv_event_t *e)
{
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (idx < 0 || idx >= s_upd_scan.n) {
        return;
    }
    snprintf(s_upd_file, sizeof(s_upd_file), "%s", s_upd_scan.bins[idx].name);
    upd_confirm(UCF_FILE, T("Cài từ thẻ nhớ?", "Install from the card?"),
                T("Máy khởi động vào trình cập nhật. Ở menu đó chọn \"Install from card\" "
                  "(Cài từ thẻ nhớ), rồi giữ phím 1 giây để chọn.",
                  "The phone restarts into the updater. In its menu pick \"Install from card\", "
                  "then hold the key for 1 s to select."),
                T("Mở trình cập nhật", "Open the updater"));
}

void upd_rebuild_list()
{
    if (!s_upd_list_card) {
        return;
    }
    lv_obj_clean(s_upd_list_card);
    for (int i = 0; i < s_upd_scan.n; i++) {
        const phone_update_bin_t &b = s_upd_scan.bins[i];
        lv_obj_t *row = grouped_row(s_upd_list_card, b.name, b.ok ? on_upd_file : nullptr,
                                    reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        lv_obj_set_flex_grow(lv_obj_get_child(row, 0), 1);
        lv_label_set_long_mode(lv_obj_get_child(row, 0), LV_LABEL_LONG_DOT);
        lv_obj_t *r = lv_label_create(row);
        lv_label_set_text_fmt(r, "%s  %u.%u MB", b.ok ? T("Cài", "Install") : T("Không hợp lệ", "Invalid"),
                              static_cast<unsigned>(b.size / 1000000), static_cast<unsigned>(b.size % 1000000 / 100000));
        lv_obj_set_style_text_color(r, lv_color_hex(b.ok ? COLOR_ACCENT : COLOR_SUB), 0);
    }
    group_end(s_upd_list_card);
    upd_show(s_upd_list_cap, s_upd_scan.n > 0);
    upd_show(s_upd_list_card, s_upd_scan.n > 0);
}

/* append to buf (cap bytes) at n, n stays inside the buffer */
void upd_add(char *buf, size_t cap, int &n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void upd_add(char *buf, size_t cap, int &n, const char *fmt, ...)
{
    if (n < 0 || static_cast<size_t>(n) >= cap - 1) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    const int w = vsnprintf(buf + n, cap - n, fmt, ap);
    va_end(ap);
    if (w > 0) {
        n += w;
        if (static_cast<size_t>(n) > cap - 1) {
            n = static_cast<int>(cap - 1);
        }
    }
}

/* text + buttons from the current state; set only when changed */
void upd_render()
{
    if (!s_upd_status) {
        return;
    }
    const bool busy = phone_update_download_busy();
    const int prog = phone_update_download_progress();
    const char *notes = phone_lang_get() == PHONE_LANG_VI ? s_upd_ch.notes_vi : s_upd_ch.notes_en;
    char txt[1400];
    char url[300];
    txt[0] = '\0';
    bool can_dl = false;
    const bool have_ch = s_upd_verdict > 0 && s_upd_verdict != PHONE_UPD_CHECK_CURRENT;
    const bool cable = have_ch && (s_upd_ch.cable_only || s_upd_ch.min_updater > UC_UPDATER_PROTOCOL);
    const bool new_same = s_upd_scan_have && s_upd_scan.new_ok && have_ch &&
                          strcmp(s_upd_scan.new_version, s_upd_ch.version) == 0;
    const char *running = esp_app_get_description()->version;
    /* the big Install button is for upgrades only; older / same / failed packages go through the file list or the
     * updater menu */
    const int vs_running = s_upd_scan.new_ok ? uc_version_compare(s_upd_scan.new_version, running) : 0;
    const bool installable = s_upd_scan_have && s_upd_scan.new_ok && !s_upd_scan.new_failed && vs_running > 0 && !cable;

    /* "Trên mạng" */
    char net[96];
    if (s_upd_checking) {
        snprintf(net, sizeof(net), "%s", T("Đang kiểm tra…", "Checking…"));
    } else if (s_upd_verdict == PHONE_UPD_CHECK_FAILED) {
        snprintf(net, sizeof(net), "%s", T("Không kết nối được", "Cannot reach the server"));
    } else if (s_upd_verdict == PHONE_UPD_CHECK_BAD) {
        snprintf(net, sizeof(net), "%s", T("Dữ liệu lỗi", "Bad data"));
    } else if (s_upd_verdict == PHONE_UPD_CHECK_CURRENT) {
        snprintf(net, sizeof(net), "%s", T("Không có bản mới hơn", "Nothing newer"));
    } else if (have_ch) {
        snprintf(net, sizeof(net), "%s (%u.%u MB)", s_upd_ch.version, static_cast<unsigned>(s_upd_ch.size / 1000000),
                 static_cast<unsigned>(s_upd_ch.size % 1000000 / 100000));
    } else {
        snprintf(net, sizeof(net), "%s", T("Chưa kiểm tra", "Not checked"));
    }
    set_text_if_changed(s_upd_net_val, net);

    /* "Trên thẻ nhớ" */
    char card[96];
    if (!s_upd_scan_have) {
        snprintf(card, sizeof(card), "…");
    } else if (!s_upd_scan.card) {
        snprintf(card, sizeof(card), "%s", T("Không có thẻ", "No card"));
    } else if (s_upd_scan.new_ok) {
        const char *why = installable                ? T("sẵn sàng cài", "ready to install")
                          : s_upd_scan.new_failed    ? T("từng lỗi trên máy", "failed on this phone")
                          : vs_running == 0          ? T("đang chạy bản này", "running this one")
                          : vs_running < 0           ? T("cũ hơn bản đang chạy", "older than the running one")
                                                     : T("cần cài qua cáp", "needs the USB cable");
        snprintf(card, sizeof(card), "%s\n%s", s_upd_scan.new_version, why);
    } else if (s_upd_scan.new_err != 0 && s_upd_scan.new_err != PHONE_UPD_E_NO_PKG) {
        snprintf(card, sizeof(card), "%s", T("Gói lỗi", "Bad package"));
    } else {
        snprintf(card, sizeof(card), "%s", T("Không có gói", "No package"));
    }
    set_text_if_changed(s_upd_card_val, card);

    /* details */
    if (busy) {
        snprintf(txt, sizeof(txt), T("Đang tải %s… %d%%\nMáy được giữ thức, có thể dừng và tiếp tục sau.",
                                     "Downloading %s… %d%%\nThe phone stays awake; you can stop and continue later."),
                 s_upd_ch.version, prog < 0 ? 0 : prog);
    } else if (!s_upd_checking) {
        int n = 0;
        if (s_upd_op_err) {
            upd_add(txt, sizeof(txt), n, "%s", phone_update_err_text(s_upd_op_err));
        }
        if (s_upd_verdict == PHONE_UPD_CHECK_FAILED) {
            upd_add(txt, sizeof(txt), n, "%s%s", n ? "\n\n" : "",
                    T("Xem mạng rồi bấm Kiểm tra lại.", "Check the network, then Check again."));
        } else if (s_upd_verdict == PHONE_UPD_CHECK_BAD) {
            upd_add(txt, sizeof(txt), n, "%s%s", n ? "\n\n" : "", phone_update_err_text(PHONE_UPD_E_PARSE));
        } else if (have_ch && cable) {
            if (!uc_full_image_url(&s_upd_ch, url, sizeof(url))) {
                snprintf(url, sizeof(url), "%s", s_upd_ch.url);
            }
            upd_add(txt, sizeof(txt), n,
                    T("%sBản %s cần cài qua cáp USB (không cập nhật được từ thẻ nhớ). Tải file 16 MB:\n%s",
                      "%sVersion %s must be installed by USB cable (not from the card). Get the 16 MB file:\n%s"),
                    n ? "\n\n" : "", s_upd_ch.version, url);
        } else if (have_ch) {
            if (s_upd_verdict == PHONE_UPD_CHECK_BLOCKED) {
                upd_add(txt, sizeof(txt), n, "%s%s", n ? "\n\n" : "",
                        T("Bản trên mạng từng không chạy được trên máy, nên không tự đề xuất. Vẫn có thể tải.",
                          "The version online failed on the phone before, so it is not offered by itself. You can still download it."));
            }
            if (installable && !new_same && uc_version_compare(s_upd_ch.version, s_upd_scan.new_version) > 0) {
                upd_add(txt, sizeof(txt), n, "%s%s", n ? "\n\n" : "",
                        T("Gói trên thẻ cũ hơn bản trên mạng; tải về sẽ thay gói này.",
                          "The package on the card is older than the one online; downloading replaces it."));
            }
            if (notes[0]) {
                upd_add(txt, sizeof(txt), n, "%s%s", n ? "\n\n" : "", notes);
            }
            can_dl = !new_same;
        }
        if (s_upd_scan_have && s_upd_scan.card && !s_upd_scan.new_ok && s_upd_scan.new_err != 0 &&
            s_upd_scan.new_err != PHONE_UPD_E_NO_PKG) {
            upd_add(txt, sizeof(txt), n, "%snew.bin: %s", n ? "\n\n" : "", phone_update_err_text(s_upd_scan.new_err));
        }
    }
    set_text_if_changed(s_upd_status, txt);
    upd_show(s_upd_status, txt[0] != '\0');
    if (busy && lv_bar_get_value(s_upd_bar) != (prog < 0 ? 0 : prog)) {
        lv_bar_set_value(s_upd_bar, prog < 0 ? 0 : prog, LV_ANIM_OFF);
    }
    upd_show(s_upd_bar, busy);
    upd_show(s_upd_btn_cancel, busy);
    upd_show(s_upd_btn_check, !busy && !s_upd_checking);
    upd_show(s_upd_btn_dl, can_dl && !busy && !s_upd_checking);
    upd_show(s_upd_btn_inst, !busy && !s_upd_checking && installable);
    upd_show(s_upd_btn_prev, !busy && !s_upd_checking && s_upd_scan_have && s_upd_scan.prev_ok);
    if (s_upd_scan_have && s_upd_scan.new_ok) {
        upd_btn_version(s_upd_btn_inst, s_upd_scan.new_version);
    }
    if (s_upd_scan_have && s_upd_scan.prev_ok) {
        upd_btn_version(s_upd_btn_prev, s_upd_scan.prev_version);
    }
}

/* page timer (500 ms): read back what the tasks finished */
void upd_refresh()
{
    if (s_upd_checking) {
        const int r = phone_update_check_take(&s_upd_ch);
        if (r != PHONE_UPD_CHECK_IDLE && r != PHONE_UPD_CHECK_BUSY) {
            s_upd_checking = false;
            s_upd_verdict = r;
            if (s_upd_recheck) {
                s_upd_recheck = false;
                upd_start_check();      // the result is for the old channel: dropped (verdict 0 again)
            }
            upd_row_sync();
        }
    }
    const bool busy = phone_update_download_busy();
    if (s_upd_dl_was_busy && !busy) {
        const int p = phone_update_download_progress();
        s_upd_op_err = p < 0 ? -p : 0;
        s_upd_want_scan = true;                 // new.bin is there now (or the partial file is kept)
    }
    s_upd_dl_was_busy = busy;
    if (s_upd_want_scan && phone_update_scan_start()) {
        s_upd_want_scan = false;
    }
    if (phone_update_scan_take(&s_upd_scan)) {
        s_upd_scan_have = true;
        upd_rebuild_list();
    }
    /* the first 60 s of a new image: say it runs on trial, a reset or power-off now brings the previous one back */
    const int left = phone_update_verify_seconds_left();
    if (left >= 0) {
        char v[200];
        snprintf(v, sizeof(v), T("Đang chạy thử %s — đừng tắt máy hay khởi động lại, còn %d giây.",
                                 "Trying %s — do not power off or restart, %d s left."),
                 esp_app_get_description()->version, left);
        set_text_if_changed(s_upd_notice, v);
        lv_obj_set_style_text_color(s_upd_notice, lv_color_hex(0xFFD60A), 0);
        upd_show(s_upd_notice, true);
        s_upd_verify_shown = true;
    } else if (s_upd_verify_shown) {
        s_upd_verify_shown = false;
        lv_obj_set_style_text_color(s_upd_notice, lv_color_hex(0x6FCF97), 0);
        upd_show(s_upd_notice, false);
        upd_row_sync();
    }
    const char *n = phone_update_notice_peek();
    if (n) {
        set_text_if_changed(s_upd_notice, n);
        upd_show(s_upd_notice, true);
        phone_update_notice_dismiss();          // shown: the page keeps the text
        upd_row_sync();
    }
    upd_render();
}

void upd_page_enter()
{
    s_upd_want_scan = true;
    s_upd_op_err = 0;
    /* the page was left (or the app closed) while a job ran: pick its state up again */
    const int r = phone_update_check_take(&s_upd_ch);
    if (r == PHONE_UPD_CHECK_BUSY) {
        s_upd_checking = true;
    } else if (r != PHONE_UPD_CHECK_IDLE) {
        s_upd_checking = false;
        s_upd_verdict = r;
    }
    const int p = phone_update_download_progress();
    if (p < 0 && !phone_update_download_busy()) {
        s_upd_op_err = -p;
    }
    if (s_upd_verdict == 0 && !s_upd_checking && phone_update_net_kind() == 1) {
        upd_start_check();                      // the JSON is a few hundred bytes: Wi-Fi only here
    }
    upd_refresh();
}

lv_obj_t *upd_button(lv_obj_t *parent, const char *text, uint32_t bg, lv_event_cb_t cb)
{
    lv_obj_t *b = make_menu_btn(parent, text, bg, COLOR_TEXT, cb);
    lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
    return b;
}

/* key / value row whose value (font 16, right aligned) may wrap to a second line: version + state */
lv_obj_t *upd_value_row(lv_obj_t *g, const char *key)
{
    lv_obj_t *v = kv_row(g, key);
    lv_obj_set_style_text_font(v, phone_font_by_size(16), 0);
    lv_obj_set_flex_grow(v, 1);
    lv_obj_set_style_pad_left(v, 12, 0);
    lv_label_set_long_mode(v, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(v, "");
    return v;
}

void build_update_page(lv_obj_t *root)
{
    lv_obj_t *p = make_page(root, T("Cập nhật phần mềm", "Software update"), PAGE_UPDATE);
    s_upd_notice = make_text(p, "", 0x6FCF97);
    lv_obj_add_flag(s_upd_notice, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *g = make_group(p, T("Phiên bản", "Version"));
    lv_obj_t *running = kv_row(g, T("Đang chạy", "Running"));
    lv_label_set_text(running, esp_app_get_description()->version);
    lv_obj_set_style_text_font(running, phone_font_by_size(16), 0);  // a dev version is long: keep it off the key
    s_upd_net_val = upd_value_row(g, T("Trên mạng", "Online"));
    s_upd_card_val = upd_value_row(g, T("Trên thẻ nhớ", "On the card"));
    lv_obj_t *beta = switch_row(g, T("Kênh Beta (bản thử nghiệm)", "Beta channel (test builds)"), phone_update_beta(),
                                [](lv_event_t *e) {
        phone_update_set_beta(lv_obj_has_state(static_cast<lv_obj_t *>(lv_event_get_target(e)), LV_STATE_CHECKED));
        s_upd_verdict = 0;
        if (s_upd_checking) {
            s_upd_recheck = true;       // the running check is for the other channel: run another after it
        } else {
            upd_start_check();
        }
        upd_row_sync();
    });
    (void)beta;
    group_end(g);

    g = make_group(p, T("Bản mới", "New version"));
    lv_obj_set_style_pad_all(g, 16, 0);
    lv_obj_set_style_pad_row(g, 12, 0);
    s_upd_status = make_text(g, "", COLOR_TEXT);
    s_upd_bar = lv_bar_create(g);
    lv_obj_set_size(s_upd_bar, LV_PCT(100), 10);
    lv_bar_set_range(s_upd_bar, 0, 100);
    lv_obj_set_style_bg_color(s_upd_bar, lv_color_hex(0x2A333C), 0);
    lv_obj_set_style_bg_color(s_upd_bar, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
    lv_obj_add_flag(s_upd_bar, LV_OBJ_FLAG_HIDDEN);

    s_upd_btn_check = upd_button(p, T("Kiểm tra", "Check"), COLOR_ACCENT, [](lv_event_t *) { upd_start_check(); });
    lv_obj_remove_flag(s_upd_btn_check, LV_OBJ_FLAG_HIDDEN);
    s_upd_btn_dl = upd_button(p, T("Tải về", "Download"), COLOR_ACCENT, [](lv_event_t *) {
        if (s_upd_verdict <= 0 || s_upd_ch.cable_only) {
            return;
        }
        if (phone_update_net_kind() == 2) {
            char body[160];
            snprintf(body, sizeof(body), T("Đang dùng dữ liệu di động (4G). Gói cập nhật khoảng %u.%u MB.",
                                           "You are on mobile data (4G). The update is about %u.%u MB."),
                     static_cast<unsigned>(s_upd_ch.size / 1000000), static_cast<unsigned>(s_upd_ch.size % 1000000 / 100000));
            upd_confirm(UCF_DL_4G, T("Tải qua 4G?", "Download over 4G?"), body, T("Tải về", "Download"));
        } else {
            upd_start_download();
        }
    });
    s_upd_btn_cancel = upd_button(p, T("Dừng tải", "Stop"), 0x2A333C, [](lv_event_t *) { phone_update_download_cancel(); });
    s_upd_btn_inst = upd_version_button(p, T("Cài đặt", "Install"), 0x27AE60, [](lv_event_t *) {
        upd_confirm(UCF_INSTALL, T("Cài bản mới?", "Install the new version?"),
                    T("Máy khởi động vào trình cập nhật và ghi phần mềm mới, mất vài phút. Đừng tắt máy hoặc rút thẻ nhớ.",
                      "The phone restarts into the updater and writes the new software, taking a few minutes. "
                      "Do not power off or remove the card."),
                    T("Cài đặt", "Install"));
    });
    s_upd_btn_prev = upd_version_button(p, T("Về bản trước", "Restore previous"), 0x2A333C, [](lv_event_t *) {
        upd_confirm(UCF_RESTORE, T("Về bản trước?", "Restore the previous version?"),
                    T("Máy khởi động vào trình cập nhật và ghi lại bản đã sao lưu trên thẻ nhớ.",
                      "The phone restarts into the updater and writes back the backup on the card."),
                    T("Về bản trước", "Restore"));
    });

    s_upd_list_cap = make_caption(p, T("File .bin trên thẻ nhớ (chép tay)", ".bin files on the card (copied by hand)"));
    s_upd_list_card = make_card(p);
    upd_show(s_upd_list_cap, false);
    upd_show(s_upd_list_card, false);
}

void on_timer(lv_timer_t *t)
{
    if (s_scan_done.exchange(false)) {
        scan_spin_stop();
        if (s_cur_page == PAGE_WIFI) {
            refresh_wifi_list();
        }
        if (!s_connect_requested && phone_net_is_enabled()) {
            phone_net_enable();     /* the scan paused auto reconnect: resume it (no-op when connected) */
        }
    }
    /* the switch follows quick settings */
    if (s_wifi_sw && lv_obj_has_state(s_wifi_sw, LV_STATE_CHECKED) != phone_net_is_enabled()) {
        s_wifi_on = phone_net_is_enabled();
        if (s_wifi_on) {
            lv_obj_add_state(s_wifi_sw, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(s_wifi_sw, LV_STATE_CHECKED);
            set_list_empty(true);
        }
        if (s_wifi_body) {
            if (s_wifi_on) {
                lv_obj_remove_flag(s_wifi_body, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_wifi_body, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
    upd_row_sync();
    if (s_cur_page == PAGE_WIFI) {
        refresh_wifi_status();
        refresh_saved();
    } else if (s_cur_page == PAGE_UPDATE) {
        upd_refresh();
    } else if (s_cur_page == PAGE_SOUND) {
        sync_sound_page();
    } else if (s_cur_page == PAGE_DISPLAY && !lv_obj_has_state(s_bri_slider, LV_STATE_PRESSED)) {
        /* follow quick settings */
        const int bri = phone_pref_get("bri", 100);
        if (lv_slider_get_value(s_bri_slider) != bri) {
            lv_slider_set_value(s_bri_slider, bri, LV_ANIM_OFF);
            lv_label_set_text_fmt(s_bri_val, "%d%%", bri);
        }
    } else if (s_cur_page == PAGE_DATETIME) {
        dt_refresh();
    } else if (s_cur_page == PAGE_SPEED) {
        speed_refresh();
    } else if (s_cur_page == PAGE_MEM) {
        mem_refresh();
        sd_refresh();
    } else if (s_cur_page == PAGE_CELL) {
        cell_refresh();
    } else if (s_cur_page == PAGE_CELLULAR) {
        cellular_refresh();
    } else if (s_cur_page == PAGE_ABOUT) {
        static int tick;
        if ((++tick % 4) == 0) {
            refresh_about();
        }
    }
}


enum SliderIcons { ICONS_BRIGHTNESS, ICONS_VOLUME };

/* A sun of `side` pixels (the symbol font has none): a disc and eight rays */
lv_obj_t *sun_icon(lv_obj_t *parent, int side)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, side, side);
    lv_obj_remove_flag(box, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    const int disc = side * 3 / 7;
    const int ray = std::max(3, side / 7);
    glyph_part(box, (side - disc) / 2, (side - disc) / 2, disc, disc, LV_RADIUS_CIRCLE, 0, true);
    const float r = (side - ray) / 2.0f;
    for (int i = 0; i < 8; i++) {
        const float a = i * 3.14159265f / 4;
        const int x = static_cast<int>(lroundf(r + r * cosf(a)));
        const int y = static_cast<int>(lroundf(r + r * sinf(a)));
        glyph_part(box, x, y, ray, ray, LV_RADIUS_CIRCLE, 0, true);
    }
    return box;
}

lv_obj_t *symbol_icon(lv_obj_t *parent, const char *symbol)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_TEXT), 0);
    lv_label_set_text(l, symbol);
    return l;
}

/* A card with the value above a slider, and an icon at each end of the slider (low, high) */
lv_obj_t *build_slider_card(lv_obj_t *root, const char *title, const char *caption, int page, int min, int value,
                            SliderIcons icons, lv_event_cb_t cb, lv_event_cb_t done_cb, lv_obj_t **val_out)
{
    lv_obj_t *p = make_page(root, title, page);
    lv_obj_t *card = make_group(p, caption);
    lv_obj_set_style_pad_all(card, 16, 0);
    lv_obj_set_style_pad_row(card, 16, 0);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *val = lv_label_create(card);
    lv_label_set_text_fmt(val, "%d%%", value);
    lv_obj_set_style_text_color(val, lv_color_hex(COLOR_TEXT), 0);
    *val_out = val;

    lv_obj_t *row = lv_obj_create(card);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 18, 0);
    /* the knob (pad 9 around the 14 px bar) reaches 9 px above and below the bar: room for it, and no
     * clipping by the row */
    lv_obj_set_style_pad_ver(row, 10, 0);
    lv_obj_add_flag(row, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    if (icons == ICONS_BRIGHTNESS) {
        sun_icon(row, 18);
    } else {
        symbol_icon(row, LV_SYMBOL_MUTE);
    }
    lv_obj_t *s = lv_slider_create(row);
    lv_obj_set_flex_grow(s, 1);
    lv_obj_set_height(s, 14);
    lv_obj_set_style_pad_all(s, 9, LV_PART_KNOB);
    lv_obj_set_ext_click_area(s, 16);
    lv_obj_set_style_bg_color(s, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s, lv_color_hex(COLOR_ACCENT), LV_PART_KNOB);
    lv_slider_set_range(s, min, 100);
    lv_slider_set_value(s, value, LV_ANIM_OFF);
    lv_obj_add_event_cb(s, cb, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_event_cb(s, done_cb, LV_EVENT_RELEASED, nullptr);
    if (icons == ICONS_BRIGHTNESS) {
        sun_icon(row, 28);
    } else {
        symbol_icon(row, LV_SYMBOL_VOLUME_MAX);
    }
    return s;
}

constexpr int TZ_MAX = 24;
lv_obj_t *s_root;
lv_obj_t *s_guard;          // touch guard over the navigation strip, kept in front of the pages
lv_obj_t *s_lang_check[2];
lv_obj_t *s_tz_check[TZ_MAX];

void lang_update_checks()
{
    int cur = static_cast<int>(phone_lang_get());
    for (int i = 0; i < 2; i++) {
        if (s_lang_check[i]) {
            lv_label_set_text(s_lang_check[i], i == cur ? LV_SYMBOL_OK : "");
        }
    }
}

void tz_update_checks()
{
    int cur = phone_tz_get();
    for (int i = 0; i < TZ_MAX; i++) {
        if (s_tz_check[i]) {
            lv_label_set_text(s_tz_check[i], i == cur ? LV_SYMBOL_OK : "");
        }
    }
}

void build_ui();

void rebuild_cb(void *)
{
    if (s_root) {
        lv_obj_delete(s_root);
        s_root = nullptr;
    }
    build_ui();
    show_page(PAGE_LANG);
    phone_power_confirm(PHONE_POWER_RESTART_LANG);
}

void on_lang_pick(lv_event_t *e)
{
    int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (idx == static_cast<int>(phone_lang_get())) {
        return;
    }
    phone_lang_set(static_cast<phone_lang_t>(idx));
    lv_async_call(rebuild_cb, nullptr);
}

void on_tz_pick(lv_event_t *e)
{
    phone_tz_set(static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e))));
    tz_update_checks();
}

/* ---------------- Date & time (phone_clock) ---------------- */

lv_obj_t *s_dt_auto_sw;
lv_obj_t *s_dt_tz_auto_sw;
lv_obj_t *s_dt_24h_sw;
lv_obj_t *s_dt_rows[3];         // date, time, time zone: dimmed and not clickable while automatic
lv_obj_t *s_dt_vals[3];
lv_obj_t *s_dt_status;
bool s_dt_no_net;               // the last "Sync now" found no network

enum { DT_DATE, DT_TIME, DT_TZ };

void set_text_if(lv_obj_t *l, const char *text)
{
    if (l && strcmp(lv_label_get_text(l), text) != 0) {
        lv_label_set_text(l, text);
    }
}

void dt_row_enable(lv_obj_t *row, bool on)
{
    if (!row) {
        return;
    }
    lv_obj_set_style_opa(row, on ? LV_OPA_COVER : LV_OPA_40, 0);
    if (on) {
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
    }
}

void date_text(const struct tm *tm, char *buf, size_t len)
{
    static const char *const MON[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (phone_lang_get() == PHONE_LANG_EN) {
        snprintf(buf, len, "%d %s %d", tm->tm_mday, MON[tm->tm_mon % 12], tm->tm_year + 1900);
    } else {
        snprintf(buf, len, "%02d/%02d/%d", tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900);
    }
}

void dt_refresh()
{
    if (!s_root || !s_pages[PAGE_DATETIME]) {
        return;
    }
    const bool aut = phone_clock_auto();
    const bool tz_aut = phone_clock_tz_auto();
    dt_row_enable(s_dt_rows[DT_DATE], !aut);
    dt_row_enable(s_dt_rows[DT_TIME], !aut);
    dt_row_enable(s_dt_rows[DT_TZ], !tz_aut);
    const time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    char buf[96], v[64];
    date_text(&tm, v, sizeof(v));
    snprintf(buf, sizeof(buf), "%s  " LV_SYMBOL_RIGHT, v);
    set_text_if(s_dt_vals[DT_DATE], buf);
    phone_clock_hhmm(&tm, v, sizeof(v));
    snprintf(buf, sizeof(buf), "%s  " LV_SYMBOL_RIGHT, v);
    set_text_if(s_dt_vals[DT_TIME], buf);
    if (tz_aut) {
        phone_clock_tz_label(v, sizeof(v));
    } else {
        strlcpy(v, phone_tz_label(phone_tz_get()), sizeof(v));
    }
    snprintf(buf, sizeof(buf), "%s  " LV_SYMBOL_RIGHT, v);
    set_text_if(s_dt_vals[DT_TZ], buf);
    if (phone_clock_syncing()) {
        strlcpy(buf, T("Đang đồng bộ…", "Syncing…"), sizeof(buf));
    } else if (s_dt_no_net) {
        strlcpy(buf, T("Chưa có mạng", "No network"), sizeof(buf));
    } else if (const time_t at = phone_clock_last_sync()) {
        struct tm st;
        localtime_r(&at, &st);
        phone_clock_hhmm(&st, v, sizeof(v));
        snprintf(buf, sizeof(buf), "%s %s", T("Đã đồng bộ lúc", "Synced at"), v);
    } else {
        strlcpy(buf, T("Chưa đồng bộ", "Not synced yet"), sizeof(buf));
    }
    set_text_if(s_dt_status, buf);
}

lv_obj_t *dt_nav_row(lv_obj_t *card, const char *text, int page, int idx)
{
    lv_obj_t *row = grouped_row(card, text, on_open_page, reinterpret_cast<void *>(static_cast<intptr_t>(page)));
    lv_obj_t *v = lv_label_create(row);
    lv_obj_set_style_text_color(v, lv_color_hex(COLOR_SUB), 0);
    lv_label_set_text(v, "");
    s_dt_rows[idx] = row;
    s_dt_vals[idx] = v;
    return row;
}

void build_datetime_page(lv_obj_t *root)
{
    lv_obj_t *p = make_page(root, T("Ngày và giờ", "Date & time"), PAGE_DATETIME);
    lv_obj_t *g = make_card(p);
    s_dt_auto_sw = switch_row(g, T("Giờ tự động", "Automatic time"), phone_clock_auto(), [](lv_event_t *e) {
        phone_clock_set_auto(lv_obj_has_state(static_cast<lv_obj_t *>(lv_event_get_target(e)), LV_STATE_CHECKED));
        s_dt_no_net = false;
        dt_refresh();
    });
    dt_nav_row(g, T("Ngày", "Date"), PAGE_SETTIME, DT_DATE);
    dt_nav_row(g, T("Giờ", "Time"), PAGE_SETTIME, DT_TIME);
    group_end(g);

    g = make_card(p);
    s_dt_tz_auto_sw = switch_row(g, T("Múi giờ tự động", "Automatic time zone"), phone_clock_tz_auto(), [](lv_event_t *e) {
        phone_clock_set_tz_auto(lv_obj_has_state(static_cast<lv_obj_t *>(lv_event_get_target(e)), LV_STATE_CHECKED));
        dt_refresh();
    });
    dt_nav_row(g, T("Múi giờ", "Time zone"), PAGE_TZ, DT_TZ);
    group_end(g);

    g = make_card(p);
    s_dt_24h_sw = switch_row(g, T("Định dạng 24 giờ", "24-hour format"), !phone_clock_is_12h(), [](lv_event_t *e) {
        phone_clock_set_12h(!lv_obj_has_state(static_cast<lv_obj_t *>(lv_event_get_target(e)), LV_STATE_CHECKED));
        dt_refresh();
    });
    group_end(g);

    lv_obj_t *btn = make_menu_btn(p, T("Đồng bộ giờ", "Sync now"), COLOR_ROW, COLOR_TEXT, [](lv_event_t *) {
        s_dt_no_net = !phone_clock_sync_now();
        dt_refresh();
    });
    lv_obj_set_style_margin_top(btn, 8, 0);
    s_dt_status = make_text(p, "", COLOR_SUB);
    lv_obj_set_style_text_align(s_dt_status, LV_TEXT_ALIGN_CENTER, 0);
    dt_refresh();
}

/* Set date and time: day, month, year, hour, minute (+ AM/PM in 12-hour format) */
constexpr int YEAR_FIRST = 2025;
constexpr int YEAR_LAST = 2099;
lv_obj_t *s_st_roll[6];         // day, month, year, hour, minute, AM/PM
enum { ST_DAY, ST_MON, ST_YEAR, ST_HOUR, ST_MIN, ST_AMPM };

int days_in(int y, int m)
{
    int d = 31;
    while (d > 28 && !phone_clock_valid_date(y, m, d)) {
        d--;
    }
    return d;
}

/* the day roller holds 31 days: a day past the end of the month moves back to its last day */
void settime_clamp()
{
    const int y = YEAR_FIRST + static_cast<int>(lv_roller_get_selected(s_st_roll[ST_YEAR]));
    const int m = 1 + static_cast<int>(lv_roller_get_selected(s_st_roll[ST_MON]));
    const int last = days_in(y, m);
    if (static_cast<int>(lv_roller_get_selected(s_st_roll[ST_DAY])) + 1 > last) {
        lv_roller_set_selected(s_st_roll[ST_DAY], last - 1, LV_ANIM_ON);
    }
}

lv_obj_t *make_roller(lv_obj_t *parent, const char *opts, int width)
{
    lv_obj_t *r = lv_roller_create(parent);
    lv_roller_set_options(r, opts, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(r, 3);
    lv_obj_set_width(r, width);
    lv_obj_set_style_text_font(r, phone_font_by_size(24), 0);
    lv_obj_set_style_text_font(r, phone_font_by_size(24), LV_PART_SELECTED);
    lv_obj_set_style_bg_color(r, lv_color_hex(COLOR_ROW), 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(r, 0, 0);
    lv_obj_set_style_radius(r, 14, 0);
    lv_obj_set_style_text_color(r, lv_color_hex(COLOR_SUB), 0);
    lv_obj_set_style_text_align(r, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_color(r, lv_color_hex(COLOR_ACCENT), LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_PART_SELECTED);
    lv_obj_set_style_text_color(r, lv_color_hex(COLOR_TEXT), LV_PART_SELECTED);
    return r;
}

lv_obj_t *roller_line(lv_obj_t *parent)
{
    lv_obj_t *line = lv_obj_create(parent);
    lv_obj_remove_style_all(line);
    lv_obj_set_size(line, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(line, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(line, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(line, 10, 0);
    lv_obj_remove_flag(line, LV_OBJ_FLAG_SCROLLABLE);
    return line;
}

/* "01\n02\n..." from first to last */
void number_opts(char *buf, size_t len, int first, int last, bool two_digits)
{
    size_t n = 0;
    for (int v = first; v <= last && n + 6 < len; v++) {
        n += snprintf(buf + n, len - n, two_digits ? "%02d%s" : "%d%s", v, v < last ? "\n" : "");
    }
}

void build_settime_page(lv_obj_t *root)
{
    lv_obj_t *p = make_page(root, T("Đặt ngày và giờ", "Set date & time"), PAGE_SETTIME);
    static char opts[480];
    make_caption(p, T("Ngày", "Date"));
    lv_obj_t *line = roller_line(p);
    number_opts(opts, sizeof(opts), 1, 31, true);
    s_st_roll[ST_DAY] = make_roller(line, opts, 96);
    number_opts(opts, sizeof(opts), 1, 12, true);
    s_st_roll[ST_MON] = make_roller(line, opts, 96);
    number_opts(opts, sizeof(opts), YEAR_FIRST, YEAR_LAST, false);
    s_st_roll[ST_YEAR] = make_roller(line, opts, 128);
    for (int i : {ST_MON, ST_YEAR}) {
        lv_obj_add_event_cb(s_st_roll[i], [](lv_event_t *) { settime_clamp(); }, LV_EVENT_VALUE_CHANGED, nullptr);
    }
    lv_obj_add_event_cb(s_st_roll[ST_DAY], [](lv_event_t *) { settime_clamp(); }, LV_EVENT_VALUE_CHANGED, nullptr);

    make_caption(p, T("Giờ", "Time"));
    line = roller_line(p);
    const bool h12 = phone_clock_is_12h();
    number_opts(opts, sizeof(opts), h12 ? 1 : 0, h12 ? 12 : 23, !h12);
    s_st_roll[ST_HOUR] = make_roller(line, opts, 96);
    number_opts(opts, sizeof(opts), 0, 59, true);
    s_st_roll[ST_MIN] = make_roller(line, opts, 96);
    s_st_roll[ST_AMPM] = h12 ? make_roller(line, "AM\nPM", 96) : nullptr;

    lv_obj_t *btn = make_menu_btn(p, T("Lưu", "Save"), COLOR_ACCENT, COLOR_TEXT, [](lv_event_t *) {
        settime_clamp();
        const int d = 1 + static_cast<int>(lv_roller_get_selected(s_st_roll[ST_DAY]));
        const int m = 1 + static_cast<int>(lv_roller_get_selected(s_st_roll[ST_MON]));
        const int y = YEAR_FIRST + static_cast<int>(lv_roller_get_selected(s_st_roll[ST_YEAR]));
        int h = static_cast<int>(lv_roller_get_selected(s_st_roll[ST_HOUR]));
        if (s_st_roll[ST_AMPM]) {
            h = (h + 1) % 12 + (lv_roller_get_selected(s_st_roll[ST_AMPM]) ? 12 : 0);    // 12 AM = 0, 12 PM = 12
        }
        const int mi = static_cast<int>(lv_roller_get_selected(s_st_roll[ST_MIN]));
        phone_clock_set_manual(y, m, d, h, mi);
        show_page(PAGE_DATETIME);
    });
    lv_obj_set_style_margin_top(btn, 16, 0);
}

/* the rollers show the time now each time the page opens */
void settime_load()
{
    if (!s_st_roll[ST_DAY]) {
        return;
    }
    const time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    int y = tm.tm_year + 1900;
    y = y < YEAR_FIRST ? YEAR_FIRST : y > YEAR_LAST ? YEAR_LAST : y;
    lv_roller_set_selected(s_st_roll[ST_YEAR], y - YEAR_FIRST, LV_ANIM_OFF);
    lv_roller_set_selected(s_st_roll[ST_MON], tm.tm_mon, LV_ANIM_OFF);
    lv_roller_set_selected(s_st_roll[ST_DAY], tm.tm_mday - 1, LV_ANIM_OFF);
    if (s_st_roll[ST_AMPM]) {
        bool pm = false;
        const int h = phone_clock_to_12h(tm.tm_hour, &pm);
        lv_roller_set_selected(s_st_roll[ST_HOUR], h - 1, LV_ANIM_OFF);
        lv_roller_set_selected(s_st_roll[ST_AMPM], pm ? 1 : 0, LV_ANIM_OFF);
    } else {
        lv_roller_set_selected(s_st_roll[ST_HOUR], tm.tm_hour, LV_ANIM_OFF);
    }
    lv_roller_set_selected(s_st_roll[ST_MIN], tm.tm_min, LV_ANIM_OFF);
}

/* ---------------- Wallpaper (phone_wallpaper, picker in phone_wall_picker) ---------------- */

lv_obj_t *s_disp_wall_val;      // "Wallpaper" row on the Display page: the home picture in use
lv_obj_t *s_wall_prev[2];       // previews of the home and lock pictures
lv_obj_t *s_wall_name[2];
lv_obj_t *s_wall_blur;

void wall_src_label(phone_wall_target_t t, char *buf, size_t len)
{
    char src[PHONE_WALL_SRC_MAX];
    phone_wallpaper_get(t, src, sizeof(src));
    const int d = phone_wall_default_index(src);
    if (t == PHONE_WALL_LOCK && !src[0]) {
        strlcpy(buf, T("Giống màn chính", "Same as home"), len);
    } else if (d >= 0) {
        snprintf(buf, len, "%s %d", T("Mặc định", "Built-in"), d + 1);
    } else {
        strlcpy(buf, src, len);
    }
    if (phone_wallpaper_missing(t)) {
        strlcat(buf, T(" (ảnh không còn)", " (picture gone)"), len);
    }
}

/* LVGL context: previews, names and the blur switch as they are now */
void disp_wall_refresh()
{
    if (!s_root || !s_disp_wall_val) {
        return;
    }
    char name[80], buf[96];
    wall_src_label(PHONE_WALL_HOME, name, sizeof(name));
    if (strlen(name) > 18) {
        strlcpy(name + 15, "...", sizeof(name) - 15);     /* a long DCIM file name stays clear of the row title */
    }
    snprintf(buf, sizeof(buf), "%s  " LV_SYMBOL_RIGHT, name);
    lv_label_set_text(s_disp_wall_val, buf);
}

void wall_refresh()
{
    if (!s_root || !s_pages[PAGE_WALL]) {
        return;
    }
    for (int t = 0; t < 2; t++) {
        const lv_image_dsc_t *img = phone_wallpaper_image(static_cast<phone_wall_target_t>(t));
        lv_image_set_src(s_wall_prev[t], img ? img : &esp_brookesia_image_middle_wallpaper_dark_480_480);
        lv_obj_invalidate(s_wall_prev[t]);
        char name[PHONE_WALL_SRC_MAX + 32];
        wall_src_label(static_cast<phone_wall_target_t>(t), name, sizeof(name));
        lv_label_set_text(s_wall_name[t], name);
    }
    if (phone_wallpaper_blur()) {
        lv_obj_add_state(s_wall_blur, LV_STATE_CHECKED);
    } else {
        lv_obj_remove_state(s_wall_blur, LV_STATE_CHECKED);
    }
}

void wall_applied()
{
    show_page(PAGE_WALL);
}

void on_wall_preview(lv_event_t *e)
{
    const auto t = static_cast<phone_wall_target_t>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    ensure_page(PAGE_WALL_PICK);
    lv_label_set_text(lv_obj_get_child(s_pages[PAGE_WALL_PICK], 0),
                      t == PHONE_WALL_HOME ? T("Ảnh màn chính", "Home picture") : T("Ảnh màn khóa", "Lock picture"));
    show_page(PAGE_WALL_PICK);
    phone_wall_picker_open(s_pages[PAGE_WALL_PICK], t, wall_applied);
}

lv_obj_t *wall_preview(lv_obj_t *parent, phone_wall_target_t t, const char *caption)
{
    lv_obj_t *col = lv_obj_create(parent);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, 190, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(col, 6, 0);
    lv_obj_add_flag(col, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(col, on_wall_preview, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<intptr_t>(t)));
    lv_obj_t *im = lv_image_create(col);
    lv_obj_set_size(im, 150, 250);        // 480x800 at 5/16
    lv_image_set_inner_align(im, LV_IMAGE_ALIGN_COVER);
    lv_obj_set_style_radius(im, 14, 0);
    lv_obj_set_style_clip_corner(im, true, 0);
    lv_obj_set_style_border_width(im, 2, 0);
    lv_obj_set_style_border_color(im, lv_color_hex(0x3A434D), 0);
    lv_obj_set_style_border_color(im, lv_color_hex(COLOR_ACCENT), LV_STATE_PRESSED);
    lv_obj_add_flag(im, LV_OBJ_FLAG_EVENT_BUBBLE);
    s_wall_prev[t] = im;
    lv_obj_t *l = lv_label_create(col);
    lv_label_set_text(l, caption);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_t *n = lv_label_create(col);
    lv_obj_set_width(n, LV_PCT(100));
    lv_label_set_long_mode(n, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(n, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(n, phone_font_by_size(16), 0);
    lv_obj_set_style_text_color(n, lv_color_hex(COLOR_SUB), 0);
    s_wall_name[t] = n;
    return col;
}

void build_wall_page(lv_obj_t *root)
{
    lv_obj_t *p = make_page(root, T("Hình nền", "Wallpaper"), PAGE_WALL);
    lv_obj_t *card = make_card(p);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_ver(card, 16, 0);
    wall_preview(card, PHONE_WALL_HOME, T("Màn chính", "Home screen"));
    wall_preview(card, PHONE_WALL_LOCK, T("Màn khóa", "Lock screen"));
    lv_obj_t *hint = make_text(p, T("Chạm vào một ảnh để đổi.", "Tap a picture to change it."), COLOR_SUB);
    lv_obj_set_style_text_font(hint, phone_font_by_size(16), 0);
    lv_obj_set_style_pad_left(hint, 12, 0);
    lv_obj_t *g = make_card(p);
    lv_obj_set_style_margin_top(g, 8, 0);
    s_wall_blur = switch_row(g, T("Làm mờ màn khóa", "Blur the lock screen"), phone_wallpaper_blur(), [](lv_event_t *e) {
        phone_wallpaper_set_blur(lv_obj_has_state(static_cast<lv_obj_t *>(lv_event_get_target(e)), LV_STATE_CHECKED));
    });
    group_end(g);
    /* a picture built in the background (choice, blur) shows here when it is ready; once for the app's life */
    static bool s_watching;
    if (!s_watching) {
        s_watching = true;
        phone_wallpaper_on_change([](phone_wall_target_t) {
            wall_refresh();
        });
    }
}

/* Pages that are seldom opened are built the first time they are shown: they took ~190 ms of the
 * ~240 ms that opening Settings spent building widgets (perf 2026-12-01) */
bool is_lazy(int page)
{
    return page == PAGE_PASS || page == PAGE_TZ || page == PAGE_SPEED || page == PAGE_CELL || page == PAGE_CELLULAR ||
           page == PAGE_MEM || page == PAGE_ABOUT || page == PAGE_UPDATE || page == PAGE_WALL || page == PAGE_WALL_PICK ||
           page == PAGE_DATETIME || page == PAGE_SETTIME;
}

void ensure_page(int page)
{
    if (!s_root || !is_lazy(page) || s_pages[page]) {
        return;
    }
    lv_obj_t *root = s_root;
    switch (page) {
    case PAGE_PASS: {
        lv_obj_t *pass = make_page(root, T("Mật khẩu", "Password"), PAGE_PASS);
        s_pass_title = make_text(pass, "", COLOR_SUB);
        lv_obj_t *pass_row = lv_obj_create(pass);
        lv_obj_remove_style_all(pass_row);
        lv_obj_set_width(pass_row, LV_PCT(100));
        lv_obj_set_height(pass_row, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(pass_row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(pass_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(pass_row, 12, 0);
        lv_obj_remove_flag(pass_row, LV_OBJ_FLAG_SCROLLABLE);
        s_pass_ta = lv_textarea_create(pass_row);
        lv_obj_set_flex_grow(s_pass_ta, 1);
        lv_obj_t *eye = lv_obj_create(pass_row);
        lv_obj_remove_style_all(eye);
        lv_obj_set_size(eye, 64, 56);
        lv_obj_add_flag(eye, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_radius(eye, 28, 0);
        lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(eye, lv_color_hex(COLOR_ROW), LV_STATE_PRESSED);
        lv_obj_add_event_cb(eye, on_eye_toggle, LV_EVENT_CLICKED, nullptr);
        s_eye_lbl = lv_label_create(eye);
        lv_obj_set_style_text_color(s_eye_lbl, lv_color_hex(COLOR_TEXT), 0);
        lv_label_set_text(s_eye_lbl, LV_SYMBOL_EYE_OPEN);
        lv_obj_center(s_eye_lbl);
        lv_textarea_set_one_line(s_pass_ta, true);
        lv_textarea_set_password_mode(s_pass_ta, true);
        lv_textarea_set_placeholder_text(s_pass_ta, T("Nhập mật khẩu", "Enter password"));
        lv_obj_t *kb = phone_keyboard_create(root, s_pass_ta);
        lv_obj_set_size(kb, LV_PCT(100), 300);
        lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, -NAV_STRIP_H);    /* above the touch guard */
        lv_obj_add_event_cb(kb, on_pass_ready, LV_EVENT_READY, nullptr);
        lv_obj_add_event_cb(kb, on_kb_cancel, LV_EVENT_CANCEL, nullptr);
        lv_obj_add_event_cb(s_pass_ta, on_pass_click, LV_EVENT_CLICKED, nullptr);
        lv_obj_add_flag(kb, LV_OBJ_FLAG_HIDDEN);
        s_kb = kb;
        break;
    }
    case PAGE_TZ: {
        lv_obj_t *tz = make_page(root, T("Múi giờ", "Time zone"), PAGE_TZ);
        for (int i = 0; i < phone_tz_count() && i < TZ_MAX; i++) {
            lv_obj_t *row = make_row(tz, phone_tz_label(i), "", on_tz_pick, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
            s_tz_check[i] = lv_obj_get_child(row, 1);
        }
        tz_update_checks();
        break;
    }
    case PAGE_SPEED:
        build_speed_page(root);
        break;
    case PAGE_WALL:
        build_wall_page(root);
        break;
    case PAGE_WALL_PICK:
        make_page(root, "", PAGE_WALL_PICK);    /* title set when opened; filled by phone_wall_picker */
        break;
    case PAGE_DATETIME:
        build_datetime_page(root);
        break;
    case PAGE_SETTIME:
        build_settime_page(root);
        break;
    case PAGE_CELL:
        build_cell_page(root);
        break;
    case PAGE_CELLULAR:
        build_cellular_page(root);
        break;
    case PAGE_MEM:
        build_mem_page(root);
        break;
    case PAGE_UPDATE:
        build_update_page(root);
        break;
    case PAGE_ABOUT: {
        lv_obj_t *about = make_page(root, T("Giới thiệu", "About"), PAGE_ABOUT);
        make_text(about, "KSDIY ESP32-P4C5", COLOR_TEXT);
        make_text(about, "ESP32-P4 + ESP32-C5 · 480×800", COLOR_SUB);
        lv_obj_t *dev = make_group(about, T("Thiết bị", "Device"));
        const char *keys[5] = {"Chip", "RAM", "PSRAM", "Flash", "MAC"};
        for (int i = 0; i < 5; i++) {
            s_about_vals[i] = kv_row(dev, keys[i]);
        }
        secret_attach(SEC_MAC, s_about_vals[4]);
        group_end(dev);

        lv_obj_t *sw = make_group(about, T("Phần mềm", "Software"));
        const esp_app_desc_t *app = esp_app_get_description();
        char ver[40];
        sw_row(sw, T("Phiên bản", "Version"), app->version);
        snprintf(ver, sizeof(ver), "%s %.5s", app->date, app->time);
        sw_row(sw, T("Ngày build", "Built"), ver);
        sw_row(sw, "ESP-IDF", esp_get_idf_version());
        s_c5_ver_val = kv_row(sw, T("Firmware Wi-Fi (C5)", "Wi-Fi firmware (C5)"));
        snprintf(ver, sizeof(ver), "%d.%d.%d", ESP_HOSTED_VERSION_MAJOR_1, ESP_HOSTED_VERSION_MINOR_1, ESP_HOSTED_VERSION_PATCH_1);
        sw_row(sw, "ESP-Hosted", ver);
        snprintf(ver, sizeof(ver), "%d.%d.%d", LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH);
        sw_row(sw, "LVGL", ver);
        snprintf(ver, sizeof(ver), "%d.%d.%d", BROOKESIA_CORE_VER_MAJOR, BROOKESIA_CORE_VER_MINOR, BROOKESIA_CORE_VER_PATCH);
        sw_row(sw, "Brookesia", ver);
        group_end(sw);

        /* Checked once when the app opens: an I2C address probe per chip */
        lv_obj_t *hw = make_group(about, T("Phần cứng", "Hardware"));
        hw_row(hw, T("Màn hình", "Display"), "ST7102 480×800", 0);
        hw_row(hw, T("Cảm ứng", "Touch"), "ST7123", 0x55);
        hw_row(hw, "PMIC", "AXP2101", 0x34);
        hw_row(hw, T("Loa (codec)", "Speaker codec"), "ES8311", 0x18);
        hw_row(hw, T("Mic (codec)", "Mic codec"), "ES7210", 0x40);
        hw_row(hw, "IMU", "LSM6DS3TR-C", 0x6A);
        hw_row(hw, "Camera", "SC2336 (CSI)", 0);
        s_sd_val = kv_row(hw, T("Thẻ nhớ", "microSD"));
        group_end(hw);
        lv_obj_t *batt = make_group(about, T("Pin và nguồn", "Battery and power"));
        const char *bkeys[6] = {T("Trạng thái", "Status"), T("Mức pin", "Level"), "USB", T("Điện áp hệ thống", "System voltage"),
                                T("Bộ sạc", "Charger"), T("Nhiệt độ PMIC", "PMIC temperature")};
        for (int i = 0; i < 6; i++) {
            s_batt_vals[i] = kv_row(batt, bkeys[i]);
        }
        group_end(batt);
        refresh_about();
        break;
    }
    default:
        break;
    }
    if (s_guard) {
        lv_obj_move_foreground(s_guard);     /* the touch guard stays over every page */
    }
}

void build_ui()
{
    memset(s_pages, 0, sizeof(s_pages));
    memset(s_about_vals, 0, sizeof(s_about_vals));
    memset(s_batt_vals, 0, sizeof(s_batt_vals));
    s_pass_title = s_pass_ta = s_eye_lbl = nullptr;
    s_upd_row_val = s_upd_notice = s_upd_status = s_upd_bar = nullptr;
    s_upd_verify_shown = false;
    s_upd_net_val = s_upd_card_val = nullptr;
    s_upd_btn_check = s_upd_btn_dl = s_upd_btn_cancel = s_upd_btn_inst = s_upd_btn_prev = nullptr;
    s_upd_list_cap = s_upd_list_card = nullptr;
    s_upd_dot = -1;
    s_upd_scan_have = false;
    s_upd_verdict = 0;
    s_upd_checking = false;
    s_upd_recheck = false;
    s_upd_confirm_kind = UCF_NONE;
    s_c5_ver_val = s_sd_val = nullptr;
    s_guard = nullptr;
    memset(s_lang_check, 0, sizeof(s_lang_check));
    memset(s_tz_check, 0, sizeof(s_tz_check));
    memset(s_dt_rows, 0, sizeof(s_dt_rows));
    s_disp_wall_val = nullptr;
    memset(s_dt_vals, 0, sizeof(s_dt_vals));
    memset(s_st_roll, 0, sizeof(s_st_roll));
    s_dt_auto_sw = s_dt_tz_auto_sw = s_dt_24h_sw = s_dt_status = nullptr;
    memset(s_speed_check, 0, sizeof(s_speed_check));
    s_speed_text = nullptr;
    s_mem_text = nullptr;
    s_sd_text = nullptr;
    s_cell_text = nullptr;
    s_cellular_sw = nullptr;
    s_cdata_sw = nullptr;
    memset(s_cellular_vals, 0, sizeof(s_cellular_vals));
    memset(s_secrets, 0, sizeof(s_secrets));
    s_cellular_hint = nullptr;
    s_usage_since = nullptr;
    s_cell_shown = SIZE_MAX;
    s_kb = nullptr;
    s_cur_page = PAGE_MAIN;
    s_wifi_on = phone_net_is_enabled();     /* also switched from quick settings */
    s_saved_sig[0] = '\0';   /* the saved list is rebuilt from scratch with the new widgets */

    lv_obj_t *scr = lv_screen_active();
    lv_obj_t *root = lv_obj_create(scr);
    s_root = root;
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(root, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_text_font(root, phone_font_by_size(20), 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *main_page = make_page(root, T("Cài đặt", "Settings"), PAGE_MAIN);
    lv_obj_t *g = make_group(main_page, T("Kết nối", "Connectivity"));
    group_row(g, LV_SYMBOL_WIFI, 0x2F80ED, "Wi-Fi", nullptr, PAGE_WIFI);
    group_row(g, "4G", 0x27AE60, T("Mạng di động", "Mobile network"), nullptr, PAGE_CELLULAR);
    group_end(g);

    g = make_group(main_page, T("Thiết bị", "Device"));
    group_row(g, LV_SYMBOL_IMAGE, 0xF2994A, T("Màn hình và độ sáng", "Display & brightness"), nullptr, PAGE_DISPLAY);
    group_row(g, LV_SYMBOL_AUDIO, 0xEB5757, T("Âm thanh", "Sound"), nullptr, PAGE_SOUND);
    group_end(g);

    g = make_group(main_page, T("Hệ thống", "System"));
    group_row(g, kIconGlobe, 0x9B51E0, T("Ngôn ngữ", "Language"), phone_lang_get() == PHONE_LANG_VI ? "Tiếng Việt" : "English", PAGE_LANG);
    group_row(g, kIconClock, 0x2D9CDB, T("Ngày và giờ", "Date & time"), nullptr, PAGE_DATETIME);
    group_row(g, LV_SYMBOL_POWER, 0xE5484D, T("Nguồn", "Power"), nullptr, PAGE_POWER);
    s_nav_val = group_row(g, LV_SYMBOL_HOME, 0x2F80ED, T("Điều hướng", "Navigation"), nav_mode_name(), PAGE_NAV);
    group_end(g);

    g = make_group(main_page, T("Thông tin", "Info"));
    s_upd_row_val = group_row(g, LV_SYMBOL_REFRESH, 0x27AE60, T("Cập nhật phần mềm", "Software update"), nullptr, PAGE_UPDATE);
    lv_obj_set_style_text_font(s_upd_row_val, phone_font_by_size(16), 0);  // fixed small size: the state words sit beside a long key
    upd_row_sync();
    group_row(g, kIconInfo, 0x6B7785, T("Giới thiệu", "About"), nullptr, PAGE_ABOUT);
    group_end(g);

    g = make_group(main_page, T("Gỡ lỗi", "Debug"));
    lv_obj_t *mon = switch_row(g, T("Thông số hệ thống", "System monitor"), phone_monitor_is_on(), [](lv_event_t *e) {
        phone_monitor_set(lv_obj_has_state(static_cast<lv_obj_t *>(lv_event_get_target(e)), LV_STATE_CHECKED));
    });
    add_tile(lv_obj_get_parent(mon), kIconChart, 0x27AE60);
    lv_obj_t *sdlog = switch_row(g, T("Ghi log vào thẻ nhớ", "Log to memory card"), phone_sdlog_is_on(), [](lv_event_t *e) {
        phone_sdlog_set(lv_obj_has_state(static_cast<lv_obj_t *>(lv_event_get_target(e)), LV_STATE_CHECKED));
    });
    add_tile(lv_obj_get_parent(sdlog), LV_SYMBOL_SD_CARD, 0x6B7785);
    group_row(g, LV_SYMBOL_DOWNLOAD, 0x2F80ED, T("Tốc độ mạng", "Network speed"), nullptr, PAGE_SPEED);
    group_row(g, LV_SYMBOL_CHARGE, 0xF2C94C, T("Tốc độ bộ nhớ", "Memory speed"), nullptr, PAGE_MEM);
    group_row(g, "4G", 0x27AE60, T("Kiểm tra module 4G", "4G module test"), nullptr, PAGE_CELL);
    group_end(g);

    lv_obj_t *wifi = make_page(root, "Wi-Fi", PAGE_WIFI);
    lv_obj_t *sw_card = make_card(wifi);
    s_wifi_sw = switch_row(sw_card, "Wi-Fi", s_wifi_on, on_wifi_toggle);
    group_end(sw_card);

    s_wifi_body = lv_obj_create(wifi);
    lv_obj_remove_style_all(s_wifi_body);
    lv_obj_set_width(s_wifi_body, LV_PCT(100));
    lv_obj_set_height(s_wifi_body, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_wifi_body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_wifi_body, 12, 0);
    lv_obj_remove_flag(s_wifi_body, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *st = make_group(s_wifi_body, T("Trạng thái", "Status"));
    lv_obj_t *st_row = lv_obj_create(st);
    lv_obj_remove_style_all(st_row);
    lv_obj_set_width(st_row, LV_PCT(100));
    lv_obj_set_height(st_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(st_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(st_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(st_row, 16, 0);
    lv_obj_remove_flag(st_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *info = lv_obj_create(st_row);
    lv_obj_remove_style_all(info);
    lv_obj_set_width(info, LV_PCT(100));
    lv_obj_set_height(info, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(info, LV_OBJ_FLAG_SCROLLABLE);
    s_wifi_status = lv_label_create(info);
    lv_obj_set_width(s_wifi_status, LV_PCT(100));
    lv_obj_set_style_text_color(s_wifi_status, lv_color_hex(COLOR_SUB), 0);
    group_end(st);

    s_saved_caption = make_caption(s_wifi_body, T("Mạng đã lưu", "Saved networks"));
    s_saved_card = make_card(s_wifi_body);
    s_saved_list = lv_obj_create(s_saved_card);
    lv_obj_remove_style_all(s_saved_list);
    lv_obj_set_width(s_saved_list, LV_PCT(100));
    lv_obj_set_height(s_saved_list, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_saved_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(s_saved_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_saved_caption, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_saved_card, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *head = lv_obj_create(s_wifi_body);
    lv_obj_remove_style_all(head);
    lv_obj_set_width(head, LV_PCT(100));
    lv_obj_set_height(head, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(head, LV_OBJ_FLAG_SCROLLABLE);
    s_wifi_list_cap = make_caption(head, T("Mạng khả dụng", "Available networks"));
    lv_obj_t *scan_btn = lv_obj_create(head);
    lv_obj_remove_style_all(scan_btn);
    lv_obj_set_size(scan_btn, 64, 56);
    lv_obj_add_flag(scan_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(scan_btn, 28, 0);
    lv_obj_set_style_bg_opa(scan_btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(scan_btn, lv_color_hex(COLOR_ROW), LV_STATE_PRESSED);
    lv_obj_add_event_cb(scan_btn, on_scan, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *ic = lv_label_create(scan_btn);
    lv_label_set_text(ic, LV_SYMBOL_REFRESH);
    s_scan_icon = ic;
    lv_obj_set_style_text_color(ic, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_center(ic);

    s_wifi_list = make_card(s_wifi_body);
    lv_obj_set_style_radius(s_wifi_list, 8, 0);
    set_list_empty(true);
    if (!s_wifi_on) {
        lv_obj_add_flag(s_wifi_body, LV_OBJ_FLAG_HIDDEN);
    }

    s_bri_slider = build_slider_card(root, T("Màn hình và độ sáng", "Display & brightness"), T("Độ sáng", "Brightness"),
                      PAGE_DISPLAY, 5, phone_pref_get("bri", 100), ICONS_BRIGHTNESS, on_brightness, on_brightness_done,
                      &s_bri_val);
    /* wallpaper: a row here, its page one level down (as on a phone) */
    lv_obj_t *wg = make_card(s_pages[PAGE_DISPLAY]);
    lv_obj_set_style_margin_top(wg, 8, 0);
    lv_obj_t *wrow = grouped_row(wg, T("Hình nền", "Wallpaper"), on_open_page, reinterpret_cast<void *>(static_cast<intptr_t>(PAGE_WALL)));
    s_disp_wall_val = lv_label_create(wrow);
    lv_obj_set_style_text_color(s_disp_wall_val, lv_color_hex(COLOR_SUB), 0);
    lv_label_set_text(s_disp_wall_val, "");
    group_end(wg);
    disp_wall_refresh();
    lv_obj_t *to = make_group(s_pages[PAGE_DISPLAY], T("Tự tắt màn hình", "Screen timeout"));
    for (int i = 0; i < phone_lock_timeout_count(); i++) {
        lv_obj_t *row = grouped_row(to, phone_lock_timeout_label(i), on_timeout_pick, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        s_to_check[i] = lv_label_create(row);
        lv_obj_set_style_text_color(s_to_check[i], lv_color_hex(COLOR_ACCENT), 0);
    }
    group_end(to);
    to_update_checks();

    s_muted = phone_pref_get("mute", 0) != 0;
    s_vol_slider = build_slider_card(root, T("Âm thanh", "Sound"), T("Âm lượng", "Volume"), PAGE_SOUND, 0,
                                     phone_pref_get("vol", 60), ICONS_VOLUME, on_volume, on_volume_done, &s_vol_val);
    lv_obj_t *sound_opts = make_group(s_pages[PAGE_SOUND], T("Tùy chọn", "Options"));
    s_mute_sw = switch_row(sound_opts, T("Tắt tiếng", "Mute"), s_muted, on_mute_toggle);
    group_end(sound_opts);
    if (s_muted) {
        lv_slider_set_value(s_vol_slider, 0, LV_ANIM_OFF);
        lv_label_set_text(s_vol_val, T("Tắt tiếng", "Muted"));
    }
    /* Navigation: applied at the next boot (each app takes its navigation bar mode when it is installed) */
    lv_obj_t *navp = make_page(root, T("Điều hướng", "Navigation"), PAGE_NAV);
    lv_obj_t *nav = make_group(navp, T("Cách điều hướng", "Navigation mode"));
    static const char *const nav_vi[] = {"3 phím", "Cử chỉ"};
    static const char *const nav_en[] = {"Three keys", "Gestures"};
    for (int i = 0; i < 2; i++) {
        lv_obj_t *row = grouped_row(nav, T(nav_vi[i], nav_en[i]), [](lv_event_t *e) {
            const bool bar = reinterpret_cast<intptr_t>(lv_event_get_user_data(e)) == 0;
            for (int k = 0; k < 2; k++) {
                lv_label_set_text(s_nav_check[k], (k == 0) == bar ? LV_SYMBOL_OK : "");
            }
            if (bar != phone_nav_bar()) {
                phone_nav_set_bar(bar);
                lv_label_set_text_fmt(s_nav_val, "%s  " LV_SYMBOL_RIGHT, nav_mode_name());
                phone_power_confirm(PHONE_POWER_RESTART_NAV);
            }
        }, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        s_nav_check[i] = lv_label_create(row);
        lv_obj_set_style_text_color(s_nav_check[i], lv_color_hex(COLOR_ACCENT), 0);
        lv_label_set_text(s_nav_check[i], (i == 0) == phone_nav_bar() ? LV_SYMBOL_OK : "");
    }
    group_end(nav);
    lv_obj_t *nav_note = make_text(navp,
                                   T("3 phím: vuốt lên từ cạnh dưới để hiện Quay lại, Màn hình chính, Ứng dụng gần đây. "
                                     "Cử chỉ: vuốt từ mép trái hoặc phải để quay lại, vuốt nhanh lên từ cạnh dưới về màn "
                                     "hình chính, vuốt lên rồi giữ để mở ứng dụng gần đây. Đổi xong cần khởi động lại.",
                                     "Three keys: swipe up from the bottom edge for Back, Home and Recents. Gestures: swipe "
                                     "from the left or right edge to go back, swipe up quickly from the bottom edge for "
                                     "home, swipe up and hold for recents. Takes effect after a restart."), COLOR_SUB);
    lv_obj_set_style_pad_hor(nav_note, 12, 0);
    lv_obj_t *lang = make_page(root, T("Ngôn ngữ", "Language"), PAGE_LANG);
    const char *lang_names[2] = {"Tiếng Việt", "English"};
    for (int i = 0; i < 2; i++) {
        lv_obj_t *row = make_row(lang, lang_names[i], "", on_lang_pick, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        s_lang_check[i] = lv_obj_get_child(row, 1);
    }
    lang_update_checks();

    lv_obj_t *power = make_page(root, T("Nguồn", "Power"), PAGE_POWER);
    make_row(power, T("Tắt nguồn", "Power off"), nullptr, on_power_pick, reinterpret_cast<void *>(PHONE_POWER_OFF));
    make_row(power, T("Khởi động lại", "Restart"), nullptr, on_power_pick, reinterpret_cast<void *>(PHONE_POWER_RESTART));



    /* A touch that starts in the navigation strip must not scroll the page under it. The system
     * reads that gesture straight from the touch panel. */
    lv_obj_t *guard = lv_obj_create(root);
    s_guard = guard;
    lv_obj_remove_style_all(guard);
    lv_obj_set_size(guard, LV_PCT(100), NAV_STRIP_H);
    lv_obj_align(guard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(guard, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(guard, LV_OBJ_FLAG_SCROLLABLE);

    show_page(PAGE_MAIN);
}

} // namespace

namespace esp_brookesia::apps {

PhoneSettings *PhoneSettings::requestInstance()
{
    if (_instance == nullptr) {
        _instance = new PhoneSettings();
    }
    return _instance;
}

PhoneSettings::PhoneSettings():
    App(phone_tr("Cài đặt", "Settings"), &phone_settings_icon, true, true, phone_nav_bar())
{
}

PhoneSettings::~PhoneSettings()
{
}

bool PhoneSettings::run()
{
    build_ui();
    lv_timer_create(on_timer, 500, nullptr);
    if (s_open_wifi) {
        s_open_wifi = false;
        show_page(PAGE_WIFI);
    }
    if (s_open_cell) {
        s_open_cell = false;
        show_page(PAGE_CELLULAR);
    }
    return true;
}

bool PhoneSettings::resume()
{
    if (s_open_wifi) {
        s_open_wifi = false;
        show_page(PAGE_WIFI);
    }
    if (s_open_cell) {
        s_open_cell = false;
        show_page(PAGE_CELLULAR);
    }
    phone_cell_set_detail(s_cur_page == PAGE_CELLULAR);
    return true;
}

/* in the background or closed: the serving cell is no longer read */
bool PhoneSettings::pause()
{
    close_confirm();
    phone_cell_set_detail(false);
    return true;
}

bool PhoneSettings::close()
{
    close_confirm();
    phone_wall_picker_close();
    phone_cell_set_detail(false);
    s_root = nullptr;           /* the core deletes the screen: no page is built on it any more */
    s_guard = nullptr;
    return true;
}

bool PhoneSettings::back()
{
    if (s_cur_page == PAGE_PASS) {
        show_page(PAGE_WIFI);
    } else if (s_cur_page == PAGE_WALL_PICK) {
        show_page(PAGE_WALL);
    } else if (s_cur_page == PAGE_WALL) {
        show_page(PAGE_DISPLAY);
    } else if (s_cur_page == PAGE_TZ || s_cur_page == PAGE_SETTIME) {
        show_page(PAGE_DATETIME);
    } else if (s_cur_page != PAGE_MAIN) {
        show_page(PAGE_MAIN);
    } else {
        return notifyCoreClosed();
    }
    return true;
}

} // namespace esp_brookesia::apps

void phone_settings_open_wifi_next(void)
{
    s_open_wifi = true;
}

void phone_settings_open_cell_next(void)
{
    s_open_cell = true;
}

namespace esp_brookesia::apps {

ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, PhoneSettings, APP_NAME, []()
{
    return std::shared_ptr<PhoneSettings>(PhoneSettings::requestInstance(), [](PhoneSettings * p) {});
})

} // namespace esp_brookesia::apps
