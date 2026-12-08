/*
 * Camera app: live preview of the MIPI CSI sensor and photos saved as JPEG on the microSD card.
 *
 * A worker task reads RGB565 frames from the V4L2 device. Each frame is cropped, scaled and
 * rotated by the PPA into one of two preview buffers, which the LVGL image then shows. A photo is
 * the full frame (the center 1/zoom of it), rotated by the PPA and compressed by the hardware JPEG
 * encoder; its thumbnail opens a viewer, over the running camera, where it can be deleted.
 *
 * Video mode records the preview's field of view to an AVI file (Motion JPEG, 720 x 1280, about 20 fps, sound
 * from the microphones; phone_avi.cpp) in Videos/, which the Video app plays; the flash lights while recording.
 *
 * Top bar: flash (the RGB LED of the board, white), self timer (off, 3 or 10 s) and a grid of thirds,
 * remembered. Zoom 1x, 2x, 4x crops the sensor frame.
 *
 * The worker runs on core 0: the CSI and DSI controllers share the DW-GDMA interrupt, and a
 * shared interrupt can only be attached on the core that first allocated it (the display).
 */
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "phone_paths.h"
#include "driver/jpeg_decode.h"
#include "driver/jpeg_encode.h"
#include "phone_pixel.h"
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_video_device.h"
#include "esp_video_ioctl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "linux/videodev2.h"
#include "bsp/esp-bsp.h"
#include "phone_frame.h"
#include "phone_update.h"
#include "lvgl.h"
#include "esp_brookesia.hpp"
#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "ph.camera"
#include "esp_lib_utils.h"
#include "phone_fonts.h"
#include "phone_led.h"
#include "phone_locale.h"
#include "phone_lock.h"
#include "phone_storage.h"
#include "phone_app_camera.hpp"
#include "phone_avi.h"

#define APP_NAME "Máy ảnh"

extern "C" const lv_image_dsc_t phone_camera_icon;
LV_FONT_DECLARE(phone_font_clock_120);      // digits, for the countdown

using namespace esp_brookesia::systems;

namespace {

#define T(vi, en) phone_tr(vi, en)

const char *TAG = "ph.camera";

constexpr int PREVIEW_W = 480;              // preview area on the screen (portrait, 3:4)
constexpr int PREVIEW_H = 640;
/* The sensor runs at 1280 x 720 (sdkconfig): at 1080p the two 4 MB buffers of the driver did not always fit
 * once other apps had used the PSRAM, and video reached only ~8 frames a second */
constexpr int BUFS = 2;                     // V4L2 frame buffers
constexpr int ALIGN = 128;                  // L2 cache line, required for PPA output buffers
constexpr const char *PHOTO_DIR = PHONE_SD_DCIM;
constexpr size_t JPEG_MAX = 768 * 1024;     // a busy photo over it is encoded again at a lower quality
constexpr int JPEG_QUALITIES[] = {90, 80, 65};
constexpr int MCU = 16;                     // the encoder takes photo sides that are multiples of this
constexpr int THUMB = 72;                   // thumbnail of the last photo
constexpr int VIEW_H = 664;                 // viewer: area of the photo
constexpr uint32_t FLASH_LEAD_MS = 300;     // LED on before the frame is taken, for the sensor exposure
constexpr int TIMERS_S[] = {0, 3, 10};
constexpr const char *LED_OWNER = "Camera";
constexpr uint32_t ACCENT = 0xFFCC00;
constexpr const char *VIDEO_DIR = PHONE_SD_ROOT "/Videos";
constexpr int VIDEO_W = 720, VIDEO_H = 1280;        // recorded upright, like the phone is held
constexpr float VIDEO_SCALE = 1.0f;                 // the whole 1280 x 720 sensor frame (zoom 1x)
constexpr int64_t VIDEO_FRAME_US = 48000;           // at most about 20 frames a second
constexpr uint32_t VIDEO_MAX_S = 600;
constexpr int64_t VIDEO_MIN_FREE = 50 * 1024 * 1024;
/* How the sensor image is turned to stand upright on the portrait screen (counter-clockwise) */
constexpr ppa_srm_rotation_angle_t ROTATION = PPA_SRM_ROTATION_ANGLE_90;
constexpr bool MIRROR_X = false;

enum State { ST_STARTING, ST_RUNNING, ST_ERROR, ST_STOPPED };
enum Shot { SHOT_NONE, SHOT_REQUESTED, SHOT_SAVED, SHOT_FAILED, SHOT_NO_CARD };
enum Rec { REC_OFF, REC_START, REC_ON, REC_STOP };
enum RecResult { RESULT_NONE, RESULT_SAVED, RESULT_FAILED, RESULT_NO_CARD, RESULT_FULL };

lv_obj_t *s_root;
lv_obj_t *s_img;
lv_obj_t *s_status;
lv_obj_t *s_shutter;
lv_image_dsc_t s_dsc[2];
uint8_t *s_preview[2];
size_t s_preview_size;

TaskHandle_t s_task;
SemaphoreHandle_t s_done;
std::atomic<bool> s_stop;
std::atomic<int> s_state{ST_STOPPED};
std::atomic<int> s_shot{SHOT_NONE};
char s_shot_name[40];
int s_shown_state = -1;
uint32_t s_msg_until;           // LVGL tick until which the last photo message stays

/* JPEG output, and the input of the viewer. The rotated photo and the decoded picture of the viewer go into a sensor
 * buffer held back for them: a 4 MB buffer of their own left the PSRAM with 1 MB free. Given back when the app goes
 * to the background or closes. */
uint8_t *s_jpg;
size_t s_jpg_size;
std::atomic<int> s_zoom{1};
std::atomic<int> s_rec{REC_OFF};
std::atomic<int> s_rec_result{RESULT_NONE};
std::atomic<uint32_t> s_rec_ms{0};
/* where the picture of the viewer is in s_shot_path: a video shows its first frame (len 0: the whole file) */
uint32_t s_view_off, s_view_len;
/* The viewer is up: the sensor stream is paused and one of its buffers is lent to the viewer */
std::atomic<bool> s_hold{false};
std::atomic<uint8_t *> s_spare{nullptr};
std::atomic<size_t> s_spare_size{0};
SemaphoreHandle_t s_spare_ready;
char s_shot_path[64];           // last saved photo ("" none)
uint8_t *s_thumb;               // its thumbnail, screen format
size_t s_thumb_size;
std::atomic<int> s_thumb_side{0};       // set by the worker when a new thumbnail is ready

/* LVGL context */
lv_obj_t *s_flash_btn, *s_timer_btn, *s_grid_btn, *s_timer_lbl, *s_grid, *s_count_lbl, *s_stop_mark;
lv_obj_t *s_zoom_btn[3], *s_thumb_img, *s_thumb_box;
lv_image_dsc_t s_thumb_dsc;
lv_obj_t *s_viewer, *s_delete_lbl;
uint8_t *s_view;                // photo shown by the viewer, screen format
lv_image_dsc_t s_view_dsc;
bool s_flash, s_grid_on;
int s_timer_index;
uint32_t s_count_end;           // LVGL tick at the end of the countdown, 0 none
int s_count_shown;
uint32_t s_fire_at;             // LVGL tick to take the photo (flash lead), 0 none
uint32_t s_delete_armed;        // LVGL tick until which a second tap deletes
bool s_video_mode;
lv_obj_t *s_mode_lbl[2], *s_rec_pill, *s_rec_lbl, *s_rec_dot;

struct Frame {
    int w, h;                   // sensor frame
    int block_w, block_h;       // cropped source block for the preview
    float scale;
};

/* Crop and scale so that the rotated block fills the preview; the PPA scales in 1/16 steps */
void plan_preview(Frame &f)
{
    const bool turned = ROTATION == PPA_SRM_ROTATION_ANGLE_90 || ROTATION == PPA_SRM_ROTATION_ANGLE_270;
    const int out_w = turned ? PREVIEW_H : PREVIEW_W;      // size of the block before rotation
    const int out_h = turned ? PREVIEW_W : PREVIEW_H;
    /* largest block with the preview aspect ratio that fits in the frame */
    int crop_w = f.w;
    int crop_h = crop_w * out_h / out_w;
    if (crop_h > f.h) {
        crop_h = f.h;
        crop_w = crop_h * out_w / out_h;
    }
    int steps = (out_w * 16 + crop_w - 1) / crop_w;         // round the scale up, then crop a bit more
    if (steps < 1) {
        steps = 1;
    }
    const int zoom = s_zoom;
    steps *= zoom;
    f.scale = steps / 16.0f;
    f.block_w = (out_w * 16 / steps) & ~1;
    f.block_h = (out_h * 16 / steps) & ~1;
    if (f.block_w > f.w) {
        f.block_w = f.w & ~1;
    }
    if (f.block_h > f.h) {
        f.block_h = f.h & ~1;
    }
}

bool render_preview(ppa_client_handle_t ppa, const Frame &f, const void *frame, uint8_t *out)
{
    ppa_srm_oper_config_t op = {};
    op.in.buffer = frame;
    op.in.pic_w = f.w;
    op.in.pic_h = f.h;
    op.in.block_w = f.block_w;
    op.in.block_h = f.block_h;
    op.in.block_offset_x = (f.w - f.block_w) / 2;
    op.in.block_offset_y = (f.h - f.block_h) / 2;
    op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.out.buffer = out;
    op.out.buffer_size = s_preview_size;
    op.out.pic_w = PREVIEW_W;
    op.out.pic_h = PREVIEW_H;
    op.out.srm_cm = PHONE_PX_PPA;
    op.rotation_angle = ROTATION;
    op.scale_x = f.scale;
    op.scale_y = f.scale;
    op.mirror_x = MIRROR_X;
    return phone_ppa_srm(ppa, &op) == ESP_OK;
}

/* Next free photo path: named after the clock when it is set, numbered otherwise */
void photo_path(char *path, size_t size)
{
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_year + 1900 >= 2024) {
        char stamp[24];
        strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tm);
        snprintf(path, size, "%s/IMG_%s.jpg", PHOTO_DIR, stamp);
        struct stat st;
        for (int n = 2; stat(path, &st) == 0 && n < 100; n++) {
            snprintf(path, size, "%s/IMG_%s_%d.jpg", PHOTO_DIR, stamp, n);
        }
        return;
    }
    int n = phone_pref_get("cam_n", 0);
    struct stat st;
    do {
        snprintf(path, size, "%s/IMG_%04d.jpg", PHOTO_DIR, ++n);
    } while (stat(path, &st) == 0 && n < 9999);
    phone_pref_set("cam_n", n);
}

