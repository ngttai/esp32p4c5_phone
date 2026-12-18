#include "phone_wallpaper.h"

#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/esp-bsp.h"
#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "phone_frame.h"
#include "phone_paths.h"
#include "phone_storage.h"

#define TAG "ph.wall"

/* The launcher wallpaper of the 480x800 dark stylesheet: "def:0" (RGB888, bytes B G R) */
LV_IMAGE_DECLARE(esp_brookesia_image_middle_wallpaper_dark_480_480);

/* LVGL 9 image cache (src/misc/cache/instance/lv_image_cache.h, not in lvgl.h): forget a picture changed in place */
extern "C" void lv_image_cache_drop(const void *src);

/* "def:1" .. "def:6" (tools/gen_wallpapers.py) */
#define WALL_JPG(n) \
    extern const uint8_t wall_d##n##_jpg_start[] asm("_binary_wall_d" #n "_jpg_start"); \
    extern const uint8_t wall_d##n##_jpg_end[] asm("_binary_wall_d" #n "_jpg_end");
WALL_JPG(1) WALL_JPG(2) WALL_JPG(3) WALL_JPG(4) WALL_JPG(5) WALL_JPG(6)
#undef WALL_JPG

namespace {

struct Embedded {
    const uint8_t *start, *end;
};
const Embedded EMBEDDED[PHONE_WALL_DEFAULTS - 1] = {
    {wall_d1_jpg_start, wall_d1_jpg_end}, {wall_d2_jpg_start, wall_d2_jpg_end},
    {wall_d3_jpg_start, wall_d3_jpg_end}, {wall_d4_jpg_start, wall_d4_jpg_end},
    {wall_d5_jpg_start, wall_d5_jpg_end}, {wall_d6_jpg_start, wall_d6_jpg_end},
};
/* decoded to RGB888 (no 16-bit bands before the dither) up to this size, else RGB565 as before: a big photo
 * would need 3 bytes a pixel of PSRAM */
constexpr size_t DEC888_MAX = 6656 * 1024;

constexpr int W = BSP_LCD_H_RES;
constexpr int H = BSP_LCD_V_RES;
constexpr size_t IMG_BYTES = static_cast<size_t>(W) * H * 2;
constexpr size_t ALIGN = 128;                 // L2 cache line, required for PPA output buffers
constexpr int DARKEN_PCT = 65;                // lock screen: keep 65 % of the brightness so white text stays readable
constexpr uint32_t D0_BG = 0x1A1A1A;          // around the 480x480 "def:0", as on the launcher
constexpr long MAX_FILE = 16L * 1024 * 1024;
constexpr int SD_WAIT_MS = 5000;              // boot: wait this long for the card to be mounted
constexpr int CALLBACKS = 4;

const char *const NVS_NS = "phone";
const char *const KEY_SRC[2] = {"wall_home", "wall_lock"};
const char *const KEY_BLUR = "wall_blur";
const char *const CACHE_PATH[2] = {PHONE_SD_SETTINGS "/wall_home.bin", PHONE_SD_SETTINGS "/wall_lock.bin"};
const char *const NAME[2] = {"home", "lock"};

enum JobKind : uint8_t { JOB_BOOT, JOB_SET, JOB_BLUR };

struct Job {
    JobKind kind;
    phone_wall_target_t target;
    char src[PHONE_WALL_SRC_MAX];
    void (*done)(bool ok);
};

SemaphoreHandle_t s_mtx;                      // s_src, s_blur, s_missing
QueueHandle_t s_jobs;
SemaphoreHandle_t s_run_mtx;                  // s_jobs and s_running together
bool s_running;                               // a worker exists; it ends once the queue is empty
char s_src[2][PHONE_WALL_SRC_MAX];
bool s_blur = true;
bool s_missing[2];

/* Written by the worker with the display lock held, read under it */
lv_image_dsc_t s_dsc[2];
uint8_t *s_buf[2];                            // s_buf[LOCK] is null while the lock screen shows the home picture
bool s_lock_shared;
void (*s_cb[CALLBACKS])(phone_wall_target_t);

/* ---------------- NVS ---------------- */

void nvs_load()
{
    strcpy(s_src[PHONE_WALL_HOME], "def:0");
    s_src[PHONE_WALL_LOCK][0] = '\0';
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    for (int t = 0; t < 2; t++) {
        char v[PHONE_WALL_SRC_MAX];
        size_t len = sizeof(v);
        if (nvs_get_str(h, KEY_SRC[t], v, &len) == ESP_OK && (phone_wall_src_ok(v) || (t == 1 && !v[0]))) {
            strcpy(s_src[t], v);
        }
    }
    uint8_t blur = 1;
    nvs_get_u8(h, KEY_BLUR, &blur);
    s_blur = blur != 0;
    nvs_close(h);
}

void nvs_save_src(phone_wall_target_t t, const char *src)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, KEY_SRC[t], src);
        nvs_commit(h);
        nvs_close(h);
    }
}

