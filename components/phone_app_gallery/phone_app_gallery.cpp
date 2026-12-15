/*
 * Gallery app: the JPEG photos of /sdcard/DCIM as a grid of thumbnails, newest first. A tap opens
 * a photo in the viewer (previous / next by buttons or swipe, delete).
 *
 * Photos are decoded by the hardware JPEG decoder into RGB565, then cropped and scaled by the PPA.
 * Thumbnails are made one by one in a worker task, so the grid stays responsive; the viewer
 * decodes in the LVGL task. Both share the decoder and the PPA under one mutex.
 */
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include "phone_paths.h"
#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "bsp/esp-bsp.h"
#include "phone_frame.h"
#include "phone_update.h"
#include "lvgl.h"
#include "esp_brookesia.hpp"
#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "ph.gallery"
#include "esp_lib_utils.h"
#include "phone_ui.h"
#include "phone_fonts.h"
#include "phone_locale.h"
#include "phone_storage.h"
#include "phone_app_gallery.hpp"
#include "phone_gallery_exif.h"

#define APP_NAME "Thư viện ảnh"

extern "C" const lv_image_dsc_t phone_gallery_icon;

using namespace esp_brookesia::systems;

namespace {

#define T(vi, en) phone_tr(vi, en)

const char *TAG = "ph.gallery";

constexpr const char *PHOTO_DIR = PHONE_SD_DCIM;
constexpr int MAX_PHOTOS = 3000;            // newest ones; a name each (the cells are reused)
constexpr int THUMB = 150;                  // thumbnail and grid cell size, px
constexpr int GRID_GAP = 10;
constexpr int COLS = 3;
constexpr int ROW_H = THUMB + GRID_GAP;
/* Thumbnails (45 KB of PSRAM each) exist only near the screen: made up to LOAD_ROWS rows above and
 * below it, freed beyond KEEP_ROWS. About 20 rows x 3 = 2.7 MB at most, whatever the number of photos.
 * The grid has cells for those rows only (the screen and KEEP_ROWS each side, about 54), moved to the
 * rows that come into view: a cell per photo made scrolling twice slower with 600 photos. */
constexpr int LOAD_ROWS = 3;
constexpr int KEEP_ROWS = 6;
constexpr int HEADER_H = 56;
constexpr int ALIGN = 128;                  // L2 cache line, required for PPA output buffers
constexpr size_t MAX_FILE = 4 * 1024 * 1024;
constexpr int MAX_SIDE = 2048;              // larger pictures are not decoded

constexpr uint32_t COLOR_BG = 0x101418;
constexpr uint32_t COLOR_CELL = 0x1E252C;
constexpr uint32_t COLOR_SUB = 0x9AA5B1;
constexpr uint32_t COLOR_DANGER = 0xE5484D;
constexpr uint32_t COLOR_SHEET = 0x1E252C;
constexpr uint32_t COLOR_BUTTON = 0x2A333C;
constexpr uint32_t COLOR_ACCENT = 0x3B82F6;
constexpr int BUTTON_H = 48;
constexpr int BUTTON_BOTTOM = 44;           // above the strip of the navigation swipe
constexpr int SHEET_RADIUS = 20;
constexpr int SHEET_ANIM_MS = 180;

struct Item {
    std::string name;
    lv_image_dsc_t dsc;         // thumbnail, valid while thumb is set
    uint8_t *thumb;             // set and freed by the worker only (with the LVGL lock)
    int slot = -1;              // the cell showing it, -1 = none
    bool failed;                // cannot be decoded: not tried again
};

struct Slot {                   // a grid cell, moved from row to row
    lv_obj_t *cell;
    lv_obj_t *img;              // the thumbnail of the photo it shows
    int row;                    // -1 = not placed
    int index;                  // the photo, -1 = none (past the last one)
};

struct Picture {                // one decoded JPEG
    uint8_t *data;
    int w, h;                   // picture size
    int buf_w, buf_h;           // size of the decoded buffer (rounded up to 16)
};

const char *s_hold_name;    // holder of the card while the app runs (phone_storage_hold)
lv_obj_t *s_root;
lv_obj_t *s_grid;
lv_obj_t *s_count;
lv_obj_t *s_empty;
lv_obj_t *s_viewer;
lv_obj_t *s_view_img;
lv_obj_t *s_view_title;
lv_obj_t *s_view_delete;
lv_obj_t *s_view_info;          // the "i" button
lv_obj_t *s_view_prev;
lv_obj_t *s_view_next;
lv_obj_t *s_info;               // the info sheet
bool s_info_open;
lv_image_dsc_t s_view_dsc;
uint8_t *s_view_buf;
size_t s_view_buf_size;
int s_view_w, s_view_h;         // whole viewer
int s_view_index = -1;
uint32_t s_delete_armed_until;

std::vector<Item> s_items;
int s_total;                    // photos on the card; s_items holds the newest MAX_PHOTOS
lv_style_t s_cell_style;
std::atomic<int> s_first_row;   // top row of the grid on screen
int s_screen_rows;              // rows on screen, counting the partial ones
std::vector<Slot> s_slots;      // s_pool_rows rows of COLS cells; row r uses slot row r % s_pool_rows
int s_pool_rows;
int s_grid_left;                // x of the first column
int s_live, s_live_max, s_made; // thumbnails held now, at most, made in all (worker only)
int s_bad;                       // photos that could not be decoded (worker only)
jpeg_decoder_handle_t s_dec;
ppa_client_handle_t s_ppa;
SemaphoreHandle_t s_codec;      // decoder + PPA
SemaphoreHandle_t s_done;
TaskHandle_t s_task;
std::atomic<bool> s_stop;

size_t align_up(size_t n)
{
    return (n + ALIGN - 1) & ~static_cast<size_t>(ALIGN - 1);
}

bool is_jpeg(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0);
}

