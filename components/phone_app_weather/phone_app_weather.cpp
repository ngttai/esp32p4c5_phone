/*
 * Weather app: current conditions, details, the next 24 hours and a 7-day forecast for a city picked from a
 * list (a text file on the card, phone_weather_cities.h; more are found by address or name on OpenStreetMap's
 * Nominatim through phone_place, or typed as "lat, lon"), or for the current location.
 *
 * Data comes from the open-meteo.com forecast API (HTTPS, no key). The current location comes from
 * beaconDB (an open location service, API of the former Mozilla Location Service): the nearby Wi-Fi
 * networks when it knows them, else the IP address, which it falls back to by itself. Its name comes
 * from Nominatim (ward, city) when Wi-Fi located it within 2 km, else from BigDataCloud's free reverse
 * geocoding for client apps (city, province; no key). The request runs in a short
 * task that never touches the UI: it fills a result that the LVGL timer picks up.
 * The air quality (air-quality-api.open-meteo.com) is only asked when its tile is touched, in a task of its own.
 * Weather icons: Meteocons by Bas Milius (MIT, meteocons/LICENSE), made into C arrays by tools/gen_meteocons.py.
 * Behind the page a short loop of the sky in this weather plays when the card has it
 * (phone_weather_bg.cpp); the cards are see-through then.
 */
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "phone_clock.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/semphr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "esp_brookesia.hpp"
#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "ph.weather"
#include "esp_lib_utils.h"
#include "phone_ui.h"
#include "phone_fonts.h"
#include "phone_locale.h"
#include "phone_net.h"
#include "phone_place.h"
#include "esp_attr.h"
#include "nvs.h"
#include "phone_keyboard.h"
#include "phone_paths.h"
#include "phone_storage.h"
#include "phone_weather_bg.h"
#include "phone_weather_cities.h"
#include "phone_app_weather.hpp"
#include "meteocons.h"

#define APP_NAME "Thời tiết"

extern "C" const lv_image_dsc_t phone_weather_icon;

using namespace esp_brookesia::systems;

namespace {

#define T(vi, en) phone_tr(vi, en)

const char *TAG = "ph.weather";

constexpr int DAYS = 7;
constexpr int HOURS = 24;
constexpr int REFRESH_S = 15 * 60;          // data older than this is fetched again when the app is shown
constexpr int AQI_REFRESH_S = 60 * 60;      // the air quality is asked again (on a touch) after this
constexpr size_t BODY_MAX = 16 * 1024;      // the forecast is about 2.3 KB (24 hours, 7 days), BigDataCloud more; PSRAM
constexpr size_t AQI_BODY_MAX = 2048;
constexpr uint32_t FETCH_STACK = 8192;

constexpr uint32_t COLOR_BG = 0x101418;
constexpr uint32_t COLOR_CARD = 0x1E252C;
constexpr uint32_t COLOR_SUB = 0x9AA5B1;
constexpr uint32_t COLOR_ACCENT = 0x2F80ED;
constexpr uint32_t COLOR_RAIN = 0x4DA3FF;
constexpr uint32_t COLOR_COLD = 0x4DA3FF;   // the left end of the temperature bars
constexpr uint32_t COLOR_WARM = 0xFFC83D;   // the right end
constexpr lv_opa_t TRACK_OPA = LV_OPA_20;   // the white track of a bar: seen on the solid and the see-through card

const char *const DASH = "\xE2\x80\x93";     // "–": a value the API did not give (the phone fonts have it)
constexpr lv_opa_t CARD_OPA_ON_BG = 115;         // black cards over the moving background (45 %)
constexpr uint32_t COLOR_SUB_ON_BG = 0xE2E8F0;   // grey text is lost on a bright sky: near white there
constexpr lv_opa_t SUB_OPA_ON_BG = LV_OPA_80;
constexpr int HEADER_GAP = 10;                  // between the city button, the status text and refresh
constexpr int CITY_LABEL_MAX = 250;             // widest city name in the header button (the arrow is apart), px

/* background loops, PHONE_SD_APPDATA "/weather/<kind>_<day|night>.mjpeg" (tools/weather_bg/gen.py) */
const char *const BG_NAMES[] = {"clear", "partly", "cloudy", "fog", "rain", "storm", "snow"};
/* without its loop on the card: a still gradient in the loop's own colours (mean of its top and bottom rows),
   [kind][night][top, bottom], kinds in BG_NAMES order */
const uint32_t BG_GRAD[][2][2] = {
    {{0x4E7BB1, 0x405F7C}, {0x0E1A3A, 0x121F38}},
    {{0x597494, 0x374D5F}, {0x132042, 0x14203A}},
    {{0x697179, 0x383F41}, {0x2B3344, 0x1D2330}},
    {{0x6A6F77, 0x4A4C4F}, {0x29313A, 0x343B42}},
    {{0x656F7E, 0x4A515E}, {0x1E2633, 0x18202D}},
    {{0x49525D, 0x30323C}, {0x19202A, 0x131923}},
    {{0x6C767E, 0x454B50}, {0x26344A, 0x1B293B}},
};

/* What is shown: the current location, or a city (phone_weather_cities.h). Kept by name and coordinates in
   NVS ("weather" / "city": "@here" or "Name;lat;lon"), so editing the list does not change it. */
struct Place {
    bool here;
    WxCity c;               // when not here
};
constexpr int CITY_DEFAULT = 1;             // TP. Hồ Chí Minh in the built-in list
constexpr int OLD_CITY_HERE = 14;           // "wx_city" before the list moved to the card: 0..13, 14 here
constexpr const char *NVS_NS = "weather";

bool same_place(const Place &a, const Place &b)
{
    return a.here == b.here && (a.here || (strcmp(a.c.lat, b.c.lat) == 0 && strcmp(a.c.lon, b.c.lon) == 0));
}

constexpr uint32_t COLOR_DANGER = 0xD64545;
constexpr uint32_t DELETE_ARMED_MS = 3000;  // a long press arms the delete; a tap within this deletes
constexpr int NAV_STRIP_H = 36;             // the swipe-up strip at the bottom (see the guard in build_ui)

constexpr int SCAN_MAX = 20;                // strongest networks sent to beaconDB
constexpr int SCAN_WAIT_MS = 20000;         // a full scan of 2.4 and 5 GHz took 10 s on the board with the defaults

/* The current location: degrees x 10000, kept in the preferences so a failed lookup uses the last one */
struct Here {
    int lat, lon;
    int accuracy;           // m
    bool by_wifi;           // false: from the IP address
    bool valid;
    char city[64];          // empty: not known (not kept across a restart); the ward when named by OpenStreetMap
    char region[64];        // province; the city when named by OpenStreetMap
    bool osm;               // named by OpenStreetMap (Nominatim), else by BigDataCloud
};
Here s_here;                // written by the fetch task while F_BUSY

enum Kind { K_CLEAR, K_PARTLY, K_CLOUDY, K_FOG, K_RAIN, K_STORM, K_SNOW };

struct Day {
    char date[11];          // YYYY-MM-DD
    int code;               // WMO, -1 unknown
    int tmin, tmax;
    int rain;               // probability of precipitation, %, -1 unknown
};

struct Hour {
    int8_t hour;            // 0..23, local time of the place
    bool is_day;
    int16_t temp;
    int16_t code;
    int16_t rain;           // probability of precipitation, %, -1 unknown
};

struct Weather {
    Place place;
    char lat[12], lon[12];  // where it was asked (the current location moves): the air quality is asked there
    int temp, feels, humidity, wind, code;
    bool is_day;
    /* details: NAN (or -1 for the integers) when the API did not give them */
    double uv, pressure, visibility, dew, precip;
    int wind_dir, cloud;    // degrees the wind comes from; cloud cover %
    int hours;
    Hour hour[HOURS];
    int days;
    Day day[DAYS];
    time_t fetched;
};

enum Fetch { F_IDLE, F_BUSY, F_DONE, F_FAILED };

lv_obj_t *s_root;
lv_obj_t *s_city_btn;
lv_obj_t *s_updated;
char s_status[48];          // the status text, and a shorter one when it does not fit ("" none)
char s_status_short[16];
lv_obj_t *s_place;          // under the header: city and province of the current location
lv_obj_t *s_content;
lv_obj_t *s_cities;         // city picker page
lv_obj_t *s_bg;             // the moving background, behind everything
lv_style_t s_card;          // the cards: solid, or see-through over the background
lv_style_t s_sub;           // secondary text: grey, or near white over the background
lv_obj_t *s_refresh;
Place s_city;
Weather s_wx;               // shown data
bool s_have_wx;
Weather s_new;              // written by the fetch task while F_BUSY
std::atomic<int> s_fetch{F_IDLE};
Place s_fetch_city;
bool s_wait_net;            // offline at the last try: fetch as soon as the network is up
int s_del_idx = -1;         // the city whose delete is armed (long press), until s_del_until
uint32_t s_del_until;

/* Air quality: asked only when its tile is touched, kept AQI_REFRESH_S for the same place */
struct Aqi {
    Place place;
    char lat[12], lon[12];  // where it was asked
    int aqi;                // US AQI, -1 unknown
    double pm25, pm10;      // µg/m³, NAN unknown
    time_t fetched;
};
Aqi s_aqi;                  // shown
bool s_have_aqi;
bool s_aqi_failed;          // the last request failed: the tile says so
Aqi s_aqi_new;              // written by aqi_task while busy
std::atomic<int> s_aqi_fetch{F_IDLE};
lv_obj_t *s_aqi_box;        // the tile while it exists
lv_obj_t *s_aqi_val;
lv_obj_t *s_aqi_sub;

lv_point_precise_t s_arrow[5];      // the wind arrow (lv_line keeps the address)

/* place search (Nominatim, phone_place): F_BUSY from the request to the answer, taken by on_timer */
lv_obj_t *s_search;         // search page, over the picker
lv_obj_t *s_search_ta;
lv_obj_t *s_search_kb;
lv_obj_t *s_search_list;
EXT_RAM_BSS_ATTR phone_place_t s_hits[PHONE_PLACE_RESULTS];    // about 2 KB: PSRAM (internal RAM is tight)
int s_hit_count;
int s_hit_status;           // HTTP status of the last search, 0 without an answer
std::atomic<int> s_searching{F_IDLE};

Kind code_kind(int code)
{
    if (code < 0) {
        return K_CLOUDY;    // not known: a neutral sky
    }
    if (code == 0 || code == 1) {
        return K_CLEAR;
    }
    if (code == 2) {
        return K_PARTLY;
    }
    if (code == 3) {
        return K_CLOUDY;
    }
    if (code == 45 || code == 48) {
        return K_FOG;
    }
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
        return K_SNOW;
    }
    if (code >= 95) {
        return K_STORM;
    }
    return K_RAIN;          // drizzle, rain, showers
}

/* WMO weather interpretation codes, as used by open-meteo */
const char *code_text(int code)
{
    switch (code) {
    case 0:
        return T("Trời quang", "Clear sky");
    case 1:
        return T("Ít mây", "Mainly clear");
    case 2:
        return T("Mây rải rác", "Partly cloudy");
    case 3:
        return T("Nhiều mây", "Overcast");
    case 45:
    case 48:
        return T("Sương mù", "Fog");
    case 51:
    case 53:
    case 55:
    case 56:
    case 57:
        return T("Mưa phùn", "Drizzle");
    case 61:
        return T("Mưa nhỏ", "Light rain");
    case 63:
        return T("Mưa vừa", "Rain");
    case 65:
    case 66:
    case 67:
        return T("Mưa to", "Heavy rain");
    case 71:
    case 73:
    case 75:
    case 77:
    case 85:
    case 86:
        return T("Tuyết", "Snow");
    case 80:
    case 81:
        return T("Mưa rào", "Showers");
    case 82:
        return T("Mưa rào to", "Heavy showers");
    case 95:
    case 96:
    case 99:
        return T("Dông", "Thunderstorm");
    default:
        return T("Không rõ", "Unknown");
    }
}