/* Square of the middle of the photo, scaled into the thumbnail buffer */
void make_thumb(ppa_client_handle_t ppa, const uint8_t *photo, int w, int h)
{
    const int side = w < h ? w : h;
    int steps = THUMB * 16 / side;          // the PPA scales in 1/16 steps
    if (steps < 1) {
        steps = 1;
    }
    int block = THUMB * 16 / steps;
    if (block > side) {
        block = side;
    }
    const int out = block * steps / 16;
    if (!s_thumb || out <= 0) {
        return;
    }
    ppa_srm_oper_config_t op = {};
    op.in.buffer = photo;
    op.in.pic_w = w;
    op.in.pic_h = h;
    op.in.block_w = block;
    op.in.block_h = block;
    op.in.block_offset_x = (w - block) / 2;
    op.in.block_offset_y = (h - block) / 2;
    op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.out.buffer = s_thumb;
    op.out.buffer_size = s_thumb_size;
    op.out.pic_w = out;
    op.out.pic_h = out;
    op.out.srm_cm = PHONE_PX_PPA;
    op.scale_x = steps / 16.0f;
    op.scale_y = steps / 16.0f;
    if (phone_ppa_srm(ppa, &op) == ESP_OK) {
        s_thumb_side = out;
    }
}

/* The middle 1/zoom of the frame, rotated like the preview, JPEG encoded and written to the card */
int take_photo(ppa_client_handle_t ppa, const Frame &f, const void *frame, uint8_t *spare, size_t spare_size)
{
    if (phone_storage_get(nullptr, nullptr) != PHONE_STORAGE_MOUNTED) {
        return SHOT_NO_CARD;
    }
    if (!s_jpg) {
        ESP_LOGE(TAG, "no JPEG buffer");
        return SHOT_FAILED;
    }
    const int zoom = s_zoom;
    const int block_w = (f.w / zoom) & ~(MCU - 1);
    const int block_h = (f.h / zoom) & ~(MCU - 1);
    const bool turned = ROTATION == PPA_SRM_ROTATION_ANGLE_90 || ROTATION == PPA_SRM_ROTATION_ANGLE_270;
    const int w = turned ? block_h : block_w;
    const int h = turned ? block_w : block_h;
    if (static_cast<size_t>(w) * h * 2 > spare_size) {
        ESP_LOGE(TAG, "sensor buffer too small for %d x %d", w, h);
        return SHOT_FAILED;
    }
    int result = SHOT_FAILED;
    jpeg_encoder_handle_t enc = nullptr;
    const jpeg_encode_engine_cfg_t eng_cfg = {.intr_priority = 0, .timeout_ms = 2000};

    if (jpeg_new_encoder_engine(&eng_cfg, &enc) == ESP_OK) {
        ppa_srm_oper_config_t op = {};
        op.in.buffer = frame;
        op.in.pic_w = f.w;
        op.in.pic_h = f.h;
        op.in.block_w = block_w;
        op.in.block_h = block_h;
        op.in.block_offset_x = ((f.w - block_w) / 2) & ~1;
        op.in.block_offset_y = ((f.h - block_h) / 2) & ~1;
        op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
        op.out.buffer = spare;
        op.out.buffer_size = spare_size;
        op.out.pic_w = w;
        op.out.pic_h = h;
        op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
        op.rotation_angle = ROTATION;
        op.scale_x = 1.0f;
        op.scale_y = 1.0f;
        op.mirror_x = MIRROR_X;

        jpeg_encode_cfg_t cfg = {};
        cfg.width = w;
        cfg.height = h;
        cfg.src_type = JPEG_ENCODE_IN_FORMAT_RGB565;
        cfg.sub_sample = JPEG_DOWN_SAMPLING_YUV422;
        uint32_t len = 0;
        bool encoded = phone_ppa_srm(ppa, &op) == ESP_OK;
        if (encoded) {
            encoded = false;
            for (const int q : JPEG_QUALITIES) {
                cfg.image_quality = q;
                /* fails when the picture does not fit in the buffer */
                if (jpeg_encoder_process(enc, &cfg, spare, static_cast<uint32_t>(w) * h * 2, s_jpg, s_jpg_size, &len) ==
                        ESP_OK) {
                    encoded = true;
                    break;
                }
                ESP_LOGW(TAG, "quality %d: over %u bytes", q, static_cast<unsigned>(s_jpg_size));
            }
        }
        if (encoded) {
            mkdir(PHOTO_DIR, 0775);
            char path[64];
            photo_path(path, sizeof(path));
            FILE *file = fopen(path, "wb");
            if (file) {
                const bool ok = fwrite(s_jpg, 1, len, file) == len;
                if (fclose(file) == 0 && ok) {
                    strlcpy(s_shot_name, strrchr(path, '/') + 1, sizeof(s_shot_name));
                    strlcpy(s_shot_path, path, sizeof(s_shot_path));
                    s_view_off = s_view_len = 0;
                    ESP_LOGI(TAG, "saved %s (%lu bytes, %d x %d, zoom %dx)", path, static_cast<unsigned long>(len), w, h, zoom);
                    make_thumb(ppa, spare, w, h);
                    result = SHOT_SAVED;
                } else {
                    unlink(path);
                }
            }
            if (result != SHOT_SAVED) {
                ESP_LOGE(TAG, "cannot write %s", path);
            }
        } else {
            ESP_LOGE(TAG, "rotate or JPEG encode of %d x %d failed", w, h);
        }
        jpeg_del_encoder_engine(enc);
    } else {
        ESP_LOGE(TAG, "no JPEG encoder");
    }
    return result;
}