void nvs_save_blur(bool on)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, KEY_BLUR, on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ---------------- buffers ---------------- */

uint8_t *alloc_img(size_t bytes)
{
    return static_cast<uint8_t *>(heap_caps_aligned_calloc(ALIGN, 1, (bytes + ALIGN - 1) & ~(ALIGN - 1),
                                                          MALLOC_CAP_SPIRAM));
}

uint16_t rgb565(uint32_t rgb)
{
    return static_cast<uint16_t>((((rgb >> 16) & 0xF8) << 8) | (((rgb >> 8) & 0xFC) << 3) | ((rgb & 0xFF) >> 3));
}

bool card_ready(bool wait)
{
    for (int waited = 0;; waited += 100) {
        const phone_storage_state_t st = phone_storage_get(nullptr, nullptr);
        if (st == PHONE_STORAGE_MOUNTED) {
            return true;
        }
        if (st != PHONE_STORAGE_CHECKING || !wait || waited >= SD_WAIT_MS) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* ---------------- "def:0": the ESP-Brookesia wallpaper ---------------- */

/* Home: the 480x480 picture centered on 0x1A1A1A, as the launcher shows it */
uint8_t *build_d0_plain()
{
    const lv_image_dsc_t *src = &esp_brookesia_image_middle_wallpaper_dark_480_480;
    uint8_t *buf = alloc_img(IMG_BYTES);
    if (!buf || src->header.cf != LV_COLOR_FORMAT_RGB888) {
        heap_caps_free(buf);
        return nullptr;
    }
    auto *out = reinterpret_cast<uint16_t *>(buf);
    const uint16_t bg = rgb565(D0_BG);
    for (int i = 0; i < W * H; i++) {
        out[i] = bg;
    }
    const int sw = LV_MIN(static_cast<int>(src->header.w), W);
    const int sh = LV_MIN(static_cast<int>(src->header.h), H);
    const int ox = (W - sw) / 2, oy = (H - sh) / 2;
    for (int y = 0; y < sh; y++) {
        phone_wall_darken_to_rgb565(src->data + y * src->header.w * 3, out + (oy + y) * W + ox, sw, 1, oy + y, 100);
    }
    return buf;
}

/* Lock with blur: scaled to cover the screen (nearest pixel, the blur hides the steps), as phone_lock did */
uint8_t *build_d0_rgb888_cover()
{
    const lv_image_dsc_t *src = &esp_brookesia_image_middle_wallpaper_dark_480_480;
    uint8_t *buf = alloc_img(static_cast<size_t>(W) * H * 3);
    if (!buf || src->header.cf != LV_COLOR_FORMAT_RGB888) {
        heap_caps_free(buf);
        return nullptr;
    }
    const int sw = src->header.w, sh = src->header.h;
    const int crop_w = LV_MIN(sw, sh * W / H);
    const int crop_h = LV_MIN(sh, sw * H / W);
    const int ox = (sw - crop_w) / 2, oy = (sh - crop_h) / 2;
    for (int y = 0; y < H; y++) {
        const uint8_t *row = src->data + (oy + y * crop_h / H) * sw * 3;
        uint8_t *dst = buf + y * W * 3;
        for (int x = 0; x < W; x++) {
            memcpy(dst + x * 3, row + (ox + x * crop_w / W) * 3, 3);
        }
    }
    return buf;
}

/* ---------------- JPEG sources ---------------- */

/* a warning unless quiet */
#define WARN(...) do { if (!quiet) { ESP_LOGW(TAG, __VA_ARGS__); } } while (0)

/* The JPEG bytes in a buffer the decoder can read; the caller frees it */
uint8_t *load_jpeg(const char *src, size_t *len, bool quiet)
{
    const jpeg_decode_memory_alloc_cfg_t in_cfg = {.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER};
    size_t got = 0;
    const int idx = phone_wall_default_index(src);
    if (idx >= 1) {
        const uint8_t *start = EMBEDDED[idx - 1].start;
        const uint8_t *end = EMBEDDED[idx - 1].end;
        *len = end - start;
        auto *in = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(*len, &in_cfg, &got));
        if (in) {
            memcpy(in, start, *len);
        }
        return in;
    }
    if (!card_ready(false)) {
        WARN("no card for %s", src);
        return nullptr;
    }
    char path[96];
    snprintf(path, sizeof(path), "%s/%s", PHONE_SD_DCIM, src);
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0 || st.st_size > MAX_FILE) {
        WARN("cannot read %s", src);
        return nullptr;
    }
    *len = st.st_size;
    auto *in = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(*len, &in_cfg, &got));
    FILE *f = in ? fopen(path, "rb") : nullptr;
    const bool ok = f && fread(in, 1, *len, f) == *len;
    if (f) {
        fclose(f);
    }
    if (!ok) {
        WARN("cannot read %s", src);
        free(in);
        return nullptr;
    }
    return in;
}

