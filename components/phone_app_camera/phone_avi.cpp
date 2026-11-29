#include "phone_avi.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "phone_audio.h"

namespace {

const char *TAG = "phone_avi";

constexpr int RATE = 16000;
constexpr int CHUNK = RATE / 20;                    // 50 ms of microphone frames
constexpr size_t RING_SIZE = 64 * 1024;             // 2 s of sound
constexpr size_t FILE_BUF = 64 * 1024;
constexpr uint32_t MAX_ENTRIES = 30000;             // 10 minutes of video and sound chunks
constexpr float MIC_GAIN_DB = 30.0f;
/* Frames are written by their own task, so that the camera does not wait for the card */
constexpr int SLOTS = 4;
constexpr size_t SLOT_SIZE = 320 * 1024;
constexpr uint32_t HEADER_BYTES = 12 + 8 + 4 + (8 + 56) + (12 + 8 + 56 + 8 + 40) + (12 + 8 + 56 + 8 + 16) + 12;

struct Entry {
    uint32_t id, flags, offset, size;
};

FILE *s_file;
char *s_file_buf;
Entry *s_index;
uint32_t s_entries, s_video_frames, s_audio_bytes, s_max_frame;
uint32_t s_movi_bytes;          // bytes of the chunks in "movi" (headers and padding included)
uint32_t s_first_off, s_first_len;
int s_width, s_height;
int64_t s_start_us;
std::atomic<bool> s_failed;
uint32_t s_dropped;             // frames the card was too slow for

/* writer task */
struct Item {
    int slot;                   // -1: no more frames
    uint32_t len;
};
uint8_t *s_slot[SLOTS];
QueueHandle_t s_full, s_free;
TaskHandle_t s_writer;
SemaphoreHandle_t s_writer_done;

/* microphones */
RingbufHandle_t s_ring;
TaskHandle_t s_mic_task;
SemaphoreHandle_t s_mic_done;
std::atomic<bool> s_mic_stop;
bool s_speaker;                 // the speaker was taken, so that music does not change the I2S frame

constexpr uint32_t fourcc(const char (&s)[5])
{
    return static_cast<uint32_t>(s[0]) | static_cast<uint32_t>(s[1]) << 8 | static_cast<uint32_t>(s[2]) << 16 |
           static_cast<uint32_t>(s[3]) << 24;
}

void mic_task(void *)
{
    esp_codec_dev_handle_t mic = bsp_audio_codec_microphone_init();
    esp_codec_dev_sample_info_t fs = {};
    fs.sample_rate = RATE;
    fs.channel = BSP_MIC_CHANNELS;          /* frames of BSP_MIC_FRAME_SLOTS int16: MIC1, MIC2 and the reference */
    fs.bits_per_sample = BSP_MIC_BITS;
    const bool open = mic && esp_codec_dev_open(mic, &fs) == ESP_CODEC_DEV_OK;
    auto *frames = static_cast<int16_t *>(heap_caps_malloc(CHUNK * BSP_MIC_FRAME_SLOTS * sizeof(int16_t), MALLOC_CAP_SPIRAM));
    auto *mono = static_cast<int16_t *>(heap_caps_malloc(CHUNK * sizeof(int16_t), MALLOC_CAP_SPIRAM));
    if (open && frames && mono) {
        esp_codec_dev_set_in_gain(mic, MIC_GAIN_DB);
        while (!s_mic_stop) {
            if (esp_codec_dev_read(mic, frames, CHUNK * BSP_MIC_FRAME_SLOTS * sizeof(int16_t)) != ESP_CODEC_DEV_OK) {
                break;
            }
            for (int i = 0; i < CHUNK; i++) {
                const int16_t *f = frames + i * BSP_MIC_FRAME_SLOTS;
                mono[i] = static_cast<int16_t>((f[BSP_MIC_SLOT_MIC1] + f[BSP_MIC_SLOT_MIC2]) / 2);
            }
            /* dropped when the writer is more than 2 s behind */
            xRingbufferSend(s_ring, mono, CHUNK * sizeof(int16_t), 0);
        }
    } else {
        ESP_LOGW(TAG, "no microphone: the video has no sound");
    }
    if (open) {
        esp_codec_dev_close(mic);
    }
    heap_caps_free(frames);
    heap_caps_free(mono);
    xSemaphoreGive(s_mic_done);
    vTaskDelete(nullptr);
}

void put32(uint8_t *&p, uint32_t v)
{
    memcpy(p, &v, 4);
    p += 4;
}

void put16(uint8_t *&p, uint16_t v)
{
    memcpy(p, &v, 2);
    p += 2;
}

void tag(uint8_t *&p, const char *t)
{
    memcpy(p, t, 4);
    p += 4;
}

/* The whole header, written at the start and again with the final numbers */
bool write_header(uint32_t usec_per_frame)
{
    uint8_t h[HEADER_BYTES];
    uint8_t *p = h;
    const uint32_t idx_bytes = 8 + s_entries * sizeof(Entry);
    tag(p, "RIFF");
    put32(p, HEADER_BYTES - 8 + s_movi_bytes + idx_bytes);
    tag(p, "AVI ");
    tag(p, "LIST");
    put32(p, 4 + (8 + 56) + (12 + 8 + 56 + 8 + 40) + (12 + 8 + 56 + 8 + 16));
    tag(p, "hdrl");
    tag(p, "avih");
    put32(p, 56);
    put32(p, usec_per_frame);
    put32(p, 0);                        // max bytes per second
    put32(p, 0);                        // padding
    put32(p, 0x10);                     // has an index
    put32(p, s_video_frames);
    put32(p, 0);                        // initial frames
    put32(p, 2);                        // streams
    put32(p, s_max_frame);
    put32(p, s_width);
    put32(p, s_height);
    for (int i = 0; i < 4; i++) {
        put32(p, 0);
    }
    /* video stream */
    tag(p, "LIST");
    put32(p, 4 + 8 + 56 + 8 + 40);
    tag(p, "strl");
    tag(p, "strh");
    put32(p, 56);
    tag(p, "vids");
    tag(p, "MJPG");
    put32(p, 0);
    put32(p, 0);
    put32(p, 0);
    put32(p, usec_per_frame);           // scale
    put32(p, 1000000);                  // rate: rate / scale frames a second
    put32(p, 0);
    put32(p, s_video_frames);
    put32(p, s_max_frame);
    put32(p, 0xFFFFFFFF);               // quality
    put32(p, 0);                        // sample size
    put16(p, 0);
    put16(p, 0);
    put16(p, s_width);
    put16(p, s_height);
    tag(p, "strf");
    put32(p, 40);
    put32(p, 40);
    put32(p, s_width);
    put32(p, s_height);
    put16(p, 1);
    put16(p, 24);
    tag(p, "MJPG");
    put32(p, s_width * s_height * 3);
    for (int i = 0; i < 4; i++) {
        put32(p, 0);
    }
    /* sound stream: PCM 16 bit mono */
    tag(p, "LIST");
    put32(p, 4 + 8 + 56 + 8 + 16);
    tag(p, "strl");
    tag(p, "strh");
    put32(p, 56);
    tag(p, "auds");
    put32(p, 0);
    put32(p, 0);
    put32(p, 0);
    put32(p, 0);
    put32(p, 1);                        // scale
    put32(p, RATE);
    put32(p, 0);
    put32(p, s_audio_bytes / 2);
    put32(p, CHUNK * 2);
    put32(p, 0xFFFFFFFF);
    put32(p, 2);                        // sample size
    put32(p, 0);
    put32(p, 0);
    tag(p, "strf");
    put32(p, 16);
    put16(p, 1);                        // PCM
    put16(p, 1);
    put32(p, RATE);
    put32(p, RATE * 2);
    put16(p, 2);
    put16(p, 16);
    tag(p, "LIST");
    put32(p, 4 + s_movi_bytes);
    tag(p, "movi");
    return p == h + sizeof(h) && fseek(s_file, 0, SEEK_SET) == 0 && fwrite(h, 1, sizeof(h), s_file) == sizeof(h);
}

bool chunk(uint32_t id, const void *data, uint32_t len)
{
    if (s_entries >= MAX_ENTRIES) {
        return false;
    }
    const uint32_t head[2] = {id, len};
    const uint8_t pad = 0;
    if (fwrite(head, 1, 8, s_file) != 8 || fwrite(data, 1, len, s_file) != len ||
            ((len & 1) && fwrite(&pad, 1, 1, s_file) != 1)) {
        return false;
    }
    /* offsets of the index count from the "movi" tag */
    s_index[s_entries++] = {id, 0x10, 4 + s_movi_bytes, len};
    s_movi_bytes += 8 + len + (len & 1);
    return true;
}

/* The sound gathered by the microphone task, as one or two chunks */
bool drain_sound()
{
    for (int i = 0; i < 2; i++) {
        size_t n = 0;
        void *data = xRingbufferReceiveUpTo(s_ring, &n, 0, RING_SIZE);
        if (!data) {
            break;
        }
        const bool ok = chunk(fourcc("01wb"), data, n);
        vRingbufferReturnItem(s_ring, data);
        if (!ok) {
            return false;
        }
        s_audio_bytes += n;
    }
    return true;
}

/* Everything that touches the card while recording */
void writer_task(void *)
{
    Item item;
    while (xQueueReceive(s_full, &item, portMAX_DELAY) == pdTRUE && item.slot >= 0) {
        if (!s_failed) {
            if (!drain_sound()) {
                s_failed = true;
            } else {
                const uint32_t off = HEADER_BYTES + s_movi_bytes + 8;
                if (!chunk(fourcc("00dc"), s_slot[item.slot], item.len)) {
                    s_failed = true;
                } else {
                    if (!s_first_len) {
                        s_first_off = off;
                        s_first_len = item.len;
                    }
                    s_video_frames++;
                    if (item.len > s_max_frame) {
                        s_max_frame = item.len;
                    }
                }
            }
        }
        xQueueSend(s_free, &item.slot, portMAX_DELAY);
    }
    xSemaphoreGive(s_writer_done);
    vTaskDelete(nullptr);
}

void stop_writer()
{
    if (s_writer) {
        const Item end = {-1, 0};
        xQueueSend(s_full, &end, portMAX_DELAY);
        xSemaphoreTake(s_writer_done, pdMS_TO_TICKS(5000));
        s_writer = nullptr;
    }
}

void stop_mic()
{
    if (s_mic_task) {
        s_mic_stop = true;
        xSemaphoreTake(s_mic_done, pdMS_TO_TICKS(1000));
        s_mic_task = nullptr;
    }
    if (s_speaker) {
        phone_audio_speaker_give();
        s_speaker = false;
    }
}

void release()
{
    if (s_file) {
        fclose(s_file);
        s_file = nullptr;
    }
    if (s_ring) {
        vRingbufferDeleteWithCaps(s_ring);
        s_ring = nullptr;
    }
    for (auto &slot : s_slot) {
        heap_caps_free(slot);
        slot = nullptr;
    }
    if (s_full) {
        vQueueDelete(s_full);
        vQueueDelete(s_free);
        s_full = s_free = nullptr;
    }
    heap_caps_free(s_file_buf);
    heap_caps_free(s_index);
    s_file_buf = nullptr;
    s_index = nullptr;
}

} // namespace