void alloc_jpeg_buffer()
{
    if (s_jpg) {
        return;
    }
    const jpeg_encode_memory_alloc_cfg_t out_cfg = {.buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER};
    s_jpg = static_cast<uint8_t *>(jpeg_alloc_encoder_mem(JPEG_MAX, &out_cfg, &s_jpg_size));
    if (!s_jpg) {
        ESP_LOGW(TAG, "no memory for photos, largest PSRAM block %u",
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
    }
}

void free_jpeg_buffer()
{
    free(s_jpg);
    s_jpg = nullptr;
}

/* ---- video (worker task) ---- */

struct Video {
    uint8_t *frame;             // rotated and scaled picture for the encoder
    size_t frame_size;
    jpeg_encoder_handle_t enc;
    int64_t start_us, next_us, free_check_us;
    char path[64];
    bool thumbed;
    uint32_t frames;
    int64_t ppa_us, enc_us, write_us, bytes;     // totals, logged at the end
} s_video;

void video_path(char *path, size_t size)
{
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    struct stat st;
    if (tm.tm_year + 1900 >= 2024) {
        char stamp[24];
        strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tm);
        snprintf(path, size, "%s/VID_%s.avi", VIDEO_DIR, stamp);
        return;
    }
    int n = phone_pref_get("cam_v", 0);
    do {
        snprintf(path, size, "%s/VID_%04d.avi", VIDEO_DIR, ++n);
    } while (stat(path, &st) == 0 && n < 9999);
    phone_pref_set("cam_v", n);
}

int64_t card_free()
{
    uint64_t total = 0, free_bytes = 0;
    if (phone_storage_get(&total, &free_bytes) != PHONE_STORAGE_MOUNTED) {
        return -1;
    }
    return static_cast<int64_t>(free_bytes);
}

void video_release()
{
    if (s_video.enc) {
        jpeg_del_encoder_engine(s_video.enc);
    }
    free(s_video.frame);
    s_video = {};
    phone_storage_release(LED_OWNER);
}

RecResult video_start()
{
    if (card_free() < VIDEO_MIN_FREE) {
        return phone_storage_get(nullptr, nullptr) == PHONE_STORAGE_MOUNTED ? RESULT_FULL : RESULT_NO_CARD;
    }
    phone_storage_hold(LED_OWNER);          /* the file stays open: no USB drive meanwhile */
    s_video = {};
    const jpeg_encode_memory_alloc_cfg_t in_cfg = {.buffer_direction = JPEG_ENC_ALLOC_INPUT_BUFFER};
    s_video.frame = static_cast<uint8_t *>(jpeg_alloc_encoder_mem(VIDEO_W * VIDEO_H * 2, &in_cfg, &s_video.frame_size));
    const jpeg_encode_engine_cfg_t eng_cfg = {.intr_priority = 0, .timeout_ms = 1000};
    mkdir(VIDEO_DIR, 0775);
    video_path(s_video.path, sizeof(s_video.path));
    if (!s_video.frame || !s_jpg || jpeg_new_encoder_engine(&eng_cfg, &s_video.enc) != ESP_OK ||
            !phone_avi_open(s_video.path, VIDEO_W, VIDEO_H)) {
        ESP_LOGE(TAG, "cannot start recording %s", s_video.path);
        video_release();
        return RESULT_FAILED;
    }
    ESP_LOGI(TAG, "recording %s", s_video.path);
    s_video.start_us = s_video.next_us = s_video.free_check_us = esp_timer_get_time();
    s_rec_ms = 0;
    return RESULT_NONE;
}

/* One sensor frame of the video; false when the recording has to end */
bool video_frame(ppa_client_handle_t ppa, const Frame &f, const void *frame, RecResult *why)
{
    const int64_t now = esp_timer_get_time();
    s_rec_ms = static_cast<uint32_t>((now - s_video.start_us) / 1000);
    if (now < s_video.next_us) {
        return true;
    }
    s_video.next_us += VIDEO_FRAME_US;
    if (s_video.next_us < now) {
        s_video.next_us = now;
    }
    const int zoom = s_zoom;
    const float scale = VIDEO_SCALE * zoom;
    ppa_srm_oper_config_t op = {};
    op.in.buffer = frame;
    op.in.pic_w = f.w;
    op.in.pic_h = f.h;
    op.in.block_w = static_cast<int>(VIDEO_H / scale);       // turned: the sensor width becomes the height
    op.in.block_h = static_cast<int>(VIDEO_W / scale);
    if (op.in.block_w > static_cast<uint32_t>(f.w)) {
        op.in.block_w = f.w;
    }
    op.in.block_offset_x = ((f.w - op.in.block_w) / 2) & ~1;
    op.in.block_offset_y = ((f.h - op.in.block_h) / 2) & ~1;
    op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.out.buffer = s_video.frame;
    op.out.buffer_size = s_video.frame_size;
    op.out.pic_w = VIDEO_W;
    op.out.pic_h = VIDEO_H;
    op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.rotation_angle = ROTATION;
    op.scale_x = scale;
    op.scale_y = scale;
    op.mirror_x = MIRROR_X;

    jpeg_encode_cfg_t cfg = {};
    cfg.width = VIDEO_W;
    cfg.height = VIDEO_H;
    cfg.src_type = JPEG_ENCODE_IN_FORMAT_RGB565;
    cfg.sub_sample = JPEG_DOWN_SAMPLING_YUV422;
    cfg.image_quality = 70;
    uint32_t len = 0;
    const int64_t t0 = esp_timer_get_time();
    const bool scaled = phone_ppa_srm(ppa, &op) == ESP_OK;
    const int64_t t1 = esp_timer_get_time();
    if (!scaled ||
            jpeg_encoder_process(s_video.enc, &cfg, s_video.frame, VIDEO_W * VIDEO_H * 2, s_jpg, s_jpg_size, &len) !=
            ESP_OK) {
        ESP_LOGE(TAG, "video frame failed");
        *why = RESULT_FAILED;
        return false;
    }
    const int64_t t2 = esp_timer_get_time();
    if (!phone_avi_frame(s_jpg, len)) {
        *why = RESULT_FULL;
        return false;
    }
    s_video.frames++;
    s_video.ppa_us += t1 - t0;
    s_video.enc_us += t2 - t1;
    s_video.write_us += esp_timer_get_time() - t2;
    s_video.bytes += len;
    if (!s_video.thumbed) {
        s_video.thumbed = true;
        make_thumb(ppa, s_video.frame, VIDEO_W, VIDEO_H);
    }
    if (now - s_video.free_check_us > 2000000) {
        s_video.free_check_us = now;
        if (card_free() < VIDEO_MIN_FREE) {
            *why = RESULT_FULL;
            return false;
        }
    }
    if (s_rec_ms >= VIDEO_MAX_S * 1000) {
        *why = RESULT_SAVED;
        return false;
    }
    return true;
}

void video_stop(RecResult why)
{
    if (s_video.frames) {
        ESP_LOGI(TAG, "video per frame: PPA %lld ms, JPEG %lld ms, queue %lld ms, %lld KB",
                 s_video.ppa_us / s_video.frames / 1000, s_video.enc_us / s_video.frames / 1000,
                 s_video.write_us / s_video.frames / 1000, s_video.bytes / s_video.frames / 1024);
    }
    uint32_t seconds = 0;
    if (phone_avi_close(&seconds)) {
        strlcpy(s_shot_path, s_video.path, sizeof(s_shot_path));
        strlcpy(s_shot_name, strrchr(s_video.path, '/') + 1, sizeof(s_shot_name));
        phone_avi_first_frame(&s_view_off, &s_view_len);
        ESP_LOGI(TAG, "saved %s, %u s", s_video.path, static_cast<unsigned>(seconds));
        if (why == RESULT_NONE || why == RESULT_FAILED) {
            why = RESULT_SAVED;
        }
    } else {
        unlink(s_video.path);
        why = RESULT_FAILED;
    }
    video_release();
    s_rec_result = why;
    s_rec = REC_OFF;
}

/* Queue every buffer again and start the stream (after a STREAMOFF they are all dequeued) */
bool restart_stream(int fd, const size_t *len)
{
    for (int i = 0; i < BUFS; i++) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.length = len[i];
        ioctl(fd, VIDIOC_QBUF, &buf);
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "stream restart failed");
        s_state = ST_ERROR;
        return false;
    }
    return true;
}