/**
 * Decode a JPEG source and let the PPA scale and center-crop it to cover the screen.
 * quiet: no warning (a picker meets many photos; Gallery logs only its first bad one).
 * Returns dw x dh RGB565 (rgb888 false) or B G R bytes (rgb888 true); null on failure.
 */
uint8_t *build_jpeg(const char *src, bool rgb888, int dw = W, int dh = H, bool quiet = false)
{
    size_t in_len = 0;
    uint8_t *in = load_jpeg(src, &in_len, quiet);
    if (!in) {
        return nullptr;
    }
    jpeg_decode_picture_info_t info = {};
    if (jpeg_decoder_get_info(in, in_len, &info) != ESP_OK || info.width == 0 || info.height == 0) {
        WARN("decode failed %s", src);
        free(in);
        return nullptr;
    }
    phone_wall_cover_t cv;
    if (!phone_wall_cover(info.width, info.height, dw, dh, &cv)) {
        WARN("too large %ux%u %s", static_cast<unsigned>(info.width), static_cast<unsigned>(info.height), src);
        free(in);
        return nullptr;
    }

    /* decode: the hardware writes whole 16x16 blocks */
    const int buf_w = (info.width + 15) & ~15;
    const int buf_h = (info.height + 15) & ~15;
    const jpeg_decode_memory_alloc_cfg_t out_cfg = {.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER};
    size_t dec_size = 0;
    const size_t pixels = static_cast<size_t>(buf_w) * buf_h;
    bool dec888 = rgb888 && pixels * 3 <= DEC888_MAX;
    auto *dec = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(pixels * (dec888 ? 3 : 2), &out_cfg, &dec_size));
    if (!dec && dec888) {
        dec888 = false;         /* short of PSRAM: 16-bit as before */
        dec = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(pixels * 2, &out_cfg, &dec_size));
    }
    jpeg_decoder_handle_t engine = nullptr;
    /* engines share the one codec, which ESP-IDF serializes with its own mutex (Gallery may hold another) */
    const jpeg_decode_engine_cfg_t eng_cfg = {.intr_priority = 0, .timeout_ms = 2000};
    bool ok = dec && jpeg_new_decoder_engine(&eng_cfg, &engine) == ESP_OK;
    if (ok) {
        const jpeg_decode_cfg_t cfg = {
            .output_format = dec888 ? JPEG_DECODE_OUT_FORMAT_RGB888 : JPEG_DECODE_OUT_FORMAT_RGB565,
            .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
            .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
        };
        uint32_t out_len = 0;
        ok = phone_jpeg_decode(engine, &cfg, in, in_len, dec, dec_size, &out_len) == ESP_OK;
    }
    if (engine) {
        jpeg_del_decoder_engine(engine);
    }
    free(in);
    if (!ok) {
        WARN("decode failed %s", src);
        free(dec);
        return nullptr;
    }

    /* scale + crop: the PPA output is a little larger than the screen, its center is kept */
    const int px = rgb888 ? 3 : 2;
    const int pic_w = (cv.out_w + 1) & ~1;
    const size_t ppa_bytes = (static_cast<size_t>(pic_w) * cv.out_h * px + ALIGN - 1) & ~(ALIGN - 1);
    uint8_t *scaled = alloc_img(ppa_bytes);
    ppa_client_handle_t ppa = nullptr;
    const ppa_client_config_t ppa_cfg = {.oper_type = PPA_OPERATION_SRM};
    ok = scaled && ppa_register_client(&ppa_cfg, &ppa) == ESP_OK;
    if (ok) {
        ppa_srm_oper_config_t op = {};
        op.in.buffer = dec;
        op.in.pic_w = buf_w;
        op.in.pic_h = buf_h;
        op.in.block_w = cv.block_w;
        op.in.block_h = cv.block_h;
        op.in.block_offset_x = cv.block_x;
        op.in.block_offset_y = cv.block_y;
        op.in.srm_cm = dec888 ? PPA_SRM_COLOR_MODE_RGB888 : PPA_SRM_COLOR_MODE_RGB565;
        op.out.buffer = scaled;
        op.out.buffer_size = ppa_bytes;
        op.out.pic_w = pic_w;
        op.out.pic_h = cv.out_h;
        op.out.srm_cm = rgb888 ? PPA_SRM_COLOR_MODE_RGB888 : PPA_SRM_COLOR_MODE_RGB565;
        op.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
        op.scale_x = cv.steps / 16.0f;
        op.scale_y = cv.steps / 16.0f;
        ok = phone_ppa_srm(ppa, &op) == ESP_OK;
    }
    if (ppa) {
        ppa_unregister_client(ppa);
    }
    free(dec);
    if (!ok) {
        WARN("scale failed %s", src);
        heap_caps_free(scaled);
        return nullptr;
    }
    /* keep the centered dw x dh, moved to the start of the same buffer (each row moves toward the start) */
    const int ox = (cv.out_w - dw) / 2, oy = (cv.out_h - dh) / 2;
    if (pic_w != dw || oy != 0 || ox != 0) {
        for (int y = 0; y < dh; y++) {
            memmove(scaled + static_cast<size_t>(y) * dw * px,
                    scaled + (static_cast<size_t>(y + oy) * pic_w + ox) * px, static_cast<size_t>(dw) * px);
        }
    }
    return scaled;
}