/* Decode a file to RGB565 with the hardware decoder. The caller frees pic.data. */
bool decode_file(const std::string &name, Picture &pic)
{
    pic = {};
    const std::string path = std::string(PHOTO_DIR) + "/" + name;
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || st.st_size <= 0 || static_cast<size_t>(st.st_size) > MAX_FILE) {
        return false;
    }
    const jpeg_decode_memory_alloc_cfg_t in_cfg = {.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER};
    const jpeg_decode_memory_alloc_cfg_t out_cfg = {.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER};
    size_t in_size = 0, out_size = 0;
    auto *in = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(st.st_size, &in_cfg, &in_size));
    bool ok = false;
    if (in) {
        FILE *file = fopen(path.c_str(), "rb");
        ok = file && fread(in, 1, st.st_size, file) == static_cast<size_t>(st.st_size);
        if (file) {
            fclose(file);
        }
    }
    jpeg_decode_picture_info_t info = {};
    ok = ok && jpeg_decoder_get_info(in, st.st_size, &info) == ESP_OK;
    ok = ok && info.width > 0 && info.height > 0 && info.width <= MAX_SIDE && info.height <= MAX_SIDE;
    if (ok) {
        pic.w = info.width;
        pic.h = info.height;
        pic.buf_w = (pic.w + 15) & ~15;
        pic.buf_h = (pic.h + 15) & ~15;
        pic.data = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(static_cast<size_t>(pic.buf_w) * pic.buf_h * 2,
                                          &out_cfg, &out_size));
        const jpeg_decode_cfg_t cfg = {
            .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
            .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
            .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
        };
        uint32_t len = 0;
        ok = pic.data && phone_jpeg_decode(s_dec, &cfg, in, st.st_size, pic.data, out_size, &len) == ESP_OK;
    }
    free(in);
    if (!ok) {
        free(pic.data);
        pic.data = nullptr;
        /* the first one by name, the others only in the count when the gallery closes: a folder of
         * broken files would print a line per thumbnail while scrolling */
        if (s_bad++ == 0) {
            ESP_LOGW(TAG, "cannot decode %s", name.c_str());
        }
    }
    return ok;
}

/* Scale the centered block_w x block_h block of a picture by steps/16 into out */
bool scale_block(const Picture &pic, int block_w, int block_h, int steps, uint8_t *out, size_t out_size,
                 int out_w, int out_h)
{
    ppa_srm_oper_config_t op = {};
    op.in.buffer = pic.data;
    op.in.pic_w = pic.buf_w;
    op.in.pic_h = pic.buf_h;
    op.in.block_w = block_w;
    op.in.block_h = block_h;
    op.in.block_offset_x = (pic.w - block_w) / 2;
    op.in.block_offset_y = (pic.h - block_h) / 2;
    op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.out.buffer = out;
    op.out.buffer_size = out_size;
    op.out.pic_w = out_w;
    op.out.pic_h = out_h;
    op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
    op.scale_x = steps / 16.0f;
    op.scale_y = steps / 16.0f;
    return phone_ppa_srm(s_ppa, &op) == ESP_OK;
}

void fill_dsc(lv_image_dsc_t &dsc, const uint8_t *data, int w, int h)
{
    dsc = {};
    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    dsc.header.w = w;
    dsc.header.h = h;
    dsc.header.stride = w * 2;
    dsc.data_size = w * h * 2;
    dsc.data = data;
}

/* Square thumbnail of the center of the picture; the PPA scales in 1/16 steps */
uint8_t *make_thumb(const std::string &name, int &side_out)
{
    Picture pic;
    uint8_t *thumb = nullptr;
    xSemaphoreTake(s_codec, portMAX_DELAY);
    if (decode_file(name, pic)) {
        const int side = std::min(pic.w, pic.h);
        int steps = (THUMB * 16 + side - 1) / side;         // round the scale up, then crop a bit more
        steps = std::clamp(steps, 1, 32);
        const int block = std::min(side, THUMB * 16 / steps) & ~1;
        const int out = block * steps / 16;
        const size_t size = align_up(static_cast<size_t>(out) * out * 2);
        thumb = static_cast<uint8_t *>(heap_caps_aligned_calloc(ALIGN, 1, size, MALLOC_CAP_SPIRAM));
        if (thumb && scale_block(pic, block, block, steps, thumb, size, out, out)) {
            side_out = out;
        } else {
            heap_caps_free(thumb);
            thumb = nullptr;
        }
        free(pic.data);
    }
    xSemaphoreGive(s_codec);
    return thumb;
}

/* Is the photo at index within `around` rows of the screen */
bool near_screen(int index, int around)
{
    const int row = index / COLS;
    const int first = s_first_row;
    return row >= first - around && row < first + s_screen_rows + around;
}

/* Next photo to make a thumbnail for: the rows on screen top to bottom, then below, then above */
int next_missing()
{
    const int n = static_cast<int>(s_items.size());
    const int first = s_first_row;
    const int top = std::min(n, first * COLS);
    const int end = std::min(n, (first + s_screen_rows + LOAD_ROWS) * COLS);
    for (int i = top; i < end; i++) {
        if (!s_items[i].thumb && !s_items[i].failed) {
            return i;
        }
    }
    for (int i = top - 1; i >= std::max(0, (first - LOAD_ROWS) * COLS); i--) {
        if (!s_items[i].thumb && !s_items[i].failed) {
            return i;
        }
    }
    return -1;
}

