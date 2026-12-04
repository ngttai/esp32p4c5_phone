/* Moving background of the Weather app: see phone_weather_bg.h */
#include "phone_weather_bg.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include "driver/jpeg_decode.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "bsp/esp-bsp.h"
#include "phone_frame.h"
#include "phone_lock.h"
#include "phone_mjpeg.h"
#include "phone_quick.h"

namespace {

const char *TAG = "ph.weather";

constexpr int64_t FRAME_US = 1000000 / 8;       // the clips are made at 8 frames a second (gen.py FPS)
constexpr int BAD_FRAMES = 10;                  // in a row: not a clip we can show

#if LV_COLOR_DEPTH == 24
constexpr jpeg_dec_output_format_t OUT_FORMAT = JPEG_DECODE_OUT_FORMAT_RGB888;
constexpr lv_color_format_t LV_FORMAT = LV_COLOR_FORMAT_RGB888;
constexpr int PX_BYTES = 3;
#else
constexpr jpeg_dec_output_format_t OUT_FORMAT = JPEG_DECODE_OUT_FORMAT_RGB565;
constexpr lv_color_format_t LV_FORMAT = LV_COLOR_FORMAT_RGB565;
constexpr int PX_BYTES = 2;
#endif

lv_obj_t *s_img;
std::string s_path;
TaskHandle_t s_task;
SemaphoreHandle_t s_done;
std::atomic<bool> s_stop;
std::atomic<bool> s_visible{true};
lv_image_dsc_t s_dsc[2];

void player_task(void *)
{
    FILE *f = fopen(s_path.c_str(), "rb");
    jpeg_decoder_handle_t dec = nullptr;
    uint8_t *in = nullptr, *out[2] = {};
    size_t in_size = 0, out_size = 0;
    int w = 0, h = 0, back = 0, bad = 0;
    long end = 0;
    const jpeg_decode_engine_cfg_t eng_cfg = {.intr_priority = 0, .timeout_ms = 1000};
    const jpeg_decode_cfg_t dec_cfg = {
        .output_format = OUT_FORMAT,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    const jpeg_decode_memory_alloc_cfg_t out_cfg = {.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER};
    int64_t due = esp_timer_get_time();

    if (!f || jpeg_new_decoder_engine(&eng_cfg, &dec) != ESP_OK) {
        ESP_LOGE(TAG, "cannot play %s", s_path.c_str());
        goto done;
    }
    setvbuf(f, nullptr, _IOFBF, 32 * 1024);
    fseek(f, 0, SEEK_END);
    end = ftell(f);
    fseek(f, 0, SEEK_SET);

    while (!s_stop) {
        if (!s_visible || phone_lock_is_locked() || phone_quick_visible()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            due = esp_timer_get_time();
            continue;
        }
        uint32_t size = 0;
        if (!phone_mjpeg_read(f, end, in, in_size, size)) {
            fseek(f, 0, SEEK_SET);              /* the loop starts again */
            if (!phone_mjpeg_read(f, end, in, in_size, size)) {
                ESP_LOGW(TAG, "%s: no picture", s_path.c_str());
                break;
            }
        }
        if (!out[0]) {
            jpeg_decode_picture_info_t info = {};
            if (jpeg_decoder_get_info(in, size, &info) != ESP_OK || info.width == 0 || info.height == 0) {
                if (++bad > BAD_FRAMES) {
                    break;
                }
                continue;
            }
            w = static_cast<int>(info.width);
            h = static_cast<int>(info.height);
            const size_t need = static_cast<size_t>((w + 15) & ~15) * ((h + 15) & ~15) * PX_BYTES;
            for (auto &buf : out) {
                buf = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(need, &out_cfg, &out_size));
            }
            if (!out[0] || !out[1]) {
                ESP_LOGE(TAG, "no memory for %d x %d", w, h);
                break;
            }
            ESP_LOGI(TAG, "%s: %d x %d", s_path.c_str(), w, h);
        }
        uint32_t len = 0;
        if (jpeg_decoder_process(dec, &dec_cfg, in, size, out[back], out_size, &len) != ESP_OK) {
            if (++bad > BAD_FRAMES) {
                break;
            }
            continue;
        }
        bad = 0;
        due += FRAME_US;
        const int64_t wait = due - esp_timer_get_time();
        if (wait > 1000) {
            vTaskDelay(pdMS_TO_TICKS(wait / 1000));
        } else if (wait < -4 * FRAME_US) {
            due = esp_timer_get_time();         /* far behind (the card was slow): do not hurry to catch up */
        }
        /* the stride of the decoded picture is its width rounded up to 16 pixels */
        if (phone_frame_lock(50)) {
            if (s_img && !s_stop) {
                lv_image_dsc_t &d = s_dsc[back];
                d = {};
                d.header.magic = LV_IMAGE_HEADER_MAGIC;
                d.header.cf = LV_FORMAT;
                d.header.w = w;
                d.header.h = h;
                d.header.stride = ((w + 15) & ~15) * PX_BYTES;
                d.data_size = d.header.stride * h;
                d.data = out[back];
                lv_image_set_src(s_img, &d);
                back ^= 1;
            }
            bsp_display_unlock();
        }
    }

done:
    if (dec) {
        jpeg_del_decoder_engine(dec);
    }
    if (f) {
        fclose(f);
    }
    free(in);
    /* the image may still point at these: the caller clears it before the buffers go (it waits for s_done) */
    s_dsc[0].data = out[0];
    s_dsc[1].data = out[1];
    xSemaphoreGive(s_done);
    vTaskSuspend(nullptr);                      /* deleted by stop, after the image let go of the buffers */
}

} // namespace

bool phone_weather_bg_play(lv_obj_t *img, const char *path)
{
    if (s_task && s_img == img && s_path == path) {
        return true;
    }
    phone_weather_bg_stop();
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    fclose(f);
    if (!s_done) {
        s_done = xSemaphoreCreateBinary();
    }
    s_img = img;
    s_path = path;
    s_stop = false;
    if (xTaskCreate(player_task, "phone_wx_bg", 4096, nullptr, 3, &s_task) != pdPASS) {
        s_task = nullptr;
        return false;
    }
    return true;
}

void phone_weather_bg_stop(void)
{
    if (!s_task) {
        return;
    }
    s_stop = true;
    /* the player waits for the LVGL lock 50 ms at most: it sees the stop soon even though the caller holds it */
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(3000)) != pdTRUE) {
        ESP_LOGE(TAG, "player did not stop");
        return;                                 /* leave it: freeing what it uses would be worse */
    }
    if (s_img) {
        lv_image_set_src(s_img, nullptr);
    }
    vTaskDelete(s_task);
    s_task = nullptr;
    for (auto &d : s_dsc) {
        free(const_cast<uint8_t *>(d.data));
        d = {};
    }
}

bool phone_weather_bg_on(void)
{
    return s_task != nullptr;
}

void phone_weather_bg_set_visible(bool visible)
{
    s_visible = visible;
}