#undef WARN

/* ---------------- building one picture ---------------- */

/* 480x800 RGB565 for a source, blurred and darkened when asked; null on failure */
uint8_t *build(const char *src, bool blur)
{
    const bool d0 = phone_wall_default_index(src) == 0;
    if (!blur && d0) {
        return build_d0_plain();
    }
    /* RGB888 first, packed to 16 bits once at the end with the dither */
    uint8_t *px = d0 ? build_d0_rgb888_cover() : build_jpeg(src, true);
    if (!px) {
        return nullptr;
    }
    if (blur) {
        uint8_t *tmp = static_cast<uint8_t *>(heap_caps_malloc(LV_MAX(W, H) * 3, MALLOC_CAP_DEFAULT));
        if (!tmp) {
            heap_caps_free(px);
            return nullptr;
        }
        phone_wall_blur_rgb888(px, W, H, tmp);
        heap_caps_free(tmp);
    }
    /* packed in place: pixel i is read at 3 i before 2 i is written; the 888 tail is then given back */
    phone_wall_darken_to_rgb565(px, reinterpret_cast<uint16_t *>(px), W, H, 0, blur ? DARKEN_PCT : 100);
    uint8_t *img = alloc_img(IMG_BYTES);
    if (img) {
        memcpy(img, px, IMG_BYTES);
        heap_caps_free(px);
        return img;
    }
    return px;
}