/* One camera session: sensor on, frames until the app stops it or the phone locks, sensor off.
 * Returns false when the camera failed. */
bool camera_session()
{
    int fd = -1;
    void *map[BUFS] = {};
    size_t len[BUFS] = {};
    ppa_client_handle_t ppa = nullptr;
    bool streaming = false;
    Frame f = {};
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    int back = 0;
    const ppa_client_config_t ppa_cfg = {.oper_type = PPA_OPERATION_SRM};

    bool ok = bsp_camera_start(nullptr) == ESP_OK;
    if (ok) {
        fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
        struct v4l2_format fmt = {};
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        /* the driver waits forever for a frame by default: a sensor that stops sending would hold this task */
        struct timeval dq_timeout = {.tv_sec = 2, .tv_usec = 0};
        ok = fd >= 0 && ioctl(fd, VIDIOC_S_DQBUF_TIMEOUT, &dq_timeout) == 0;
        ok = ok && ioctl(fd, VIDIOC_G_FMT, &fmt) == 0;
        if (ok) {
            fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565;
            ok = ioctl(fd, VIDIOC_S_FMT, &fmt) == 0 && fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_RGB565;
            f.w = fmt.fmt.pix.width;
            f.h = fmt.fmt.pix.height;
        }
        if (ok) {
            alloc_jpeg_buffer();
        }
        struct v4l2_requestbuffers req = {};
        req.count = BUFS;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        req.memory = V4L2_MEMORY_MMAP;
        ok = ok && ioctl(fd, VIDIOC_REQBUFS, &req) == 0;
        for (int i = 0; ok && i < BUFS; i++) {
            struct v4l2_buffer buf = {};
            buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            buf.memory = V4L2_MEMORY_MMAP;
            buf.index = i;
            ok = ioctl(fd, VIDIOC_QUERYBUF, &buf) == 0;
            if (ok) {
                void *p = mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
                ok = p != MAP_FAILED && ioctl(fd, VIDIOC_QBUF, &buf) == 0;
                if (p != MAP_FAILED) {
                    map[i] = p;
                    len[i] = buf.length;
                }
            }
        }
        ok = ok && ppa_register_client(&ppa_cfg, &ppa) == ESP_OK;
        ok = ok && ioctl(fd, VIDIOC_STREAMON, &type) == 0;
        streaming = ok;
    }
    if (ok) {
        plan_preview(f);
        ESP_LOGI(TAG, "sensor %d x %d, preview block %d x %d, scale %.4f", f.w, f.h, f.block_w, f.block_h, f.scale);
        s_state = ST_RUNNING;
    } else {
        ESP_LOGE(TAG, "camera start failed");
        s_state = ST_ERROR;
    }

    bool failed = !ok;
    int zoom = s_zoom;
    s_spare = nullptr;
    while (ok && !s_stop && !phone_lock_is_locked()) {
        if (zoom != s_zoom) {
            zoom = s_zoom;
            plan_preview(f);
        }
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_DQBUF, &buf) != 0) {
            ESP_LOGE(TAG, "frame read failed");
            s_state = ST_ERROR;
            failed = true;
            break;
        }
        if (s_hold) {
            /* stream off: the buffers are ours, one goes to the viewer until it closes */
            ioctl(fd, VIDIOC_STREAMOFF, &type);
            s_spare_size = len[0];
            s_spare = static_cast<uint8_t *>(map[0]);
            xSemaphoreGive(s_spare_ready);
            while (s_hold && !s_stop && !phone_lock_is_locked()) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            s_spare = nullptr;
            if (s_stop || phone_lock_is_locked()) {
                streaming = false;
                break;
            }
            ok = restart_stream(fd, len);
            failed = !ok;
            continue;
        }
        const void *frame = map[buf.index];
        if (s_shot == SHOT_REQUESTED) {
            /* stream off, so that the other buffer is free for the rotated photo (the CSI driver does not deliver a
             * frame into one buffer while the other is held). This frame stays in its buffer. */
            ioctl(fd, VIDIOC_STREAMOFF, &type);
            const int other = (buf.index + 1) % BUFS;
            s_shot = take_photo(ppa, f, frame, static_cast<uint8_t *>(map[other]), len[other]);
            ok = restart_stream(fd, len);
            failed = !ok;
            continue;
        }
        if (s_rec == REC_START) {
            const RecResult r = video_start();
            if (r == RESULT_NONE) {
                s_rec = REC_ON;
            } else {
                s_rec_result = r;
                s_rec = REC_OFF;
            }
        }
        if (s_rec == REC_ON) {
            RecResult why = RESULT_NONE;
            if (!video_frame(ppa, f, frame, &why)) {
                video_stop(why);
            }
        } else if (s_rec == REC_STOP) {
            video_stop(RESULT_SAVED);
        }
        if (render_preview(ppa, f, frame, s_preview[back])) {
            if (phone_frame_lock(50)) {
                if (s_img && !s_stop) {
                    lv_image_set_src(s_img, &s_dsc[back]);
                    back ^= 1;
                }
                bsp_display_unlock();
            }
        }
        ioctl(fd, VIDIOC_QBUF, &buf);
    }

    /* the screen locks or the app goes away: the video so far is kept */
    if (s_rec == REC_ON || s_rec == REC_STOP) {
        video_stop(RESULT_SAVED);
    }
    s_rec = REC_OFF;
    if (streaming) {
        ioctl(fd, VIDIOC_STREAMOFF, &type);
    }
    for (int i = 0; i < BUFS; i++) {
        if (map[i]) {
            munmap(map[i], len[i]);
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    if (ppa) {
        ppa_unregister_client(ppa);
    }
    s_spare = nullptr;
    bsp_camera_stop();
    return !failed;
}

/* While the lock screen is up or the screen is off nothing is seen: the sensor is off (core 0 stayed near 50 %
 * behind the lock screen), and on again once unlocked. Runs here rather than in an LVGL timer: LVGL is paused
 * while the screen is off. */
void worker(void *)
{
    while (!s_stop) {
        if (phone_lock_is_locked()) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        s_state = ST_STARTING;
        if (!camera_session()) {
            break;
        }
        if (!s_stop) {
            ESP_LOGI(TAG, "locked: camera off until unlocked");
        }
    }
    if (s_state != ST_ERROR) {
        s_state = ST_STOPPED;
    }
    xSemaphoreGive(s_done);
    vTaskDelete(nullptr);
}

void start_worker()
{
    if (s_task) {
        return;
    }
    if (!s_done) {
        s_done = xSemaphoreCreateBinary();
    }
    if (!s_spare_ready) {
        s_spare_ready = xSemaphoreCreateBinary();
    }
    s_stop = false;
    s_shot = SHOT_NONE;
    s_state = ST_STARTING;
    if (xTaskCreatePinnedToCore(worker, "phone_cam", 8192, nullptr, 4, &s_task, 0) != pdPASS) {
        s_task = nullptr;
        s_state = ST_ERROR;
    }
}

/* Called with the LVGL lock held: the worker never waits for that lock longer than 50 ms.
 * Every wait in the worker is bounded (frame 2 s, PPA 2 s, JPEG 1-2 s, video file close ~6 s), so a worker still
 * running after 10 s is stuck. It still uses the preview, JPEG and video buffers and the camera, so freeing them or
 * starting a second worker would corrupt memory: the phone restarts instead. */
void stop_worker()
{
    if (!s_task) {
        return;
    }
    s_stop = true;
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(10000)) != pdTRUE) {
        ESP_LOGE(TAG, "camera task did not stop in 10 s, restart");
        vTaskDelay(pdMS_TO_TICKS(500));   /* the log reaches the card */
        phone_update_before_restart();
        esp_restart();
    }
    s_task = nullptr;
}

void set_status(const char *text, uint32_t color)
{
    lv_label_set_text(s_status, text);
    lv_obj_set_style_text_color(s_status, lv_color_hex(color), 0);
    /* no text: no empty pill over the preview */
    lv_obj_set_flag(s_status, LV_OBJ_FLAG_HIDDEN, text[0] == '\0');
}

void led_off()
{
    phone_led_release(LED_OWNER);
}