bool phone_avi_open(const char *path, int width, int height)
{
    s_width = width;
    s_height = height;
    s_entries = s_video_frames = s_audio_bytes = s_max_frame = s_movi_bytes = s_first_off = s_first_len = 0;
    s_failed = false;
    s_index = static_cast<Entry *>(heap_caps_malloc(MAX_ENTRIES * sizeof(Entry), MALLOC_CAP_SPIRAM));
    s_file_buf = static_cast<char *>(heap_caps_malloc(FILE_BUF, MALLOC_CAP_SPIRAM));
    s_ring = xRingbufferCreateWithCaps(RING_SIZE, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM);
    if (!s_mic_done) {
        s_mic_done = xSemaphoreCreateBinary();
        s_writer_done = xSemaphoreCreateBinary();
    }
    s_dropped = 0;
    s_full = xQueueCreate(SLOTS + 1, sizeof(Item));
    s_free = xQueueCreate(SLOTS, sizeof(int));
    bool slots = s_full && s_free;
    for (int i = 0; slots && i < SLOTS; i++) {
        s_slot[i] = static_cast<uint8_t *>(heap_caps_malloc(SLOT_SIZE, MALLOC_CAP_SPIRAM));
        slots = s_slot[i] != nullptr;
        if (slots) {
            xQueueSend(s_free, &i, 0);
        }
    }
    s_file = s_index && s_file_buf && s_ring && slots ? fopen(path, "wb") : nullptr;
    if (!s_file) {
        release();
        return false;
    }
    setvbuf(s_file, s_file_buf, _IOFBF, FILE_BUF);
    if (!write_header(50000)) {
        release();
        unlink(path);
        return false;
    }
    /* music stops: the speaker and the microphones share the I2S frame */
    s_speaker = phone_audio_speaker_take() != nullptr;
    s_mic_stop = false;
    xSemaphoreTake(s_mic_done, 0);
    if (xTaskCreate(mic_task, "cam_mic", 4096, nullptr, 5, &s_mic_task) != pdPASS) {
        s_mic_task = nullptr;
    }
    xSemaphoreTake(s_writer_done, 0);
    if (xTaskCreate(writer_task, "cam_avi", 4096, nullptr, 4, &s_writer) != pdPASS) {
        s_writer = nullptr;
        stop_mic();
        release();
        unlink(path);
        return false;
    }
    s_start_us = esp_timer_get_time();
    return true;
}