/* ---------------- cache files ---------------- */

uint8_t *cache_read(phone_wall_target_t t, uint32_t hash)
{
    if (!card_ready(true)) {
        return nullptr;
    }
    phone_storage_hold("wallpaper");
    uint8_t *img = nullptr;
    FILE *f = fopen(CACHE_PATH[t], "rb");
    if (f) {
        uint8_t hdr[PHONE_WALL_HEADER_SIZE];
        if (fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && phone_wall_header_check(hdr, W, H, hash)) {
            img = alloc_img(IMG_BYTES);
            if (img && fread(img, 1, IMG_BYTES, f) != IMG_BYTES) {
                heap_caps_free(img);
                img = nullptr;
            }
        }
        fclose(f);
    }
    phone_storage_release("wallpaper");
    return img;
}

void cache_write(phone_wall_target_t t, uint32_t hash, const uint8_t *img)
{
    if (!card_ready(false) || phone_sd_make_dirs(CACHE_PATH[t]) != 0) {
        return;
    }
    phone_storage_hold("wallpaper");
    char tmp_path[80];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", CACHE_PATH[t]);
    FILE *f = fopen(tmp_path, "wb");
    bool ok = f != nullptr;
    if (f) {
        uint8_t hdr[PHONE_WALL_HEADER_SIZE];
        phone_wall_header_write(hdr, W, H, hash);
        ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && fwrite(img, 1, IMG_BYTES, f) == IMG_BYTES;
        ok = fclose(f) == 0 && ok;
    }
    /* FAT does not rename over a file: a torn write leaves the .tmp, never half a cache */
    if (ok) {
        unlink(CACHE_PATH[t]);
        ok = rename(tmp_path, CACHE_PATH[t]) == 0;
    }
    if (!ok) {
        unlink(tmp_path);
        ESP_LOGW(TAG, "cache write failed (%s)", NAME[t]);
    }
    phone_storage_release("wallpaper");
}

/* ---------------- publishing (display lock) ---------------- */

void fill_dsc(lv_image_dsc_t &dsc, const uint8_t *data)
{
    dsc = {};
    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    dsc.header.w = W;
    dsc.header.h = H;
    dsc.header.stride = W * 2;
    dsc.data_size = IMG_BYTES;
    dsc.data = data;
}

void notify(phone_wall_target_t t)
{
    for (auto cb : s_cb) {
        if (cb) {
            cb(t);
        }
    }
}

/* Put a new picture in use (img null with shared: the lock screen shows the home picture); frees the old one */
void publish(phone_wall_target_t t, uint8_t *img, bool shared = false)
{
    uint8_t *old = nullptr;
    bsp_display_lock(0);
    old = s_buf[t];
    lv_image_cache_drop(&s_dsc[t]);
    s_buf[t] = img;
    if (img) {
        fill_dsc(s_dsc[t], img);
    }
    if (t == PHONE_WALL_LOCK) {
        s_lock_shared = shared;
    }
    notify(t);
    if (t == PHONE_WALL_HOME && s_lock_shared) {
        notify(PHONE_WALL_LOCK);
    }
    bsp_display_unlock();
    heap_caps_free(old);
}

struct Done {
    void (*cb)(bool ok);
    bool ok;
};

void report(void (*cb)(bool ok), bool ok)
{
    if (!cb) {
        return;
    }
    auto *d = new Done{cb, ok};
    bsp_display_lock(0);
    lv_async_call([](void *p) {
        auto *d = static_cast<Done *>(p);
        d->cb(d->ok);
        delete d;
    }, d);
    bsp_display_unlock();
}

/* ---------------- worker ---------------- */

struct Choice {
    char home[PHONE_WALL_SRC_MAX];
    char lock[PHONE_WALL_SRC_MAX];      // the effective source: the home one when "" was chosen
    bool blur;
};