void led_white(bool blink)
{
    const phone_led_pattern_t p = {blink ? PHONE_LED_BLINK : PHONE_LED_SOLID, 0xFFFFFF, 1000, 120};
    phone_led_request(LED_OWNER, PHONE_LED_ALERT, &p);
}

/* The countdown, the flash lead and the shot in progress all end here */
void shot_end()
{
    s_count_end = 0;
    s_fire_at = 0;
    led_off();
    lv_obj_add_flag(s_count_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_stop_mark, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_shutter, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_state(s_shutter, LV_STATE_DISABLED);
}

/* Countdown over or no timer: LED on for the flash, then the worker takes the next frame */
void fire()
{
    s_count_end = 0;
    lv_obj_add_flag(s_count_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_stop_mark, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_shutter, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_state(s_shutter, LV_STATE_DISABLED);
    if (s_flash) {
        led_white(false);
        s_fire_at = lv_tick_get() + FLASH_LEAD_MS;
    } else {
        led_off();
        s_shot = SHOT_REQUESTED;
    }
    set_status(T("Đang lưu...", "Saving..."), 0x9AA5B1);
}

void paint_mode();

void show_thumb()
{
    const int side = s_thumb_side.exchange(0);
    if (!side) {
        return;
    }
    s_thumb_dsc = {};
    s_thumb_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_thumb_dsc.header.cf = PHONE_PX_LV;
    s_thumb_dsc.header.w = side;
    s_thumb_dsc.header.h = side;
    s_thumb_dsc.header.stride = side * PHONE_PX_BYTES;
    s_thumb_dsc.data_size = side * side * PHONE_PX_BYTES;
    s_thumb_dsc.data = s_thumb;
    lv_image_cache_drop(&s_thumb_dsc);
    lv_image_set_src(s_thumb_img, nullptr);
    lv_image_set_src(s_thumb_img, &s_thumb_dsc);
    lv_obj_remove_flag(s_thumb_box, LV_OBJ_FLAG_HIDDEN);
}

void on_timer(lv_timer_t *)
{
    if (!s_root) {
        return;
    }
    const int state = s_state;
    const int shot = s_shot;
    const uint32_t now = lv_tick_get();

    if (s_count_end || s_fire_at) {
        if (state != ST_RUNNING || phone_lock_is_locked()) {
            shot_end();
            set_status("", 0x9AA5B1);
        } else if (s_count_end && static_cast<int32_t>(now - s_count_end) >= 0) {
            fire();
        } else if (s_count_end) {
            const int left = static_cast<int>((s_count_end - now + 999) / 1000);
            if (left != s_count_shown) {
                s_count_shown = left;
                lv_label_set_text_fmt(s_count_lbl, "%d", left);
            }
        } else if (static_cast<int32_t>(now - s_fire_at) >= 0) {
            s_fire_at = 0;
            s_shot = SHOT_REQUESTED;
        }
    }
    const int result = s_rec_result.exchange(RESULT_NONE);
    if (result != RESULT_NONE) {
        led_off();
        paint_mode();
        if (result == RESULT_SAVED || (result == RESULT_FULL && s_view_len)) {
            show_thumb();
        }
        if (result == RESULT_SAVED) {
            lv_label_set_text_fmt(s_status, "%s %s", T("Đã lưu", "Saved"), s_shot_name);
            lv_obj_set_style_text_color(s_status, lv_color_hex(0x22C55E), 0);
            lv_obj_remove_flag(s_status, LV_OBJ_FLAG_HIDDEN);
        } else if (result == RESULT_NO_CARD) {
            set_status(T("Không có thẻ nhớ", "No microSD card"), 0xF87171);
        } else if (result == RESULT_FULL) {
            set_status(T("Thẻ nhớ đã đầy", "The card is full"), 0xF87171);
        } else {
            set_status(T("Không quay được video", "Could not record the video"), 0xF87171);
        }
        s_msg_until = now + 3000;
        s_shown_state = -1;
    } else if (s_rec == REC_ON) {
        const uint32_t secs = s_rec_ms / 1000;
        lv_label_set_text_fmt(s_rec_lbl, "%02u:%02u", static_cast<unsigned>(secs / 60), static_cast<unsigned>(secs % 60));
    }
    if (s_delete_armed && static_cast<int32_t>(now - s_delete_armed) >= 0) {
        s_delete_armed = 0;
        if (s_delete_lbl) {
            lv_label_set_text(s_delete_lbl, s_view_len ? T("Xóa video", "Delete video") : T("Xóa ảnh", "Delete"));
        }
    }

    if (shot == SHOT_SAVED || shot == SHOT_FAILED || shot == SHOT_NO_CARD) {
        s_shot = SHOT_NONE;
        if (shot == SHOT_SAVED) {
            lv_label_set_text_fmt(s_status, "%s %s", T("Đã lưu", "Saved"), s_shot_name);
            lv_obj_set_style_text_color(s_status, lv_color_hex(0x22C55E), 0);
            lv_obj_remove_flag(s_status, LV_OBJ_FLAG_HIDDEN);
            show_thumb();
        } else if (shot == SHOT_NO_CARD) {
            set_status(T("Không có thẻ nhớ", "No microSD card"), 0xF87171);
        } else {
            set_status(T("Không lưu được ảnh", "Could not save the photo"), 0xF87171);
        }
        shot_end();
        s_msg_until = now + 3000;
        s_shown_state = -1;
    } else if (shot == SHOT_NONE && !s_fire_at && state != s_shown_state && now >= s_msg_until) {
        s_shown_state = state;
        if (state == ST_STARTING) {
            set_status(T("Đang mở máy ảnh...", "Starting the camera..."), 0x9AA5B1);
        } else if (state == ST_ERROR) {
            set_status(T("Không mở được máy ảnh", "Camera not available"), 0xF87171);
        } else {
            set_status("", 0x9AA5B1);
        }
    }
    /* The preview is being watched: keep the screen on */
    if (state == ST_RUNNING && !phone_lock_is_locked() && lv_obj_get_screen(s_root) == lv_screen_active()) {
        lv_display_trigger_activity(nullptr);
    }
}

void on_shutter(lv_event_t *)
{
    if (s_state != ST_RUNNING || s_shot != SHOT_NONE || s_fire_at || s_rec != REC_OFF) {
        return;
    }
    if (s_video_mode) {
        if (s_flash) {
            led_white(false);       // a torch for the whole recording
        }
        set_status("", 0x9AA5B1);
        lv_label_set_text(s_rec_lbl, "00:00");
        s_rec = REC_START;
        paint_mode();
        return;
    }
    const int secs = TIMERS_S[s_timer_index];
    if (!secs) {
        fire();
        return;
    }
    s_count_end = lv_tick_get() + secs * 1000;
    s_count_shown = 0;
    lv_label_set_text_fmt(s_count_lbl, "%d", secs);
    lv_obj_remove_flag(s_count_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_shutter, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_stop_mark, LV_OBJ_FLAG_HIDDEN);
    set_status("", 0x9AA5B1);
    led_white(true);
}

/* ---------------- top bar and zoom ---------------- */

void paint_toggle(lv_obj_t *btn, bool on)
{
    lv_obj_set_style_bg_color(btn, lv_color_hex(on ? ACCENT : 0x000000), 0);
    lv_obj_set_style_bg_opa(btn, on ? LV_OPA_COVER : LV_OPA_50, 0);
    /* the icon: text colour for the symbol and the label, border / fill for the drawn shapes */
    const lv_color_t c = lv_color_hex(on ? 0x000000 : 0xFFFFFF);
    lv_obj_set_style_text_color(btn, c, 0);
    for (uint32_t i = 0; i < lv_obj_get_child_count(btn); i++) {
        lv_obj_t *child = lv_obj_get_child(btn, i);
        if (!lv_obj_check_type(child, &lv_label_class)) {
            lv_obj_set_style_border_color(child, c, 0);
            lv_obj_set_style_bg_color(child, c, 0);
        }
    }
}

void paint_bar()
{
    paint_toggle(s_flash_btn, s_flash);
    paint_toggle(s_timer_btn, s_timer_index != 0);
    paint_toggle(s_grid_btn, s_grid_on);
    if (s_timer_index) {
        lv_label_set_text_fmt(s_timer_lbl, "%ds", TIMERS_S[s_timer_index]);
    } else {
        lv_label_set_text(s_timer_lbl, T("Tắt", "Off"));
    }
    lv_obj_set_flag(s_grid, LV_OBJ_FLAG_HIDDEN, !s_grid_on);
    for (int i = 0; i < 3; i++) {
        const bool on = s_zoom == (1 << i);
        lv_obj_set_style_bg_opa(s_zoom_btn[i], on ? LV_OPA_80 : LV_OPA_20, 0);
        lv_obj_set_style_text_color(s_zoom_btn[i], lv_color_hex(on ? ACCENT : 0xFFFFFF), 0);
    }
}

/* Photo or video mode, and recording or not */
void paint_mode()
{
    const bool rec = s_rec != REC_OFF;
    lv_obj_set_flag(s_timer_btn, LV_OBJ_FLAG_HIDDEN, s_video_mode);
    lv_obj_set_flag(s_rec_pill, LV_OBJ_FLAG_HIDDEN, !s_video_mode);
    lv_obj_set_flag(s_rec_dot, LV_OBJ_FLAG_HIDDEN, !rec);
    if (!rec) {
        lv_label_set_text(s_rec_lbl, "HD");
    }
    lv_obj_align(s_rec_lbl, LV_ALIGN_CENTER, rec ? 12 : 0, 0);
    for (int i = 0; i < 2; i++) {
        lv_obj_set_flag(s_mode_lbl[i], LV_OBJ_FLAG_HIDDEN, rec);
        lv_obj_set_style_text_color(s_mode_lbl[i], lv_color_hex((i == 1) == s_video_mode ? ACCENT : 0xAAB2BB), 0);
    }
    lv_obj_set_style_bg_color(s_shutter, lv_color_hex(s_video_mode ? 0xEF4444 : 0xFFFFFF), 0);
    lv_obj_set_flag(s_shutter, LV_OBJ_FLAG_HIDDEN, rec);
    lv_obj_set_flag(s_stop_mark, LV_OBJ_FLAG_HIDDEN, !rec);
}

void on_mode(lv_event_t *e)
{
    if (s_rec != REC_OFF || s_count_end || s_fire_at || s_shot != SHOT_NONE) {
        return;
    }
    s_video_mode = reinterpret_cast<intptr_t>(lv_event_get_user_data(e)) != 0;
    phone_pref_set("cam_video", s_video_mode);
    paint_mode();
}

void on_flash(lv_event_t *)
{
    s_flash = !s_flash;
    phone_pref_set("cam_flash", s_flash);
    paint_bar();
}

void on_self_timer(lv_event_t *)
{
    s_timer_index = (s_timer_index + 1) % 3;
    phone_pref_set("cam_timer", s_timer_index);
    paint_bar();
}

void on_grid(lv_event_t *)
{
    s_grid_on = !s_grid_on;
    phone_pref_set("cam_grid", s_grid_on);
    paint_bar();
}

void on_zoom(lv_event_t *e)
{
    s_zoom = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    paint_bar();
}

/* ---------------- viewer of the last photo ---------------- */

/* Decode the photo (hardware) and scale it to fit the viewer, in the screen format */
bool load_view()
{
    struct stat st;
    if (!s_jpg || stat(s_shot_path, &st) != 0 || st.st_size <= 0) {
        return false;
    }
    const size_t length = s_view_len ? s_view_len : static_cast<size_t>(st.st_size);
    if (length > s_jpg_size || s_view_off + length > static_cast<size_t>(st.st_size)) {
        return false;
    }
    size_t out_size = 0;
    uint8_t *in = s_jpg;           // the file goes where it was encoded
    uint8_t *pix = s_spare;        // the sensor buffer lent by the worker
    jpeg_decoder_handle_t dec = nullptr;
    ppa_client_handle_t ppa = nullptr;
    FILE *file = fopen(s_shot_path, "rb");
    bool ok = file && fseek(file, s_view_off, SEEK_SET) == 0 && fread(in, 1, length, file) == length;
    if (file) {
        fclose(file);
    }
    jpeg_decode_picture_info_t info = {};
    ok = ok && jpeg_decoder_get_info(in, length, &info) == ESP_OK && info.width && info.height;
    const int w = info.width, h = info.height;
    const int buf_w = (w + 15) & ~15, buf_h = (h + 15) & ~15;
    ok = ok && pix && static_cast<size_t>(buf_w) * buf_h * 2 <= s_spare_size;
    if (ok) {
        out_size = s_spare_size;
        const jpeg_decode_engine_cfg_t eng = {.intr_priority = 0, .timeout_ms = 2000};
        const jpeg_decode_cfg_t cfg = {
            .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
            .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
            .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
        };
        uint32_t len = 0;
        ok = pix && jpeg_new_decoder_engine(&eng, &dec) == ESP_OK &&
             jpeg_decoder_process(dec, &cfg, in, length, pix, out_size, &len) == ESP_OK;
    }
    if (ok) {
        int steps = PREVIEW_W * 16 / w;
        if (VIEW_H * 16 / h < steps) {
            steps = VIEW_H * 16 / h;
        }
        if (steps < 1) {
            steps = 1;
        }
        const int out_w = w * steps / 16, out_h = h * steps / 16;
        const size_t size = (static_cast<size_t>(out_w) * out_h * PHONE_PX_BYTES + ALIGN - 1) & ~static_cast<size_t>(ALIGN - 1);
        s_view = static_cast<uint8_t *>(heap_caps_aligned_calloc(ALIGN, 1, size, MALLOC_CAP_SPIRAM));
        const ppa_client_config_t ppa_cfg = {.oper_type = PPA_OPERATION_SRM};
        ok = s_view && ppa_register_client(&ppa_cfg, &ppa) == ESP_OK;
        if (ok) {
            ppa_srm_oper_config_t op = {};
            op.in.buffer = pix;
            op.in.pic_w = buf_w;
            op.in.pic_h = buf_h;
            op.in.block_w = w;
            op.in.block_h = h;
            op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
            op.out.buffer = s_view;
            op.out.buffer_size = size;
            op.out.pic_w = out_w;
            op.out.pic_h = out_h;
            op.out.srm_cm = PHONE_PX_PPA;
            op.scale_x = steps / 16.0f;
            op.scale_y = steps / 16.0f;
            ok = phone_ppa_srm(ppa, &op) == ESP_OK;
        }
        if (ok) {
            s_view_dsc = {};
            s_view_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
            s_view_dsc.header.cf = PHONE_PX_LV;
            s_view_dsc.header.w = out_w;
            s_view_dsc.header.h = out_h;
            s_view_dsc.header.stride = out_w * PHONE_PX_BYTES;
            s_view_dsc.data_size = out_w * out_h * PHONE_PX_BYTES;
            s_view_dsc.data = s_view;
        }
    }
    if (ppa) {
        ppa_unregister_client(ppa);
    }
    if (dec) {
        jpeg_del_decoder_engine(dec);
    }
    if (!ok) {
        ESP_LOGW(TAG, "cannot show %s", s_shot_path);
        heap_caps_free(s_view);
        s_view = nullptr;
    }
    return ok;
}

void close_viewer()
{
    if (!s_viewer) {
        return;
    }
    lv_image_cache_drop(&s_view_dsc);
    lv_obj_delete(s_viewer);
    s_viewer = nullptr;
    s_delete_lbl = nullptr;
    s_delete_armed = 0;
    heap_caps_free(s_view);
    s_view = nullptr;
    s_hold = false;
    s_shown_state = -1;
}

void on_delete(lv_event_t *)
{
    if (!s_delete_armed) {
        s_delete_armed = lv_tick_get() + 3000;
        lv_label_set_text(s_delete_lbl, T("Bấm lần nữa để xóa", "Tap again to delete"));
        return;
    }
    if (unlink(s_shot_path) == 0) {
        ESP_LOGI(TAG, "deleted %s", s_shot_path);
        s_shot_path[0] = '\0';
        lv_obj_add_flag(s_thumb_box, LV_OBJ_FLAG_HIDDEN);
    }
    close_viewer();
}

lv_obj_t *pill_button(lv_obj_t *parent, int w, int h, lv_event_cb_t cb, void *data);

void open_viewer(lv_event_t *)
{
    if (s_viewer || !s_shot_path[0] || s_count_end || s_fire_at || s_shot != SHOT_NONE || s_rec != REC_OFF) {
        return;
    }
    /* borrow a sensor buffer from the worker (it does not take the LVGL lock while holding) */
    xSemaphoreTake(s_spare_ready, 0);
    s_hold = true;
    if (!s_spare && xSemaphoreTake(s_spare_ready, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "no sensor buffer for the viewer");
    }
    s_viewer = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_viewer);
    lv_obj_set_size(s_viewer, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(s_viewer, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_viewer, lv_color_black(), 0);
    lv_obj_add_flag(s_viewer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_viewer, LV_OBJ_FLAG_SCROLLABLE);

    if (load_view()) {
        lv_obj_t *img = lv_image_create(s_viewer);
        lv_image_set_src(img, &s_view_dsc);
        lv_obj_align(img, LV_ALIGN_TOP_MID, 0, (VIEW_H - static_cast<int>(s_view_dsc.header.h)) / 2);
    } else {
        lv_obj_t *l = lv_label_create(s_viewer);
        lv_label_set_text(l, T("Không mở được ảnh", "Cannot open the photo"));
        lv_obj_center(l);
    }
    lv_obj_t *back = pill_button(s_viewer, 64, 48, [](lv_event_t *) {
        close_viewer();
    }, nullptr);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 12, 12);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT);
    lv_obj_center(bl);
    lv_obj_t *del = pill_button(s_viewer, 260, 52, on_delete, nullptr);
    lv_obj_align(del, LV_ALIGN_TOP_MID, 0, VIEW_H + 4);
    s_delete_lbl = lv_label_create(del);
    lv_label_set_text(s_delete_lbl, s_view_len ? T("Xóa video", "Delete video") : T("Xóa ảnh", "Delete"));
    if (s_view_len) {
        lv_obj_t *hint = lv_label_create(s_viewer);
        lv_label_set_text(hint, T("Xem video trong app Video", "Play it in the Video app"));
        lv_obj_set_style_bg_color(hint, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(hint, LV_OPA_60, 0);
        lv_obj_set_style_pad_all(hint, 6, 0);
        lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, VIEW_H - 48);
    }
    lv_obj_set_style_text_color(s_delete_lbl, lv_color_hex(0xF87171), 0);
    lv_obj_set_style_text_font(s_delete_lbl, phone_font_by_size(20), 0);
    lv_obj_center(s_delete_lbl);
}

