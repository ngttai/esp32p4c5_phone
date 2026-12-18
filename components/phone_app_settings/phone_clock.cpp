#include "phone_clock.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/time.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "phone_cell.h"
#include "phone_clock_fmt.h"
#include "phone_locale.h"
#include "phone_net.h"

#define TAG "ph.clock"

namespace {

SemaphoreHandle_t s_mtx;            // SNTP start / stop (event task, LVGL task, the stop timer)
esp_timer_handle_t s_stop_timer;    // automatic time off: SNTP is taken down after its one sync
bool s_sntp_on;
std::atomic<bool> s_auto{true};
std::atomic<bool> s_12h{false};
std::atomic<bool> s_synced{false};
std::atomic<bool> s_syncing{false};
std::atomic<time_t> s_last_sync{0};

/* automatic time zone */
enum : uint8_t { SRC_NONE = 0, SRC_4G = 1, SRC_METEO = 2 };
constexpr int64_t DAY_US = 24LL * 3600 * 1000000;
constexpr int64_t METEO_WAIT_US = 30LL * 1000000;   // after a link comes up: NITZ usually arrives first
std::atomic<bool> s_tz_auto{true};
std::atomic<int> s_tz_off{0};
std::atomic<uint8_t> s_tz_src{SRC_NONE};
std::atomic<int64_t> s_nitz_us{0};                  // esp_timer time of the last NITZ, 0 = none
std::atomic<bool> s_meteo_busy{false};
esp_timer_handle_t s_meteo_timer;                   // 30 s after a link comes up, then once a day
esp_timer_handle_t s_meteo_take;                    // puts the answer in use from the timer task (NVS write)
char s_meteo_url[200];                              // written before the fetch task starts, read by it
std::atomic<int> s_meteo_off{0};

struct Lock {
    Lock()
    {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    ~Lock()
    {
        xSemaphoreGive(s_mtx);
    }
};

bool network_up()
{
    phone_net_status_t st = {};
    phone_net_get_status(&st);
    bool data_up = false;
    phone_cell_icon_level(&data_up);
    return st.wifi_connected || data_up;
}

void sntp_stop_locked()
{
    if (s_sntp_on) {
        esp_netif_sntp_deinit();
        s_sntp_on = false;
    }
}

void on_sync(struct timeval *)
{
    s_last_sync = time(nullptr);
    s_synced = true;
    s_syncing = false;
    ESP_LOGI(TAG, "synced");
    if (!s_auto) {
        /* a one-off sync: SNTP is taken down from a timer, not from inside its own callback */
        esp_timer_start_once(s_stop_timer, 0);
    }
}

/* Start SNTP, or ask the running one for a sync now */
void sntp_begin()
{
    Lock l;
    if (s_sntp_on) {
        esp_netif_sntp_start();
        return;
    }
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    cfg.wait_for_sync = false;
    cfg.sync_cb = on_sync;
    if (esp_netif_sntp_init(&cfg) == ESP_OK) {
        s_sntp_on = true;
    } else {
        s_syncing = false;
        ESP_LOGW(TAG, "SNTP start failed");
    }
}

void tz_load()
{
    nvs_handle_t h;
    if (nvs_open("phone", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    int32_t off = 0;
    uint8_t src = SRC_NONE;
    if (nvs_get_i32(h, "tz_auto_off", &off) == ESP_OK && nvs_get_u8(h, "tz_auto_src", &src) == ESP_OK &&
            src != SRC_NONE && abs(off) <= 14 * 3600) {
        s_tz_off = off;
        s_tz_src = src;
    }
    nvs_close(h);
}

void tz_save(int off, uint8_t src)
{
    nvs_handle_t h;
    if (nvs_open("phone", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "tz_auto_off", off);
        nvs_set_u8(h, "tz_auto_src", src);
        nvs_commit(h);
        nvs_close(h);
    }
}

void offset_text(int off, char *buf, size_t len)
{
    const int a = abs(off);
    if (a % 3600) {
        snprintf(buf, len, "UTC%c%d:%02d", off < 0 ? '-' : '+', a / 3600, a % 3600 / 60);
    } else {
        snprintf(buf, len, "UTC%c%d", off < 0 ? '-' : '+', a / 3600);
    }
}

const char *src_name(uint8_t src)
{
    return src == SRC_4G ? "4G" : src == SRC_METEO ? "Open-Meteo" : "?";
}

/* A zone offset from a source: kept, and applied while the zone is automatic */
void tz_take(int off, uint8_t src)
{
    if (abs(off) > 14 * 3600 || off % 900) {
        return;
    }
    const bool changed = off != s_tz_off || s_tz_src == SRC_NONE;
    if (!changed && src == s_tz_src) {
        return;
    }
    s_tz_off = off;
    s_tz_src = src;
    tz_save(off, src);
    if (changed && s_tz_auto) {
        phone_tz_apply_offset(off);
        char t[16];
        offset_text(off, t, sizeof(t));
        ESP_LOGI(TAG, "tz auto %s (%s)", t, src_name(src));
    }
}

/* Weather location (degrees x 10000) as text, without float formatting */
void coord_text(int32_t v, char *out, size_t len)
{
    const int32_t a = v < 0 ? -v : v;
    snprintf(out, len, "%s%ld.%04ld", v < 0 ? "-" : "", static_cast<long>(a / 10000), static_cast<long>(a % 10000));
}

/* Zone of the Weather location from Open-Meteo, when no NITZ came in the last day. Timer task (internal stack:
 * NVS): false when there is nothing to ask, else the URL is in s_meteo_url */
bool meteo_prepare()
{
    const int64_t nitz = s_nitz_us;
    if (!s_tz_auto || (nitz && esp_timer_get_time() - nitz < DAY_US) || !network_up()) {
        return false;
    }
    nvs_handle_t h;
    int32_t lat = 0, lon = 0, acc = 0;
    bool have = false;
    if (nvs_open("weather", NVS_READONLY, &h) == ESP_OK) {
        have = nvs_get_i32(h, "here_lat", &lat) == ESP_OK && nvs_get_i32(h, "here_lon", &lon) == ESP_OK &&
               nvs_get_i32(h, "here_acc", &acc) == ESP_OK && acc != 0;
        nvs_close(h);
    }
    if (!have) {
        ESP_LOGD(TAG, "tz auto: no Weather location");
        return false;
    }
    char la[16], lo[16];
    coord_text(lat, la, sizeof(la));
    coord_text(lon, lo, sizeof(lo));
    snprintf(s_meteo_url, sizeof(s_meteo_url),
             "https://api.open-meteo.com/v1/forecast?latitude=%s&longitude=%s&timezone=auto&forecast_days=1", la, lo);
    return true;
}

/* The HTTPS request, in a task with a PSRAM stack: no flash or NVS here. The offset is put in use by s_meteo_take. */
void meteo_fetch()
{
    esp_http_client_config_t cfg = {};
    cfg.url = s_meteo_url;
    cfg.timeout_ms = 10000;
    cfg.buffer_size_tx = 1024;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.user_agent = "KSDIY-Phone (clock)";
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return;
    }
    char body[768];
    int got = 0, status = -1;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        int n;
        while (got < static_cast<int>(sizeof(body)) - 1 &&
               (n = esp_http_client_read(c, body + got, sizeof(body) - 1 - got)) > 0) {
            got += n;
        }
        status = esp_http_client_get_status_code(c);
    }
    esp_http_client_cleanup(c);
    body[got] = '\0';
    const char *p = status == 200 ? strstr(body, "\"utc_offset_seconds\":") : nullptr;
    if (!p) {
        ESP_LOGW(TAG, "tz auto: Open-Meteo answered %d", status);
        return;
    }
    s_meteo_off = atoi(p + strlen("\"utc_offset_seconds\":"));
    esp_timer_start_once(s_meteo_take, 0);
}

void meteo_task(void *)
{
    meteo_fetch();
    esp_timer_stop(s_meteo_timer);
    esp_timer_start_once(s_meteo_timer, DAY_US);
    s_meteo_busy = false;
    vTaskDeleteWithCaps(nullptr);
}

void meteo_later(int64_t us)
{
    esp_timer_stop(s_meteo_timer);
    esp_timer_start_once(s_meteo_timer, us);
}

} // namespace

extern "C" void phone_clock_init(void)
{
    if (s_mtx) {
        return;
    }
    s_mtx = xSemaphoreCreateMutex();
    const esp_timer_create_args_t args = {
        .callback = [](void *) {
            if (!s_auto) {
                Lock l;
                sntp_stop_locked();
            }
        },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_stop",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&args, &s_stop_timer);
    const esp_timer_create_args_t meteo = {
        .callback = [](void *) {
            if (s_meteo_busy.exchange(true)) {
                return;
            }
            if (!meteo_prepare()) {
                s_meteo_busy = false;
                meteo_later(DAY_US);
                return;
            }
            /* TLS needs ~8 KB of stack for a few seconds: PSRAM, so internal (DMA) RAM is not cut up meanwhile */
            if (xTaskCreatePinnedToCoreWithCaps(meteo_task, "clock_tz", 8192, nullptr, 1, nullptr, tskNO_AFFINITY,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
                ESP_LOGW(TAG, "tz auto: no RAM for the request");
                s_meteo_busy = false;
            }
        },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_tz",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&meteo, &s_meteo_timer);
    const esp_timer_create_args_t take = {
        .callback = [](void *) {
            tz_take(s_meteo_off, SRC_METEO);
        },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_tz_take",
        .skip_unhandled_events = false,
    };
    esp_timer_create(&take, &s_meteo_take);
    s_tz_auto = phone_pref_get("tz_auto", 1) != 0;
    tz_load();
    if (s_tz_auto && s_tz_src != SRC_NONE) {
        phone_tz_apply_offset(s_tz_off);    /* over the zone of the list, applied by phone_locale_init */
    }
    s_auto = phone_pref_get("time_auto", 1) != 0;
    s_12h = phone_pref_get("clock_12h", 0) != 0;
}

extern "C" void phone_clock_net_up(void)
{
    if (s_auto) {
        sntp_begin();
    }
    if (s_tz_auto && !esp_timer_is_active(s_meteo_timer) && !s_meteo_busy) {
        esp_timer_start_once(s_meteo_timer, METEO_WAIT_US);
    }
}

extern "C" bool phone_clock_tz_auto(void)
{
    return s_tz_auto;
}

extern "C" void phone_clock_set_tz_auto(bool on)
{
    if (s_tz_auto == on) {
        return;
    }
    s_tz_auto = on;
    phone_pref_set("tz_auto", on ? 1 : 0);
    if (!on) {
        phone_tz_apply_manual();
        return;
    }
    if (s_tz_src != SRC_NONE) {
        phone_tz_apply_offset(s_tz_off);
        char t[16];
        offset_text(s_tz_off, t, sizeof(t));
        ESP_LOGI(TAG, "tz auto %s (%s)", t, src_name(s_tz_src));
    }
    if (!s_meteo_busy) {
        meteo_later(1000000);       /* refreshed from Open-Meteo unless NITZ came today */
    }
}

extern "C" void phone_clock_tz_from_network(int offset_s)
{
    s_nitz_us = esp_timer_get_time();
    tz_take(offset_s, SRC_4G);
}

extern "C" void phone_clock_tz_label(char *buf, size_t len)
{
    if (!buf || !len) {
        return;
    }
    char t[16];
    if (s_tz_src != SRC_NONE) {
        offset_text(s_tz_off, t, sizeof(t));
        snprintf(buf, len, "%s (%s)", t, src_name(s_tz_src));
        return;
    }
    /* none yet: the offset in use */
    const time_t now = time(nullptr);
    struct tm g;
    gmtime_r(&now, &g);
    g.tm_isdst = -1;
    offset_text(static_cast<int>(now - mktime(&g)), t, sizeof(t));
    snprintf(buf, len, "%s (%s)", t, phone_tr("chưa xác định", "unknown"));
}

extern "C" bool phone_clock_auto(void)
{
    return s_auto;
}

extern "C" void phone_clock_set_auto(bool on)
{
    if (s_auto == on) {
        return;
    }
    s_auto = on;
    phone_pref_set("time_auto", on ? 1 : 0);
    if (on) {
        if (network_up()) {
            s_syncing = true;
            sntp_begin();
        }
    } else {
        Lock l;
        sntp_stop_locked();
        s_syncing = false;
    }
}

extern "C" bool phone_clock_set_manual(int y, int mo, int d, int h, int mi)
{
    if (s_auto || !phone_clock_valid_date(y, mo, d) || h < 0 || h > 23 || mi < 0 || mi > 59) {
        return false;
    }
    struct tm tm = {};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_isdst = -1;
    const time_t t = mktime(&tm);      // local time, in the zone in use
    if (t == static_cast<time_t>(-1)) {
        return false;
    }
    const struct timeval tv = {.tv_sec = t, .tv_usec = 0};
    settimeofday(&tv, nullptr);
    ESP_LOGI(TAG, "manual set");
    return true;
}

extern "C" bool phone_clock_sync_now(void)
{
    if (!network_up()) {
        ESP_LOGW(TAG, "sync without network");
        return false;
    }
    s_syncing = true;
    sntp_begin();
    return true;
}

extern "C" bool phone_clock_syncing(void)
{
    return s_syncing;
}

extern "C" time_t phone_clock_last_sync(void)
{
    return s_last_sync;
}

extern "C" bool phone_clock_synced(void)
{
    return s_synced;
}

extern "C" bool phone_clock_is_12h(void)
{
    return s_12h;
}

extern "C" void phone_clock_set_12h(bool on)
{
    s_12h = on;
    phone_pref_set("clock_12h", on ? 1 : 0);
}

extern "C" void phone_clock_hhmm(const struct tm *tm, char *buf, size_t len)
{
    if (!tm || !buf || !len) {
        return;
    }
    if (s_12h) {
        bool pm = false;
        const int h = phone_clock_to_12h(tm->tm_hour, &pm);
        snprintf(buf, len, "%d:%02d %s", h, tm->tm_min, pm ? "PM" : "AM");
    } else {
        snprintf(buf, len, "%02d:%02d", tm->tm_hour, tm->tm_min);
    }
}