Choice choice()
{
    Choice c;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    strcpy(c.home, s_src[PHONE_WALL_HOME]);
    strcpy(c.lock, s_src[PHONE_WALL_LOCK][0] ? s_src[PHONE_WALL_LOCK] : s_src[PHONE_WALL_HOME]);
    c.blur = s_blur;
    xSemaphoreGive(s_mtx);
    return c;
}

void set_missing(phone_wall_target_t t, bool missing)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_missing[t] = missing;
    xSemaphoreGive(s_mtx);
}

/* Build (or read back) one picture and put it in use. from_cache: try the card first (boot). */
bool make(phone_wall_target_t t, const char *src, bool blur, bool from_cache)
{
    const uint32_t hash = phone_wall_hash(src, blur);
    if (from_cache) {
        if (uint8_t *img = cache_read(t, hash)) {
            publish(t, img);
            ESP_LOGI(TAG, "%s %s from the card", NAME[t], src);
            return true;
        }
    }
    const int64_t t0 = esp_timer_get_time();
    uint8_t *img = build(src, blur);
    if (!img) {
        return false;
    }
    ESP_LOGI(TAG, "%s built in %d ms", NAME[t], static_cast<int>((esp_timer_get_time() - t0) / 1000));
    cache_write(t, hash, img);
    publish(t, img);
    ESP_LOGI(TAG, "%s %s in use", NAME[t], src);
    return true;
}

/* The lock picture after a change of either choice */
bool make_lock(const Choice &c, bool from_cache)
{
    if (!c.blur && strcmp(c.lock, c.home) == 0) {
        publish(PHONE_WALL_LOCK, nullptr, true);
        return true;
    }
    return make(PHONE_WALL_LOCK, c.lock, c.blur, from_cache);
}

void boot(const Choice &c)
{
    ESP_LOGI(TAG, "boot: home %s, lock %s, blur %d", c.home, c.lock, c.blur);
    if (!make(PHONE_WALL_HOME, c.home, false, true)) {
        ESP_LOGW(TAG, "home %s unavailable, default shown", c.home);
        set_missing(PHONE_WALL_HOME, true);
        make(PHONE_WALL_HOME, "def:0", false, false);
    }
    if (!make_lock(c, true)) {
        ESP_LOGW(TAG, "lock %s unavailable, default shown", c.lock);
        set_missing(PHONE_WALL_LOCK, true);
        make(PHONE_WALL_LOCK, "def:0", c.blur, false);
    }
}

/* Next job, or false when there is none: then the worker is marked gone under the same lock post() takes,
 * so a job posted meanwhile starts a new one */
bool next_job(Job &job)
{
    xSemaphoreTake(s_run_mtx, portMAX_DELAY);
    const bool got = xQueueReceive(s_jobs, &job, 0) == pdTRUE;
    if (!got) {
        s_running = false;
    }
    xSemaphoreGive(s_run_mtx);
    return got;
}

/* Runs only while there are jobs: its 4 KB stack is internal RAM (the card and the NVS need one), which the
 * camera and video need when no wallpaper is being made */