/* ---------------- layout ---------------- */

lv_obj_t *plain(lv_obj_t *parent, int w, int h)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    lv_obj_remove_flag(o, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    return o;
}

lv_obj_t *pill_button(lv_obj_t *parent, int w, int h, lv_event_cb_t cb, void *data)
{
    lv_obj_t *b = plain(parent, w, h);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_50, 0);
    lv_obj_set_style_opa(b, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(b, 8);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, data);
    return b;
}

/* A filled bar or a ring drawn for the icons (repainted by paint_toggle) */
lv_obj_t *shape(lv_obj_t *parent, int x, int y, int w, int h, int border)
{
    lv_obj_t *o = plain(parent, w, h);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_style_border_width(o, border, 0);
    lv_obj_set_style_bg_opa(o, border ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
    return o;
}

void build_ui()
{
    s_shown_state = -1;
    s_msg_until = 0;
    s_count_end = s_fire_at = s_delete_armed = 0;
    s_viewer = nullptr;
    s_flash = phone_pref_get("cam_flash", 0) != 0;
    s_grid_on = phone_pref_get("cam_grid", 0) != 0;
    s_timer_index = phone_pref_get("cam_timer", 0);
    if (s_timer_index < 0 || s_timer_index > 2) {
        s_timer_index = 0;
    }
    s_zoom = 1;

    lv_obj_t *root = lv_obj_create(lv_screen_active());
    s_root = root;
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(root, lv_color_black(), 0);
    lv_obj_set_style_text_color(root, lv_color_white(), 0);
    lv_obj_set_style_text_font(root, phone_font_by_size(18), 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(root, [](lv_event_t *) {
        s_root = nullptr;
        s_img = nullptr;
        s_viewer = nullptr;
        s_delete_lbl = nullptr;
    }, LV_EVENT_DELETE, nullptr);

    s_img = lv_image_create(root);
    lv_obj_set_size(s_img, PREVIEW_W, PREVIEW_H);
    lv_obj_align(s_img, LV_ALIGN_TOP_MID, 0, 0);
    lv_image_set_src(s_img, &s_dsc[0]);

    /* grid of thirds */
    s_grid = plain(root, PREVIEW_W, PREVIEW_H);
    for (int k = 1; k <= 2; k++) {
        for (int v = 0; v < 2; v++) {
            lv_obj_t *line = plain(s_grid, v ? 1 : PREVIEW_W, v ? PREVIEW_H : 1);
            lv_obj_set_pos(line, v ? PREVIEW_W * k / 3 : 0, v ? 0 : PREVIEW_H * k / 3);
            lv_obj_set_style_bg_color(line, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(line, LV_OPA_40, 0);
        }
    }

    s_flash_btn = pill_button(root, 68, 48, on_flash, nullptr);
    lv_obj_set_pos(s_flash_btn, 16, 14);
    lv_obj_t *bolt = lv_label_create(s_flash_btn);
    lv_label_set_text(bolt, LV_SYMBOL_CHARGE);
    lv_obj_center(bolt);

    s_timer_btn = pill_button(root, 96, 48, on_self_timer, nullptr);
    lv_obj_align(s_timer_btn, LV_ALIGN_TOP_MID, 0, 14);
    shape(s_timer_btn, 14, 14, 22, 22, 2);              // dial
    shape(s_timer_btn, 24, 19, 2, 7, 0);                // hand
    shape(s_timer_btn, 20, 9, 10, 3, 0);                // knob
    s_timer_lbl = lv_label_create(s_timer_btn);
    lv_obj_align(s_timer_lbl, LV_ALIGN_LEFT_MID, 46, 0);

    s_grid_btn = pill_button(root, 68, 48, on_grid, nullptr);
    lv_obj_set_pos(s_grid_btn, PREVIEW_W - 16 - 68, 14);
    shape(s_grid_btn, 22, 12, 24, 24, 2);
    shape(s_grid_btn, 29, 12, 2, 24, 0);
    shape(s_grid_btn, 37, 12, 2, 24, 0);
    shape(s_grid_btn, 22, 19, 24, 2, 0);
    shape(s_grid_btn, 22, 27, 24, 2, 0);

    s_status = lv_label_create(root);
    lv_obj_set_style_bg_color(s_status, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_status, LV_OPA_50, 0);
    lv_obj_set_style_radius(s_status, 12, 0);
    lv_obj_set_style_pad_hor(s_status, 12, 0);
    lv_obj_set_style_pad_ver(s_status, 4, 0);
    lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, 74);
    lv_label_set_text(s_status, "");
    lv_obj_add_flag(s_status, LV_OBJ_FLAG_HIDDEN);

    s_count_lbl = lv_label_create(root);
    lv_obj_set_style_text_font(s_count_lbl, &phone_font_clock_120, 0);
    lv_obj_align(s_count_lbl, LV_ALIGN_TOP_MID, 0, PREVIEW_H / 2 - 70);
    lv_obj_add_flag(s_count_lbl, LV_OBJ_FLAG_HIDDEN);

    /* video: "HD", or the time while recording */
    s_rec_pill = plain(root, 128, 40);
    lv_obj_align(s_rec_pill, LV_ALIGN_TOP_MID, 0, 18);
    lv_obj_set_style_radius(s_rec_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_rec_pill, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_rec_pill, LV_OPA_50, 0);
    s_rec_dot = plain(s_rec_pill, 14, 14);
    lv_obj_set_pos(s_rec_dot, 18, 13);
    lv_obj_set_style_radius(s_rec_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_rec_dot, lv_color_hex(0xEF4444), 0);
    lv_obj_set_style_bg_opa(s_rec_dot, LV_OPA_COVER, 0);
    s_rec_lbl = lv_label_create(s_rec_pill);

    lv_obj_t *zoom_bar = plain(root, 184, 56);
    lv_obj_align(zoom_bar, LV_ALIGN_TOP_MID, 0, PREVIEW_H - 68);
    lv_obj_set_style_radius(zoom_bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(zoom_bar, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(zoom_bar, LV_OPA_40, 0);
    for (int i = 0; i < 3; i++) {
        s_zoom_btn[i] = pill_button(zoom_bar, 48, 48, on_zoom, reinterpret_cast<void *>(static_cast<intptr_t>(1 << i)));
        lv_obj_set_ext_click_area(s_zoom_btn[i], 4);
        lv_obj_set_pos(s_zoom_btn[i], 6 + i * 62, 4);
        lv_obj_t *l = lv_label_create(s_zoom_btn[i]);
        lv_label_set_text_fmt(l, "%dx", 1 << i);
        lv_obj_center(l);
    }

    /* thumbnail of the last photo, left of the shutter */
    s_thumb_box = pill_button(root, THUMB + 4, THUMB + 4, open_viewer, nullptr);
    lv_obj_set_pos(s_thumb_box, 30, PREVIEW_H + 14);
    lv_obj_set_style_radius(s_thumb_box, 14, 0);
    lv_obj_set_style_border_width(s_thumb_box, 2, 0);
    lv_obj_set_style_border_color(s_thumb_box, lv_color_white(), 0);
    s_thumb_img = lv_image_create(s_thumb_box);
    lv_obj_center(s_thumb_img);
    lv_obj_add_flag(s_thumb_box, LV_OBJ_FLAG_HIDDEN);

    /* Shutter: white disc in a ring, in the bar under the preview; a red square while counting down (stops it) */
    lv_obj_t *ring = plain(root, 84, 84);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(ring, 4, 0);
    lv_obj_set_style_border_color(ring, lv_color_white(), 0);
    lv_obj_align(ring, LV_ALIGN_TOP_MID, 0, PREVIEW_H + 10);

    s_shutter = lv_button_create(ring);
    lv_obj_remove_style_all(s_shutter);
    lv_obj_set_size(s_shutter, 64, 64);
    lv_obj_center(s_shutter);
    lv_obj_set_ext_click_area(s_shutter, 14);
    lv_obj_set_style_radius(s_shutter, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_shutter, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_shutter, lv_color_white(), 0);
    lv_obj_set_style_bg_color(s_shutter, lv_color_hex(0xB0B8C0), LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(s_shutter, lv_color_hex(0x5A6470), LV_STATE_DISABLED);
    lv_obj_add_event_cb(s_shutter, on_shutter, LV_EVENT_CLICKED, nullptr);

    s_stop_mark = pill_button(ring, 34, 34, [](lv_event_t *) {
        if (s_rec == REC_ON || s_rec == REC_START) {
            s_rec = REC_STOP;
        } else {
            shot_end();
        }
    }, nullptr);
    lv_obj_center(s_stop_mark);
    lv_obj_set_ext_click_area(s_stop_mark, 28);
    lv_obj_set_style_radius(s_stop_mark, 8, 0);
    lv_obj_set_style_bg_opa(s_stop_mark, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_stop_mark, lv_color_hex(0xEF4444), 0);
    lv_obj_add_flag(s_stop_mark, LV_OBJ_FLAG_HIDDEN);

    /* photo / video, right of the shutter */
    const char *names[2] = {T("ẢNH", "PHOTO"), "VIDEO"};
    for (int i = 0; i < 2; i++) {
        s_mode_lbl[i] = lv_label_create(root);
        lv_label_set_text(s_mode_lbl[i], names[i]);
        lv_obj_set_pos(s_mode_lbl[i], i ? 400 : 326, PREVIEW_H + 40);
        lv_obj_add_flag(s_mode_lbl[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(s_mode_lbl[i], 14);
        lv_obj_add_event_cb(s_mode_lbl[i], on_mode, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
    }
    s_video_mode = phone_pref_get("cam_video", 0) != 0;
    s_rec = REC_OFF;
    s_rec_result = RESULT_NONE;
    s_view_off = s_view_len = 0;

    paint_bar();
    paint_mode();
}

bool alloc_preview()
{
    s_preview_size = (static_cast<size_t>(PREVIEW_W) * PREVIEW_H * PHONE_PX_BYTES + ALIGN - 1) & ~static_cast<size_t>(ALIGN - 1);
    for (int i = 0; i < 2; i++) {
        if (!s_preview[i]) {
            s_preview[i] = static_cast<uint8_t *>(heap_caps_aligned_calloc(ALIGN, 1, s_preview_size, MALLOC_CAP_SPIRAM));
        }
        if (!s_preview[i]) {
            return false;
        }
        memset(s_preview[i], 0, s_preview_size);
        s_dsc[i] = {};
        s_dsc[i].header.magic = LV_IMAGE_HEADER_MAGIC;
        s_dsc[i].header.cf = PHONE_PX_LV;
        s_dsc[i].header.w = PREVIEW_W;
        s_dsc[i].header.h = PREVIEW_H;
        s_dsc[i].header.stride = PREVIEW_W * PHONE_PX_BYTES;
        s_dsc[i].data_size = PREVIEW_W * PREVIEW_H * PHONE_PX_BYTES;
        s_dsc[i].data = s_preview[i];
    }
    if (!s_thumb) {
        s_thumb_size = (static_cast<size_t>(THUMB + 16) * (THUMB + 16) * PHONE_PX_BYTES + ALIGN - 1) &
                       ~static_cast<size_t>(ALIGN - 1);
        s_thumb = static_cast<uint8_t *>(heap_caps_aligned_calloc(ALIGN, 1, s_thumb_size, MALLOC_CAP_SPIRAM));
    }
    s_thumb_side = 0;
    s_shot_path[0] = '\0';
    return true;
}

void free_preview()
{
    heap_caps_free(s_thumb);
    s_thumb = nullptr;
    for (int i = 0; i < 2; i++) {
        heap_caps_free(s_preview[i]);
        s_preview[i] = nullptr;
    }
}

} // namespace

namespace esp_brookesia::apps {

PhoneCamera *PhoneCamera::requestInstance()
{
    if (_instance == nullptr) {
        _instance = new PhoneCamera();
    }
    return _instance;
}

PhoneCamera::PhoneCamera():
    App(phone_tr("Máy ảnh", "Camera"), &phone_camera_icon, true, true, phone_nav_bar())
{
}

PhoneCamera::~PhoneCamera()
{
}

bool PhoneCamera::run()
{
    if (!alloc_preview()) {
        ESP_LOGE(TAG, "no memory for the preview");
        free_preview();
        return false;
    }
    build_ui();
    lv_timer_create(on_timer, 100, nullptr);
    start_worker();
    return true;
}

bool PhoneCamera::back()
{
    if (s_viewer) {
        close_viewer();
        return true;
    }
    return notifyCoreClosed();
}

bool PhoneCamera::close()
{
    s_count_end = s_fire_at = 0;
    led_off();
    close_viewer();
    stop_worker();
    free_jpeg_buffer();
    if (s_thumb_img) {
        lv_image_cache_drop(&s_thumb_dsc);
        lv_image_set_src(s_thumb_img, nullptr);
    }
    /* the image still points at the preview buffers until the core deletes the screen */
    if (s_img) {
        lv_obj_add_flag(s_img, LV_OBJ_FLAG_HIDDEN);
        lv_image_set_src(s_img, nullptr);
    }
    free_preview();
    return true;
}

/* In the background (home, recents): the sensor is powered down */
bool PhoneCamera::pause()
{
    if (s_count_end || s_fire_at) {
        shot_end();
    }
    close_viewer();
    stop_worker();
    free_jpeg_buffer();
    return true;
}

bool PhoneCamera::resume()
{
    start_worker();
    return true;
}

ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, PhoneCamera, APP_NAME, []()
{
    return std::shared_ptr<PhoneCamera>(PhoneCamera::requestInstance(), [](PhoneCamera * p) {});
})

} // namespace esp_brookesia::apps