/* Meteocons icon of a WMO code; day or night where the icon has both */
meteo_icon_t meteo_icon(int code, bool day)
{
    switch (code) {
    case 0:
        return day ? METEO_CLEAR_DAY : METEO_CLEAR_NIGHT;
    case 1:
        return day ? METEO_MOSTLY_CLEAR_DAY : METEO_MOSTLY_CLEAR_NIGHT;
    case 2:
        return day ? METEO_PARTLY_CLOUDY_DAY : METEO_PARTLY_CLOUDY_NIGHT;
    case 3:
        return METEO_OVERCAST;
    case 45:
    case 48:
        return METEO_FOG;
    case 51:
    case 53:
        return METEO_DRIZZLE;
    case 55:
        return METEO_EXTREME_DRIZZLE;
    case 56:
    case 57:
    case 66:
    case 67:
        return METEO_SLEET;
    case 61:
    case 63:
        return METEO_RAIN;
    case 65:
    case 82:
        return METEO_EXTREME_RAIN;
    case 71:
    case 73:
    case 77:
        return METEO_SNOW;
    case 75:
        return METEO_EXTREME_SNOW;
    case 80:
    case 81:
        return day ? METEO_PARTLY_CLOUDY_DAY_RAIN : METEO_PARTLY_CLOUDY_NIGHT_RAIN;
    case 85:
    case 86:
        return day ? METEO_PARTLY_CLOUDY_DAY_SNOW : METEO_PARTLY_CLOUDY_NIGHT_SNOW;
    case 95:
        return day ? METEO_THUNDERSTORMS_DAY_RAIN : METEO_THUNDERSTORMS_NIGHT_RAIN;
    case 96:
    case 99:
        return day ? METEO_THUNDERSTORMS_DAY_HAIL : METEO_THUNDERSTORMS_NIGHT_HAIL;
    default:
        return METEO_NOT_AVAILABLE;
    }
}

/* s x s icon (120 or 56); the parent lays it out */
lv_obj_t *make_icon(lv_obj_t *parent, int code, bool is_day, int s)
{
    lv_obj_t *img = lv_image_create(parent);
    const meteo_icon_t i = meteo_icon(code, is_day);
    lv_image_set_src(img, s >= 120 ? &meteocons_120[i] : &meteocons_56[i]);
    lv_obj_remove_flag(img, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    return img;
}

/* ---- data ---- */

int json_int(const cJSON *obj, const char *key, int def = 0)
{
    const cJSON *v = cJSON_GetObjectItem(obj, key);
    return cJSON_IsNumber(v) ? static_cast<int>(lround(v->valuedouble)) : def;
}

int json_at(const cJSON *arr, int i, int def = 0)
{
    const cJSON *v = cJSON_GetArrayItem(arr, i);
    return cJSON_IsNumber(v) ? static_cast<int>(lround(v->valuedouble)) : def;
}

double json_num(const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItem(obj, key);
    return cJSON_IsNumber(v) ? v->valuedouble : NAN;
}

bool parse(const char *body, Weather &wx)
{
    cJSON *root = cJSON_Parse(body);
    const cJSON *cur = cJSON_GetObjectItem(root, "current");
    const cJSON *daily = cJSON_GetObjectItem(root, "daily");
    const cJSON *times = cJSON_GetObjectItem(daily, "time");
    const bool ok = cJSON_IsObject(cur) && cJSON_IsArray(times);
    if (ok) {
        wx.temp = json_int(cur, "temperature_2m");
        wx.feels = json_int(cur, "apparent_temperature");
        wx.humidity = json_int(cur, "relative_humidity_2m");
        wx.wind = json_int(cur, "wind_speed_10m");
        wx.code = json_int(cur, "weather_code", -1);
        wx.is_day = json_int(cur, "is_day", 1) != 0;
        wx.uv = json_num(cur, "uv_index");
        wx.pressure = json_num(cur, "pressure_msl");
        wx.visibility = json_num(cur, "visibility");
        wx.dew = json_num(cur, "dew_point_2m");
        wx.precip = json_num(cur, "precipitation");
        wx.wind_dir = json_int(cur, "wind_direction_10m", -1);
        wx.cloud = json_int(cur, "cloud_cover", -1);

        const cJSON *codes = cJSON_GetObjectItem(daily, "weather_code");
        const cJSON *tmax = cJSON_GetObjectItem(daily, "temperature_2m_max");
        const cJSON *tmin = cJSON_GetObjectItem(daily, "temperature_2m_min");
        const cJSON *rain = cJSON_GetObjectItem(daily, "precipitation_probability_max");
        wx.days = cJSON_GetArraySize(times) < DAYS ? cJSON_GetArraySize(times) : DAYS;
        for (int i = 0; i < wx.days; i++) {
            const cJSON *t = cJSON_GetArrayItem(times, i);
            strlcpy(wx.day[i].date, cJSON_IsString(t) ? t->valuestring : "", sizeof(wx.day[i].date));
            wx.day[i].code = json_at(codes, i, -1);
            wx.day[i].tmax = json_at(tmax, i);
            wx.day[i].tmin = json_at(tmin, i);
            wx.day[i].rain = json_at(rain, i, -1);     /* null for days some models do not cover */
        }

        /* the next 24 hours, from the current hour: time is "YYYY-MM-DDTHH:MM" in the time zone of the place */
        const cJSON *hourly = cJSON_GetObjectItem(root, "hourly");
        const cJSON *htimes = cJSON_GetObjectItem(hourly, "time");
        const cJSON *htemp = cJSON_GetObjectItem(hourly, "temperature_2m");
        const cJSON *hcode = cJSON_GetObjectItem(hourly, "weather_code");
        const cJSON *hrain = cJSON_GetObjectItem(hourly, "precipitation_probability");
        const cJSON *hday = cJSON_GetObjectItem(hourly, "is_day");
        const int nh = cJSON_IsArray(htimes) ? cJSON_GetArraySize(htimes) : 0;
        wx.hours = 0;
        for (int i = 0; i < nh && wx.hours < HOURS; i++) {
            const cJSON *t = cJSON_GetArrayItem(htimes, i);
            if (!cJSON_IsString(t) || strlen(t->valuestring) < 13) {
                continue;
            }
            Hour &h = wx.hour[wx.hours++];
            h.hour = static_cast<int8_t>(atoi(t->valuestring + 11) % 24);
            h.temp = static_cast<int16_t>(json_at(htemp, i));
            h.code = static_cast<int16_t>(json_at(hcode, i, -1));
            h.rain = static_cast<int16_t>(json_at(hrain, i, -1));
            h.is_day = json_at(hday, i, 1) != 0;
        }
    }
    cJSON_Delete(root);
    return ok;
}

/* Degrees x 10000 as text, without float formatting */
void coord_text(int v, char *out, size_t len)
{
    wx_coord_text(v, out, len);
}

/* beaconDB asks clients to identify themselves: "KSDIY-Phone/<version> (weather)" */
const char *user_agent()
{
    static char ua[64];
    if (!ua[0]) {
        snprintf(ua, sizeof(ua), "KSDIY-Phone/%s (weather)", esp_app_get_description()->version);
    }
    return ua;
}

/* A buffer for an answer: in PSRAM, the internal RAM is kept for the rest */
char *body_alloc(size_t size)
{
    char *p = static_cast<char *>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM));
    return p ? p : static_cast<char *>(malloc(size));
}

/* Body of an HTTPS request into body (max bytes with the closing 0), returns the HTTP status or -1 */
int http_request(const char *url, const char *post, char *body, size_t max = BODY_MAX)
{
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 10000;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 1024;      /* the request line alone is over 300 bytes: the default 512 is too small */
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.user_agent = user_agent();
    cfg.method = post ? HTTP_METHOD_POST : HTTP_METHOD_GET;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return -1;
    }
    const int post_len = post ? strlen(post) : 0;
    if (post) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
    }
    int status = -1;
    esp_err_t err = esp_http_client_open(client, post_len);
    if (err == ESP_OK && post && esp_http_client_write(client, post, post_len) != post_len) {
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(client);
        size_t len = 0;
        int n;
        while (len < max - 1 && (n = esp_http_client_read(client, body + len, max - 1 - len)) > 0) {
            len += n;
        }
        body[len] = '\0';
        status = esp_http_client_get_status_code(client);
        if (len >= max - 1) {
            ESP_LOGW(TAG, "answer cut at %u bytes", static_cast<unsigned>(len));
        }
    } else {
        ESP_LOGW(TAG, "request failed: %s", esp_err_to_name(err));
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return status;
}

SemaphoreHandle_t s_scan_sem;

void on_scan_done(void *, esp_event_base_t, int32_t, void *)
{
    xSemaphoreGive(s_scan_sem);
}

/* Nearby networks as beaconDB wants them, the strongest SCAN_MAX. Hidden networks and those whose name
 * ends in "_nomap" (their owners opted out of location services) are left out. No scan when Wi-Fi is off
 * (4G only) or busy: beaconDB then uses the IP address. */
cJSON *scan_networks()
{
    cJSON *list = cJSON_CreateArray();
    if (!phone_net_radio_on()) {
        return list;
    }
    if (!s_scan_sem) {
        s_scan_sem = xSemaphoreCreateBinary();
    }
    xSemaphoreTake(s_scan_sem, 0);
    esp_event_handler_instance_t h = nullptr;
    esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, on_scan_done, nullptr, &h);
    /* shorter dwell per channel than the default (120 ms): about 40 channels on the C5 */
    wifi_scan_config_t sc = {};
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    sc.scan_time.active.min = 30;
    sc.scan_time.active.max = 80;
    const esp_err_t err = esp_wifi_scan_start(&sc, false);
    const bool done = err == ESP_OK && xSemaphoreTake(s_scan_sem, pdMS_TO_TICKS(SCAN_WAIT_MS)) == pdTRUE;
    esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, h);
    uint16_t n = 0;
    if (done) {
        esp_wifi_scan_get_ap_num(&n);
    } else {
        ESP_LOGW(TAG, "no Wi-Fi scan (%s): location by IP", esp_err_to_name(err == ESP_OK ? ESP_ERR_TIMEOUT : err));
        if (err == ESP_OK) {
            esp_wifi_scan_stop();
        }
    }
    /* fetch every record (the C5 frees its list on this call); they come strongest first */
    auto *aps = n ? static_cast<wifi_ap_record_t *>(calloc(n, sizeof(wifi_ap_record_t))) : nullptr;
    if (aps && esp_wifi_scan_get_ap_records(&n, aps) == ESP_OK) {
        int used = 0;
        for (int i = 0; i < n && used < SCAN_MAX; i++) {
            const char *ssid = reinterpret_cast<const char *>(aps[i].ssid);
            const size_t sl = strlen(ssid);
            if (sl == 0 || (sl >= 6 && strcmp(ssid + sl - 6, "_nomap") == 0)) {
                continue;
            }
            char mac[18];
            snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", aps[i].bssid[0], aps[i].bssid[1],
                     aps[i].bssid[2], aps[i].bssid[3], aps[i].bssid[4], aps[i].bssid[5]);
            cJSON *ap = cJSON_CreateObject();
            cJSON_AddStringToObject(ap, "macAddress", mac);
            cJSON_AddNumberToObject(ap, "signalStrength", aps[i].rssi);
            cJSON_AddNumberToObject(ap, "channel", aps[i].primary);
            cJSON_AddItemToArray(list, ap);
            used++;
        }
    }
    free(aps);
    return list;
}

constexpr int WARD_ACCURACY_M = 2000;       // a location this good (by Wi-Fi) is named down to its ward