void worker(void *)
{
    Job job;
    while (next_job(job)) {
        bool ok = true;
        if (job.kind == JOB_BOOT) {
            boot(choice());
        } else if (job.kind == JOB_BLUR) {
            ok = make_lock(choice(), false);
        } else {
            Choice c = choice();
            if (job.target == PHONE_WALL_HOME) {
                /* the lock screen shows the home picture although it chose that name itself: give it its own
                 * copy first, or it would change with home */
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                const bool own_name = s_src[PHONE_WALL_LOCK][0] != '\0';
                xSemaphoreGive(s_mtx);
                if (own_name && s_lock_shared) {
                    make(PHONE_WALL_LOCK, c.lock, false, false);
                }
                ok = make(PHONE_WALL_HOME, job.src, false, false);
            } else {
                strcpy(c.lock, job.src[0] ? job.src : c.home);
                ok = make_lock(c, false);
            }
            if (ok) {
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                const bool lock_follows = job.target == PHONE_WALL_HOME && !s_src[PHONE_WALL_LOCK][0];
                strcpy(s_src[job.target], job.src);
                s_missing[job.target] = false;
                xSemaphoreGive(s_mtx);
                nvs_save_src(job.target, job.src);
                if (lock_follows) {
                    make_lock(choice(), false);
                }
            }
        }
        report(job.done, ok);
        ESP_LOGD(TAG, "PSRAM free %u", static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    }
    ESP_LOGD(TAG, "worker done");
    vTaskDelete(nullptr);
}

bool post(const Job &job)
{
    if (!s_jobs || !s_run_mtx) {
        return false;
    }
    xSemaphoreTake(s_run_mtx, portMAX_DELAY);
    bool ok = xQueueSend(s_jobs, &job, 0) == pdTRUE;
    if (ok && !s_running) {
        /* low priority: ready long before the first lock screen */
        s_running = xTaskCreate(worker, "wallpaper", 4096, nullptr, 1, nullptr) == pdPASS;
        if (!s_running) {
            /* no worker means the queue held only this job */
            ESP_LOGE(TAG, "no RAM for the worker, %u internal free",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
            xQueueReset(s_jobs);
            ok = false;
        }
    }
    xSemaphoreGive(s_run_mtx);
    return ok;
}

} // namespace

extern "C" bool phone_wallpaper_set(phone_wall_target_t t, const char *src, void (*done)(bool ok))
{
    if (!src || (!phone_wall_src_ok(src) && !(t == PHONE_WALL_LOCK && !src[0]))) {
        return false;
    }
    Job job = {JOB_SET, t, {}, done};
    strlcpy(job.src, src, sizeof(job.src));
    return post(job);
}

extern "C" void phone_wallpaper_get(phone_wall_target_t t, char *src, size_t len)
{
    if (!src || !len) {
        return;
    }
    if (!s_mtx) {
        strlcpy(src, t == PHONE_WALL_HOME ? "def:0" : "", len);
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    strlcpy(src, s_src[t], len);
    xSemaphoreGive(s_mtx);
}

extern "C" void phone_wallpaper_set_blur(bool on)
{
    if (!s_mtx) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const bool changed = s_blur != on;
    s_blur = on;
    xSemaphoreGive(s_mtx);
    if (changed) {
        nvs_save_blur(on);
        post(Job{JOB_BLUR, PHONE_WALL_LOCK, {}, nullptr});
    }
}

extern "C" bool phone_wallpaper_blur(void)
{
    if (!s_mtx) {
        return true;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const bool on = s_blur;
    xSemaphoreGive(s_mtx);
    return on;
}

extern "C" bool phone_wallpaper_missing(phone_wall_target_t t)
{
    if (!s_mtx) {
        return false;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const bool m = s_missing[t];
    xSemaphoreGive(s_mtx);
    return m;
}

extern "C" const lv_image_dsc_t *phone_wallpaper_image(phone_wall_target_t t)
{
    if (t == PHONE_WALL_LOCK && s_lock_shared) {
        t = PHONE_WALL_HOME;
    }
    return s_buf[t] ? &s_dsc[t] : nullptr;
}

extern "C" uint8_t *phone_wallpaper_thumb(const char *src, int w, int h)
{
    const int idx = phone_wall_default_index(src);
    if (idx == 0 || !phone_wall_src_ok(src) || w <= 0 || h <= 0) {
        return nullptr;
    }
    return build_jpeg(src, false, w, h, true);
}

extern "C" void phone_wallpaper_on_change(void (*cb)(phone_wall_target_t t))
{
    for (auto &slot : s_cb) {
        if (!slot || slot == cb) {
            slot = cb;
            return;
        }
    }
    ESP_LOGW(TAG, "too many change callbacks");
}

extern "C" void phone_wallpaper_start(void)
{
    if (s_mtx) {
        return;
    }
    s_mtx = xSemaphoreCreateMutex();
    s_jobs = xQueueCreate(4, sizeof(Job));
    s_run_mtx = xSemaphoreCreateMutex();
    nvs_load();
    if (!s_mtx || !s_jobs || !s_run_mtx || !post(Job{JOB_BOOT, PHONE_WALL_HOME, {}, nullptr})) {
        ESP_LOGE(TAG, "start failed");
    }
}