bool phone_avi_frame(const uint8_t *jpg, size_t len)
{
    if (!s_writer || s_failed) {
        return false;
    }
    Item item = {0, static_cast<uint32_t>(len)};
    /* the card is behind (or a very large picture): this frame is left out */
    if (len > SLOT_SIZE || xQueueReceive(s_free, &item.slot, 0) != pdTRUE) {
        s_dropped++;
        return true;
    }
    memcpy(s_slot[item.slot], jpg, len);
    xQueueSend(s_full, &item, portMAX_DELAY);
    return true;
}

bool phone_avi_close(uint32_t *seconds)
{
    if (!s_file) {
        return false;
    }
    const int64_t us = esp_timer_get_time() - s_start_us;
    stop_writer();          // the queued frames are written first
    stop_mic();
    drain_sound();
    bool ok = s_video_frames > 0;
    if (ok) {
        /* the index after the chunks, then the header with the real frame rate */
        const uint32_t head[2] = {fourcc("idx1"), static_cast<uint32_t>(s_entries * sizeof(Entry))};
        ok = fwrite(head, 1, 8, s_file) == 8 && fwrite(s_index, sizeof(Entry), s_entries, s_file) == s_entries;
        ok = write_header(static_cast<uint32_t>(us / s_video_frames)) && ok;
    }
    ok = fflush(s_file) == 0 && ok;
    fsync(fileno(s_file));
    if (seconds) {
        *seconds = static_cast<uint32_t>(us / 1000000);
    }
    ESP_LOGI(TAG, "%u frames (%u left out), %u bytes of sound, %lld ms%s", static_cast<unsigned>(s_video_frames),
             static_cast<unsigned>(s_dropped), static_cast<unsigned>(s_audio_bytes), us / 1000,
             ok ? "" : ", write failed");
    release();
    return ok;
}

void phone_avi_first_frame(uint32_t *offset, uint32_t *len)
{
    *offset = s_first_off;
    *len = s_first_len;
}