/* With the LVGL lock held: free the thumbnails far from the screen */
void drop_far()
{
    for (size_t i = 0; i < s_items.size(); i++) {
        Item &it = s_items[i];
        if (it.thumb && !near_screen(static_cast<int>(i), KEEP_ROWS)) {
            if (it.slot >= 0) {             /* near the top the cells reach a bit further than the thumbnails */
                lv_image_set_src(s_slots[it.slot].img, nullptr);
            }
            lv_image_cache_drop(&it.dsc);
            heap_caps_free(it.thumb);
            it.thumb = nullptr;
            s_live--;
        }
    }
}

void worker(void *)
{
    while (!s_stop) {
        const int i = next_missing();
        if (i < 0) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));       /* until the grid scrolls */
            continue;
        }
        int side = 0;
        uint8_t *thumb = make_thumb(s_items[i].name, side);
        if (!thumb) {
            s_items[i].failed = true;
            continue;
        }
        s_made++;
        bool done = false;
        while (!done && !s_stop) {
            if (phone_frame_lock(50)) {
                Item &it = s_items[i];
                if (near_screen(i, KEEP_ROWS)) {                /* the grid may have moved meanwhile */
                    it.thumb = thumb;
                    thumb = nullptr;
                    fill_dsc(it.dsc, it.thumb, side, side);
                    if (it.slot >= 0) {
                        lv_image_set_src(s_slots[it.slot].img, &it.dsc);
                    }
                    s_live_max = std::max(s_live_max, ++s_live);
                }
                drop_far();
                done = true;
                bsp_display_unlock();
            }
        }
        heap_caps_free(thumb);
    }
    xSemaphoreGive(s_done);
    vTaskDelete(nullptr);
}

/* Called with the LVGL lock held: the worker never waits for that lock longer than 50 ms.
 * Its waits are bounded (JPEG 2 s, PPA 2 s, the codec while the viewer decodes one photo), so a worker still
 * running after 5 s is stuck. It still reads the photo list and writes thumbnails into the cells that the caller
 * frees next: the phone restarts instead. */
void stop_worker()
{
    if (!s_task) {
        return;
    }
    s_stop = true;
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGE(TAG, "thumbnail task did not stop in 5 s, restart");
        vTaskDelay(pdMS_TO_TICKS(500));   /* the log reaches the card */
        phone_update_before_restart();
        esp_restart();
    }
    s_task = nullptr;
    ESP_LOGI(TAG, "%d thumbnails made, at most %d held (%d KB), %d photos not decoded", s_made, s_live_max,
             s_live_max * THUMB * THUMB * 2 / 1024, s_bad);
}

/* Move the cells to the rows near the screen (KEEP_ROWS each side, like the thumbnails) and show
 * the photo of each; only rows that changed are touched */
