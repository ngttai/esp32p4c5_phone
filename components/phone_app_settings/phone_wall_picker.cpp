#include "phone_wall_picker.h"

#include <algorithm>
#include <dirent.h>
#include <string>
#include <vector>
#include "bsp/esp-bsp.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "phone_fonts.h"
#include "phone_locale.h"
#include "phone_paths.h"
#include "phone_storage.h"

#define TAG "ph.wall"

LV_IMAGE_DECLARE(esp_brookesia_image_middle_wallpaper_dark_480_480);

namespace {

constexpr uint32_t COLOR_ROW = 0x1E252C;
constexpr uint32_t COLOR_ACCENT = 0x2F80ED;
constexpr uint32_t COLOR_TEXT = 0xFFFFFF;
constexpr uint32_t COLOR_SUB = 0x9AA5B1;
constexpr uint32_t D0_BG = 0x1A1A1A;
constexpr int TILE_W = 136;
constexpr int TILE_H = 226;                  // 480x800 shape
constexpr int WANT_MARGIN = 2 * TILE_H;      // thumbnails made this far above and below the screen
constexpr int KEEP_MARGIN = 5 * TILE_H;      // and freed past this
constexpr size_t MAX_PHOTOS = 300;           // tiles of DCIM, newest names first
constexpr uint32_t ERROR_MS = 2000;

struct Item {
    std::string src;            // "" = same as home (lock only), "def:N" or a DCIM name
    lv_obj_t *tile = nullptr;
    lv_obj_t *img = nullptr;
    uint8_t *thumb = nullptr;
    lv_image_dsc_t dsc = {};
    bool tried = false;         // the worker took it (a failed one is not tried again)
};

/* LVGL context (display lock held), the worker reads them under the lock too */
std::vector<Item> s_items;
lv_obj_t *s_page;
lv_obj_t *s_busy;
phone_wall_target_t s_target;
void (*s_applied)(void);
uint32_t s_gen;                 // changes at every open and close: a worker of an older one stops
bool s_open;
int s_want_top, s_want_bottom;  // screen coordinates the thumbnails are wanted for
TaskHandle_t s_task;

bool is_thumb_src(const std::string &src)
{
    return !src.empty() && phone_wall_default_index(src.c_str()) != 0;
}

/* ---------------- tiles ---------------- */

void mark_selected(lv_obj_t *tile, bool on)
{
    lv_obj_set_style_border_width(tile, on ? 4 : 0, 0);
    lv_obj_set_style_border_color(tile, lv_color_hex(COLOR_ACCENT), 0);
}

void on_tile(lv_event_t *e);

lv_obj_t *make_grid(lv_obj_t *parent)
{
    lv_obj_t *g = lv_obj_create(parent);
    lv_obj_remove_style_all(g);
    lv_obj_set_size(g, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(g, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(g, 8, 0);
    lv_obj_set_style_pad_row(g, 8, 0);
    lv_obj_remove_flag(g, LV_OBJ_FLAG_SCROLLABLE);
    return g;
}

lv_obj_t *make_caption(lv_obj_t *parent, const char *text)
{
    lv_obj_t *cap = lv_label_create(parent);
    lv_label_set_text(cap, text);
    lv_obj_set_style_text_color(cap, lv_color_hex(COLOR_SUB), 0);
    lv_obj_set_style_pad_left(cap, 12, 0);
    lv_obj_set_style_margin_top(cap, 8, 0);
    return cap;
}

void add_tile(lv_obj_t *grid, size_t index, const char *current)
{
    Item &it = s_items[index];
    lv_obj_t *t = lv_obj_create(grid);
    lv_obj_remove_style_all(t);
    lv_obj_set_size(t, TILE_W, TILE_H);
    lv_obj_set_style_radius(t, 12, 0);
    lv_obj_set_style_clip_corner(t, true, 0);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(t, lv_color_hex(COLOR_ROW), 0);
    lv_obj_set_style_border_side(t, LV_BORDER_SIDE_FULL, 0);
    lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(t, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(t, on_tile, LV_EVENT_CLICKED, reinterpret_cast<void *>(index));
    it.tile = t;
    if (it.src.empty()) {
        lv_obj_t *l = lv_label_create(t);
        lv_label_set_text(l, phone_tr("Giống màn chính", "Same as home"));
        lv_obj_set_width(l, TILE_W - 16);
        lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(l, phone_font_by_size(16), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(COLOR_TEXT), 0);
        lv_obj_center(l);
    } else if (phone_wall_default_index(it.src.c_str()) == 0) {
        /* the 480x480 ESP-Brookesia picture on its dark ground, as on the launcher */
        lv_obj_set_style_bg_color(t, lv_color_hex(D0_BG), 0);
        lv_obj_t *im = lv_image_create(t);
        lv_image_set_src(im, &esp_brookesia_image_middle_wallpaper_dark_480_480);
        lv_image_set_scale(im, LV_SCALE_NONE * TILE_W / 480);
        lv_obj_center(im);
    }
    mark_selected(t, it.src == current);
}

/* ---------------- thumbnails ---------------- */

bool in_band(const Item &it, int top, int bottom)
{
    lv_area_t a;
    lv_obj_get_coords(it.tile, &a);
    return a.y2 >= top && a.y1 <= bottom;
}

/* LVGL context: the band of wanted thumbnails follows the scroll; the far ones are given back */
void update_band()
{
    if (!s_open) {
        return;
    }
    lv_area_t p;
    lv_obj_get_coords(s_page, &p);
    s_want_top = p.y1 - WANT_MARGIN;
    s_want_bottom = p.y2 + WANT_MARGIN;
    for (Item &it : s_items) {
        if (it.thumb && !in_band(it, p.y1 - KEEP_MARGIN, p.y2 + KEEP_MARGIN)) {
            lv_obj_delete(it.img);
            it.img = nullptr;
            heap_caps_free(it.thumb);
            it.thumb = nullptr;
            it.tried = false;    // made again if it comes back
        }
    }
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

void on_scroll(lv_event_t *)
{
    update_band();
}

void worker(void *arg)
{
    const uint32_t gen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    for (;;) {
        std::string src;
        int idx = -1;
        bsp_display_lock(0);
        if (!s_open || gen != s_gen) {
            if (s_task == xTaskGetCurrentTaskHandle()) {
                s_task = nullptr;
            }
            bsp_display_unlock();
            break;
        }
        for (size_t i = 0; i < s_items.size(); i++) {
            Item &it = s_items[i];
            if (!it.tried && !it.thumb && is_thumb_src(it.src) && in_band(it, s_want_top, s_want_bottom)) {
                it.tried = true;
                src = it.src;
                idx = static_cast<int>(i);
                break;
            }
        }
        bsp_display_unlock();
        if (idx < 0) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            continue;
        }
        uint8_t *thumb = phone_wallpaper_thumb(src.c_str(), TILE_W, TILE_H);
        bsp_display_lock(0);
        if (thumb && s_open && gen == s_gen && static_cast<size_t>(idx) < s_items.size() && s_items[idx].src == src &&
                !s_items[idx].thumb) {
            Item &it = s_items[idx];
            it.thumb = thumb;
            it.dsc = {};
            it.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
            it.dsc.header.cf = LV_COLOR_FORMAT_RGB565;
            it.dsc.header.w = TILE_W;
            it.dsc.header.h = TILE_H;
            it.dsc.header.stride = TILE_W * 2;
            it.dsc.data_size = TILE_W * TILE_H * 2;
            it.dsc.data = thumb;
            it.img = lv_image_create(it.tile);
            lv_image_set_src(it.img, &it.dsc);
            lv_obj_center(it.img);
            lv_obj_move_to_index(it.img, 0);     // under the selection border
            thumb = nullptr;
        }
        bsp_display_unlock();
        heap_caps_free(thumb);
    }
    vTaskDelete(nullptr);
}

/* ---------------- choosing ---------------- */

void busy_hide()
{
    if (s_busy) {
        lv_obj_delete(s_busy);
        s_busy = nullptr;
    }
}

void busy_show(const char *text, bool spinner)
{
    busy_hide();
    /* a child of the page, so it goes with it; floating: it stays put while the page scrolls */
    lv_obj_t *dim = lv_obj_create(s_page);
    lv_obj_remove_style_all(dim);
    lv_obj_add_flag(dim, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(dim, lv_obj_get_width(s_page), lv_obj_get_height(s_page));
    lv_obj_set_pos(dim, -lv_obj_get_style_pad_left(s_page, LV_PART_MAIN), -lv_obj_get_style_pad_top(s_page, LV_PART_MAIN));
    lv_obj_set_style_bg_opa(dim, LV_OPA_70, 0);
    lv_obj_set_style_bg_color(dim, lv_color_hex(0x000000), 0);
    lv_obj_add_flag(dim, LV_OBJ_FLAG_CLICKABLE);     // no other choice meanwhile
    lv_obj_t *box = lv_obj_create(dim);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 360, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(box, lv_color_hex(COLOR_ROW), 0);
    lv_obj_set_style_radius(box, 16, 0);
    lv_obj_set_style_pad_all(box, 24, 0);
    lv_obj_set_style_pad_row(box, 12, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_center(box);
    if (spinner) {
        lv_obj_t *sp = lv_spinner_create(box);
        lv_obj_set_size(sp, 48, 48);
        lv_obj_set_style_arc_color(sp, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
    }
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, text);
    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_TEXT), 0);
    s_busy = dim;
}

void show_error()
{
    busy_show(phone_tr("Không đọc được ảnh này", "Can't read this picture"), false);
    lv_timer_t *t = lv_timer_create([](lv_timer_t *timer) {
        if (s_open && reinterpret_cast<uintptr_t>(lv_timer_get_user_data(timer)) == s_gen) {
            busy_hide();
        }
    }, ERROR_MS, reinterpret_cast<void *>(static_cast<uintptr_t>(s_gen)));
    lv_timer_set_repeat_count(t, 1);
}

uint32_t s_busy_gen;

void on_done(bool ok)
{
    if (!s_open || s_busy_gen != s_gen) {
        return;     // the picker was left meanwhile; the choice is in use (or not) all the same
    }
    busy_hide();
    if (!ok) {
        show_error();
        return;
    }
    if (s_applied) {
        s_applied();
    }
}

void on_tile(lv_event_t *e)
{
    const size_t i = reinterpret_cast<size_t>(lv_event_get_user_data(e));
    if (s_busy || i >= s_items.size()) {
        return;
    }
    s_busy_gen = s_gen;
    if (!phone_wallpaper_set(s_target, s_items[i].src.c_str(), on_done)) {
        show_error();
        return;
    }
    busy_show(phone_tr("Đang áp dụng…", "Applying…"), true);
}

/* DCIM photos, newest names first (camera names count up), at most MAX_PHOTOS */
std::vector<std::string> list_photos()
{
    std::vector<std::string> names;
    DIR *dir = opendir(PHONE_SD_DCIM);
    if (!dir) {
        return names;
    }
    while (struct dirent *e = readdir(dir)) {
        if (e->d_type != DT_DIR && phone_wall_src_ok(e->d_name) && phone_wall_default_index(e->d_name) < 0) {
            names.emplace_back(e->d_name);
        }
    }
    closedir(dir);
    std::sort(names.begin(), names.end(), std::greater<std::string>());
    if (names.size() > MAX_PHOTOS) {
        names.resize(MAX_PHOTOS);
    }
    return names;
}

} // namespace

extern "C" void phone_wall_picker_open(lv_obj_t *page, phone_wall_target_t t, void (*applied)(void))
{
    phone_wall_picker_close();
    s_page = page;
    s_target = t;
    s_applied = applied;
    s_open = true;
    s_gen++;
    /* everything but the title */
    while (lv_obj_get_child_count(page) > 1) {
        lv_obj_delete(lv_obj_get_child(page, 1));
    }
    char current[PHONE_WALL_SRC_MAX];
    phone_wallpaper_get(t, current, sizeof(current));

    s_items.clear();
    if (t == PHONE_WALL_LOCK) {
        s_items.push_back(Item{""});
    }
    for (int i = 0; i < PHONE_WALL_DEFAULTS; i++) {
        s_items.push_back(Item{"def:" + std::to_string(i)});
    }
    const size_t n_defaults = s_items.size();
    const bool card = phone_storage_get(nullptr, nullptr) == PHONE_STORAGE_MOUNTED;
    if (card) {
        for (std::string &name : list_photos()) {
            s_items.push_back(Item{std::move(name)});
        }
    }

    make_caption(page, phone_tr("Mặc định", "Built in"));
    lv_obj_t *grid = make_grid(page);
    for (size_t i = 0; i < n_defaults; i++) {
        add_tile(grid, i, current);
    }
    if (!card) {
        make_caption(page, phone_tr("Chưa có thẻ nhớ", "No memory card"));
    } else if (s_items.size() == n_defaults) {
        make_caption(page, phone_tr("Không có ảnh trong DCIM", "No photos in DCIM"));
    } else {
        make_caption(page, phone_tr("Ảnh trong thẻ nhớ (DCIM)", "Photos on the card (DCIM)"));
        grid = make_grid(page);
        for (size_t i = n_defaults; i < s_items.size(); i++) {
            add_tile(grid, i, current);
        }
    }
    lv_obj_remove_event_cb(page, on_scroll);
    lv_obj_add_event_cb(page, on_scroll, LV_EVENT_SCROLL, nullptr);
    lv_obj_scroll_to_y(page, 0, LV_ANIM_OFF);
    lv_obj_update_layout(page);
    update_band();
    TaskHandle_t task = nullptr;
    if (xTaskCreate(worker, "wall_thumb", 4096, reinterpret_cast<void *>(static_cast<uintptr_t>(s_gen)), 2,
                    &task) == pdPASS) {
        s_task = task;
    } else {
        ESP_LOGW(TAG, "thumbnail task not started");
    }
}

extern "C" void phone_wall_picker_close(void)
{
    if (!s_open) {
        return;
    }
    /* no LVGL object is touched: the page may be gone with the app's screen. It is hidden (never drawn with
     * the freed thumbnails) and its children are deleted at the next open. */
    s_open = false;
    s_gen++;
    s_busy = nullptr;
    for (Item &it : s_items) {
        heap_caps_free(it.thumb);
        it.thumb = nullptr;
    }
    s_items.clear();
    if (s_task) {
        xTaskNotifyGive(s_task);    // it sees the new generation and ends
    }
}