/* First of `keys` in the address object of Nominatim, other than `skip` */
const char *addr_pick(const cJSON *addr, const char *const *keys, const char *skip)
{
    for (; *keys; keys++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(addr, *keys);
        if (cJSON_IsString(v) && v->valuestring[0] && (!skip || strcmp(v->valuestring, skip) != 0)) {
            return v->valuestring;
        }
    }
    return nullptr;
}

/* Ward and city of s_here from OpenStreetMap (nominatim.openstreetmap.org/reverse, the position is sent there) */
bool name_place_osm()
{
    char lat[16], lon[16], path[200];
    coord_text(s_here.lat, lat, sizeof(lat));
    coord_text(s_here.lon, lon, sizeof(lon));
    snprintf(path, sizeof(path), "/reverse?format=jsonv2&lat=%s&lon=%s&zoom=16&addressdetails=1&accept-language=%s",
             lat, lon, phone_place_lang());
    char *body = body_alloc(4096);
    const int status = body ? phone_place_get(path, body, 4096) : -1;
    cJSON *root = status == 200 ? cJSON_Parse(body) : nullptr;
    const cJSON *addr = cJSON_GetObjectItemCaseSensitive(root, "address");
    static const char *const local[] = {"suburb", "quarter", "city_district", "district", "town", "village", nullptr};
    static const char *const city[] = {"city", "province", "state", nullptr};
    static const char *const region[] = {"province", "state", nullptr};
    const char *l = addr_pick(addr, local, nullptr);
    const char *c = addr_pick(addr, city, nullptr);
    if (c && l && strcmp(c, l) == 0) {
        c = addr_pick(addr, region, l);     /* the town is the city: its province */
    }
    const bool ok = l || c;
    if (ok) {
        strlcpy(s_here.city, l ? l : c, sizeof(s_here.city));
        strlcpy(s_here.region, l && c ? c : "", sizeof(s_here.region));
        s_here.osm = true;
    } else {
        ESP_LOGW(TAG, "no OpenStreetMap place name: HTTP %d", status);
    }
    cJSON_Delete(root);
    free(body);
    return ok;
}

/* Name of s_here: its ward and city (OpenStreetMap) when located by Wi-Fi within WARD_ACCURACY_M, else (or when
 * that fails) its city and province from BigDataCloud; left empty when the lookups fail */
void name_place(char *body)
{
    static int s_named_lat, s_named_lon;    /* where the ward name was asked: not asked again within ~200 m */
    const bool ward = s_here.by_wifi && s_here.accuracy > 0 && s_here.accuracy <= WARD_ACCURACY_M;
    if (ward && s_here.osm && s_here.city[0] && abs(s_here.lat - s_named_lat) < 20 && abs(s_here.lon - s_named_lon) < 20) {
        return;
    }
    s_here.city[0] = s_here.region[0] = '\0';
    s_here.osm = false;
    if (ward && name_place_osm()) {
        s_named_lat = s_here.lat;
        s_named_lon = s_here.lon;
        return;
    }
    char lat[16], lon[16], url[200];
    coord_text(s_here.lat, lat, sizeof(lat));
    coord_text(s_here.lon, lon, sizeof(lon));
    snprintf(url, sizeof(url), "https://api.bigdatacloud.net/data/reverse-geocode-client?latitude=%s&longitude=%s"
             "&localityLanguage=%s", lat, lon, phone_lang_get() == PHONE_LANG_VI ? "vi" : "en");
    const int status = http_request(url, nullptr, body);
    cJSON *root = status == 200 ? cJSON_Parse(body) : nullptr;
    const cJSON *city = cJSON_GetObjectItem(root, "city");
    if (!cJSON_IsString(city) || !city->valuestring[0]) {
        city = cJSON_GetObjectItem(root, "locality");
    }
    const cJSON *region = cJSON_GetObjectItem(root, "principalSubdivision");
    if (cJSON_IsString(city)) {
        strlcpy(s_here.city, city->valuestring, sizeof(s_here.city));
    }
    if (cJSON_IsString(region) && strcmp(region->valuestring, s_here.city) != 0) {
        strlcpy(s_here.region, region->valuestring, sizeof(s_here.region));
    }
    if (!s_here.city[0]) {
        ESP_LOGW(TAG, "no place name: HTTP %d", status);
    }
    cJSON_Delete(root);
}

/* The current location into s_here; false keeps the last one */
bool locate(char *body)
{
    cJSON *req = cJSON_CreateObject();
    cJSON_AddBoolToObject(req, "considerIp", true);
    cJSON *aps = scan_networks();
    const int sent = cJSON_GetArraySize(aps);
    cJSON_AddItemToObject(req, "wifiAccessPoints", aps);
    char *post = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    const int status = post ? http_request("https://api.beacondb.net/v1/geolocate", post, body) : -1;
    cJSON_free(post);
    cJSON *root = status == 200 ? cJSON_Parse(body) : nullptr;
    const cJSON *loc = cJSON_GetObjectItem(root, "location");
    const cJSON *lat = cJSON_GetObjectItem(loc, "lat");
    const cJSON *lng = cJSON_GetObjectItem(loc, "lng");
    const bool ok = cJSON_IsNumber(lat) && cJSON_IsNumber(lng);
    if (ok) {
        s_here.lat = static_cast<int>(lround(lat->valuedouble * 10000));
        s_here.lon = static_cast<int>(lround(lng->valuedouble * 10000));
        s_here.accuracy = json_int(root, "accuracy");
        s_here.by_wifi = !cJSON_IsString(cJSON_GetObjectItem(root, "fallback"));     /* "ipf": by IP */
        s_here.valid = true;
        /* no coordinates in the log */
        ESP_LOGI(TAG, "location: %d networks sent, %s, accuracy %d m", sent, s_here.by_wifi ? "by Wi-Fi" : "by IP",
                 s_here.accuracy);
    } else {
        ESP_LOGW(TAG, "no location: HTTP %d, %d networks sent", status, sent);
    }
    cJSON_Delete(root);
    if (ok) {
        name_place(body);
    }
    return ok;
}

void fetch_task(void *)
{
    char *body = body_alloc(BODY_MAX);
    bool ok = false;
    char lat[16], lon[16];
    if (body && s_fetch_city.here) {
        locate(body);           /* on failure the last known location is used */
        coord_text(s_here.lat, lat, sizeof(lat));
        coord_text(s_here.lon, lon, sizeof(lon));
    } else {
        strlcpy(lat, s_fetch_city.c.lat, sizeof(lat));
        strlcpy(lon, s_fetch_city.c.lon, sizeof(lon));
    }
    if (body && (!s_fetch_city.here || s_here.valid)) {
        char url[640];
        snprintf(url, sizeof(url),
                 "https://api.open-meteo.com/v1/forecast?latitude=%s&longitude=%s"
                 "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,wind_speed_10m,is_day,"
                 "wind_direction_10m,uv_index,pressure_msl,visibility,dew_point_2m,cloud_cover,precipitation"
                 "&hourly=temperature_2m,weather_code,precipitation_probability,is_day&forecast_hours=%d"
                 "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
                 "&timezone=auto&forecast_days=%d", lat, lon, HOURS, DAYS);
        const int status = http_request(url, nullptr, body);
        s_new = {};
        s_new.place = s_fetch_city;
        strlcpy(s_new.lat, lat, sizeof(s_new.lat));
        strlcpy(s_new.lon, lon, sizeof(s_new.lon));
        ok = status == 200 && parse(body, s_new);
        if (ok) {
            ESP_LOGD(TAG, "forecast: %d hours, %d days", s_new.hours, s_new.days);
        } else {
            ESP_LOGW(TAG, "bad answer: HTTP %d", status);
        }
    }
    free(body);
    s_new.fetched = time(nullptr);
    s_fetch = ok ? F_DONE : F_FAILED;
    vTaskDelete(nullptr);
}

/* The air quality of s_aqi_new's place: US AQI, PM2.5, PM10 */
void aqi_task(void *)
{
    char url[256];
    snprintf(url, sizeof(url),
             "https://air-quality-api.open-meteo.com/v1/air-quality?latitude=%s&longitude=%s"
             "&current=us_aqi,pm2_5,pm10&timezone=auto", s_aqi_new.lat, s_aqi_new.lon);
    bool ok = false;
    char *body = body_alloc(AQI_BODY_MAX);
    if (body) {
        const int status = http_request(url, nullptr, body, AQI_BODY_MAX);
        cJSON *root = status == 200 ? cJSON_Parse(body) : nullptr;
        const cJSON *cur = cJSON_GetObjectItem(root, "current");
        if (cJSON_IsObject(cur)) {
            s_aqi_new.aqi = json_int(cur, "us_aqi", -1);
            s_aqi_new.pm25 = json_num(cur, "pm2_5");
            s_aqi_new.pm10 = json_num(cur, "pm10");
            ok = s_aqi_new.aqi >= 0;
        }
        if (!ok) {
            ESP_LOGW(TAG, "no air quality: HTTP %d", status);
        }
        cJSON_Delete(root);
        free(body);
    }
    s_aqi_new.fetched = time(nullptr);
    s_aqi_fetch = ok ? F_DONE : F_FAILED;
    vTaskDelete(nullptr);
}

/* The name kept for a search result: three levels by the type of the address parts, the result, its ward or
 * district, its city (else province or state): "Võ Văn Hát, Phường Long Trường, Thành phố Hồ Chí Minh". No postal
 * code or country. Without address parts: the first two parts of the full name, without a postal code or the last
 * part (the country). A name too long for the list ends at the last whole part. (From the MetalioClaw4 phone.) */
void place_name(const phone_place_t &r, char *out, size_t len)
{
    char parts[4][96];
    int np = 0;
    if (r.local[0] || r.city[0]) {
        for (const char *x : {r.local, r.city}) {
            if (x[0] && strcmp(x, r.name) != 0 && (np == 0 || strcmp(x, parts[0]) != 0)) {
                strlcpy(parts[np++], x, sizeof(parts[0]));
            }
        }
    } else {
        const char *p = r.area;
        while (*p && np < 4) {
            const size_t n = strcspn(p, ",");
            char part[96];
            snprintf(part, sizeof(part), "%.*s", static_cast<int>(n), p);
            p += n;
            while (*p == ',' || *p == ' ') {
                p++;
            }
            const bool last = !*p;
            const bool postal = part[0] && strspn(part, "0123456789 -") == strlen(part);
            if (part[0] && !postal && !last && strcmp(part, r.name) != 0) {
                strlcpy(parts[np++], part, sizeof(parts[0]));
            }
        }
    }
    strlcpy(out, r.name, len);
    for (int i = 0; i < np && i < 2; i++) {
        const size_t o = strlen(out);
        if (o + 2 + strlen(parts[i]) >= len) {
            break;              /* only whole parts */
        }
        snprintf(out + o, len - o, ", %s", parts[i]);
    }
}

/* Degrees into the text of a city (4 decimals) */
void deg_text(double v, char *out, size_t len)
{
    coord_text(static_cast<int>(lround(v * 10000)), out, len);
}

/* ---- the choice, kept in NVS ---- */

void save_choice()
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    char v[180];            // "Name;lat;lon", the name up to 127 bytes
    if (s_city.here) {
        strcpy(v, "@here");
    } else {
        snprintf(v, sizeof(v), "%s;%s;%s", s_city.c.name, s_city.c.lat, s_city.c.lon);
    }
    nvs_set_str(h, "city", v);
    nvs_commit(h);
    nvs_close(h);
}

void load_choice()
{
    s_city = {};
    char v[180] = "";
    size_t len = sizeof(v);
    nvs_handle_t h;
    bool found = false;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        found = nvs_get_str(h, "city", v, &len) == ESP_OK;
        nvs_close(h);
    }
    int n = 0;
    const WxCity *built_in = wx_cities_built_in(&n);
    if (found && strcmp(v, "@here") == 0) {
        s_city.here = true;
    } else if (!found || !wx_city_parse(v, s_city.c)) {
        /* before: the index in the built-in list, OLD_CITY_HERE for the current location */
        const int old = phone_pref_get("wx_city", CITY_DEFAULT);
        s_city.here = old == OLD_CITY_HERE;
        s_city.c = built_in[old >= 0 && old < n ? old : CITY_DEFAULT];
        save_choice();
    }
}

