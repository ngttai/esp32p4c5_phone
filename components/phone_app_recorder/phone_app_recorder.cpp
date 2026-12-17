/*
 * Recorder app: records the two microphones, mixed, to WAV files (16 kHz, mono, 16 bit) in /sdcard/Recordings and plays
 * them back. Recording goes on behind the lock screen, with the screen off and from the home screen; closing
 * the app ends it and keeps the file. The WAV header is written again every few seconds, so a file cut by a
 * reset or a full card still plays up to there.
 *
 * Two tasks own the audio: the recorder (microphone -> card) and the player (card -> speaker). The LVGL side
 * only sets requests and reads their progress.
 */
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <strings.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "esp_brookesia.hpp"
#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "ph.recorder"
#include "esp_lib_utils.h"
#include "phone_audio.h"
#include "phone_fonts.h"
#include "phone_led.h"
#include "phone_locale.h"
#include "phone_paths.h"
#include "phone_storage.h"
#include "phone_app_recorder.hpp"

#define APP_NAME "Ghi âm"

extern "C" const lv_image_dsc_t phone_recorder_icon;

using namespace esp_brookesia::systems;

namespace {

#define T(vi, en) phone_tr(vi, en)

constexpr const char *TAG = "ph.recorder";
constexpr const char *HOLD_NAME = "Recorder";
constexpr const char *REC_DIR = PHONE_SD_RECORDINGS;

/* Settings (NVS, applied to the next recording): channels "rec_ch" (0 mono, 1 stereo: MIC1 left, MIC2 right),
 * the microphone of a mono recording "rec_mic" (MonoMic), sample rate "rec_rate" (index in RATES), microphone
 * gain "rec_gain" (index in GAINS) */
constexpr int RATES[] = {16000, 32000, 48000};
constexpr float GAINS[] = {24.0f, 30.0f, 36.0f};
constexpr int CHUNKS_PER_SEC = 20;                  // 50 ms: one bar of the wave
constexpr int MAX_CHUNK = 48000 / CHUNKS_PER_SEC;   // frames of the longest chunk
constexpr size_t WRITE_SIZE = 32 * 1024;            // bytes gathered before a write to the card
constexpr uint32_t HEADER_EVERY_MS = 5000;          // WAV header written again (sizes so far)
constexpr int64_t MIN_FREE = 4 * 1024 * 1024;       // stop before the card is completely full

constexpr uint32_t COLOR_BG = 0x101418;
constexpr uint32_t COLOR_CARD = 0x1E252C;
constexpr uint32_t COLOR_ROW_ON = 0x2A333C;
constexpr uint32_t COLOR_TEXT = 0xFFFFFF;
constexpr uint32_t COLOR_SUB = 0x9AA5B1;
constexpr uint32_t COLOR_REC = 0xEF4444;
constexpr uint32_t COLOR_PLAY = 0x3DDCFF;
constexpr uint32_t COLOR_DANGER = 0xDC2626;

constexpr int BARS = 64;                // bars of the wave
constexpr int BAR_W = 4;
constexpr int BAR_GAP = 3;
constexpr int WAVE_H = 120;
constexpr int BUTTON_D = 96;

/* ---------- shared with the audio tasks ---------- */

std::atomic<bool> s_recording;          // the recorder task runs
std::atomic<bool> s_rec_stop;           // asks it to end
std::atomic<bool> s_rec_paused;         // the recorder task keeps reading the mic but keeps nothing
std::atomic<uint32_t> s_rec_bytes;      // PCM bytes written so far
std::atomic<uint32_t> s_rec_byte_rate{32000};   // bytes per second of the recording running
std::atomic<int> s_rec_error;           // 0, or why it ended early (REC_ERR_*)
enum { REC_OK, REC_ERR_MIC, REC_ERR_FILE, REC_ERR_FULL, REC_ERR_WRITE };

std::atomic<bool> s_playing;            // the player task runs
std::atomic<bool> s_play_stop;
std::atomic<bool> s_paused;
std::atomic<uint32_t> s_play_pos;       // PCM bytes played
std::atomic<uint32_t> s_play_total;
std::atomic<bool> s_play_failed;
std::atomic<bool> s_play_ended;         // the player ran to the end of the file (and not for any other reason)
std::atomic<uint32_t> s_play_start;     // PCM byte the player starts from
std::atomic<int64_t> s_play_seek{-1};   // PCM byte to jump to, set by the UI, taken by the player (-1: none)
std::atomic<bool> s_play_yielded;       // the player stopped because another app took the speaker

/* the wave: peaks of the last BARS chunks, 0..100, written by whichever task runs */
std::atomic<uint8_t> s_peaks[BARS];
std::atomic<uint32_t> s_peak_count;

char s_rec_path[96];
char s_play_path[96];
int s_play_rate;                        // format of the file playing (set before the player starts)
int s_play_ch;

int pref_channels()
{
    return phone_pref_get("rec_ch", 0) == 1 ? 2 : 1;
}

/* The microphone of a mono recording: one of the two, or their mean (the default) */
enum MonoMic { MONO_MIC1, MONO_MIC2, MONO_MEAN };
constexpr const char *MONO_MIC_NAMES[] = {"Mic 1", "Mic 2", "Mic 1+2"};

int pref_mono_mic()
{
    const int v = phone_pref_get("rec_mic", MONO_MEAN);
    return v >= MONO_MIC1 && v <= MONO_MEAN ? v : MONO_MEAN;
}

int pref_rate()
{
    const int i = phone_pref_get("rec_rate", 0);
    return RATES[i >= 0 && i < 3 ? i : 0];
}

float pref_gain()
{
    const int i = phone_pref_get("rec_gain", 1);
    return GAINS[i >= 0 && i < 3 ? i : 1];
}

/* ---------- LVGL side ---------- */

struct Entry {
    std::string name;       // file name
    uint32_t bytes;         // PCM bytes
    int rate;
    int channels;
    bool read;              // the header and size were read (when the row is made)
    uint32_t byte_rate() const
    {
        return static_cast<uint32_t>(rate) * channels * 2;
    }
};

/* Three screens of the same size in the app's root, one shown at a time: the list of recordings, the recording
 * running and the player */
enum class Screen { List, Rec, Play };
Screen s_screen = Screen::List;

lv_obj_t *s_root;
lv_obj_t *s_scr_list;
lv_obj_t *s_scr_rec;
lv_obj_t *s_scr_play;
lv_obj_t *s_time;
lv_obj_t *s_state;
lv_obj_t *s_wave;                       // moved into the Rec or the Play screen
lv_obj_t *s_button;                     // the red record button floating over the list
lv_obj_t *s_rec_strip;                  // "Recording 0:42" on the list while recording
lv_obj_t *s_strip_label;
lv_obj_t *s_gear;
lv_obj_t *s_list;
lv_obj_t *s_empty;
lv_obj_t *s_rec_format;                 // "48 kHz · Stereo" of the recording running
lv_obj_t *s_rec_paused_label;           // "Paused" (empty while recording)
lv_obj_t *s_rec_pause_icon;             // ⏸ while recording
lv_obj_t *s_rec_resume_dot;             // the red dot of "resume" while paused
lv_obj_t *s_rec_pause_cap;              // caption under the pause button
char s_rec_format_text[40];             // taken when the recording starts: settings changes do not move it
int s_shown_sec = -1;                   // second and paused state the labels show now
int s_shown_paused = -1;
int s_list_full_h;                      // height of the list while the red strip is hidden
constexpr int STRIP_H = 52;
constexpr int SCREEN_ROW_GAP = 12;
constexpr int BUTTON_BOTTOM = 16;               // record button above the screen's bottom padding
std::vector<Entry> s_entries;
std::vector<lv_obj_t *> s_subs;         // second line of each row
std::vector<lv_obj_t *> s_rows;         // the rows of the list and their play icons (delete armed by a long press)
std::vector<lv_obj_t *> s_icons;
int s_row_del_armed = -1;               // row whose next tap deletes its file
lv_timer_t *s_row_del_timer;            // disarms that row
lv_timer_t *s_fill_timer;               // makes the rows after the first screenful, a few per tick
int s_play_index = -1;                  // row playing (or paused)
/* the Play screen */
lv_obj_t *s_play_title;
lv_obj_t *s_play_info;                  // "1:23 · 2.6 MB · 48 kHz · Stereo"
lv_obj_t *s_play_slider;                // 0..1000: thousandths of s_play_total
lv_obj_t *s_play_time;                  // position, left under the slider
lv_obj_t *s_play_len;                   // length, right under the slider
lv_obj_t *s_play_icon;                  // ▶ or ⏸ in the middle button
lv_obj_t *s_play_msg;                   // "The speaker is in use"
lv_obj_t *s_play_del;
lv_obj_t *s_play_del_label;
lv_timer_t *s_timer;                    // the UI timer (on_timer), made once in run()
lv_timer_t *s_play_del_timer;           // disarms the delete button
bool s_play_del_armed;
uint32_t s_play_pending;                // where ▶ starts the player when it does not run (0 after the end)
bool s_dragging;                        // a finger on the slider: the timer leaves the knob alone
int s_shown_play_sec = -1;
int s_shown_play_running = -1;
bool s_was_recording;
bool s_was_playing;

void put_level(int peak)
{
    /* about a log scale: quiet speech still moves the bars */
    int level = 0;
    for (int v = peak; v > 64 && level < 100; v = v * 7 / 8) {
        level += 3;
    }
    const uint32_t i = s_peak_count.load();
    s_peaks[i % BARS] = static_cast<uint8_t>(std::min(level, 100));
    s_peak_count = i + 1;
}

void put_peak(const int16_t *pcm, int n)
{
    int peak = 0;
    for (int i = 0; i < n; i++) {
        peak = std::max(peak, std::abs(static_cast<int>(pcm[i])));
    }
    put_level(peak);
}

void clear_peaks()
{
    for (auto &p : s_peaks) {
        p = 0;
    }
    s_peak_count = 0;
}

/* A position in the PCM data: kept inside [0, total], rounded down to a whole frame (2 * channels bytes) */
uint32_t align_pos(int64_t bytes, uint32_t total, int channels)
{
    if (bytes < 0) {
        bytes = 0;
    }
    if (bytes > static_cast<int64_t>(total)) {
        bytes = total;
    }
    return static_cast<uint32_t>(bytes) & ~static_cast<uint32_t>(2 * channels - 1);
}

void wav_header(uint8_t *h, uint32_t data_bytes, int rate, int channels)
{
    auto put32 = [](uint8_t *p, uint32_t v) {
        p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
    };
    auto put16 = [](uint8_t *p, uint16_t v) {
        p[0] = v; p[1] = v >> 8;
    };
    memcpy(h, "RIFF", 4);
    put32(h + 4, 36 + data_bytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16);
    put16(h + 20, 1);               // PCM
    put16(h + 22, channels);
    put32(h + 24, rate);
    put32(h + 28, rate * channels * 2);
    put16(h + 32, channels * 2);
    put16(h + 34, 16);
    memcpy(h + 36, "data", 4);
    put32(h + 40, data_bytes);
}

/* One of our WAV files (44-byte header): rate and channels from the header, data bytes from the file size
 * (also right when the header was not written at the end: a reset during the recording) */
bool wav_info(const char *path, uint32_t *bytes, int *rate, int *channels)
{
    *bytes = 0;
    *rate = 16000;
    *channels = 1;
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    uint8_t h[44];
    const bool ok = fread(h, 1, sizeof(h), f) == sizeof(h) && memcmp(h, "RIFF", 4) == 0;
    /* fstat, not fseek to the end: on FAT that walks the file's whole cluster chain (~3 ms for a long recording) */
    struct stat st;
    const long size = fstat(fileno(f), &st) == 0 ? static_cast<long>(st.st_size) : 0;
    fclose(f);
    if (ok) {
        const int ch = h[22] | (h[23] << 8);
        const int r = h[24] | (h[25] << 8) | (h[26] << 16) | (h[27] << 24);
        if ((ch == 1 || ch == 2) && r >= 8000 && r <= 48000) {
            *channels = ch;
            *rate = r;
        }
    }
    if (size > 44) {
        *bytes = static_cast<uint32_t>(size - 44) & ~static_cast<uint32_t>(*channels * 2 - 1);
    }
    return ok;
}

int64_t card_free()
{
    uint64_t total = 0, free_bytes = 0;
    if (phone_storage_get(&total, &free_bytes) != PHONE_STORAGE_MOUNTED) {
        return -1;
    }
    return static_cast<int64_t>(free_bytes);
}

void rec_task(void *)
{
    int error = REC_OK;
    /* the settings as they are now: a change applies to the next recording */
    const int rate = pref_rate();
    const int channels = pref_channels();
    const int mono_mic = pref_mono_mic();
    const int chunk = rate / CHUNKS_PER_SEC;
    const size_t chunk_bytes = static_cast<size_t>(chunk) * channels * 2;
    s_rec_byte_rate = static_cast<uint32_t>(rate) * channels * 2;
    esp_codec_dev_handle_t mic = bsp_audio_codec_microphone_init();
    esp_codec_dev_sample_info_t fs = {};
    fs.sample_rate = rate;
    fs.channel = BSP_MIC_CHANNELS;          /* frames of BSP_MIC_FRAME_SLOTS int16: MIC1, MIC2 and the reference */
    fs.bits_per_sample = BSP_MIC_BITS;
    /* without the room for its DMA buffers, opening panics the board */
    const bool mic_open = mic && phone_audio_mic_room() && esp_codec_dev_open(mic, &fs) == ESP_CODEC_DEV_OK;
    auto *buf = static_cast<uint8_t *>(heap_caps_malloc(WRITE_SIZE, MALLOC_CAP_SPIRAM));
    auto *frames = static_cast<int16_t *>(heap_caps_malloc(chunk * BSP_MIC_FRAME_SLOTS * sizeof(int16_t), MALLOC_CAP_SPIRAM));
    FILE *f = nullptr;
    if (!mic_open) {
        error = REC_ERR_MIC;
    } else {
        esp_codec_dev_set_in_gain(mic, pref_gain());
        f = buf && frames ? fopen(s_rec_path, "wb") : nullptr;
        if (!f) {
            error = REC_ERR_FILE;
        }
    }
    uint8_t header[44];
    uint32_t bytes = 0;
    size_t fill = 0;
    if (f) {
        wav_header(header, 0, rate, channels);
        if (fwrite(header, 1, sizeof(header), f) != sizeof(header)) {
            error = REC_ERR_WRITE;
        }
        ESP_LOGI(TAG, "recording %s: %d Hz, %s, %.0f dB", s_rec_path, rate, channels == 2 ? "stereo" : "mono", pref_gain());
    }
    if (error == REC_OK) {
        /* the LED blinks red while recording: seen from the home screen and with the screen off */
        const phone_led_pattern_t blink = {PHONE_LED_BLINK, 0xFF0000, 2000, 120};
        phone_led_request(HOLD_NAME, PHONE_LED_ALERT, &blink);
    }
    uint32_t last_header = xTaskGetTickCount();
    bool was_paused = false;
    bool pause_flush = false;       /* set when a pause starts: flush, header and fsync once even though nothing grows */
    int64_t free_left = card_free();
    while (error == REC_OK && !s_rec_stop) {
        /* the buffer is written once the next chunk would not fit; the header follows every few seconds */
        if (WRITE_SIZE - fill < chunk_bytes || pause_flush) {
            if (fwrite(buf, 1, fill, f) != fill) {
                error = REC_ERR_WRITE;
                break;
            }
            free_left -= fill;
            fill = 0;
            if (pause_flush || pdTICKS_TO_MS(xTaskGetTickCount() - last_header) >= HEADER_EVERY_MS) {
                pause_flush = false;
                last_header = xTaskGetTickCount();
                wav_header(header, bytes, rate, channels);
                fseek(f, 0, SEEK_SET);
                fwrite(header, 1, sizeof(header), f);
                fseek(f, 0, SEEK_END);
                fflush(f);
                fsync(fileno(f));
            }
        }
        if (esp_codec_dev_read(mic, frames, chunk * BSP_MIC_FRAME_SLOTS * sizeof(int16_t)) != ESP_CODEC_DEV_OK) {
            error = REC_ERR_MIC;
            break;
        }
        /* paused: the mic is still read (its DMA keeps running) but nothing is kept; the LED turns solid red */
        const bool paused = s_rec_paused;
        if (paused != was_paused) {
            was_paused = paused;
            pause_flush = paused;
            const phone_led_pattern_t solid = {PHONE_LED_SOLID, 0xFF0000, 0, 0};
            const phone_led_pattern_t blink = {PHONE_LED_BLINK, 0xFF0000, 2000, 120};
            phone_led_request(HOLD_NAME, PHONE_LED_ALERT, paused ? &solid : &blink);
        }
        if (!paused) {
            /* mono: one microphone or the mean of both (rec_mic); stereo: MIC1 left, MIC2 right */
            auto *out = reinterpret_cast<int16_t *>(buf + fill);
            int peak = 0;
            for (int i = 0; i < chunk; i++) {
                const int16_t *fr = frames + i * BSP_MIC_FRAME_SLOTS;
                const int m1 = fr[BSP_MIC_SLOT_MIC1], m2 = fr[BSP_MIC_SLOT_MIC2];
                if (channels == 2) {
                    out[i * 2] = static_cast<int16_t>(m1);
                    out[i * 2 + 1] = static_cast<int16_t>(m2);
                    peak = std::max(peak, std::max(std::abs(m1), std::abs(m2)));
                } else {
                    const int mono = mono_mic == MONO_MIC1 ? m1 : mono_mic == MONO_MIC2 ? m2 : (m1 + m2) / 2;
                    out[i] = static_cast<int16_t>(mono);
                    peak = std::max(peak, std::abs(mono));
                }
            }
            put_level(peak);
            fill += chunk_bytes;
            bytes += chunk_bytes;
            s_rec_bytes = bytes;
        }
        if (free_left >= 0 && free_left - static_cast<int64_t>(fill) < MIN_FREE) {
            error = REC_ERR_FULL;
            break;
        }
    }
    if (f) {
        if (fill && fwrite(buf, 1, fill, f) != fill && error == REC_OK) {
            error = REC_ERR_WRITE;
        }
        wav_header(header, bytes, rate, channels);
        fseek(f, 0, SEEK_SET);
        fwrite(header, 1, sizeof(header), f);
        fclose(f);
        ESP_LOGI(TAG, "recorded %lu s, %s", static_cast<unsigned long>(bytes / s_rec_byte_rate),
                 error == REC_OK ? "ok" : "ended early");
    }
    phone_led_release(HOLD_NAME);
    if (mic_open) {
        esp_codec_dev_close(mic);
    }
    heap_caps_free(buf);
    heap_caps_free(frames);
    s_rec_error = error;
    s_recording = false;
    vTaskDelete(nullptr);
}

/* Plays a recording at its own rate; a stereo one is mixed down for the speaker */
void play_task(void *)
{
    const int rate = s_play_rate;
    const int channels = s_play_ch;
    const int chunk = rate / CHUNKS_PER_SEC;
    FILE *f = fopen(s_play_path, "rb");
    auto spk = f ? static_cast<esp_codec_dev_handle_t>(phone_audio_speaker_take_yielding([]() {
        s_play_yielded = true;  /* music, the radio or a video takes the speaker */
        s_play_stop = true;
    })) : nullptr;
    esp_codec_dev_sample_info_t fs = {};
    fs.sample_rate = rate;
    fs.channel = 1;
    fs.bits_per_sample = 16;
    const bool open = spk && esp_codec_dev_open(spk, &fs) == ESP_CODEC_DEV_OK;
    auto *pcm = static_cast<int16_t *>(heap_caps_malloc(MAX_CHUNK * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM));
    bool failed = !open || !pcm;
    bool ended = false;
    if (open && pcm) {
        esp_codec_dev_set_out_vol(spk, phone_audio_get_volume());
        const uint32_t start = align_pos(s_play_start, s_play_total, channels);
        fseek(f, 44 + static_cast<long>(start), SEEK_SET);
        s_play_pos = start;
        int volume = phone_audio_get_volume();
        while (!s_play_stop) {
            /* a jump asked by the UI, also while paused */
            const int64_t seek = s_play_seek.exchange(-1);
            if (seek >= 0) {
                const uint32_t pos = align_pos(seek, s_play_total, channels);
                fseek(f, 44 + static_cast<long>(pos), SEEK_SET);
                s_play_pos = pos;
            }
            if (s_paused) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            const size_t got = fread(pcm, 2 * channels, chunk, f);
            if (got == 0) {
                ended = true;
                break;
            }
            if (channels == 2) {
                for (size_t i = 0; i < got; i++) {
                    pcm[i] = static_cast<int16_t>((pcm[i * 2] + pcm[i * 2 + 1]) / 2);
                }
            }
            if (phone_audio_get_volume() != volume) {
                volume = phone_audio_get_volume();
                esp_codec_dev_set_out_vol(spk, volume);
            }
            put_peak(pcm, got);
            if (esp_codec_dev_write(spk, pcm, got * 2) != ESP_CODEC_DEV_OK) {
                failed = true;
                break;
            }
            s_play_pos = s_play_pos + got * 2 * channels;
        }
    }
    if (open) {
        esp_codec_dev_close(spk);
    }
    if (spk) {
        phone_audio_speaker_give();
    }
    if (f) {
        fclose(f);
    }
    heap_caps_free(pcm);
    s_play_failed = failed;
    s_play_ended = ended && !failed;
    s_playing = false;
    vTaskDelete(nullptr);
}

/* Wait for a task to end after asking it to (the recorder writes the header, the player closes the codec) */
void wait_until_false(std::atomic<bool> &running, int tries = 300)
{
    for (int i = 0; i < tries && running; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* true when the player task is gone; it can block ~3 s on the speaker, so wait longer than that */
bool stop_playback()
{
    if (s_playing) {
        s_play_stop = true;
        wait_until_false(s_playing, 400);
    }
    return !s_playing;
}

void stop_recording()
{
    if (s_recording) {
        s_rec_stop = true;
        wait_until_false(s_recording);
    }
}

std::string mmss(uint32_t seconds)
{
    char t[16];
    if (seconds >= 3600) {
        snprintf(t, sizeof(t), "%lu:%02lu:%02lu", static_cast<unsigned long>(seconds / 3600),
                 static_cast<unsigned long>(seconds / 60 % 60), static_cast<unsigned long>(seconds % 60));
    } else {
        snprintf(t, sizeof(t), "%lu:%02lu", static_cast<unsigned long>(seconds / 60), static_cast<unsigned long>(seconds % 60));
    }
    return t;
}

/* "REC_20261124_153012.wav" -> "24/11/2026 15:30"; other names as they are, without ".wav" */
std::string title_of(const std::string &name)
{
    int y, mo, d, h, mi, s;
    if (sscanf(name.c_str(), "REC_%4d%2d%2d_%2d%2d%2d", &y, &mo, &d, &h, &mi, &s) == 6) {
        char t[32];
        snprintf(t, sizeof(t), "%02d/%02d/%04d %02d:%02d", d, mo, y, h, mi);
        return t;
    }
    return name.size() > 4 ? name.substr(0, name.size() - 4) : name;
}

std::string size_text(uint32_t bytes)
{
    char t[24];
    const double mb = (bytes + 44) / (1024.0 * 1024.0);
    snprintf(t, sizeof(t), mb >= 10 ? "%.0f MB" : "%.1f MB", mb);
    return t;
}

std::string path_of(const std::string &name)
{
    return std::string(REC_DIR) + "/" + name;
}

void show_list();
void show_idle_state();
void show_list_chrome();
void show_screen(Screen s);

/* Starts the player on the file named in s_play_path (and its rate, channels and total set before), from byte `start` */
bool start_play_task(uint32_t start)
{
    s_play_stop = false;
    s_play_yielded = false;
    s_paused = false;
    s_play_failed = false;
    s_play_ended = false;
    s_play_seek = -1;
    s_play_start = start;
    s_play_pos = start;
    clear_peaks();
    s_playing = true;
    if (xTaskCreatePinnedToCore(play_task, "rec_play", 4096, nullptr, 5, nullptr, 1) != pdPASS) {
        s_playing = false;
        return false;
    }
    return true;
}

void open_player(int i);
void fill_player();
void show_play_view();
void disarm_play_delete();

void update_row(int i);

/* A row back to its normal look; its delete is no longer armed */
void disarm_row_delete()
{
    if (s_row_del_timer) {
        lv_timer_delete(s_row_del_timer);
        s_row_del_timer = nullptr;
    }
    const int i = s_row_del_armed;
    s_row_del_armed = -1;
    if (i < 0 || i >= static_cast<int>(s_rows.size())) {
        return;
    }
    lv_obj_set_style_bg_color(s_rows[i], lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_bg_color(s_rows[i], lv_color_hex(COLOR_ROW_ON), LV_STATE_PRESSED);
    lv_label_set_text(s_icons[i], LV_SYMBOL_PLAY);
    lv_obj_set_style_text_color(s_icons[i], lv_color_hex(COLOR_SUB), 0);
    lv_obj_set_style_text_color(s_subs[i], lv_color_hex(COLOR_SUB), 0);
    update_row(i);
}

/* A long press arms the row: red (also while the finger is still down), "Tap again to delete"; the next tap on it
 * deletes the file. The 3 s to disarm count from when the finger lifts (on_row_released). */
void on_row_long(lv_event_t *e)
{
    const int i = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (i < 0 || i >= static_cast<int>(s_rows.size()) || s_recording) {
        return;
    }
    disarm_row_delete();
    s_row_del_armed = i;
    lv_obj_set_style_bg_color(s_rows[i], lv_color_hex(COLOR_DANGER), 0);
    lv_obj_set_style_bg_color(s_rows[i], lv_color_hex(COLOR_DANGER), LV_STATE_PRESSED);
    lv_label_set_text(s_icons[i], LV_SYMBOL_TRASH);
    lv_obj_set_style_text_color(s_icons[i], lv_color_hex(COLOR_TEXT), 0);
    lv_obj_set_style_text_color(s_subs[i], lv_color_hex(COLOR_TEXT), 0);
    lv_label_set_text(s_subs[i], T("Chạm lần nữa để xóa", "Tap again to delete"));
}

/* The finger lifts from the row it armed (or slides off it): the 3 s to disarm start now */
void on_row_released(lv_event_t *e)
{
    const int i = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (i != s_row_del_armed || s_row_del_timer) {
        return;
    }
    s_row_del_timer = lv_timer_create([](lv_timer_t *) {
        s_row_del_timer = nullptr;      /* a one-shot timer: LVGL deletes it */
        disarm_row_delete();
    }, 3000, nullptr);
    lv_timer_set_repeat_count(s_row_del_timer, 1);
}

void on_row(lv_event_t *e)
{
    const int i = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (i < 0 || i >= static_cast<int>(s_entries.size()) || s_recording) {
        return;
    }
    if (i == s_row_del_armed) {
        disarm_row_delete();
        const std::string path = path_of(s_entries[i].name);
        if (s_playing && path == s_play_path) {
            return;     /* never under a running player (the list hides while one plays) */
        }
        if (unlink(path.c_str()) == 0) {
            ESP_LOGI(TAG, "deleted %s", path.c_str());
        } else {
            ESP_LOGW(TAG, "could not delete %s", path.c_str());
        }
        show_screen(Screen::List);      /* the rows and the time left again */
        return;
    }
    disarm_row_delete();
    open_player(i);
}

void update_row(int i)
{
    if (i < 0 || i >= static_cast<int>(s_subs.size())) {
        return;
    }
    const Entry &e = s_entries[i];
    std::string text = mmss(e.bytes / e.byte_rate()) + "  ·  " + size_text(e.bytes);
    /* what differs from the default (16 kHz mono) */
    if (e.channels == 2) {
        text += "  ·  Stereo";
    }
    if (e.rate != 16000) {
        text += "  ·  " + std::to_string(e.rate / 1000) + " kHz";
    }
    lv_label_set_text(s_subs[i], text.c_str());
}

/* The format and length of a file: its header is read when its row is made (opening a file on the card costs ~3 ms) */
void read_entry(Entry &e)
{
    if (!e.read) {
        e.read = true;
        wav_info(path_of(e.name).c_str(), &e.bytes, &e.rate, &e.channels);
    }
}

constexpr int FIRST_ROWS = 8;           // made in show_list: a screenful and a bit
constexpr int ROWS_PER_TICK = 4;        // then this many per tick of s_fill_timer

void make_row(int i)
{
    /* shared styles: fewer style lists to build per object */
    static lv_style_t st_row, st_row_on, st_row_off, st_icon, st_title, st_sub;
    static bool st_made;
    if (!st_made) {
        st_made = true;
        lv_style_init(&st_row);
        lv_style_set_width(&st_row, LV_PCT(100));
        lv_style_set_height(&st_row, 72);
        lv_style_set_radius(&st_row, 14);
        lv_style_set_bg_opa(&st_row, LV_OPA_COVER);
        lv_style_set_bg_color(&st_row, lv_color_hex(COLOR_CARD));
        lv_style_init(&st_row_on);
        lv_style_set_bg_color(&st_row_on, lv_color_hex(COLOR_ROW_ON));
        lv_style_init(&st_row_off);
        lv_style_set_opa(&st_row_off, LV_OPA_50);
        lv_style_init(&st_icon);
        lv_style_set_text_font(&st_icon, &lv_font_montserrat_24);
        lv_style_set_text_color(&st_icon, lv_color_hex(COLOR_SUB));
        lv_style_init(&st_title);
        lv_style_set_width(&st_title, 360);
        lv_style_init(&st_sub);
        lv_style_set_text_color(&st_sub, lv_color_hex(COLOR_SUB));
    }
    if (i == 0) {
        /* the fonts follow the language: set before the first row of each list uses the styles */
        lv_style_set_text_font(&st_title, phone_font_by_size(20));
        lv_style_set_text_font(&st_sub, phone_font_by_size(16));
    }
    read_entry(s_entries[i]);
    void *user = reinterpret_cast<void *>(static_cast<intptr_t>(i));
    lv_obj_t *row = lv_button_create(s_list);
    lv_obj_remove_style_all(row);
    lv_obj_add_style(row, &st_row, 0);
    lv_obj_add_style(row, &st_row_on, LV_STATE_PRESSED);
    lv_obj_add_style(row, &st_row_off, LV_STATE_DISABLED);
    lv_obj_add_event_cb(row, on_row, LV_EVENT_SHORT_CLICKED, user);
    lv_obj_add_event_cb(row, on_row_long, LV_EVENT_LONG_PRESSED, user);
    lv_obj_add_event_cb(row, on_row_released, LV_EVENT_RELEASED, user);
    lv_obj_add_event_cb(row, on_row_released, LV_EVENT_PRESS_LOST, user);   /* the finger slid into a scroll */
    s_rows.push_back(row);
    if (s_recording) {
        lv_obj_add_state(row, LV_STATE_DISABLED);   /* recording and playing exclude each other */
    }

    lv_obj_t *icon = lv_label_create(row);
    lv_obj_add_style(icon, &st_icon, 0);
    lv_label_set_text(icon, LV_SYMBOL_PLAY);
    lv_obj_align(icon, LV_ALIGN_LEFT_MID, 18, 0);
    s_icons.push_back(icon);

    lv_obj_t *title = lv_label_create(row);
    lv_obj_add_style(title, &st_title, 0);
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
    lv_label_set_text(title, title_of(s_entries[i].name).c_str());
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 60, 12);

    lv_obj_t *sub = lv_label_create(row);
    lv_obj_add_style(sub, &st_sub, 0);
    lv_obj_align(sub, LV_ALIGN_BOTTOM_LEFT, 60, -12);
    s_subs.push_back(sub);

    update_row(i);
}

void stop_fill()
{
    if (s_fill_timer) {
        lv_timer_delete(s_fill_timer);
        s_fill_timer = nullptr;
    }
}

/* The rows below the first screenful, a few per tick: the app shows at once with ~40 recordings */
void on_fill(lv_timer_t *)
{
    const int n = static_cast<int>(s_entries.size());
    for (int k = 0; k < ROWS_PER_TICK && static_cast<int>(s_rows.size()) < n; k++) {
        make_row(static_cast<int>(s_rows.size()));
    }
    if (static_cast<int>(s_rows.size()) >= n) {
        stop_fill();
    }
}

/* The list from the names in the folder (no file opened here), newest first */
void show_list()
{
    stop_fill();
    s_entries.clear();
    if (DIR *d = opendir(REC_DIR)) {
        while (dirent *de = readdir(d)) {
            const std::string name = de->d_name;
            if (name.size() > 4 && strcasecmp(name.c_str() + name.size() - 4, ".wav") == 0) {
                /* the file being recorded shows once it ends */
                if (s_recording && path_of(name) == s_rec_path) {
                    continue;
                }
                s_entries.push_back({name, 0, 16000, 1, false});
            }
        }
        closedir(d);
    }
    /* newest first: the names carry the date */
    std::sort(s_entries.begin(), s_entries.end(), [](const Entry & a, const Entry & b) {
        return a.name > b.name;
    });
    if (s_play_index >= 0) {
        /* the file playing keeps its row */
        int found = -1;
        for (int i = 0; i < static_cast<int>(s_entries.size()); i++) {
            if (path_of(s_entries[i].name) == s_play_path) {
                found = i;
            }
        }
        s_play_index = found;
    }
    if (s_row_del_timer) {
        lv_timer_delete(s_row_del_timer);
        s_row_del_timer = nullptr;
    }
    s_row_del_armed = -1;
    lv_obj_clean(s_list);
    s_subs.clear();
    s_rows.clear();
    s_icons.clear();
    if (s_entries.empty()) {
        lv_obj_remove_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
    }
    const int n = static_cast<int>(s_entries.size());
    for (int i = 0; i < std::min(n, FIRST_ROWS); i++) {
        make_row(i);
    }
    if (n > FIRST_ROWS) {
        s_fill_timer = lv_timer_create(on_fill, 10, nullptr);
    }
}

/* A new file name: the date and time when the clock is set, else the next free number */
void new_path()
{
    mkdir(REC_DIR, 0775);
    const time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_year + 1900 >= 2025) {
        char name[48];
        strftime(name, sizeof(name), "REC_%Y%m%d_%H%M%S.wav", &tm);
        snprintf(s_rec_path, sizeof(s_rec_path), "%s/%s", REC_DIR, name);
        return;
    }
    for (int n = 1; n < 10000; n++) {
        snprintf(s_rec_path, sizeof(s_rec_path), "%s/REC_%04d.wav", REC_DIR, n);
        struct stat st;
        if (stat(s_rec_path, &st) != 0) {
            return;
        }
    }
}

void show_idle_state()
{
    const int64_t free_bytes = card_free();
    if (free_bytes < 0) {
        lv_label_set_text(s_state, T("Không có thẻ nhớ", "No memory card"));
        return;
    }
    const int64_t secs = std::max<int64_t>(0, free_bytes - MIN_FREE) / (static_cast<int64_t>(pref_rate()) * pref_channels() * 2);
    char t[96];
    snprintf(t, sizeof(t), T("Ghi được khoảng %lld giờ", "About %lld hours of recording left"),
             static_cast<long long>(secs / 3600));
    lv_label_set_text(s_state, secs >= 3600 ? t : T("Thẻ nhớ sắp đầy", "The memory card is almost full"));
}

/* "Recording 0:42 · Paused" on the strip of the list */
void show_strip_text()
{
    std::string t = std::string(T("Đang ghi ", "Recording ")) + mmss(s_rec_bytes / s_rec_byte_rate);
    if (s_rec_paused) {
        t += T(" · Tạm dừng", " · Paused");
    }
    if (strcmp(lv_label_get_text(s_strip_label), t.c_str()) != 0) {
        lv_label_set_text(s_strip_label, t.c_str());
    }
}

/* What the list shows around the rows depends on a recording running: the red strip, or the record button */
void show_list_chrome()
{
    /* the strip (and the gap after it) takes room from the list */
    lv_obj_set_height(s_list, s_recording ? s_list_full_h - STRIP_H - SCREEN_ROW_GAP : s_list_full_h);
    if (s_recording) {
        lv_obj_remove_flag(s_rec_strip, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_state(s_gear, LV_STATE_DISABLED);
        show_strip_text();
    } else {
        lv_obj_add_flag(s_rec_strip, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_state(s_gear, LV_STATE_DISABLED);
    }
}

/* The Rec screen: the time, the pause button (⏸, or the red dot "Resume") and the "Paused" line */
void show_rec_controls()
{
    if (!s_scr_rec) {
        return;
    }
    const bool paused = s_rec_paused;
    lv_label_set_text(s_rec_format, s_rec_format_text);
    lv_label_set_text(s_rec_paused_label, paused ? T("Đã tạm dừng", "Paused") : "");
    lv_label_set_text(s_rec_pause_cap, paused ? T("Ghi tiếp", "Resume") : T("Tạm dừng", "Pause"));
    if (paused) {
        lv_obj_add_flag(s_rec_pause_icon, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_rec_resume_dot, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(s_rec_pause_icon, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_rec_resume_dot, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(s_time, mmss(s_rec_bytes / s_rec_byte_rate).c_str());
    s_shown_sec = static_cast<int>(s_rec_bytes / s_rec_byte_rate);
    s_shown_paused = paused;
}

/* Shows one screen and hides the two others; the wave goes into the Rec or the Play screen */
void show_screen(Screen s)
{
    s_screen = s;
    lv_obj_t *const screens[] = {s_scr_list, s_scr_rec, s_scr_play};
    for (int i = 0; i < 3; i++) {
        if (i == static_cast<int>(s)) {
            lv_obj_remove_flag(screens[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(screens[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    switch (s) {
    case Screen::List:
        show_list();
        show_idle_state();
        show_list_chrome();
        break;
    case Screen::Rec:
        lv_obj_set_parent(s_wave, s_scr_rec);
        lv_obj_move_to_index(s_wave, 2);        /* under the back button and the time */
        show_rec_controls();
        break;
    case Screen::Play:
        lv_obj_set_parent(s_wave, s_scr_play);
        lv_obj_move_to_index(s_wave, 2);        /* under the title row and the format line */
        break;
    }
    if (s != Screen::Play) {
        disarm_play_delete();
    }
}

/* The record button: starts a recording and shows it */
void on_record(lv_event_t *)
{
    if (s_recording) {
        show_screen(Screen::Rec);
        return;
    }
    if (card_free() < MIN_FREE) {
        lv_label_set_text(s_state, card_free() < 0 ? T("Không có thẻ nhớ", "No memory card")
                          : T("Thẻ nhớ đã đầy", "The memory card is full"));
        return;
    }
    stop_playback();
    s_play_index = -1;
    new_path();
    s_rec_stop = false;
    s_rec_paused = false;
    s_rec_bytes = 0;
    s_rec_error = REC_OK;
    if (pref_channels() == 2) {
        snprintf(s_rec_format_text, sizeof(s_rec_format_text), "%g kHz · Stereo", pref_rate() / 1000.0);
    } else {
        snprintf(s_rec_format_text, sizeof(s_rec_format_text), "%g kHz · Mono · %s", pref_rate() / 1000.0,
                 MONO_MIC_NAMES[pref_mono_mic()]);
    }
    clear_peaks();
    s_recording = true;
    if (xTaskCreatePinnedToCore(rec_task, "rec_mic", 4096, nullptr, 6, nullptr, 1) != pdPASS) {
        s_recording = false;
        return;
    }
    s_was_recording = true;     /* the timer sees the end even of a recording that fails at once */
    show_screen(Screen::Rec);
}

void on_wave_draw(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(s_wave, &a);
    const int cy = (a.y1 + a.y2) / 2;
    const uint32_t count = s_peak_count;
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.radius = BAR_W / 2;
    dsc.bg_color = lv_color_hex(s_recording ? COLOR_REC : s_playing ? COLOR_PLAY : COLOR_SUB);
    const int x0 = a.x1 + (lv_area_get_width(&a) - (BARS * (BAR_W + BAR_GAP) - BAR_GAP)) / 2;
    for (int b = 0; b < BARS; b++) {
        /* the newest peak on the right */
        const int back = BARS - 1 - b;
        int level = 0;
        if (static_cast<uint32_t>(back) < count) {
            level = s_peaks[(count - 1 - back) % BARS];
        }
        const int h = std::max(BAR_W, level * (WAVE_H - 8) / 100);
        lv_area_t r = {x0 + b * (BAR_W + BAR_GAP), cy - h / 2, x0 + b * (BAR_W + BAR_GAP) + BAR_W - 1, cy + h / 2};
        dsc.bg_opa = level ? LV_OPA_COVER : LV_OPA_40;
        lv_draw_rect(layer, &dsc, &r);
    }
}

void on_timer(lv_timer_t *)
{
    if (!s_root) {
        return;
    }
    static uint32_t shown_peaks;
    if (s_peak_count != shown_peaks) {
        shown_peaks = s_peak_count;
        lv_obj_invalidate(s_wave);
    }
    if (s_recording) {
        /* the labels change only when the shown second, or the paused state, does */
        const int sec = static_cast<int>(s_rec_bytes / s_rec_byte_rate);
        const int paused = s_rec_paused ? 1 : 0;
        if (sec != s_shown_sec || paused != s_shown_paused) {
            if (s_screen == Screen::Rec) {
                show_rec_controls();
            } else if (s_screen == Screen::List) {
                show_strip_text();
                s_shown_sec = sec;
                s_shown_paused = paused;
            }
        }
        s_was_recording = true;
    } else if (s_was_recording) {
        /* the recording just ended: back to the list, the new file first, and why it ended early */
        s_was_recording = false;
        s_shown_sec = -1;
        s_shown_paused = -1;
        lv_label_set_text(s_time, "0:00");
        clear_peaks();
        lv_obj_invalidate(s_wave);
        show_screen(Screen::List);
        switch (s_rec_error.load()) {
        case REC_ERR_MIC:
            lv_label_set_text(s_state, T("Không mở được micro (Trợ lý AI đang dùng?)",
                                         "Could not open the microphone (AI Assistant using it?)"));
            break;
        case REC_ERR_FILE:
        case REC_ERR_WRITE:
            lv_label_set_text(s_state, T("Không ghi được vào thẻ nhớ", "Could not write to the memory card"));
            break;
        case REC_ERR_FULL:
            lv_label_set_text(s_state, T("Thẻ nhớ đã đầy: đã lưu bản ghi", "The memory card is full: recording saved"));
            break;
        default:
            break;
        }
    }
    if (s_playing) {
        s_was_playing = true;
    } else if (s_was_playing) {
        /* the player ended: from the start after the end of the file, else from where it stopped */
        s_was_playing = false;
        clear_peaks();
        lv_obj_invalidate(s_wave);
        if (s_play_ended) {
            s_play_pending = 0;
        } else {
            s_play_pending = align_pos(s_play_pos, s_play_total, s_play_ch);
            if (s_play_failed || s_play_yielded) {
                lv_label_set_text(s_play_msg, T("Loa đang được dùng", "The speaker is in use"));
            }
        }
    }
    if (s_screen == Screen::Play) {
        show_play_view();
    }
}

lv_obj_t *plain(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

/* ---------- settings sheet ---------- */

struct Option {
    const char *key;
    int def;
    const char *title_vi, *title_en;
    const char *names[3];
    int count;
};

const Option OPTIONS[] = {
    {"rec_ch", 0, "Kênh", "Channels", {"Mono", "Stereo", nullptr}, 2},
    {"rec_mic", MONO_MEAN, "Micro", "Microphone", {MONO_MIC_NAMES[0], MONO_MIC_NAMES[1], MONO_MIC_NAMES[2]}, 3},
    {"rec_rate", 0, "Chất lượng", "Quality", {"16 kHz", "32 kHz", "48 kHz"}, 3},
    {"rec_gain", 1, "Độ nhạy micro", "Microphone gain", {nullptr, nullptr, nullptr}, 3},
};
constexpr int OPTION_COUNT = sizeof(OPTIONS) / sizeof(OPTIONS[0]);
constexpr int OPT_MIC = 1;                  // rows with a note under them
constexpr int OPT_RATE = 2;
constexpr uint32_t COLOR_PICK = 0x2F80ED;   // the chosen cell
constexpr int SHEET_RADIUS = 26;
constexpr uint32_t SHEET_ANIM_MS = 200;

lv_obj_t *s_sheet;                          // the shade over the app; its child the card at the bottom
lv_obj_t *s_sheet_card;
lv_obj_t *s_opt_rows[OPTION_COUNT];         // the segmented control of each setting
lv_obj_t *s_opt_btns[OPTION_COUNT][3];
lv_obj_t *s_mic_note;
lv_obj_t *s_rate_note;

const char *option_name(int o, int v)
{
    if (strcmp(OPTIONS[o].key, "rec_gain") == 0) {
        static const char *const vi[] = {"Thấp", "Vừa", "Cao"};
        static const char *const en[] = {"Low", "Medium", "High"};
        return T(vi[v], en[v]);
    }
    return OPTIONS[o].names[v];
}

/* The chosen cells, the microphone row (off in stereo) and the notes, from the settings as stored */
void show_options()
{
    const bool stereo = pref_channels() == 2;
    for (int o = 0; o < OPTION_COUNT; o++) {
        const int cur = o == OPT_MIC ? pref_mono_mic() : phone_pref_get(OPTIONS[o].key, OPTIONS[o].def);
        for (int v = 0; v < OPTIONS[o].count; v++) {
            lv_obj_set_style_bg_opa(s_opt_btns[o][v], v == cur ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        }
    }
    for (int v = 0; v < OPTIONS[OPT_MIC].count; v++) {
        if (stereo) {
            lv_obj_add_state(s_opt_btns[OPT_MIC][v], LV_STATE_DISABLED);
        } else {
            lv_obj_remove_state(s_opt_btns[OPT_MIC][v], LV_STATE_DISABLED);
        }
    }
    lv_obj_set_style_opa(s_opt_rows[OPT_MIC], stereo ? LV_OPA_40 : LV_OPA_COVER, 0);
    lv_label_set_text(s_mic_note, stereo ? T("Stereo dùng cả hai mic: Mic 1 trái, Mic 2 phải",
                                             "Stereo uses both: Mic 1 left, Mic 2 right")
                                         : T("Mic 1+2: trung bình hai mic", "Mic 1+2: the mean of both"));
    const double mb = pref_rate() * pref_channels() * 2 * 60 / 1e6;
    char t[48];
    snprintf(t, sizeof(t), T("~ %.1f MB mỗi phút", "~ %.1f MB per minute"), mb);
    lv_label_set_text(s_rate_note, t);
}

void on_option(lv_event_t *e)
{
    const int code = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    const int o = code / 16, v = code % 16;
    if (o == OPT_MIC && pref_channels() == 2) {
        return;
    }
    phone_pref_set(OPTIONS[o].key, v);
    show_options();
    if (!s_recording) {
        show_idle_state();      /* the time left depends on the format */
    }
}

void sheet_anim(void *obj, int32_t v)
{
    lv_obj_set_style_translate_y(static_cast<lv_obj_t *>(obj), v, 0);
}

/* Opens the sheet: the card slides up from the bottom edge */
void build_sheet(lv_obj_t *root);

void open_sheet()
{
    if (!s_sheet) {
        build_sheet(s_root);
    }
    show_options();
    lv_obj_remove_flag(s_sheet, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_sheet);
    lv_anim_delete(s_sheet_card, sheet_anim);
    lv_obj_update_layout(s_sheet);
    const int32_t h = lv_obj_get_height(s_sheet_card);
    lv_obj_set_style_translate_y(s_sheet_card, h, 0);       /* off screen until the animation */
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_sheet_card);
    lv_anim_set_exec_cb(&a, sheet_anim);
    lv_anim_set_values(&a, h, 0);
    lv_anim_set_duration(&a, SHEET_ANIM_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

void close_sheet()
{
    lv_anim_delete(s_sheet_card, sheet_anim);
    lv_obj_set_style_translate_y(s_sheet_card, 0, 0);
    lv_obj_add_flag(s_sheet, LV_OBJ_FLAG_HIDDEN);
}

bool sheet_open()
{
    return s_sheet && !lv_obj_has_flag(s_sheet, LV_OBJ_FLAG_HIDDEN);
}

lv_obj_t *sheet_label(lv_obj_t *parent, int size, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(l, phone_font_by_size(size), 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    return l;
}

/* The settings sheet over the app (child of root) and its gear in the title row of the list (header) */
/* Made when the gear is first tapped (~40 objects the list does not need to show) */
void build_sheet(lv_obj_t *root)
{
    /* a shade over the app; a tap on it closes the sheet */
    s_sheet = lv_obj_create(root);
    lv_obj_remove_style_all(s_sheet);
    lv_obj_add_flag(s_sheet, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_set_size(s_sheet, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(s_sheet, LV_OPA_60, 0);
    lv_obj_set_style_bg_color(s_sheet, lv_color_hex(0x000000), 0);
    lv_obj_remove_flag(s_sheet, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_sheet, [](lv_event_t *e) {
        if (lv_event_get_target_obj(e) == s_sheet) {
            close_sheet();
        }
    }, LV_EVENT_CLICKED, nullptr);

    /* the card on the bottom edge: rounded on top only (its lower corners are below the screen) */
    s_sheet_card = lv_obj_create(s_sheet);
    lv_obj_remove_style_all(s_sheet_card);
    lv_obj_set_size(s_sheet_card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_align(s_sheet_card, LV_ALIGN_BOTTOM_MID, 0, SHEET_RADIUS);
    lv_obj_set_style_bg_opa(s_sheet_card, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_sheet_card, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_radius(s_sheet_card, SHEET_RADIUS, 0);
    lv_obj_set_style_pad_hor(s_sheet_card, 20, 0);
    lv_obj_set_style_pad_top(s_sheet_card, 12, 0);
    lv_obj_set_style_pad_bottom(s_sheet_card, SHEET_RADIUS + 48, 0);     /* above the navigation strip */
    lv_obj_set_style_pad_row(s_sheet_card, 8, 0);
    lv_obj_set_flex_flow(s_sheet_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_sheet_card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(s_sheet_card, LV_OBJ_FLAG_CLICKABLE);       /* a tap on the card does not close the sheet */
    lv_obj_remove_flag(s_sheet_card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *grip = plain(s_sheet_card);
    lv_obj_set_size(grip, 56, 6);
    lv_obj_set_style_radius(grip, 3, 0);
    lv_obj_set_style_bg_opa(grip, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(grip, lv_color_hex(0x4A5560), 0);

    lv_obj_t *title = sheet_label(s_sheet_card, 24, COLOR_TEXT);
    lv_label_set_text(title, T("Cài đặt ghi âm", "Recording settings"));

    for (int o = 0; o < OPTION_COUNT; o++) {
        lv_obj_t *cap = sheet_label(s_sheet_card, 18, COLOR_SUB);
        lv_obj_set_style_pad_top(cap, 8, 0);
        lv_label_set_text(cap, T(OPTIONS[o].title_vi, OPTIONS[o].title_en));

        /* the segmented control: the cells on one rounded strip, the chosen one filled */
        lv_obj_t *row = plain(s_sheet_card);
        lv_obj_set_size(row, LV_PCT(100), 58);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(COLOR_ROW_ON), 0);
        lv_obj_set_style_pad_all(row, 4, 0);
        lv_obj_set_style_pad_column(row, 4, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        s_opt_rows[o] = row;
        for (int v = 0; v < OPTIONS[o].count; v++) {
            lv_obj_t *b = lv_button_create(row);
            lv_obj_remove_style_all(b);
            lv_obj_set_height(b, LV_PCT(100));
            lv_obj_set_flex_grow(b, 1);
            lv_obj_set_style_radius(b, 12, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(COLOR_PICK), 0);
            lv_obj_set_style_opa(b, LV_OPA_80, LV_STATE_PRESSED);
            lv_obj_add_event_cb(b, on_option, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<intptr_t>(o * 16 + v)));
            lv_obj_t *l = lv_label_create(b);
            lv_label_set_text(l, option_name(o, v));
            lv_obj_set_style_text_font(l, phone_font_by_size(18), 0);
            lv_obj_set_style_text_color(l, lv_color_hex(COLOR_TEXT), 0);
            lv_obj_center(l);
            s_opt_btns[o][v] = b;
        }
        if (o == OPT_MIC) {
            s_mic_note = sheet_label(s_sheet_card, 16, COLOR_SUB);
        } else if (o == OPT_RATE) {
            s_rate_note = sheet_label(s_sheet_card, 16, COLOR_SUB);
        }
    }
    show_options();
}

/* The gear, right of the title; not while recording */
void build_gear(lv_obj_t *header)
{
    s_gear = lv_button_create(header);
    lv_obj_remove_style_all(s_gear);
    lv_obj_set_size(s_gear, 56, 56);
    lv_obj_set_style_radius(s_gear, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_gear, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(s_gear, lv_color_hex(COLOR_CARD), LV_STATE_PRESSED);
    lv_obj_set_style_opa(s_gear, LV_OPA_50, LV_STATE_DISABLED);
    lv_obj_add_event_cb(s_gear, [](lv_event_t *) {
        if (s_recording) {
            return;
        }
        open_sheet();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *gl = lv_label_create(s_gear);
    lv_label_set_text(gl, LV_SYMBOL_SETTINGS);
    lv_obj_set_style_text_color(gl, lv_color_hex(COLOR_SUB), 0);
    lv_obj_set_style_text_font(gl, &lv_font_montserrat_24, 0);
    lv_obj_center(gl);
}

/* A screen of the app: fills the root, a column of its parts, hidden until show_screen() */
lv_obj_t *make_screen(lv_obj_t *root)
{
    lv_obj_t *scr = plain(root);
    lv_obj_set_size(scr, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_pad_hor(scr, 16, 0);
    lv_obj_set_style_pad_top(scr, 16, 0);
    lv_obj_set_style_pad_bottom(scr, 40, 0);        /* above the navigation strip */
    lv_obj_set_style_pad_row(scr, 12, 0);
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(scr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return scr;
}

lv_obj_t *make_title(lv_obj_t *parent, const char *text)
{
    lv_obj_t *title = lv_label_create(parent);
    lv_label_set_text(title, text);
    lv_obj_set_style_text_font(title, phone_font_by_size(24), 0);
    return title;
}

void forget_ui()
{
    s_root = nullptr;
    s_scr_list = s_scr_rec = s_scr_play = nullptr;
    s_time = s_state = s_wave = s_button = nullptr;
    s_rec_strip = s_strip_label = s_gear = nullptr;
    s_list = s_empty = s_sheet = s_sheet_card = s_mic_note = s_rate_note = nullptr;
    s_rec_format = s_rec_paused_label = s_rec_pause_icon = s_rec_resume_dot = s_rec_pause_cap = nullptr;
    if (s_timer) {
        lv_timer_delete(s_timer);
        s_timer = nullptr;
    }
    if (s_play_del_timer) {
        lv_timer_delete(s_play_del_timer);
        s_play_del_timer = nullptr;
    }
    s_play_title = s_play_info = s_play_slider = s_play_time = s_play_len = s_play_icon = s_play_msg = nullptr;
    s_play_del = s_play_del_label = nullptr;
    s_play_del_armed = false;
    s_dragging = false;
    s_subs.clear();
    s_rows.clear();
    s_icons.clear();
    s_row_del_armed = -1;
    if (s_row_del_timer) {
        lv_timer_delete(s_row_del_timer);
        s_row_del_timer = nullptr;
    }
    stop_fill();
}

/* ① the list: title and gear, state, the red strip while recording, the rows, the record button over them */
void build_list(lv_obj_t *root)
{
    s_scr_list = make_screen(root);

    lv_obj_t *header = plain(s_scr_list);
    lv_obj_set_size(header, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    make_title(header, T("Ghi âm", "Recorder"));
    build_gear(header);

    s_state = lv_label_create(s_scr_list);
    lv_obj_set_style_text_color(s_state, lv_color_hex(COLOR_SUB), 0);
    lv_obj_set_style_text_font(s_state, phone_font_by_size(16), 0);
    lv_obj_set_width(s_state, LV_PCT(100));
    lv_label_set_long_mode(s_state, LV_LABEL_LONG_MODE_WRAP);

    s_rec_strip = lv_button_create(s_scr_list);
    lv_obj_remove_style_all(s_rec_strip);
    lv_obj_set_size(s_rec_strip, LV_PCT(100), STRIP_H);
    lv_obj_set_style_radius(s_rec_strip, 14, 0);
    lv_obj_set_style_bg_opa(s_rec_strip, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_rec_strip, lv_color_hex(COLOR_REC), 0);
    lv_obj_set_style_opa(s_rec_strip, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_set_style_pad_hor(s_rec_strip, 18, 0);
    lv_obj_set_style_pad_column(s_rec_strip, 10, 0);
    lv_obj_set_flex_flow(s_rec_strip, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_rec_strip, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(s_rec_strip, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_rec_strip, [](lv_event_t *) {
        show_screen(Screen::Rec);
    }, LV_EVENT_CLICKED, nullptr);
    /* the dot as a shape: the UI fonts have no U+25CF */
    lv_obj_t *dot = plain(s_rec_strip);
    lv_obj_set_size(dot, 12, 12);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    s_strip_label = lv_label_create(s_rec_strip);
    lv_obj_set_style_text_font(s_strip_label, phone_font_by_size(20), 0);
    lv_label_set_text(s_strip_label, "");

    s_list = lv_obj_create(s_scr_list);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_width(s_list, LV_PCT(100));
    lv_obj_set_flex_grow(s_list, 1);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list, 8, 0);
    lv_obj_set_style_pad_bottom(s_list, 4, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    /* a thin bar while scrolling, as in Settings, in a gap right of the rows */
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_pad_right(s_list, 10, 0);
    lv_obj_set_style_width(s_list, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(s_list, 2, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(s_list, lv_color_hex(COLOR_TEXT), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_40, LV_PART_SCROLLBAR);
    lv_obj_set_style_pad_right(s_list, 2, LV_PART_SCROLLBAR);
    lv_obj_set_style_pad_ver(s_list, 4, LV_PART_SCROLLBAR);

    s_empty = lv_label_create(s_scr_list);
    lv_label_set_text(s_empty, T("Chưa có bản ghi. Chạm nút đỏ để ghi.", "No recordings yet. Tap the red button to record."));
    lv_obj_set_style_text_color(s_empty, lv_color_hex(COLOR_SUB), 0);
    lv_obj_set_style_text_font(s_empty, phone_font_by_size(16), 0);
    lv_obj_add_flag(s_empty, LV_OBJ_FLAG_FLOATING);
    lv_obj_add_flag(s_empty, LV_OBJ_FLAG_HIDDEN);
    lv_obj_center(s_empty);

    /* the record button sits under the list, above the navigation strip (the list stops above it) */
    s_button = lv_button_create(s_scr_list);
    lv_obj_remove_style_all(s_button);
    lv_obj_add_flag(s_button, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(s_button, BUTTON_D, BUTTON_D);
    lv_obj_align(s_button, LV_ALIGN_BOTTOM_MID, 0, -BUTTON_BOTTOM);
    lv_obj_set_style_radius(s_button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_button, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_button, lv_color_hex(COLOR_REC), 0);
    lv_obj_set_style_opa(s_button, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(s_button, 24, 0);
    lv_obj_set_style_shadow_opa(s_button, LV_OPA_50, 0);
    lv_obj_set_style_shadow_color(s_button, lv_color_hex(0x000000), 0);
    lv_obj_add_event_cb(s_button, on_record, LV_EVENT_CLICKED, nullptr);

    /* the list takes the height left above the record button (a fixed height: it scrolls inside it) */
    lv_obj_update_layout(s_scr_list);
    lv_area_t sc, lc;
    lv_obj_get_coords(s_scr_list, &sc);
    lv_obj_get_coords(s_list, &lc);
    const int list_h = sc.y2 - lv_obj_get_style_pad_bottom(s_scr_list, LV_PART_MAIN) - lc.y1 - (BUTTON_D + BUTTON_BOTTOM + SCREEN_ROW_GAP);
    lv_obj_set_flex_grow(s_list, 0);
    s_list_full_h = std::max(list_h, 100 + STRIP_H + SCREEN_ROW_GAP);   /* the strip is hidden here */
    lv_obj_set_height(s_list, s_list_full_h);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_SCROLLABLE);
}

/* A round 96 px button with a caption under it, in the row of the Rec screen */
lv_obj_t *make_round_button(lv_obj_t *row, uint32_t color, lv_event_cb_t cb, lv_obj_t **caption)
{
    lv_obj_t *col = plain(row);
    lv_obj_set_size(col, 140, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(col, 8, 0);

    lv_obj_t *btn = lv_button_create(col);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, BUTTON_D, BUTTON_D);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(color), 0);
    lv_obj_set_style_opa(btn, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, nullptr);

    *caption = lv_label_create(col);
    lv_obj_set_style_text_font(*caption, phone_font_by_size(16), 0);
    lv_obj_set_style_text_color(*caption, lv_color_hex(COLOR_SUB), 0);
    return btn;
}

/* ② the recording running: back, time, wave, format, "Paused", then pause/resume and stop */
void build_rec(lv_obj_t *root)
{
    s_scr_rec = make_screen(root);
    lv_obj_set_flex_align(s_scr_rec, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    /* back to the list; the recording goes on (what PhoneRecorder::back() does here) */
    lv_obj_t *back = lv_button_create(s_scr_rec);
    lv_obj_remove_style_all(back);
    lv_obj_add_flag(back, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(back, 56, 56);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(COLOR_CARD), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_add_event_cb(back, [](lv_event_t *) {
        show_screen(Screen::List);
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_24, 0);
    lv_obj_center(bl);

    s_time = lv_label_create(s_scr_rec);
    lv_obj_set_style_text_font(s_time, &lv_font_montserrat_44, 0);
    lv_label_set_text(s_time, "0:00");

    s_wave = plain(s_scr_rec);
    lv_obj_set_size(s_wave, LV_PCT(100), WAVE_H);
    lv_obj_add_event_cb(s_wave, on_wave_draw, LV_EVENT_DRAW_MAIN, nullptr);

    s_rec_format = lv_label_create(s_scr_rec);
    lv_obj_set_style_text_font(s_rec_format, phone_font_by_size(16), 0);
    lv_label_set_text(s_rec_format, "");

    s_rec_paused_label = lv_label_create(s_scr_rec);
    lv_obj_set_style_text_font(s_rec_paused_label, phone_font_by_size(16), 0);
    lv_obj_set_style_text_color(s_rec_paused_label, lv_color_hex(COLOR_SUB), 0);
    lv_label_set_text(s_rec_paused_label, "");

    lv_obj_t *row = plain(s_scr_rec);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(row, 32, 0);

    /* pause / resume: the pause bars, or the red dot of recording */
    lv_obj_t *pause = make_round_button(row, COLOR_CARD, [](lv_event_t *) {
        s_rec_paused = !s_rec_paused;
        show_rec_controls();
    }, &s_rec_pause_cap);
    s_rec_pause_icon = lv_label_create(pause);
    lv_label_set_text(s_rec_pause_icon, LV_SYMBOL_PAUSE);
    lv_obj_set_style_text_font(s_rec_pause_icon, &lv_font_montserrat_44, 0);
    lv_obj_center(s_rec_pause_icon);
    s_rec_resume_dot = plain(pause);
    lv_obj_set_size(s_rec_resume_dot, 40, 40);
    lv_obj_set_style_radius(s_rec_resume_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_rec_resume_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_rec_resume_dot, lv_color_hex(COLOR_REC), 0);
    lv_obj_remove_flag(s_rec_resume_dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(s_rec_resume_dot);
    lv_obj_add_flag(s_rec_resume_dot, LV_OBJ_FLAG_HIDDEN);

    /* stop: the timer sees the end and shows the list */
    lv_obj_t *stop_cap;
    lv_obj_t *stop = make_round_button(row, COLOR_REC, [](lv_event_t *) {
        stop_recording();
    }, &stop_cap);
    lv_label_set_text(stop_cap, T("Dừng", "Stop"));
    lv_obj_t *mark = plain(stop);
    lv_obj_set_size(mark, 34, 34);
    lv_obj_set_style_radius(mark, 6, 0);
    lv_obj_set_style_bg_opa(mark, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(mark, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_remove_flag(mark, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(mark);
}

/* ---------- ③ the player ---------- */

uint32_t play_byte_rate()
{
    return std::max<uint32_t>(1, static_cast<uint32_t>(s_play_rate) * s_play_ch * 2);
}

/* Where the player is, or where ▶ will start it: a jump asked and not taken yet counts */
uint32_t play_cur()
{
    if (s_playing) {
        const int64_t seek = s_play_seek;
        return seek >= 0 ? static_cast<uint32_t>(seek) : s_play_pos.load();
    }
    return s_play_pending;
}

void set_play_time(uint32_t pos)
{
    const int sec = static_cast<int>(pos / play_byte_rate());
    if (sec != s_shown_play_sec) {
        s_shown_play_sec = sec;
        lv_label_set_text(s_play_time, mmss(sec).c_str());
    }
}

/* The slider, the position and ▶/⏸, changed only when they differ (also called by the timer) */
void show_play_view()
{
    if (!s_scr_play) {
        return;
    }
    if (!s_dragging) {
        const uint32_t total = s_play_total;
        const uint32_t pos = std::min(play_cur(), total);
        const int v = total ? static_cast<int>(static_cast<uint64_t>(pos) * 1000 / total) : 0;
        if (lv_slider_get_value(s_play_slider) != v) {
            lv_slider_set_value(s_play_slider, v, LV_ANIM_OFF);
        }
        set_play_time(pos);
    }
    const int running = s_playing && !s_paused ? 1 : 0;
    if (running != s_shown_play_running) {
        s_shown_play_running = running;
        lv_label_set_text(s_play_icon, running ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    }
}

/* A jump: the player takes it, or ▶ starts from there when it does not run */
void play_seek(int64_t bytes)
{
    const uint32_t pos = align_pos(bytes, s_play_total, s_play_ch);
    if (s_playing) {
        s_play_seek = pos;
    } else {
        s_play_pending = pos;
    }
    show_play_view();
}

void play_from(uint32_t pos)
{
    lv_label_set_text(s_play_msg, "");
    s_was_playing = true;       /* the timer sees the end even of a player that fails at once */
    if (!start_play_task(pos)) {
        s_was_playing = false;
        s_play_pending = pos;
        lv_label_set_text(s_play_msg, T("Không phát được", "Could not play"));
    }
    show_play_view();
}

void disarm_play_delete()
{
    if (s_play_del_timer) {
        lv_timer_delete(s_play_del_timer);
        s_play_del_timer = nullptr;
    }
    s_play_del_armed = false;
    if (s_play_del) {
        lv_obj_set_style_bg_color(s_play_del, lv_color_hex(COLOR_CARD), 0);
        lv_label_set_text(s_play_del_label, (std::string(LV_SYMBOL_TRASH "  ") + T("Xóa", "Delete")).c_str());
    }
}

/* Delete: the first tap arms the button for 3 s, the second deletes the file and goes back to the list */
void on_play_delete(lv_event_t *)
{
    if (!s_play_del_armed) {
        s_play_del_armed = true;
        lv_obj_set_style_bg_color(s_play_del, lv_color_hex(COLOR_DANGER), 0);
        lv_label_set_text(s_play_del_label, T("Chạm lần nữa để xóa", "Tap again to delete"));
        s_play_del_timer = lv_timer_create([](lv_timer_t *) {
            s_play_del_timer = nullptr;     /* a one-shot timer: LVGL deletes it */
            disarm_play_delete();
        }, 3000, nullptr);
        lv_timer_set_repeat_count(s_play_del_timer, 1);
        return;
    }
    disarm_play_delete();
    if (!stop_playback()) {     /* the player closes the file first; it is still alive, so the file stays */
        lv_label_set_text(s_play_msg, T("Chưa xóa được, thử lại", "Could not delete yet, try again"));
        return;
    }
    if (unlink(s_play_path) == 0) {
        ESP_LOGI(TAG, "deleted %s", s_play_path);
    } else {
        ESP_LOGW(TAG, "could not delete %s", s_play_path);
    }
    s_play_index = -1;
    show_screen(Screen::List);
}

/* Back from the player: it stops */
void leave_player()
{
    stop_playback();
    s_play_index = -1;
    show_screen(Screen::List);
}

/* The Play screen from the file in s_play_path and the format the player is given */
void fill_player()
{
    if (!s_scr_play) {
        return;
    }
    const char *slash = strrchr(s_play_path, '/');
    lv_label_set_text(s_play_title, title_of(slash ? slash + 1 : s_play_path).c_str());
    const uint32_t len = s_play_total / play_byte_rate();
    char rate[40];
    snprintf(rate, sizeof(rate), "%g kHz", s_play_rate / 1000.0);
    const std::string info = mmss(len) + " · " + size_text(s_play_total) + " · " + rate + " · " +
                             (s_play_ch == 2 ? "Stereo" : "Mono");
    lv_label_set_text(s_play_info, info.c_str());
    lv_label_set_text(s_play_len, mmss(len).c_str());
    lv_label_set_text(s_play_msg, "");
    s_dragging = false;
    s_shown_play_sec = -1;
    s_shown_play_running = -1;
    disarm_play_delete();
    show_play_view();
}

/* The Play screen of row i, playing from the start */
void open_player(int i)
{
    if (!stop_playback()) {     /* the old player is still alive: its file and format must not change under it */
        return;
    }
    read_entry(s_entries[i]);
    strlcpy(s_play_path, path_of(s_entries[i].name).c_str(), sizeof(s_play_path));
    s_play_index = i;
    s_play_total = s_entries[i].bytes;
    s_play_rate = s_entries[i].rate;
    s_play_ch = s_entries[i].channels;
    s_play_pending = 0;
    fill_player();
    show_screen(Screen::Play);
    play_from(0);
}

void on_play_slider(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    const uint32_t total = s_play_total;
    const int64_t bytes = static_cast<int64_t>(lv_slider_get_value(s_play_slider)) * total / 1000;
    if (code == LV_EVENT_PRESSED) {
        s_dragging = true;
    } else if (code == LV_EVENT_VALUE_CHANGED) {
        if (s_dragging) {
            set_play_time(align_pos(bytes, total, s_play_ch));      /* the time follows the finger */
        }
    } else if ((code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) && s_dragging) {
        s_dragging = false;
        play_seek(bytes);
    }
}

void on_play_skip(lv_event_t *e)
{
    const int dir = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    play_seek(static_cast<int64_t>(play_cur()) + dir * 10 * static_cast<int64_t>(play_byte_rate()));
}

/* A plain round button of diameter d */
lv_obj_t *circle_button(lv_obj_t *parent, int d, uint32_t color, lv_event_cb_t cb, void *user)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, d, d);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(color), 0);
    lv_obj_set_style_opa(btn, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user);
    return btn;
}

/* ③ the player: back and title, format, wave, slider, times, -10 / ▶⏸ / +10, message, delete */
void build_play(lv_obj_t *root)
{
    s_scr_play = make_screen(root);

    lv_obj_t *header = plain(s_scr_play);
    lv_obj_set_size(header, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(header, 8, 0);
    lv_obj_t *back = lv_button_create(header);
    lv_obj_remove_style_all(back);
    lv_obj_set_size(back, 56, 56);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(COLOR_CARD), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_add_event_cb(back, [](lv_event_t *) {
        leave_player();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_24, 0);
    lv_obj_center(bl);
    s_play_title = lv_label_create(header);
    lv_obj_set_style_text_font(s_play_title, phone_font_by_size(20), 0);
    lv_obj_set_flex_grow(s_play_title, 1);
    lv_label_set_long_mode(s_play_title, LV_LABEL_LONG_MODE_DOTS);
    lv_label_set_text(s_play_title, "");

    s_play_info = lv_label_create(s_scr_play);
    lv_obj_set_style_text_font(s_play_info, phone_font_by_size(16), 0);
    lv_obj_set_style_text_color(s_play_info, lv_color_hex(COLOR_SUB), 0);
    lv_label_set_text(s_play_info, "");
    /* s_wave goes here (index 2) in show_screen(Play) */

    s_play_slider = lv_slider_create(s_scr_play);
    lv_obj_set_size(s_play_slider, LV_PCT(100), 8);
    lv_slider_set_range(s_play_slider, 0, 1000);
    lv_obj_set_ext_click_area(s_play_slider, 20);
    lv_obj_set_style_margin_ver(s_play_slider, 10, 0);
    lv_obj_set_style_bg_opa(s_play_slider, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_play_slider, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_bg_opa(s_play_slider, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_play_slider, lv_color_hex(COLOR_PLAY), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_play_slider, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_bg_color(s_play_slider, lv_color_hex(COLOR_TEXT), LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_play_slider, 6, LV_PART_KNOB);
    for (lv_event_code_t c : {LV_EVENT_PRESSED, LV_EVENT_VALUE_CHANGED, LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST}) {
        lv_obj_add_event_cb(s_play_slider, on_play_slider, c, nullptr);
    }

    lv_obj_t *times = plain(s_scr_play);
    lv_obj_set_size(times, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(times, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(times, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    s_play_time = lv_label_create(times);
    s_play_len = lv_label_create(times);
    for (lv_obj_t *l : {s_play_time, s_play_len}) {
        lv_obj_set_style_text_font(l, phone_font_by_size(16), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(COLOR_SUB), 0);
        lv_label_set_text(l, "0:00");
    }

    lv_obj_t *row = plain(s_scr_play);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 32, 0);
    const char *const skips[] = {"-10", "+10"};
    lv_obj_t *skip_btns[2];
    for (int k = 0; k < 2; k++) {
        skip_btns[k] = circle_button(row, 64, COLOR_CARD, on_play_skip,
                                     reinterpret_cast<void *>(static_cast<intptr_t>(k ? 1 : -1)));
        lv_obj_t *l = lv_label_create(skip_btns[k]);
        lv_label_set_text(l, skips[k]);
        lv_obj_set_style_text_font(l, phone_font_by_size(16), 0);
        lv_obj_center(l);
    }
    /* ▶/⏸ between the skips: pause or resume the player, or start it where it was left */
    lv_obj_t *play = circle_button(row, BUTTON_D, COLOR_PLAY, [](lv_event_t *) {
        if (s_playing) {
            s_paused = !s_paused;
            show_play_view();
        } else {
            play_from(s_play_pending);
        }
    }, nullptr);
    lv_obj_move_to_index(play, 1);
    s_play_icon = lv_label_create(play);
    lv_obj_set_style_text_font(s_play_icon, &lv_font_montserrat_44, 0);
    lv_obj_set_style_text_color(s_play_icon, lv_color_hex(COLOR_BG), 0);
    lv_label_set_text(s_play_icon, LV_SYMBOL_PLAY);
    lv_obj_center(s_play_icon);

    s_play_msg = lv_label_create(s_scr_play);
    lv_obj_set_style_text_font(s_play_msg, phone_font_by_size(16), 0);
    lv_obj_set_style_text_color(s_play_msg, lv_color_hex(COLOR_SUB), 0);
    lv_obj_set_style_text_align(s_play_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_play_msg, LV_PCT(100));
    lv_label_set_long_mode(s_play_msg, LV_LABEL_LONG_MODE_WRAP);
    lv_label_set_text(s_play_msg, "");

    s_play_del = lv_button_create(s_scr_play);
    lv_obj_remove_style_all(s_play_del);
    lv_obj_set_size(s_play_del, LV_SIZE_CONTENT, 52);
    lv_obj_set_style_pad_hor(s_play_del, 28, 0);
    lv_obj_set_style_radius(s_play_del, 26, 0);
    lv_obj_set_style_bg_opa(s_play_del, LV_OPA_COVER, 0);
    lv_obj_set_style_opa(s_play_del, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_add_event_cb(s_play_del, on_play_delete, LV_EVENT_CLICKED, nullptr);
    s_play_del_label = lv_label_create(s_play_del);
    lv_obj_set_style_text_font(s_play_del_label, phone_font_by_size(20), 0);
    lv_obj_center(s_play_del_label);
    disarm_play_delete();       /* the card colour and "Delete" */
}

void build_ui()
{
    lv_obj_t *root = plain(lv_screen_active());
    s_root = root;
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(root, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_text_color(root, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_set_style_text_font(root, phone_font_by_size(20), 0);
    lv_obj_add_event_cb(root, [](lv_event_t *) {
        forget_ui();
    }, LV_EVENT_DELETE, nullptr);

    /* the screens fill the root; the settings sheet, made on its first opening, goes over them */
    build_rec(root);
    build_play(root);
    build_list(root);
}

} // namespace

namespace esp_brookesia::apps {

PhoneRecorder *PhoneRecorder::requestInstance()
{
    if (_instance == nullptr) {
        _instance = new PhoneRecorder();
    }
    return _instance;
}

PhoneRecorder::PhoneRecorder():
    App(phone_tr("Ghi âm", "Recorder"), &phone_recorder_icon, true, true, phone_nav_bar())
{
}

PhoneRecorder::~PhoneRecorder()
{
}

bool PhoneRecorder::run()
{
    phone_storage_hold(HOLD_NAME);        /* the file being written stays open in the background */
    if (!s_playing) {
        s_play_index = -1;                /* a playback going on keeps its file */
    }
    s_was_recording = s_recording;
    s_was_playing = s_playing;
    if (!s_recording && !s_playing) {
        clear_peaks();
    }
    build_ui();
    if (s_playing) {
        fill_player();                    /* the file playing, from what the player was given */
    }
    show_screen(s_recording ? Screen::Rec : s_playing ? Screen::Play : Screen::List);
    if (!s_timer) {
        s_timer = lv_timer_create(on_timer, 50, nullptr);
    }
    return true;
}

/* The sheet closes first; the Rec screen goes back to the list (still recording), the Play screen stops and goes
 * back; the list closes the app */
bool PhoneRecorder::back()
{
    if (sheet_open()) {
        close_sheet();
        return true;
    }
    if (s_root && s_screen == Screen::Rec) {
        show_screen(Screen::List);
        return true;
    }
    if (s_root && s_screen == Screen::Play) {
        leave_player();
        return true;
    }
    return notifyCoreClosed();
}

/* From the home screen a recording or a playback goes on; closing the app ends them (the file is kept) */
bool PhoneRecorder::keepRunning() const
{
    return s_recording || s_playing;
}

bool PhoneRecorder::close()
{
    stop_recording();
    stop_playback();
    s_was_recording = false;
    s_play_index = -1;
    s_screen = Screen::List;
    s_entries.clear();
    forget_ui();
    phone_storage_release(HOLD_NAME);
    return true;
}

ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, PhoneRecorder, APP_NAME, []()
{
    return std::shared_ptr<PhoneRecorder>(PhoneRecorder::requestInstance(), [](PhoneRecorder * p) {});
})

} // namespace esp_brookesia::apps