void bind_rows()
{
    if (s_slots.empty()) {
        return;
    }
    const int n = static_cast<int>(s_items.size());
    const int first = std::max(0, s_first_row - KEEP_ROWS);
    for (int r = first; r < first + s_pool_rows; r++) {
        const int base = (r % s_pool_rows) * COLS;
        if (s_slots[base].row == r) {
            continue;
        }
        for (int c = 0; c < COLS; c++) {
            Slot &s = s_slots[base + c];
            if (s.index >= 0) {
                s_items[s.index].slot = -1;
            }
            s.row = r;
            s.index = r * COLS + c < n ? r * COLS + c : -1;
            if (s.index < 0) {
                lv_image_set_src(s.img, nullptr);
                lv_obj_add_flag(s.cell, LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            Item &it = s_items[s.index];
            it.slot = base + c;
            lv_obj_set_pos(s.cell, s_grid_left + c * ROW_H, r * ROW_H);
            lv_image_set_src(s.img, it.thumb ? &it.dsc : nullptr);
            lv_obj_remove_flag(s.cell, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* The cells and the worker follow the scroll: thumbnails near the new rows first, far ones freed */
void on_grid_scroll(lv_event_t *)
{
    const int row = std::max(0, static_cast<int>(lv_obj_get_scroll_y(s_grid)) / ROW_H);
    if (row != s_first_row) {
        s_first_row = row;
        bind_rows();
        if (s_task) {
            xTaskNotifyGive(s_task);
        }
    }
}

void start_worker()
{
    s_stop = false;
    s_live = s_live_max = s_made = s_bad = 0;
    if (s_items.empty()) {
        return;
    }
    if (xTaskCreate(worker, "phone_gallery", 6144, nullptr, 3, &s_task) != pdPASS) {
        s_task = nullptr;
    }
}

void free_items()
{
    for (Item &it : s_items) {
        if (it.thumb) {
            lv_image_cache_drop(&it.dsc);
            heap_caps_free(it.thumb);
        }
    }
    std::vector<Item>().swap(s_items);         /* clear() would keep the room of every name */
}

/* Names like IMG_20261202_140512.jpg (Camera, USB camera, many phones) carry the time they were taken */
constexpr const char *NAME_DATE = "%*[A-Za-z]_%4d%2d%2d_%2d%2d%2d";

struct When {
    int y, mo, d, h, mi, s;
};

bool when_from_text(const char *text, const char *fmt, When &w)
{
    return sscanf(text, fmt, &w.y, &w.mo, &w.d, &w.h, &w.mi, &w.s) == 6 && w.y >= 1990 && w.y <= 2100 &&
           w.mo >= 1 && w.mo <= 12 && w.d >= 1 && w.d <= 31 && w.h >= 0 && w.h < 24 && w.mi >= 0 && w.mi < 60 &&
           w.s >= 0 && w.s < 61;
}

When when_from_time(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    return {tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec};
}

/* YYYYMMDDhhmmss as a number: the order of the dates */
int64_t when_key(const When &w)
{
    return ((((static_cast<int64_t>(w.y) * 100 + w.mo) * 100 + w.d) * 100 + w.h) * 100 + w.mi) * 100 + w.s;
}

/* The time of the file, for photos without a date in the name (one stat each, slower) */
int64_t file_key(const std::string &name)
{
    struct stat st;
    const std::string path = std::string(PHOTO_DIR) + "/" + name;
    return stat(path.c_str(), &st) == 0 ? when_key(when_from_time(st.st_mtime)) : 0;
}

void scan_photos()
{
    const int64_t t0 = esp_timer_get_time();
    struct Found {
        int64_t key;
        std::string name;
    };
    std::vector<Found> found;
    int stats = 0;
    DIR *dir = opendir(PHOTO_DIR);
    if (dir) {
        while (struct dirent *e = readdir(dir)) {
            if (e->d_type != DT_DIR && is_jpeg(e->d_name)) {
                Found f = {0, e->d_name};
                When w;
                if (when_from_text(f.name.c_str(), NAME_DATE, w)) {
                    f.key = when_key(w);
                } else {
                    f.key = file_key(f.name);
                    stats++;
                }
                found.push_back(std::move(f));
            }
        }
        closedir(dir);
    }
    /* newest first, whatever the names (IMG_, USB_, copied from a phone); same time: by name */
    std::sort(found.begin(), found.end(), [](const Found &a, const Found &b) {
        return a.key != b.key ? a.key > b.key : a.name > b.name;
    });
    ESP_LOGI(TAG, "%d photos (%d by file time) in %d ms, showing the newest %d", static_cast<int>(found.size()), stats,
             static_cast<int>((esp_timer_get_time() - t0) / 1000), std::min(static_cast<int>(found.size()), MAX_PHOTOS));
    s_total = static_cast<int>(found.size());
    if (found.size() > MAX_PHOTOS) {
        found.resize(MAX_PHOTOS);
    }
    for (Found &f : found) {
        Item it = {};
        it.name = std::move(f.name);
        s_items.push_back(std::move(it));
    }
}

void show_viewer(int index);

void on_cell(lv_event_t *e)
{
    const int slot = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (slot >= 0 && slot < static_cast<int>(s_slots.size()) && s_slots[slot].index >= 0) {
        show_viewer(s_slots[slot].index);
    }
}

/* Rebuild the grid from the card; stops and restarts the thumbnail task */
void reload()
{
    stop_worker();
    const int32_t scroll_y = lv_obj_get_scroll_y(s_grid);  /* kept across a delete */
    s_slots.clear();
    lv_obj_clean(s_grid);
    free_items();
    const bool mounted = phone_storage_get(nullptr, nullptr) == PHONE_STORAGE_MOUNTED;
    if (mounted) {
        scan_photos();
    }
    /* an empty object as tall as all the rows gives the scroll range; the cells (placed by hand,
     * a flex layout would move them back) are reused for the rows near the screen */
    const int rows = (static_cast<int>(s_items.size()) + COLS - 1) / COLS;
    if (rows > 0) {
        lv_obj_t *spacer = lv_obj_create(s_grid);
        lv_obj_remove_style_all(spacer);
        lv_obj_set_size(spacer, 1, rows * ROW_H - GRID_GAP);
        lv_obj_remove_flag(spacer, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    }
    s_pool_rows = s_screen_rows + 2 * KEEP_ROWS;
    s_slots.resize(rows > 0 ? s_pool_rows * COLS : 0);
    for (size_t i = 0; i < s_slots.size(); i++) {
        Slot &s = s_slots[i];
        s.cell = lv_obj_create(s_grid);
        lv_obj_remove_style_all(s.cell);
        lv_obj_add_style(s.cell, &s_cell_style, 0);
        lv_obj_set_size(s.cell, THUMB, THUMB);
        lv_obj_remove_flag(s.cell, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s.cell, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN));
        lv_obj_add_event_cb(s.cell, on_cell, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        s.img = lv_image_create(s.cell);
        lv_obj_center(s.img);
        lv_obj_remove_flag(s.img, LV_OBJ_FLAG_CLICKABLE);
        s.row = -1;
        s.index = -1;
    }
    lv_obj_update_layout(s_grid);
    s_first_row = -1;                                       /* placed below, whatever the scroll does */
    lv_obj_scroll_to_y(s_grid, scroll_y, LV_ANIM_OFF);     /* clamped to the new height */
    s_first_row = std::max(0, static_cast<int>(lv_obj_get_scroll_y(s_grid)) / ROW_H);
    bind_rows();
    s_total = mounted ? s_total : 0;
    if (s_total > static_cast<int>(s_items.size())) {
        lv_label_set_text_fmt(s_count, "%d / %d %s", static_cast<int>(s_items.size()), s_total, T("ảnh", "photos"));
    } else {
        lv_label_set_text_fmt(s_count, "%d %s", static_cast<int>(s_items.size()), T("ảnh", "photos"));
    }
    if (s_items.empty()) {
        lv_label_set_text(s_empty, mounted ? T("Chưa có ảnh nào.\nHãy chụp bằng app Máy ảnh.",
                                               "No photos yet.\nTake some with the Camera app.")
                          : T("Không có thẻ nhớ", "No microSD card"));
        lv_obj_remove_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
    }
    start_worker();
}

void close_info_sheet()
{
    s_info_open = false;
    lv_anim_delete(s_info, nullptr);
    lv_obj_add_flag(s_info, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_bg_color(s_view_info, lv_color_hex(COLOR_BUTTON), 0);
}

void close_viewer()
{
    /* back in the grid at the photo last shown, which swipes may have moved far */
    if (s_view_index >= 0 && s_view_index < static_cast<int>(s_items.size())) {
        const int top = s_view_index / COLS * ROW_H;
        const int y = lv_obj_get_scroll_y(s_grid);
        const int h = lv_obj_get_content_height(s_grid);
        if (top < y) {
            lv_obj_scroll_to_y(s_grid, top, LV_ANIM_OFF);
        } else if (top + THUMB > y + h) {
            lv_obj_scroll_to_y(s_grid, top + THUMB - h, LV_ANIM_OFF);
        }
    }
    lv_obj_add_flag(s_viewer, LV_OBJ_FLAG_HIDDEN);
    lv_image_set_src(s_view_img, nullptr);
    s_view_index = -1;
    close_info_sheet();
}

void disarm_delete()
{
    s_delete_armed_until = 0;
    lv_obj_set_style_bg_color(s_view_delete, lv_color_hex(COLOR_BUTTON), 0);
    lv_label_set_text(lv_obj_get_child(s_view_delete, 0), LV_SYMBOL_TRASH);
}

/* ---- Info sheet ---- */

int weekday(int y, int m, int d)                /* 0 = Sunday */
{
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3) {
        y--;
    }
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

/* Up to `decimals` decimals without trailing zeros; decimal comma in Vietnamese */
std::string num(double v, int decimals)
{
    char b[32];
    snprintf(b, sizeof(b), "%.*f", decimals, v);
    if (strchr(b, '.')) {
        char *e = b + strlen(b);
        while (e[-1] == '0') {
            *--e = '\0';
        }
        if (e[-1] == '.') {
            *--e = '\0';
        }
    }
    if (phone_lang_get() == PHONE_LANG_VI) {
        for (char *p = b; *p; p++) {
            if (*p == '.') {
                *p = ',';
            }
        }
    }
    return b;
}

void join(std::string &line, const std::string &part)
{
    if (!part.empty()) {
        line += line.empty() ? "" : "  ·  ";
        line += part;
    }
}

lv_obj_t *info_line(const std::string &text, int size, uint32_t color)
{
    lv_obj_t *l = lv_label_create(s_info);
    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(l, phone_font_by_size(size), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text.c_str());
    return l;
}

void info_rule()
{
    lv_obj_t *r = lv_obj_create(s_info);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, LV_PCT(100), 1);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(r, lv_color_hex(0x37414B), 0);
}

void fill_info(int index)
{
    lv_obj_clean(s_info);
    const std::string &name = s_items[index].name;
    const std::string path = std::string(PHOTO_DIR) + "/" + name;
    GalleryExif x;
    gallery_exif_read(path.c_str(), x);
    struct stat st = {};
    const bool have_stat = stat(path.c_str(), &st) == 0;
    const bool vi = phone_lang_get() == PHONE_LANG_VI;

    /* when: the camera's own date, else a name like IMG_20261202_140512 (Camera, USB camera, phones), else the file time */
    When w = {};
    bool have_when = (x.date[0] && when_from_text(x.date, "%d:%d:%d %d:%d:%d", w)) ||
                     when_from_text(name.c_str(), NAME_DATE, w);
    if (!have_when && have_stat) {
        w = when_from_time(st.st_mtime);
        have_when = w.y >= 2020;                /* older: the clock was not set */
    }
    if (have_when) {
        static const char *const WD_VI[] = {"Chủ Nhật", "Thứ Hai", "Thứ Ba", "Thứ Tư", "Thứ Năm", "Thứ Sáu", "Thứ Bảy"};
        static const char *const WD_EN[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
        static const char *const MON_EN[] = {"January", "February", "March", "April", "May", "June", "July",
                                             "August", "September", "October", "November", "December"
                                            };
        const int wd = weekday(w.y, w.mo, w.d);
        char b[64];
        if (vi) {
            snprintf(b, sizeof(b), "%s, %d tháng %d, %d", WD_VI[wd], w.d, w.mo, w.y);
        } else {
            snprintf(b, sizeof(b), "%s, %d %s %d", WD_EN[wd], w.d, MON_EN[w.mo - 1], w.y);
        }
        info_line(b, 24, 0xFFFFFF);
        snprintf(b, sizeof(b), "%02d:%02d:%02d", w.h, w.mi, w.s);
        info_line(b, 18, COLOR_SUB);
    } else {
        info_line(T("Không rõ ngày chụp", "Date unknown"), 24, 0xFFFFFF);
    }
    info_rule();

    /* the file */
    info_line(name, 20, 0xFFFFFF);
    std::string line;
    if (x.width > 0 && x.height > 0) {
        join(line, std::to_string(x.width) + " × " + std::to_string(x.height));
        join(line, num(x.width * static_cast<double>(x.height) / 1e6, 1) + " MP");
    }
    if (have_stat) {
        const double kb = st.st_size / 1024.0;
        join(line, kb < 1000 ? std::to_string(std::max(1, static_cast<int>(std::lround(kb)))) + " KB"
             : num(kb / 1024, 1) + " MB");
    }
    if (!line.empty()) {
        info_line(line, 18, COLOR_SUB);
    }
    info_line(PHOTO_DIR, 18, COLOR_SUB);

    /* the camera, from EXIF: "Apple" + "iPhone 13", but "NIKON CORPORATION" + "NIKON D750" is just the model */
    std::string camera = x.model;
    const size_t brand = strcspn(x.make, " ");
    if (brand && strncasecmp(x.model, x.make, brand) != 0) {
        camera = std::string(x.make) + (camera.empty() ? "" : " ") + camera;
    }
    std::string shot;
    if (x.f_number[1]) {
        join(shot, "f/" + num(static_cast<double>(x.f_number[0]) / x.f_number[1], 1));
    }
    if (x.exposure[0] && x.exposure[1]) {
        const double t = static_cast<double>(x.exposure[0]) / x.exposure[1];
        join(shot, t >= 0.5 ? num(t, 1) + " s" : "1/" + std::to_string(std::lround(1 / t)) + " s");
    }
    if (x.focal[1]) {
        join(shot, num(static_cast<double>(x.focal[0]) / x.focal[1], 1) + " mm");
    }
    if (x.iso) {
        join(shot, "ISO " + std::to_string(x.iso));
    }
    if (!camera.empty() || !shot.empty() || x.has_gps) {
        info_rule();
    }
    if (!camera.empty()) {
        info_line(camera, 20, 0xFFFFFF);
    }
    if (!shot.empty()) {
        info_line(shot, 18, COLOR_SUB);
    }
    if (x.has_gps) {
        char b[48];
        snprintf(b, sizeof(b), LV_SYMBOL_GPS "  %.5f, %.5f", x.lat, x.lon);
        info_line(b, 18, COLOR_SUB);
    }
}

void show_viewer(int index)
{
    if (index < 0 || index >= static_cast<int>(s_items.size())) {
        return;
    }
    s_view_index = index;
    disarm_delete();
    lv_label_set_text_fmt(s_view_title, "%d / %d", index + 1, static_cast<int>(s_items.size()));
    lv_obj_remove_flag(s_viewer, LV_OBJ_FLAG_HIDDEN);

    /* the picture fits above the info sheet when it is open */
    int fit_h = s_view_h;
    if (s_info_open) {
        fill_info(index);
        lv_obj_update_layout(s_info);
        fit_h = std::max(120, s_view_h - static_cast<int>(lv_obj_get_height(s_info) - SHEET_RADIUS));
    }
    lv_obj_align(s_view_prev, LV_ALIGN_LEFT_MID, 10, (fit_h - s_view_h) / 2);
    lv_obj_align(s_view_next, LV_ALIGN_RIGHT_MID, -10, (fit_h - s_view_h) / 2);

    /* Whole picture, scaled down to fit (1/16 steps, never enlarged) */
    Picture pic;
    bool ok = false;
    int pic_h = 0;
    xSemaphoreTake(s_codec, portMAX_DELAY);
    if (decode_file(s_items[index].name, pic)) {
        int steps = std::min(s_view_w * 16 / pic.w, fit_h * 16 / pic.h);
        steps = std::clamp(steps, 1, 16);
        const int w = pic.w * steps / 16;
        const int h = pic.h * steps / 16;
        ok = w <= s_view_w && h <= s_view_h && scale_block(pic, pic.w, pic.h, steps, s_view_buf, s_view_buf_size, w, h);
        if (ok) {
            fill_dsc(s_view_dsc, s_view_buf, w, h);
            pic_h = h;
        }
        free(pic.data);
    }
    xSemaphoreGive(s_codec);
    if (ok) {
        lv_image_cache_drop(&s_view_dsc);       /* same descriptor, new pixels */
        lv_image_set_src(s_view_img, &s_view_dsc);
        lv_obj_align(s_view_img, LV_ALIGN_TOP_MID, 0, std::max(0, (fit_h - pic_h) / 2));
        lv_obj_invalidate(s_view_img);
    } else {
        lv_image_set_src(s_view_img, nullptr);
        lv_label_set_text_fmt(s_view_title, "%s   %s", T("Không mở được", "Cannot open"), s_items[index].name.c_str());
    }
}

void step_viewer(int delta)
{
    const int next = s_view_index + delta;
    if (next >= 0 && next < static_cast<int>(s_items.size())) {
        show_viewer(next);
    }
}

void on_prev(lv_event_t *)
{
    step_viewer(-1);
}

void on_next(lv_event_t *)
{
    step_viewer(1);
}

void sheet_anim(void *obj, int32_t v)
{
    lv_obj_set_style_translate_y(static_cast<lv_obj_t *>(obj), v, 0);
}

/* Open slides the sheet up from the bottom; the picture moves above it */
void set_info(bool open)
{
    if (s_view_index < 0 || open == s_info_open) {
        return;
    }
    if (!open) {
        close_info_sheet();
        show_viewer(s_view_index);
        return;
    }
    s_info_open = true;
    lv_obj_set_style_bg_color(s_view_info, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_translate_y(s_info, s_view_h, 0);      /* off screen until the animation */
    lv_obj_remove_flag(s_info, LV_OBJ_FLAG_HIDDEN);
    show_viewer(s_view_index);                              /* fills the sheet, fits the picture */
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_info);
    lv_anim_set_exec_cb(&a, sheet_anim);
    lv_anim_set_values(&a, lv_obj_get_height(s_info), 0);
    lv_anim_set_duration(&a, SHEET_ANIM_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

void on_info(lv_event_t *)
{
    set_info(!s_info_open);
}

void on_swipe(lv_event_t *)
{
    const lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    if (dir == LV_DIR_LEFT) {
        step_viewer(1);
    } else if (dir == LV_DIR_RIGHT) {
        step_viewer(-1);
    } else if (dir == LV_DIR_TOP) {
        set_info(true);
    } else if (dir == LV_DIR_BOTTOM) {
        set_info(false);
    }
}

/* First tap arms the button for 3 s, the second one deletes */
void on_delete(lv_event_t *)
{
    if (s_view_index < 0) {
        return;
    }
    if (lv_tick_get() >= s_delete_armed_until) {
        s_delete_armed_until = lv_tick_get() + 3000;
        lv_obj_set_style_bg_color(s_view_delete, lv_color_hex(COLOR_DANGER), 0);
        lv_label_set_text(lv_obj_get_child(s_view_delete, 0), T("Xóa?", "Delete?"));
        return;
    }
    const int index = s_view_index;
    const std::string path = std::string(PHOTO_DIR) + "/" + s_items[index].name;
    if (unlink(path.c_str()) != 0) {
        ESP_LOGE(TAG, "cannot delete %s", path.c_str());
    }
    close_viewer();
    reload();
    if (!s_items.empty()) {
        show_viewer(std::min(index, static_cast<int>(s_items.size()) - 1));
    }
}

void on_timer(lv_timer_t *)
{
    if (s_root && s_delete_armed_until && lv_tick_get() >= s_delete_armed_until) {
        disarm_delete();
    }
}

lv_obj_t *make_round_button(lv_obj_t *parent, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, LV_SIZE_CONTENT, BUTTON_H);
    lv_obj_set_style_min_width(b, BUTTON_H, 0);
    lv_obj_set_style_pad_hor(b, 14, 0);
    lv_obj_set_style_radius(b, BUTTON_H / 2, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_70, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(COLOR_BUTTON), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x4A5560), LV_STATE_PRESSED);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

void build_ui()
{
    lv_obj_t *root = lv_obj_create(lv_screen_active());
    s_root = root;
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(root, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_text_color(root, lv_color_white(), 0);
    lv_obj_set_style_text_font(root, phone_font_by_size(20), 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(root, [](lv_event_t *) {
        s_root = nullptr;
    }, LV_EVENT_DELETE, nullptr);
    lv_obj_update_layout(root);
    const int root_w = lv_obj_get_width(root);
    const int root_h = lv_obj_get_height(root);

    lv_obj_t *title = lv_label_create(root);
    lv_label_set_text(title, T("Thư viện ảnh", "Gallery"));
    lv_obj_set_style_text_font(title, phone_font_by_size(24), 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 16, 14);
    s_count = lv_label_create(root);
    lv_obj_set_style_text_color(s_count, lv_color_hex(COLOR_SUB), 0);
    lv_obj_set_style_text_font(s_count, phone_font_by_size(18), 0);
    lv_obj_align(s_count, LV_ALIGN_TOP_RIGHT, -16, 18);
    lv_label_set_text(s_count, "");

    s_grid = lv_obj_create(root);
    lv_obj_remove_style_all(s_grid);
    lv_obj_set_size(s_grid, root_w, root_h - HEADER_H);
    lv_obj_set_y(s_grid, HEADER_H);
    lv_obj_set_style_pad_bottom(s_grid, 28, 0);
    lv_obj_set_scroll_dir(s_grid, LV_DIR_VER);
    phone_ui_scrollbar(s_grid);
    lv_obj_add_event_cb(s_grid, on_grid_scroll, LV_EVENT_SCROLL, nullptr);
    s_screen_rows = (root_h - HEADER_H + ROW_H - 1) / ROW_H + 1;
    s_grid_left = (root_w - COLS * THUMB - (COLS - 1) * GRID_GAP) / 2;

    static bool cell_style_ready;               /* shared by every cell, kept for the next run */
    if (!cell_style_ready) {
        lv_style_init(&s_cell_style);
        lv_style_set_bg_opa(&s_cell_style, LV_OPA_COVER);
        lv_style_set_bg_color(&s_cell_style, lv_color_hex(COLOR_CELL));
        lv_style_set_radius(&s_cell_style, 8);
        lv_style_set_clip_corner(&s_cell_style, true);
        cell_style_ready = true;
    }

    s_empty = lv_label_create(root);
    lv_obj_set_style_text_color(s_empty, lv_color_hex(COLOR_SUB), 0);
    lv_obj_set_style_text_align(s_empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_empty);
    lv_obj_add_flag(s_empty, LV_OBJ_FLAG_HIDDEN);

    /* Viewer: covers the grid */
    s_viewer = lv_obj_create(root);
    lv_obj_remove_style_all(s_viewer);
    lv_obj_set_size(s_viewer, root_w, root_h);
    lv_obj_set_style_bg_opa(s_viewer, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_viewer, lv_color_black(), 0);
    lv_obj_remove_flag(s_viewer, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE));
    lv_obj_add_flag(s_viewer, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN));
    lv_obj_add_event_cb(s_viewer, on_swipe, LV_EVENT_GESTURE, nullptr);

    s_view_w = root_w;
    s_view_h = root_h;
    s_view_img = lv_image_create(s_viewer);
    lv_obj_center(s_view_img);
    lv_obj_remove_flag(s_view_img, LV_OBJ_FLAG_CLICKABLE);

    s_view_title = lv_label_create(s_viewer);
    lv_obj_set_style_text_font(s_view_title, phone_font_by_size(16), 0);
    lv_obj_set_style_bg_color(s_view_title, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_view_title, LV_OPA_50, 0);
    lv_obj_set_style_radius(s_view_title, 10, 0);
    lv_obj_set_style_pad_hor(s_view_title, 10, 0);
    lv_obj_set_style_pad_ver(s_view_title, 4, 0);
    lv_obj_align(s_view_title, LV_ALIGN_TOP_MID, 0, 12);
    lv_label_set_text(s_view_title, "");

    s_view_prev = make_round_button(s_viewer, LV_SYMBOL_LEFT, on_prev);
    s_view_next = make_round_button(s_viewer, LV_SYMBOL_RIGHT, on_next);

    /* Info sheet: its bottom corners hang below the screen, the buttons sit on its lower part */
    s_info = lv_obj_create(s_viewer);
    lv_obj_remove_style_all(s_info);
    lv_obj_set_size(s_info, root_w, LV_SIZE_CONTENT);
    lv_obj_align(s_info, LV_ALIGN_BOTTOM_MID, 0, SHEET_RADIUS);
    lv_obj_set_style_bg_opa(s_info, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_info, lv_color_hex(COLOR_SHEET), 0);
    lv_obj_set_style_radius(s_info, SHEET_RADIUS, 0);
    lv_obj_set_style_pad_hor(s_info, 24, 0);
    lv_obj_set_style_pad_top(s_info, 20, 0);
    lv_obj_set_style_pad_bottom(s_info, SHEET_RADIUS + BUTTON_BOTTOM + BUTTON_H + 16, 0);
    lv_obj_set_style_pad_row(s_info, 8, 0);
    lv_obj_set_flex_flow(s_info, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(s_info, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_add_flag(s_info, LV_OBJ_FLAG_HIDDEN);

    s_view_info = make_round_button(s_viewer, "i", on_info);
    lv_obj_set_style_text_font(lv_obj_get_child(s_view_info, 0), phone_font_by_size(24), 0);
    lv_obj_align(s_view_info, LV_ALIGN_BOTTOM_LEFT, 24, -BUTTON_BOTTOM);
    s_view_delete = make_round_button(s_viewer, LV_SYMBOL_TRASH, on_delete);
    lv_obj_align(s_view_delete, LV_ALIGN_BOTTOM_RIGHT, -24, -BUTTON_BOTTOM);

    /* The strip where the swipe-up for the navigation bar starts: a touch there must not scroll
     * the list under it. The system reads that gesture straight from the touch panel. */
    lv_obj_t *guard = lv_obj_create(root);
    lv_obj_remove_style_all(guard);
    lv_obj_set_size(guard, LV_PCT(100), 36);
    lv_obj_align(guard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(guard, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(guard, LV_OBJ_FLAG_SCROLLABLE);
}

bool init_codec()
{
    if (!s_codec) {
        s_codec = xSemaphoreCreateMutex();
    }
    if (!s_done) {
        s_done = xSemaphoreCreateBinary();
    }
    const jpeg_decode_engine_cfg_t dec_cfg = {.intr_priority = 0, .timeout_ms = 2000};
    const ppa_client_config_t ppa_cfg = {.oper_type = PPA_OPERATION_SRM};
    if (!s_dec && jpeg_new_decoder_engine(&dec_cfg, &s_dec) != ESP_OK) {
        s_dec = nullptr;
        return false;
    }
    if (!s_ppa && ppa_register_client(&ppa_cfg, &s_ppa) != ESP_OK) {
        s_ppa = nullptr;
        return false;
    }
    return true;
}

void deinit_codec()
{
    if (s_dec) {
        jpeg_del_decoder_engine(s_dec);
        s_dec = nullptr;
    }
    if (s_ppa) {
        ppa_unregister_client(s_ppa);
        s_ppa = nullptr;
    }
}

} // namespace

namespace esp_brookesia::apps {

PhoneGallery *PhoneGallery::requestInstance()
{
    if (_instance == nullptr) {
        _instance = new PhoneGallery();
    }
    return _instance;
}

PhoneGallery::PhoneGallery():
    App(phone_tr("Thư viện ảnh", "Gallery"), &phone_gallery_icon, true, true, phone_nav_bar())
{
}

PhoneGallery::~PhoneGallery()
{
}

bool PhoneGallery::run()
{
    s_hold_name = phone_tr("Thư viện ảnh", "Gallery");
    phone_storage_hold(s_hold_name);      /* the thumbnail worker reads in the background */
    if (!init_codec()) {
        ESP_LOGE(TAG, "no JPEG decoder or PPA");
        deinit_codec();
        return false;
    }
    build_ui();
    s_view_buf_size = align_up(static_cast<size_t>(s_view_w) * s_view_h * 2);
    s_view_buf = static_cast<uint8_t *>(heap_caps_aligned_calloc(ALIGN, 1, s_view_buf_size, MALLOC_CAP_SPIRAM));
    if (!s_view_buf) {
        deinit_codec();
        return false;
    }
    lv_timer_create(on_timer, 250, nullptr);
    reload();
    return true;
}

bool PhoneGallery::back()
{
    if (s_info_open) {
        set_info(false);
        return true;
    }
    if (s_view_index >= 0) {
        close_viewer();
        return true;
    }
    return notifyCoreClosed();
}

bool PhoneGallery::close()
{
    stop_worker();
    phone_storage_release(s_hold_name);
    /* the widgets still point at the buffers until the core deletes the screen */
    std::vector<Slot>().swap(s_slots);
    if (s_root) {
        lv_obj_clean(s_root);
    }
    s_view_index = -1;
    s_info_open = false;
    free_items();
    heap_caps_free(s_view_buf);
    s_view_buf = nullptr;
    deinit_codec();
    return true;
}

/* In the background (home, recents, another app): no thumbnails are made behind the app in front.
 * They decoded JPEGs and ran the PPA next to the Camera preview, which hung the PPA (phone_frame.h). */
bool PhoneGallery::pause()
{
    stop_worker();
    return true;
}

/* Back from another app (the camera): show the new photos */
bool PhoneGallery::resume()
{
    if (s_root && s_view_index < 0) {
        reload();
    } else if (s_root) {
        start_worker();
    }
    return true;
}

ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, PhoneGallery, APP_NAME, []()
{
    return std::shared_ptr<PhoneGallery>(PhoneGallery::requestInstance(), [](PhoneGallery * p) {});
})

} // namespace esp_brookesia::apps