/* The last location found, so a failed lookup uses it. Degrees x 10000 need 32 bits: phone_pref keeps a byte. */
void save_here()
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_i32(h, "here_lat", s_here.lat);
    nvs_set_i32(h, "here_lon", s_here.lon);
    nvs_set_i32(h, "here_acc", s_here.accuracy * (s_here.by_wifi ? 1 : -1));
    nvs_commit(h);
    nvs_close(h);
}

void load_here()
{
    nvs_handle_t h;
    int32_t lat, lon, acc;
    if (s_here.valid || nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    if (nvs_get_i32(h, "here_lat", &lat) == ESP_OK && nvs_get_i32(h, "here_lon", &lon) == ESP_OK &&
            nvs_get_i32(h, "here_acc", &acc) == ESP_OK && acc != 0) {
        s_here = {static_cast<int>(lat), static_cast<int>(lon), abs(static_cast<int>(acc)), acc > 0, true};
    }
    nvs_close(h);
}

/* ---- UI ---- */

void show_message(const char *text, bool with_retry);
void set_status(const char *text, const char *short_text = "");

void start_fetch()
{
    if (s_fetch == F_BUSY) {
        /* the city changed while a request runs: on_timer asks again for the new one once it ends */
        if (!s_have_wx) {
            show_message(T("Đang tải...", "Loading..."), false);
            set_status(T("Đang cập nhật...", "Updating..."));
        }
        return;
    }
    s_wait_net = false;
    if (!phone_net_online()) {
        s_wait_net = true;
        if (!s_have_wx) {
            show_message(T("Chưa có Internet (Wi-Fi hoặc 4G)", "No Internet (Wi-Fi or 4G)"), true);
        }
        set_status(T("Không có mạng", "Offline"));
        return;
    }
    s_fetch_city = s_city;
    s_fetch = F_BUSY;
    set_status(T("Đang cập nhật...", "Updating..."));
    if (!s_have_wx) {
        show_message(T("Đang tải...", "Loading..."), false);
    }
    if (xTaskCreate(fetch_task, "phone_weather", FETCH_STACK, nullptr, 3, nullptr) != pdPASS) {
        s_fetch = F_FAILED;
    }
}

void on_retry(lv_event_t *)
{
    start_fetch();
}

void show_message(const char *text, bool with_retry)
{
    lv_obj_clean(s_content);
    lv_obj_t *l = lv_label_create(s_content);
    lv_obj_add_style(l, &s_sub, 0);
    lv_obj_set_style_pad_top(l, 120, 0);
    lv_label_set_text(l, text);
    if (with_retry) {
        lv_obj_t *b = lv_button_create(s_content);
        lv_obj_set_style_radius(b, 16, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(COLOR_ACCENT), 0);
        lv_obj_set_style_pad_hor(b, 28, 0);
        lv_obj_set_style_pad_ver(b, 12, 0);
        lv_obj_add_event_cb(b, on_retry, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *t = lv_label_create(b);
        lv_label_set_text(t, T("Thử lại", "Retry"));
    }
}

/* YYYY-MM-DD; false when it is not a date */
bool parse_date(const char *date, int &y, int &m, int &d)
{
    return sscanf(date, "%d-%d-%d", &y, &m, &d) == 3 && m >= 1 && m <= 12 && d >= 1 && d <= 31;
}

/* Day of the week of a YYYY-MM-DD date, 0 = Sunday, -1 not a date */
int weekday(const char *date)
{
    int y = 0, m = 0, d = 0;
    if (!parse_date(date, y, m, d)) {
        return -1;
    }
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3) {
        y -= 1;
    }
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

void card_look(bool over_bg)
{
    lv_style_set_bg_color(&s_card, over_bg ? lv_color_black() : lv_color_hex(COLOR_CARD));
    lv_style_set_bg_opa(&s_card, over_bg ? CARD_OPA_ON_BG : static_cast<lv_opa_t>(LV_OPA_COVER));
    lv_obj_report_style_change(&s_card);
    lv_style_set_text_color(&s_sub, lv_color_hex(over_bg ? COLOR_SUB_ON_BG : COLOR_SUB));
    lv_style_set_text_opa(&s_sub, over_bg ? SUB_OPA_ON_BG : static_cast<lv_opa_t>(LV_OPA_COVER));
    lv_obj_report_style_change(&s_sub);
}

/* The background of the shown weather: its loop, or a still gradient in its colours when the card does not
   have the loop. The page behind (seen before there is any weather) stays the plain dark one. */
void show_bg(const Weather &wx)
{
    const int kind = static_cast<int>(code_kind(wx.code));
    char path[96];
    snprintf(path, sizeof(path), PHONE_SD_APPDATA "/weather/%s_%s.mjpeg", BG_NAMES[kind],
             wx.is_day ? "day" : "night");
    if (!phone_weather_bg_play(s_bg, path)) {
        phone_weather_bg_stop();
    }
    const uint32_t *grad = BG_GRAD[kind][wx.is_day ? 0 : 1];
    lv_obj_set_style_bg_color(s_root, lv_color_hex(grad[0]), 0);
    lv_obj_set_style_bg_grad_color(s_root, lv_color_hex(grad[1]), 0);
    lv_obj_set_style_bg_grad_dir(s_root, LV_GRAD_DIR_VER, 0);
    card_look(true);
}

/* No weather shown yet (another city is loading): the plain dark page, as when the app opens */
void plain_bg()
{
    phone_weather_bg_stop();
    lv_obj_set_style_bg_color(s_root, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_grad_dir(s_root, LV_GRAD_DIR_NONE, 0);
    card_look(false);
}

/* A rounded card that fills the width (solid, or see-through over the background); the caller sets its layout */
lv_obj_t *card(lv_obj_t *parent)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_add_style(c, &s_card, 0);
    lv_obj_set_style_radius(c, 16, 0);
    lv_obj_remove_flag(c, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    return c;
}

/* A section of the page: a small title, then what the caller puts in the returned column */
lv_obj_t *section(const char *title)
{
    lv_obj_t *sec = lv_obj_create(s_content);
    lv_obj_remove_style_all(sec);
    lv_obj_set_size(sec, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(sec, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(sec, 8, 0);
    lv_obj_remove_flag(sec, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_t *l = lv_label_create(sec);
    lv_obj_add_style(l, &s_sub, 0);
    lv_obj_set_style_text_font(l, phone_font_by_size(16), 0);
    lv_obj_set_style_pad_left(l, 4, 0);
    lv_label_set_text(l, title);
    return sec;
}

/* A row of the details grid: its 3 tiles share the width (3 x 142 px on the 480 px screen) */
lv_obj_t *tile_row(lv_obj_t *parent)
{
    lv_obj_t *r = lv_obj_create(parent);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(r, 10, 0);
    lv_obj_remove_flag(r, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    return r;
}

/* A details tile: small title over the value, which wraps in the narrow tile. Returns the value label. */
lv_obj_t *tile(lv_obj_t *row, const char *title, const char *value)
{
    lv_obj_t *box = card(row);
    lv_obj_set_width(box, 0);
    lv_obj_set_flex_grow(box, 1);
    lv_obj_set_style_pad_all(box, 12, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 4, 0);
    lv_obj_t *t = lv_label_create(box);
    lv_obj_add_style(t, &s_sub, 0);
    lv_obj_set_style_text_font(t, phone_font_by_size(16), 0);
    lv_obj_set_width(t, LV_PCT(100));
    lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_height(t, lv_font_get_line_height(phone_font_by_size(16)));      /* one line: dots */
    lv_label_set_text(t, title);
    lv_obj_t *v = lv_label_create(box);
    lv_obj_set_width(v, LV_PCT(100));
    lv_label_set_long_mode(v, LV_LABEL_LONG_MODE_WRAP);
    lv_label_set_text(v, value);
    return v;
}

/* The tiles of a row are as high as the highest one: a value that wrapped makes its row taller */
void even_rows(lv_obj_t *grid)
{
    lv_obj_update_layout(grid);
    const uint32_t rows = lv_obj_get_child_count(grid);
    for (uint32_t r = 0; r < rows; r++) {
        lv_obj_t *row = lv_obj_get_child(grid, r);
        const uint32_t n = lv_obj_get_child_count(row);
        int32_t h = 0;
        for (uint32_t i = 0; i < n; i++) {
            h = LV_MAX(h, lv_obj_get_height(lv_obj_get_child(row, i)));
        }
        for (uint32_t i = 0; i < n; i++) {
            lv_obj_set_height(lv_obj_get_child(row, i), h);
        }
    }
}

/* 8 points of the compass, of the direction the wind comes from */
const char *compass(int deg)
{
    static const char *const vi[] = {"B", "ĐB", "Đ", "ĐN", "N", "TN", "T", "TB"};
    static const char *const en[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    const int i = ((deg % 360 + 360) % 360 * 2 + 45) / 90 % 8;
    return phone_lang_get() == PHONE_LANG_VI ? vi[i] : en[i];
}

/* An arrow in a 26 x 26 box, pointing where the wind goes (from = the meteorological direction); drawn with
   a line, not a glyph: the phone fonts have no arrows */
void wind_arrow(lv_obj_t *parent, int from)
{
    const double a = (from + 180) * M_PI / 180.0;
    const double vx = sin(a), vy = -cos(a);         /* screen: y goes down, north is up */
    const double c = 13, r = 11, h = 7;
    const double tx = c + vx * r, ty = c + vy * r;
    auto pt = [](lv_point_precise_t &p, double x, double y) {
        p.x = static_cast<lv_value_precise_t>(lround(x));
        p.y = static_cast<lv_value_precise_t>(lround(y));
    };
    const double w = 0.6;                           /* the half angle of the head, radians */
    pt(s_arrow[0], c - vx * r, c - vy * r);
    pt(s_arrow[1], tx, ty);
    pt(s_arrow[2], tx - h * (vx * cos(w) - vy * sin(w)), ty - h * (vx * sin(w) + vy * cos(w)));
    pt(s_arrow[3], tx, ty);
    pt(s_arrow[4], tx - h * (vx * cos(-w) - vy * sin(-w)), ty - h * (vx * sin(-w) + vy * cos(-w)));
    lv_obj_t *line = lv_line_create(parent);
    lv_obj_set_size(line, 26, 26);
    lv_line_set_points(line, s_arrow, 5);
    lv_obj_set_style_line_width(line, 3, 0);
    lv_obj_set_style_line_color(line, lv_color_hex(COLOR_RAIN), 0);
    lv_obj_set_style_line_rounded(line, true, 0);
}

const char *uv_level(double uv)
{
    if (uv < 3) {
        return T("Thấp", "Low");
    }
    if (uv < 6) {
        return T("Vừa", "Moderate");
    }
    if (uv < 8) {
        return T("Cao", "High");
    }
    if (uv < 11) {
        return T("Rất cao", "Very high");
    }
    return T("Cực cao", "Extreme");
}

/* ---- air quality ---- */

struct AqiLevel {
    int max;
    uint32_t bg;
    bool dark_text;
    const char *vi, *en;
};

const AqiLevel AQI_LEVELS[] = {
    {50, 0x3BB54A, true, "Tốt", "Good"},
    {100, 0xF5D33B, true, "Trung bình", "Moderate"},
    {150, 0xF28C28, true, "Kém với nhóm nhạy cảm", "Unhealthy for sensitive groups"},
    {200, 0xE53935, false, "Xấu", "Unhealthy"},
    {300, 0x8F3F97, false, "Rất xấu", "Very unhealthy"},
    {100000, 0x7E0023, false, "Nguy hại", "Hazardous"},
};

const AqiLevel &aqi_level(int aqi)
{
    for (const AqiLevel &l : AQI_LEVELS) {
        if (aqi <= l.max) {
            return l;
        }
    }
    return AQI_LEVELS[sizeof(AQI_LEVELS) / sizeof(AQI_LEVELS[0]) - 1];
}

/* Two places (degrees as text) less than about 5 km apart: the current location moves a little at each lookup */
bool near_place(const char *lat0, const char *lon0, const char *lat1, const char *lon1)
{
    int a0, o0, a1, o1;
    return wx_coord_parse(lat0, 90, a0) && wx_coord_parse(lon0, 180, o0) && wx_coord_parse(lat1, 90, a1) &&
           wx_coord_parse(lon1, 180, o1) && abs(a0 - a1) < 500 && abs(o0 - o1) < 500;
}

/* The air quality held is for the place shown and not too old */
bool aqi_fresh()
{
    return s_have_aqi && s_have_wx && same_place(s_aqi.place, s_wx.place) &&
           time(nullptr) - s_aqi.fetched < AQI_REFRESH_S && near_place(s_aqi.lat, s_aqi.lon, s_wx.lat, s_wx.lon);
}

/* The AQI tile shows what is known: nothing yet (touch to load), loading, the level, or a failure.
   With a level it takes the colour of the level; else it is a card like the others. */
void aqi_fill()
{
    if (!s_aqi_box) {
        return;
    }
    const AqiLevel *lv = nullptr;
    if (s_aqi_fetch == F_BUSY) {
        lv_label_set_text(s_aqi_val, "...");
        lv_label_set_text(s_aqi_sub, T("Đang tải...", "Loading..."));
    } else if (aqi_fresh()) {
        lv = &aqi_level(s_aqi.aqi);
        lv_label_set_text_fmt(s_aqi_val, "%d  %s", s_aqi.aqi, phone_lang_get() == PHONE_LANG_VI ? lv->vi : lv->en);
        char pm25[12], pm10[12];
        if (std::isnan(s_aqi.pm25)) {
            strlcpy(pm25, DASH, sizeof(pm25));
        } else {
            snprintf(pm25, sizeof(pm25), "%.0f", s_aqi.pm25);
        }
        if (std::isnan(s_aqi.pm10)) {
            strlcpy(pm10, DASH, sizeof(pm10));
        } else {
            snprintf(pm10, sizeof(pm10), "%.0f", s_aqi.pm10);
        }
        struct tm tm;
        localtime_r(&s_aqi.fetched, &tm);
        char hhmm[12];
        phone_clock_hhmm(&tm, hhmm, sizeof(hhmm));
        lv_label_set_text_fmt(s_aqi_sub, "PM2.5 %s · PM10 %s µg/m³ · %s", pm25, pm10, hhmm);
    } else if (s_aqi_failed) {
        lv_label_set_text(s_aqi_val, DASH);
        lv_label_set_text(s_aqi_sub, T("Không tải được, chạm để thử lại", "Could not load, touch to retry"));
    } else {
        lv_label_set_text(s_aqi_val, T("Chạm để xem", "Touch to see"));
        lv_label_set_text(s_aqi_sub, T("Chỉ số US AQI, bụi PM2.5 và PM10", "US AQI, PM2.5 and PM10 dust"));
    }
    lv_obj_t *title = lv_obj_get_child(s_aqi_box, 0);
    if (lv) {
        lv_obj_set_style_bg_color(s_aqi_box, lv_color_hex(lv->bg), 0);
        lv_obj_set_style_bg_opa(s_aqi_box, LV_OPA_COVER, 0);
        const lv_color_t fg = lv->dark_text ? lv_color_hex(COLOR_BG) : lv_color_white();
        for (lv_obj_t *l : {title, s_aqi_val, s_aqi_sub}) {
            lv_obj_set_style_text_color(l, fg, 0);
            lv_obj_set_style_text_opa(l, LV_OPA_COVER, 0);
        }
    } else {
        /* back to the look of the cards (s_card, s_sub) */
        lv_obj_remove_local_style_prop(s_aqi_box, LV_STYLE_BG_COLOR, 0);
        lv_obj_remove_local_style_prop(s_aqi_box, LV_STYLE_BG_OPA, 0);
        for (lv_obj_t *l : {title, s_aqi_val, s_aqi_sub}) {
            lv_obj_remove_local_style_prop(l, LV_STYLE_TEXT_COLOR, 0);
            lv_obj_remove_local_style_prop(l, LV_STYLE_TEXT_OPA, 0);
        }
    }
}

/* Touch on the AQI tile: one request at a time, none while the held value is fresh */
void on_aqi_click(lv_event_t *)
{
    if (s_aqi_fetch != F_IDLE || !s_have_wx || aqi_fresh()) {
        return;
    }
    if (!phone_net_online()) {
        s_aqi_failed = true;
        aqi_fill();
        lv_label_set_text(s_aqi_sub, T("Chưa có Internet (Wi-Fi hoặc 4G)", "No Internet (Wi-Fi or 4G)"));
        return;
    }
    s_aqi_new = {};
    s_aqi_new.place = s_wx.place;
    strlcpy(s_aqi_new.lat, s_wx.lat, sizeof(s_aqi_new.lat));
    strlcpy(s_aqi_new.lon, s_wx.lon, sizeof(s_aqi_new.lon));
    s_aqi_failed = false;
    s_aqi_fetch = F_BUSY;
    if (xTaskCreate(aqi_task, "phone_wx_aqi", FETCH_STACK, nullptr, 3, nullptr) != pdPASS) {
        s_aqi_fetch = F_FAILED;
    }
    aqi_fill();
}

void aqi_tile(lv_obj_t *parent)
{
    lv_obj_t *box = card(parent);
    s_aqi_box = box;
    lv_obj_set_style_pad_all(box, 14, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(box, 4, 0);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(box, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_add_event_cb(box, on_aqi_click, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(box, [](lv_event_t *) {
        s_aqi_box = s_aqi_val = s_aqi_sub = nullptr;
    }, LV_EVENT_DELETE, nullptr);
    lv_obj_t *t = lv_label_create(box);
    lv_obj_add_style(t, &s_sub, 0);
    lv_obj_set_style_text_font(t, phone_font_by_size(16), 0);
    lv_label_set_text(t, T("Chất lượng không khí", "Air quality"));
    s_aqi_val = lv_label_create(box);
    lv_obj_set_width(s_aqi_val, LV_PCT(100));
    lv_label_set_long_mode(s_aqi_val, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(s_aqi_val, phone_font_by_size(24), 0);
    s_aqi_sub = lv_label_create(box);
    lv_obj_add_style(s_aqi_sub, &s_sub, 0);
    lv_obj_set_width(s_aqi_sub, LV_PCT(100));
    lv_label_set_long_mode(s_aqi_sub, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(s_aqi_sub, phone_font_by_size(16), 0);
    aqi_fill();
}

/* ---- the page (480 px wide: 448 px inside the margins), scrolled up and down ---- */

/* Now: the 120 px icon, then temperature, description, low and high of today */
void show_now(const Weather &wx)
{
    lv_obj_t *now = lv_obj_create(s_content);
    lv_obj_remove_style_all(now);
    lv_obj_set_size(now, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(now, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(now, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(now, 20, 0);
    lv_obj_remove_flag(now, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    make_icon(now, wx.code, wx.is_day, 120);
    lv_obj_t *col = lv_obj_create(now);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(col, 448 - 120 - 20, 0);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(col, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_t *temp = lv_label_create(col);
    lv_obj_set_style_text_font(temp, &lv_font_montserrat_44, 0);
    lv_label_set_text_fmt(temp, "%d°C", wx.temp);
    lv_obj_t *desc = lv_label_create(col);
    lv_obj_set_style_text_font(desc, phone_font_by_size(24), 0);
    lv_label_set_text(desc, code_text(wx.code));
    if (wx.days > 0) {
        lv_obj_t *hl = lv_label_create(col);
        lv_obj_add_style(hl, &s_sub, 0);
        lv_obj_set_style_text_font(hl, phone_font_by_size(18), 0);
        lv_label_set_text_fmt(hl, T("Thấp %d° · Cao %d°", "Low %d° · High %d°"), wx.day[0].tmin, wx.day[0].tmax);
    }
}

/* The next 24 hours in one card scrolled sideways, 68 px a cell (about 6 seen): hour, icon, temperature,
   chance of rain */
void show_hours(const Weather &wx)
{
    if (wx.hours == 0) {
        return;
    }
    lv_obj_t *strip = card(section(T("24 giờ tới", "Next 24 hours")));
    /* clickable: a drag that starts on it scrolls it (the cells are not clickable, so it gets the touch);
       an up or down drag goes on to the page */
    lv_obj_add_flag(strip, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_set_scroll_dir(strip, LV_DIR_HOR);
    lv_obj_set_scrollbar_mode(strip, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(strip, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_ver(strip, 12, 0);
    lv_obj_set_style_pad_hor(strip, 6, 0);
    for (int i = 0; i < wx.hours; i++) {
        const Hour &h = wx.hour[i];
        lv_obj_t *c = lv_obj_create(strip);
        lv_obj_remove_style_all(c);
        lv_obj_set_size(c, 68, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(c, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(c, 2, 0);
        lv_obj_remove_flag(c, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        lv_obj_t *hl = lv_label_create(c);
        lv_obj_set_style_text_font(hl, phone_font_by_size(16), 0);
        if (i == 0) {
            lv_label_set_text(hl, T("Bây giờ", "Now"));
        } else {
            lv_obj_add_style(hl, &s_sub, 0);
            lv_label_set_text_fmt(hl, "%02d:00", h.hour);
        }
        make_icon(c, h.code, h.is_day, 56);
        lv_obj_t *tl = lv_label_create(c);
        lv_label_set_text_fmt(tl, "%d°", h.temp);
        lv_obj_t *rl = lv_label_create(c);
        lv_obj_set_style_text_font(rl, phone_font_by_size(16), 0);
        if (h.rain >= 30) {
            lv_obj_set_style_text_color(rl, lv_color_hex(COLOR_RAIN), 0);
        } else {
            lv_obj_add_style(rl, &s_sub, 0);
        }
        if (h.rain < 0) {
            lv_label_set_text(rl, DASH);
        } else {
            lv_label_set_text_fmt(rl, "%d%%", h.rain);
        }
    }
}

/* 3 x 3 tiles: feels like, humidity, wind; UV, pressure, visibility; dew point, clouds, precipitation;
   then the air quality across the width */
void show_details(const Weather &wx)
{
    lv_obj_t *sec = section(T("Chi tiết", "Details"));
    lv_obj_t *grid = lv_obj_create(sec);
    lv_obj_remove_style_all(grid);
    lv_obj_set_size(grid, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(grid, 10, 0);
    lv_obj_remove_flag(grid, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    char buf[40], title[40];

    lv_obj_t *row = tile_row(grid);
    snprintf(buf, sizeof(buf), "%d°C", wx.feels);
    tile(row, T("Cảm giác", "Feels like"), buf);
    snprintf(buf, sizeof(buf), "%d%%", wx.humidity);
    tile(row, T("Độ ẩm", "Humidity"), buf);
    /* the tile is narrow: the compass point goes in the title, the arrow before the speed */
    if (wx.wind_dir >= 0) {
        snprintf(title, sizeof(title), "%s · %s", T("Gió", "Wind"), compass(wx.wind_dir));
    } else {
        strlcpy(title, T("Gió", "Wind"), sizeof(title));
    }
    snprintf(buf, sizeof(buf), "%d km/h", wx.wind);
    lv_obj_t *wv = tile(row, title, buf);
    if (wx.wind_dir >= 0) {
        lv_obj_t *box = lv_obj_get_parent(wv);
        lv_obj_t *wr = lv_obj_create(box);
        lv_obj_remove_style_all(wr);
        lv_obj_set_size(wr, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(wr, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(wr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(wr, 6, 0);
        lv_obj_remove_flag(wr, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        wind_arrow(wr, wx.wind_dir);
        lv_obj_set_parent(wv, wr);
        lv_obj_set_width(wv, 0);
        lv_obj_set_flex_grow(wv, 1);
    }

    row = tile_row(grid);
    if (std::isnan(wx.uv)) {
        strlcpy(buf, DASH, sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), "%.0f · %s", wx.uv, uv_level(wx.uv));
    }
    tile(row, T("Chỉ số UV", "UV index"), buf);
    if (std::isnan(wx.pressure)) {
        strlcpy(buf, DASH, sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), "%.0f hPa", wx.pressure);
    }
    tile(row, T("Áp suất", "Pressure"), buf);
    if (std::isnan(wx.visibility)) {
        strlcpy(buf, DASH, sizeof(buf));
    } else if (wx.visibility >= 1000) {
        snprintf(buf, sizeof(buf), "%.0f km", wx.visibility / 1000);
    } else {
        snprintf(buf, sizeof(buf), "%.0f m", wx.visibility);
    }
    tile(row, T("Tầm nhìn", "Visibility"), buf);

    row = tile_row(grid);
    if (std::isnan(wx.dew)) {
        strlcpy(buf, DASH, sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), "%.0f°C", wx.dew);
    }
    tile(row, T("Điểm sương", "Dew point"), buf);
    if (wx.cloud < 0) {
        strlcpy(buf, DASH, sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), "%d%%", wx.cloud);
    }
    tile(row, T("Mây", "Clouds"), buf);
    if (std::isnan(wx.precip)) {
        strlcpy(buf, DASH, sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), "%.1f mm", wx.precip);
    }
    tile(row, T("Lượng mưa", "Rain"), buf);
    even_rows(grid);

    aqi_tile(sec);
}

/* 7 days, a 64 px row each: day over date (80), icon (56), chance of rain (48), min (44), a bar on the scale
   of the week (the rest, about 130 px), max (44) */
void show_days(const Weather &wx)
{
    static const char *const days_vi[] = {"CN", "T2", "T3", "T4", "T5", "T6", "T7"};
    static const char *const days_en[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    if (wx.days == 0) {
        return;
    }
    int lo = wx.day[0].tmin, hi = wx.day[0].tmax;
    for (int i = 1; i < wx.days; i++) {
        lo = wx.day[i].tmin < lo ? wx.day[i].tmin : lo;
        hi = wx.day[i].tmax > hi ? wx.day[i].tmax : hi;
    }
    const int span = hi > lo ? hi - lo : 1;
    const lv_color_t cold = lv_color_hex(COLOR_COLD), warm = lv_color_hex(COLOR_WARM);

    lv_obj_t *list = card(section(T("7 ngày tới", "7-day forecast")));
    lv_obj_set_style_pad_hor(list, 14, 0);
    lv_obj_set_style_pad_ver(list, 4, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    for (int i = 0; i < wx.days; i++) {
        const Day &d = wx.day[i];
        lv_obj_t *row = lv_obj_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), 64);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_flag(row, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

        /* the day over its date */
        lv_obj_t *nm = lv_obj_create(row);
        lv_obj_remove_style_all(nm);
        lv_obj_set_size(nm, 80, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(nm, LV_FLEX_FLOW_COLUMN);
        lv_obj_remove_flag(nm, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        lv_obj_t *name = lv_label_create(nm);
        const int wd = weekday(d.date);
        lv_label_set_text(name, i == 0 ? T("Hôm nay", "Today")
                          : wd < 0 ? DASH : (phone_lang_get() == PHONE_LANG_VI ? days_vi[wd] : days_en[wd]));
        int y, m, dd;
        if (parse_date(d.date, y, m, dd)) {
            lv_obj_t *date = lv_label_create(nm);
            lv_obj_add_style(date, &s_sub, 0);
            lv_obj_set_style_text_font(date, phone_font_by_size(16), 0);
            lv_label_set_text_fmt(date, "%02d/%02d", dd, m);
        }

        make_icon(row, d.code, true, 56);

        lv_obj_t *rain = lv_label_create(row);
        lv_obj_set_width(rain, 48);
        lv_obj_set_style_text_align(rain, LV_TEXT_ALIGN_RIGHT, 0);
        if (d.rain >= 50) {
            lv_obj_set_style_text_color(rain, lv_color_hex(COLOR_RAIN), 0);
        } else {
            lv_obj_add_style(rain, &s_sub, 0);
        }
        lv_obj_set_style_text_font(rain, phone_font_by_size(16), 0);
        if (d.rain < 0) {
            lv_label_set_text(rain, DASH);
        } else {
            lv_label_set_text_fmt(rain, "%d%%", d.rain);
        }

        lv_obj_t *tmin = lv_label_create(row);
        lv_obj_set_width(tmin, 44);
        lv_obj_set_style_text_align(tmin, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_add_style(tmin, &s_sub, 0);
        lv_label_set_text_fmt(tmin, "%d°", d.tmin);

        /* the bar: from min to max of the day on the scale of the week, coloured cold to warm by place */
        lv_obj_t *track = lv_obj_create(row);
        lv_obj_remove_style_all(track);
        lv_obj_set_size(track, 0, 8);
        lv_obj_set_flex_grow(track, 1);
        lv_obj_set_style_margin_hor(track, 10, 0);
        lv_obj_set_style_radius(track, 4, 0);
        lv_obj_set_style_bg_opa(track, TRACK_OPA, 0);
        lv_obj_set_style_bg_color(track, lv_color_white(), 0);
        lv_obj_remove_flag(track, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        int p0 = (d.tmin - lo) * 100 / span;
        int p1 = (d.tmax - lo) * 100 / span;
        p0 = p0 < 0 ? 0 : (p0 > 100 ? 100 : p0);
        p1 = p1 < p0 ? p0 : (p1 > 100 ? 100 : p1);
        if (p1 - p0 < 4) {                          /* a day with min = max is still a short bar */
            p0 = p1 - 4 < 0 ? 0 : p1 - 4;
            p1 = p0 + 4;
        }
        lv_obj_t *fill = lv_obj_create(track);
        lv_obj_remove_style_all(fill);
        lv_obj_set_pos(fill, LV_PCT(p0), 0);
        lv_obj_set_size(fill, LV_PCT(p1 - p0), LV_PCT(100));
        lv_obj_set_style_radius(fill, 4, 0);
        lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(fill, lv_color_mix(warm, cold, static_cast<uint8_t>(p0 * 255 / 100)), 0);
        lv_obj_set_style_bg_grad_color(fill, lv_color_mix(warm, cold, static_cast<uint8_t>(p1 * 255 / 100)), 0);
        lv_obj_set_style_bg_grad_dir(fill, LV_GRAD_DIR_HOR, 0);
        lv_obj_remove_flag(fill, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

        lv_obj_t *tmax = lv_label_create(row);
        lv_obj_set_width(tmax, 44);
        lv_obj_set_style_text_align(tmax, LV_TEXT_ALIGN_RIGHT, 0);
        lv_label_set_text_fmt(tmax, "%d°", d.tmax);
    }
}

void show_weather()
{
    const Weather &wx = s_wx;
    lv_obj_clean(s_content);
    show_bg(wx);

    show_now(wx);
    show_hours(wx);
    show_details(wx);
    show_days(wx);

    lv_obj_t *credit = lv_label_create(s_content);
    lv_obj_add_style(credit, &s_sub, 0);
    lv_obj_set_width(credit, LV_PCT(100));
    lv_label_set_long_mode(credit, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(credit, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(credit, phone_font_by_size(14), 0);
    if (wx.place.here) {
        char acc[16];
        if (s_here.accuracy >= 1000) {
            snprintf(acc, sizeof(acc), "%d km", (s_here.accuracy + 500) / 1000);
        } else {
            snprintf(acc, sizeof(acc), "%d m", s_here.accuracy);
        }
        lv_label_set_text_fmt(credit, "%s %s, ±%s\n%s", T("Vị trí theo", "Location by"),
                              s_here.by_wifi ? "Wi-Fi" : "IP", acc,
                              s_here.city[0] && s_here.osm
                              ? T("Dữ liệu: open-meteo.com, beaconDB, © OpenStreetMap · Icon: Meteocons",
                                  "Data: open-meteo.com, beaconDB, © OpenStreetMap · Icons: Meteocons")
                              : s_here.city[0] ? T("Dữ liệu: open-meteo.com, beaconDB, BigDataCloud · Icon: Meteocons",
                                                 "Data: open-meteo.com, beaconDB, BigDataCloud · Icons: Meteocons")
                                            : T("Dữ liệu: open-meteo.com, beaconDB · Icon: Meteocons",
                                                "Data: open-meteo.com, beaconDB · Icons: Meteocons"));
    } else {
        lv_label_set_text(credit, T("Dữ liệu: open-meteo.com · Icon: Meteocons", "Data: open-meteo.com · Icons: Meteocons"));
    }

    struct tm tm;
    localtime_r(&wx.fetched, &tm);
    char full[48], hhmm[12];
    phone_clock_hhmm(&tm, hhmm, sizeof(hhmm));
    snprintf(full, sizeof(full), "%s %s", T("Cập nhật", "Updated"), hhmm);
    set_status(full, hhmm);
}

/* The status text ("Updated 08:46", "Update failed") takes the room left between the city button and
 * refresh; a long text ends in dots instead of running under the button */
void fit_status()
{
    lv_obj_update_layout(s_root);
    const int left = lv_obj_get_x(s_city_btn) + lv_obj_get_width(s_city_btn) + HEADER_GAP;
    const int right = lv_obj_get_x(s_refresh) - HEADER_GAP;
    const int room = LV_MAX(right - left, 0);
    lv_obj_set_width(s_updated, room);
    lv_obj_align(s_updated, LV_ALIGN_TOP_LEFT, left, 24);
    /* "Updated 08:46" becomes "08:46" when it does not fit; other texts end in dots */
    lv_point_t size;
    lv_text_get_size(&size, s_status, phone_font_by_size(16), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_label_set_text(s_updated, size.x > room && s_status_short[0] ? s_status_short : s_status);
}

void set_status(const char *text, const char *short_text)
{
    strlcpy(s_status, text, sizeof(s_status));
    strlcpy(s_status_short, short_text, sizeof(s_status_short));
    fit_status();
}

void set_city_label()
{
    const bool here = s_city.here;
    lv_obj_t *cl = lv_obj_get_child(s_city_btn, 0);
    if (here) {
        lv_label_set_text_fmt(cl, LV_SYMBOL_GPS " %s", T("Vị trí hiện tại", "Current location"));
    } else {
        lv_label_set_text(cl, s_city.c.name);
    }
    /* one line: a name wider than CITY_LABEL_MAX ends in dots (they need a set width) */
    lv_point_t size;
    lv_text_get_size(&size, lv_label_get_text(cl), phone_font_by_size(24), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_obj_set_width(cl, LV_MIN(size.x + 1, CITY_LABEL_MAX));
    /* the place name, small and grey under the button; the content moves down to make room */
    const bool named = here && s_here.city[0];
    if (named) {
        lv_label_set_text_fmt(s_place, "%s%s%s", s_here.city, s_here.region[0] ? ", " : "", s_here.region);
        lv_obj_remove_flag(s_place, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_place, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_style_pad_top(s_content, named ? 96 : 76, 0);
    fit_status();
}

void fill_cities();
void show_hits();

void on_timer(lv_timer_t *)
{
    if (!s_root) {
        return;
    }
    /* the background plays only while the page is seen */
    phone_weather_bg_set_visible(lv_obj_get_screen(s_root) == lv_screen_active() &&
                                 lv_obj_has_flag(s_cities, LV_OBJ_FLAG_HIDDEN));
    if (s_del_idx >= 0 && static_cast<int32_t>(lv_tick_get() - s_del_until) >= 0) {
        s_del_idx = -1;                     /* the armed delete ran out */
        fill_cities();
    }
    if (s_searching == F_BUSY) {
        const phone_place_state_t st = phone_place_search_take(s_hits, PHONE_PLACE_RESULTS, &s_hit_count, &s_hit_status);
        if (st == PHONE_PLACE_DONE || st == PHONE_PLACE_FAILED) {
            s_searching = st == PHONE_PLACE_DONE ? F_IDLE : F_FAILED;
            show_hits();
        }
    }
    const int f = s_fetch;
    if (f == F_IDLE && s_wait_net && phone_net_online()) {
        start_fetch();
        return;
    }
    if (f == F_DONE || f == F_FAILED) {
        s_fetch = F_IDLE;
        if (f == F_DONE && s_new.place.here) {
            save_here();
        }
        if (f == F_DONE && same_place(s_new.place, s_city)) {
            s_wx = s_new;
            s_have_wx = true;
            set_city_label();       /* the place name of the current location may have changed */
            show_weather();
        } else if (f == F_DONE || !same_place(s_fetch_city, s_city)) {
            start_fetch();      /* the city changed while the request was running */
        } else if (s_have_wx) {
            set_status(T("Lỗi cập nhật", "Update failed"));
        } else {
            show_message(s_city.here && !s_here.valid
                         ? T("Không xác định được vị trí", "Could not find the location")
                         : T("Không tải được dữ liệu", "Could not load the weather"), true);
            set_status("");
        }
    }
    const int a = s_aqi_fetch;
    if (a == F_DONE || a == F_FAILED) {
        s_aqi_fetch = F_IDLE;
        if (a == F_DONE) {
            s_aqi = s_aqi_new;
            s_have_aqi = true;
        } else {
            s_aqi_failed = true;
        }
        aqi_fill();
    }
}

/* Show this place: kept as the choice, fetched again */
void choose(const Place &p)
{
    lv_obj_add_flag(s_search, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_cities, LV_OBJ_FLAG_HIDDEN);
    if (same_place(p, s_city)) {
        return;
    }
    s_city = p;
    save_choice();
    set_city_label();
    s_have_wx = false;
    s_aqi_failed = false;
    plain_bg();                             /* not the sky of the city before */
    start_fetch();
}

constexpr intptr_t ROW_HERE = -1;           // user data of the "Current location" row (else: the list index)

/* The rows are made again after the event that asked for it: not while one of them is in its own handler */
void fill_cities_later()
{
    lv_async_call([](void *) {
        if (s_cities) {
            fill_cities();
        }
    }, nullptr);
}

/* A tap chooses the city, or deletes it when its delete is armed; a long press arms the delete */
void on_city_row(lv_event_t *e)
{
    const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    const bool armed = s_del_idx >= 0 && static_cast<int32_t>(lv_tick_get() - s_del_until) < 0;
    if (lv_event_get_code(e) == LV_EVENT_LONG_PRESSED) {
        if (idx != ROW_HERE) {
            s_del_idx = idx;
            s_del_until = lv_tick_get() + DELETE_ARMED_MS;
            fill_cities_later();
        }
        return;
    }
    if (armed && idx == s_del_idx) {
        s_del_idx = -1;
        if (!wx_cities_remove(idx)) {
            lv_label_set_text(lv_obj_get_child(s_cities, 0), T("Không ghi được thẻ nhớ", "Cannot write the card"));
            return;
        }
        fill_cities_later();
        return;
    }
    if (s_del_idx >= 0) {                   /* another row: the armed delete is dropped */
        s_del_idx = -1;
        fill_cities_later();
    }
    Place p = {};
    p.here = idx == ROW_HERE;
    if (!p.here) {
        p.c = wx_city_at(idx);
    }
    choose(p);
}

void on_search_open(lv_event_t *);

lv_obj_t *list_button(lv_obj_t *parent, uint32_t color)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, LV_PCT(100), 52);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_pad_hor(b, 16, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x3A444E), LV_STATE_PRESSED);
    return b;
}

/* One line ending with "...": LVGL cuts a DOTS label only at its height, else it wraps (and runs over the next line) */
void one_line(lv_obj_t *l, const lv_font_t *font)
{
    lv_obj_set_style_text_font(l, font, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_height(l, lv_font_get_line_height(font));
}

lv_obj_t *list_label(lv_obj_t *button, const char *text)
{
    lv_obj_t *l = lv_label_create(button);
    lv_obj_set_width(l, LV_PCT(100));
    one_line(l, lv_obj_get_style_text_font(l, LV_PART_MAIN));
    lv_label_set_text(l, text);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
    return l;
}

/* The picker, made again from the list: title, search, current location, the cities */
void fill_cities()
{
    const int32_t y = lv_obj_get_scroll_y(s_cities);
    lv_obj_clean(s_cities);
    lv_obj_t *title = lv_label_create(s_cities);
    lv_obj_set_style_text_font(title, phone_font_by_size(24), 0);
    lv_obj_set_style_pad_bottom(title, 6, 0);
    lv_label_set_text(title, T("Chọn địa điểm", "Choose a place"));

    lv_obj_t *find = list_button(s_cities, COLOR_CARD);
    lv_obj_set_style_border_width(find, 1, 0);
    lv_obj_set_style_border_color(find, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_add_event_cb(find, on_search_open, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *fl = list_label(find, "");
    lv_label_set_text_fmt(fl, LV_SYMBOL_PLUS "  %s", T("Thêm địa điểm", "Add a place"));
    lv_obj_set_style_text_color(fl, lv_color_hex(0x8DBBFF), 0);

    for (int k = -1; k < wx_cities_count(); k++) {
        const bool here = k < 0;
        const bool chosen = here ? s_city.here : !s_city.here && strcmp(wx_city_at(k).lat, s_city.c.lat) == 0 &&
                            strcmp(wx_city_at(k).lon, s_city.c.lon) == 0;
        const bool armed = k >= 0 && k == s_del_idx;
        lv_obj_t *b = list_button(s_cities, armed ? COLOR_DANGER : chosen ? COLOR_ACCENT : COLOR_CARD);
        void *user = reinterpret_cast<void *>(here ? ROW_HERE : static_cast<intptr_t>(k));
        lv_obj_add_event_cb(b, on_city_row, LV_EVENT_SHORT_CLICKED, user);
        lv_obj_add_event_cb(b, on_city_row, LV_EVENT_LONG_PRESSED, user);
        lv_obj_t *l = list_label(b, "");
        if (here) {
            lv_label_set_text_fmt(l, LV_SYMBOL_GPS "  %s", T("Vị trí hiện tại", "Current location"));
        } else if (armed) {
            lv_label_set_text_fmt(l, LV_SYMBOL_TRASH "  %s: %s", T("Chạm để xóa", "Tap to delete"), wx_city_at(k).name);
        } else {
            lv_label_set_text(l, wx_city_at(k).name);
        }
    }
    lv_obj_update_layout(s_cities);
    lv_obj_scroll_to_y(s_cities, y, LV_ANIM_OFF);
}

void on_city_open(lv_event_t *)
{
    s_del_idx = -1;
    fill_cities();
    lv_obj_scroll_to_y(s_cities, 0, LV_ANIM_OFF);
    lv_obj_remove_flag(s_cities, LV_OBJ_FLAG_HIDDEN);
}

/* ---- place search page (Nominatim, or "lat, lon" typed) ---- */

void search_note(const char *text)
{
    lv_obj_clean(s_search_list);
    lv_obj_t *l = lv_label_create(s_search_list);
    lv_obj_set_width(l, LV_PCT(100));
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_SUB), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(l, 40, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_label_set_text(l, text);
}

void show_keyboard(bool on)
{
    if (on) {
        phone_keyboard_reset(s_search_kb);
        lv_obj_remove_flag(s_search_kb, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_state(s_search_ta, LV_STATE_FOCUSED);
    } else {
        lv_obj_add_flag(s_search_kb, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_state(s_search_ta, LV_STATE_FOCUSED);
    }
    /* the results end above the keyboard while it is shown */
    lv_obj_update_layout(s_search);
    const int top = lv_obj_get_y(s_search_list);
    const int bottom = on ? lv_obj_get_y(s_search_kb) : lv_obj_get_height(s_search) - NAV_STRIP_H;
    lv_obj_set_height(s_search_list, LV_MAX(bottom - top - 8, 40));
}

/* A place found or typed: into the list of the card (once), then shown */
void add_place(const WxCity &c)
{
    Place p = {};
    p.c = c;
    if (wx_cities_find(c.lat, c.lon) < 0 && !wx_cities_add(c)) {
        ESP_LOGW(TAG, "the place is shown but not kept: no card");
    }
    choose(p);
}

void on_hit(lv_event_t *e)
{
    const int i = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (s_searching == F_BUSY || i < 0 || i >= s_hit_count) {
        return;
    }
    WxCity c = {};
    place_name(s_hits[i], c.name, sizeof(c.name));
    deg_text(s_hits[i].lat, c.lat, sizeof(c.lat));
    deg_text(s_hits[i].lon, c.lon, sizeof(c.lon));
    add_place(c);
}

void show_hits()
{
    lv_obj_clean(s_search_list);
    if (s_searching == F_FAILED) {
        s_searching = F_IDLE;
        char t[96];
        snprintf(t, sizeof(t), "%s (HTTP %d)", T("Không tìm được, thử lại sau", "Search failed, try again later"),
                 s_hit_status);
        search_note(t);
        return;
    }
    if (s_hit_count == 0) {
        search_note(T("Không tìm thấy. Thử ghi rõ hơn, ví dụ thêm phường hoặc thành phố.",
                      "Nothing found. Try a fuller address, with the district or the city."));
        return;
    }
    for (int i = 0; i < s_hit_count; i++) {
        lv_obj_t *b = list_button(s_search_list, COLOR_CARD);
        lv_obj_set_height(b, 64);
        lv_obj_set_style_pad_ver(b, 8, 0);
        lv_obj_add_event_cb(b, on_hit, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        lv_obj_t *n = list_label(b, s_hits[i].name);
        lv_obj_align(n, LV_ALIGN_TOP_LEFT, 0, 0);
        lv_obj_t *w = list_label(b, s_hits[i].area);
        one_line(w, phone_font_by_size(16));
        lv_obj_set_style_text_color(w, lv_color_hex(COLOR_SUB), 0);
        lv_obj_align(w, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    }
    /* Nominatim usage policy: credit OpenStreetMap */
    lv_obj_t *src = lv_label_create(s_search_list);
    lv_obj_set_width(src, LV_PCT(100));
    lv_obj_set_style_text_align(src, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(src, phone_font_by_size(14), 0);
    lv_obj_set_style_text_color(src, lv_color_hex(COLOR_SUB), 0);
    lv_label_set_text(src, T("Kết quả: © OpenStreetMap contributors (Nominatim)",
                             "Results: © OpenStreetMap contributors (Nominatim)"));
}

void start_search()
{
    const char *text = lv_textarea_get_text(s_search_ta);
    while (*text == ' ') {
        text++;
    }
    if (!*text || s_searching == F_BUSY) {
        return;
    }
    show_keyboard(false);
    /* "10.7769, 106.7009": the place at once, no network needed; its name is the coordinates */
    double lat, lon;
    if (phone_place_parse_coords(text, &lat, &lon)) {
        WxCity c = {};
        deg_text(lat, c.lat, sizeof(c.lat));
        deg_text(lon, c.lon, sizeof(c.lon));
        snprintf(c.name, sizeof(c.name), "%s, %s", c.lat, c.lon);
        add_place(c);
        return;
    }
    if (!phone_net_online()) {
        search_note(T("Chưa có Internet (Wi-Fi hoặc 4G). Toạ độ thì nhập được không cần mạng.",
                      "No Internet (Wi-Fi or 4G). Coordinates work without one."));
        return;
    }
    s_hit_count = 0;
    if (!phone_place_search_start(text)) {
        search_note(T("Đang tìm, hoặc không bắt đầu được: hãy thử lại", "Busy or could not start, try again"));
        return;
    }
    s_searching = F_BUSY;
    search_note(T("Đang tìm...", "Searching..."));
}

void on_search_ready(lv_event_t *)
{
    start_search();
}

void on_search_cancel(lv_event_t *)
{
    show_keyboard(false);
}

void on_search_ta(lv_event_t *)
{
    show_keyboard(true);
}

void close_search()
{
    lv_obj_add_flag(s_search, LV_OBJ_FLAG_HIDDEN);
}

void on_search_back(lv_event_t *)
{
    close_search();
}

void on_search_open(lv_event_t *)
{
    s_del_idx = -1;
    lv_textarea_set_text(s_search_ta, "");
    search_note(wx_cities_from_card() || phone_storage_get(nullptr, nullptr) == PHONE_STORAGE_MOUNTED
                ? T("Gõ địa chỉ, tên nơi (phường, quận, thành phố) hoặc \"vĩ độ, kinh độ\", rồi bấm OK",
                    "Type an address, a place (district, city) or \"lat, lon\", then OK")
                : T("Gõ địa chỉ, tên nơi hoặc \"vĩ độ, kinh độ\", rồi bấm OK.\nKhông có thẻ nhớ: nơi tìm được không lưu vào danh sách.",
                    "Type an address, a place or \"lat, lon\", then OK.\nNo memory card: a place found is not kept in the list."));
    lv_obj_remove_flag(s_search, LV_OBJ_FLAG_HIDDEN);
    show_keyboard(true);
}

void build_search(lv_obj_t *root)
{
    s_search = lv_obj_create(root);
    lv_obj_add_event_cb(s_search, [](lv_event_t *) {
        s_search = nullptr;
    }, LV_EVENT_DELETE, nullptr);
    lv_obj_remove_style_all(s_search);
    lv_obj_set_size(s_search, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(s_search, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_search, lv_color_hex(COLOR_BG), 0);
    lv_obj_remove_flag(s_search, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_search, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *back = lv_button_create(s_search);
    lv_obj_remove_style_all(back);
    lv_obj_set_size(back, 48, 48);
    lv_obj_set_style_radius(back, 24, 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x3A444E), LV_STATE_PRESSED);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 16, 12);
    lv_obj_add_event_cb(back, on_search_back, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT);
    lv_obj_center(bl);

    s_search_ta = lv_textarea_create(s_search);
    lv_textarea_set_one_line(s_search_ta, true);
    lv_textarea_set_max_length(s_search_ta, PHONE_PLACE_QUERY_MAX - 1);
    lv_textarea_set_placeholder_text(s_search_ta, T("Địa chỉ, nơi hoặc vĩ độ, kinh độ", "Address, place or lat, lon"));
    lv_obj_set_width(s_search_ta, 480 - 16 - 48 - 12 - 16);
    lv_obj_align(s_search_ta, LV_ALIGN_TOP_LEFT, 16 + 48 + 12, 10);
    lv_obj_add_event_cb(s_search_ta, on_search_ta, LV_EVENT_CLICKED, nullptr);

    s_search_list = lv_obj_create(s_search);
    lv_obj_remove_style_all(s_search_list);
    lv_obj_set_width(s_search_list, LV_PCT(100));
    lv_obj_set_style_pad_hor(s_search_list, 16, 0);
    lv_obj_set_style_pad_row(s_search_list, 8, 0);
    lv_obj_set_flex_flow(s_search_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_search_list, LV_DIR_VER);
    phone_ui_scrollbar(s_search_list);
    lv_obj_align(s_search_list, LV_ALIGN_TOP_LEFT, 0, 76);

    s_search_kb = phone_keyboard_create(s_search, s_search_ta);
    lv_obj_set_size(s_search_kb, LV_PCT(100), 300);
    lv_obj_align(s_search_kb, LV_ALIGN_BOTTOM_MID, 0, -NAV_STRIP_H);    /* above the touch guard */
    lv_obj_add_event_cb(s_search_kb, on_search_ready, LV_EVENT_READY, nullptr);
    lv_obj_add_event_cb(s_search_kb, on_search_cancel, LV_EVENT_CANCEL, nullptr);
    lv_obj_add_flag(s_search_kb, LV_OBJ_FLAG_HIDDEN);
}

void on_refresh(lv_event_t *)
{
    start_fetch();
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

    static bool style_ready;
    if (!style_ready) {
        lv_style_init(&s_card);
        lv_style_init(&s_sub);
        style_ready = true;
    }
    card_look(false);
    /* the moving background: an image at the back of the page; its player stops with it */
    s_bg = lv_image_create(root);
    lv_obj_set_pos(s_bg, 0, 0);
    lv_obj_remove_flag(s_bg, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_bg, [](lv_event_t *) {
        phone_weather_bg_stop();
        s_bg = nullptr;
    }, LV_EVENT_DELETE, nullptr);

    /* header: city (opens the picker), last update, refresh */
    s_city_btn = lv_button_create(root);
    lv_obj_remove_style_all(s_city_btn);
    lv_obj_set_size(s_city_btn, LV_SIZE_CONTENT, 44);
    lv_obj_set_style_pad_hor(s_city_btn, 14, 0);
    lv_obj_set_style_radius(s_city_btn, 22, 0);
    lv_obj_add_style(s_city_btn, &s_card, 0);
    lv_obj_set_style_bg_opa(s_city_btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(s_city_btn, lv_color_hex(0x3A444E), LV_STATE_PRESSED);
    lv_obj_align(s_city_btn, LV_ALIGN_TOP_LEFT, 16, 12);
    lv_obj_add_event_cb(s_city_btn, on_city_open, LV_EVENT_CLICKED, nullptr);
    /* the name, then the arrow apart: a long name ends in dots and the arrow stays */
    lv_obj_set_flex_flow(s_city_btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_city_btn, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_city_btn, 10, 0);
    lv_obj_t *cl = lv_label_create(s_city_btn);
    lv_obj_set_style_text_font(cl, phone_font_by_size(24), 0);
    lv_label_set_long_mode(cl, LV_LABEL_LONG_MODE_DOTS);   /* width: see set_city_label */
    lv_obj_set_height(cl, lv_font_get_line_height(phone_font_by_size(24)));       /* one line: dots */
    lv_obj_t *arrow = lv_label_create(s_city_btn);
    lv_obj_set_style_text_font(arrow, phone_font_by_size(24), 0);
    lv_label_set_text(arrow, LV_SYMBOL_DOWN);

    lv_obj_t *refresh = lv_button_create(root);
    s_refresh = refresh;
    lv_obj_remove_style_all(refresh);
    lv_obj_set_size(refresh, 44, 44);
    lv_obj_set_style_radius(refresh, 22, 0);
    lv_obj_add_style(refresh, &s_card, 0);
    lv_obj_set_style_bg_opa(refresh, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(refresh, lv_color_hex(0x3A444E), LV_STATE_PRESSED);
    lv_obj_align(refresh, LV_ALIGN_TOP_RIGHT, -16, 12);
    lv_obj_add_event_cb(refresh, on_refresh, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *rl = lv_label_create(refresh);
    lv_label_set_text(rl, LV_SYMBOL_REFRESH);
    lv_obj_center(rl);

    s_updated = lv_label_create(root);
    lv_obj_add_style(s_updated, &s_sub, 0);
    lv_obj_set_style_text_align(s_updated, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(s_updated, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_updated, phone_font_by_size(16), 0);
    lv_obj_set_height(s_updated, lv_font_get_line_height(phone_font_by_size(16)));      /* one line: dots */
    lv_label_set_text(s_updated, "");
    s_status[0] = s_status_short[0] = '\0';

    s_content = lv_obj_create(root);
    lv_obj_remove_style_all(s_content);
    lv_obj_set_size(s_content, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_pad_top(s_content, 76, 0);
    lv_obj_set_style_pad_hor(s_content, 16, 0);
    lv_obj_set_style_pad_bottom(s_content, 32, 0);
    lv_obj_set_style_pad_row(s_content, 18, 0);
    lv_obj_set_flex_flow(s_content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_content, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(s_content, LV_DIR_VER);
    phone_ui_scrollbar(s_content);
    lv_obj_move_background(s_content);

    s_place = lv_label_create(root);
    lv_obj_add_style(s_place, &s_sub, 0);
    lv_obj_set_style_text_font(s_place, phone_font_by_size(16), 0);
    lv_obj_set_width(s_place, LV_PCT(70));
    lv_label_set_long_mode(s_place, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(s_place, LV_ALIGN_TOP_LEFT, 30, 60);
    set_city_label();

    /* city picker: covers the page */
    s_cities = lv_obj_create(root);
    lv_obj_add_event_cb(s_cities, [](lv_event_t *) {
        s_cities = nullptr;                 /* for a refill still queued when the app closes */
    }, LV_EVENT_DELETE, nullptr);
    lv_obj_remove_style_all(s_cities);
    lv_obj_set_size(s_cities, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(s_cities, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_cities, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_pad_all(s_cities, 16, 0);
    lv_obj_set_style_pad_bottom(s_cities, 32, 0);
    lv_obj_set_style_pad_row(s_cities, 8, 0);
    lv_obj_set_flex_flow(s_cities, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_cities, LV_DIR_VER);
    phone_ui_scrollbar(s_cities);
    lv_obj_add_flag(s_cities, LV_OBJ_FLAG_HIDDEN);
    build_search(root);                     /* over the picker; the rows are made when it opens */

    /* The strip where the swipe-up for the navigation bar starts: a touch there must not scroll
     * the list under it. The system reads that gesture straight from the touch panel. */
    lv_obj_t *guard = lv_obj_create(root);
    lv_obj_remove_style_all(guard);
    lv_obj_set_size(guard, LV_PCT(100), 36);
    lv_obj_align(guard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(guard, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(guard, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_background(s_bg);           /* under the content, which was moved back above */
}

/* Show what is known, and fetch when there is nothing or it is old */
void refresh_if_needed()
{
    if (s_have_wx && same_place(s_wx.place, s_city)) {
        show_weather();
        if (time(nullptr) - s_wx.fetched < REFRESH_S) {
            return;
        }
    } else {
        s_have_wx = false;
    }
    start_fetch();
}

} // namespace

namespace esp_brookesia::apps {

PhoneWeather *PhoneWeather::requestInstance()
{
    if (_instance == nullptr) {
        _instance = new PhoneWeather();
    }
    return _instance;
}

PhoneWeather::PhoneWeather():
    App(phone_tr("Thời tiết", "Weather"), &phone_weather_icon, true, true, phone_nav_bar())
{
}

PhoneWeather::~PhoneWeather()
{
}

bool PhoneWeather::run()
{
    wx_cities_load();
    load_choice();
    load_here();                            /* the last location found */
    build_ui();
    lv_timer_create(on_timer, 200, nullptr);
    refresh_if_needed();
    return true;
}

bool PhoneWeather::back()
{
    if (s_search && !lv_obj_has_flag(s_search, LV_OBJ_FLAG_HIDDEN)) {
        close_search();
        return true;
    }
    if (s_cities && !lv_obj_has_flag(s_cities, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(s_cities, LV_OBJ_FLAG_HIDDEN);
        return true;
    }
    return notifyCoreClosed();
}

bool PhoneWeather::resume()
{
    if (s_root) {
        refresh_if_needed();
    }
    return true;
}

ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, PhoneWeather, APP_NAME, []()
{
    return std::shared_ptr<PhoneWeather>(PhoneWeather::requestInstance(), [](PhoneWeather * p) {});
})

} // namespace esp_brookesia::apps
