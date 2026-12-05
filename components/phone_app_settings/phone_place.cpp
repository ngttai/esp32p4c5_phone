#include "phone_place.h"
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "phone_locale.h"

namespace {

const char *TAG = "ph.place";

constexpr const char *HOST = "https://nominatim.openstreetmap.org";
constexpr int64_t GAP_US = 1100 * 1000;         // between two requests of any app
constexpr int SEARCH_BODY = 12 * 1024;

std::atomic<int64_t> s_last_us{0};

std::atomic<int> s_state{PHONE_PLACE_IDLE};
EXT_RAM_BSS_ATTR char s_query[PHONE_PLACE_QUERY_MAX];       // written before the task starts
EXT_RAM_BSS_ATTR phone_place_t s_res[PHONE_PLACE_RESULTS];  // written by the task before DONE
int s_res_n;
int s_status;

const char *user_agent()
{
    static char ua[64];
    if (!ua[0]) {
        snprintf(ua, sizeof(ua), "KSDIY-Phone/%s (places)", esp_app_get_description()->version);
    }
    return ua;
}

/* "%XX" for every byte but the unreserved ones (UTF-8 passes as its bytes) */
void url_encode(const char *in, char *out, size_t len)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(in); *p && o + 4 < len; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("-_.~", *p)) {
            out[o++] = static_cast<char>(*p);
        } else {
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = 0;
}

/* First of `keys` in the address object, other than `skip` */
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

/* The ward / district and the city of a result, by the type of the address parts (never the postcode or the country) */
void addr_levels(const cJSON *addr, phone_place_t &r)
{
    static const char *const local[] = {"suburb", "quarter", "city_district", "district", "town", "village", nullptr};
    static const char *const city[] = {"city", "province", "state", nullptr};
    static const char *const region[] = {"province", "state", nullptr};
    r.local[0] = r.city[0] = 0;
    if (!cJSON_IsObject(addr)) {
        return;
    }
    const char *l = addr_pick(addr, local, r.name);
    const char *c = addr_pick(addr, city, r.name);
    if (c && l && strcmp(c, l) == 0) {
        c = addr_pick(addr, region, r.name);    /* the town is the city: its province */
    }
    if (l) {
        strlcpy(r.local, l, sizeof(r.local));
    }
    if (c) {
        strlcpy(r.city, c, sizeof(r.city));
    }
}

void search_task(void *)
{
    char q[400];
    url_encode(s_query, q, sizeof(q));
    char path[480];
    snprintf(path, sizeof(path), "/search?format=jsonv2&addressdetails=1&limit=%d&accept-language=%s&q=%s",
             PHONE_PLACE_RESULTS,
             phone_place_lang(), q);
    int n = 0, status = 0;
    /* the answer in PSRAM: internal RAM is kept for Wi-Fi and the display */
    char *body = static_cast<char *>(heap_caps_malloc(SEARCH_BODY, MALLOC_CAP_SPIRAM));
    if (body) {
        status = phone_place_get(path, body, SEARCH_BODY);
        cJSON *root = status == 200 ? cJSON_Parse(body) : nullptr;
        const cJSON *arr = cJSON_IsArray(root) ? root : nullptr;
        const cJSON *it;
        cJSON_ArrayForEach(it, arr) {
            if (n >= PHONE_PLACE_RESULTS) {
                break;
            }
            const cJSON *lat = cJSON_GetObjectItemCaseSensitive(it, "lat");
            const cJSON *lon = cJSON_GetObjectItemCaseSensitive(it, "lon");
            const cJSON *dn = cJSON_GetObjectItemCaseSensitive(it, "display_name");
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive(it, "name");
            if (!cJSON_IsString(lat) || !cJSON_IsString(lon) || !cJSON_IsString(dn)) {
                continue;
            }
            phone_place_t &r = s_res[n];
            r.lat = strtod(lat->valuestring, nullptr);
            r.lon = strtod(lon->valuestring, nullptr);
            const char *full = dn->valuestring;
            if (cJSON_IsString(nm) && nm->valuestring[0]) {
                strlcpy(r.name, nm->valuestring, sizeof(r.name));
            } else {
                const char *c = strchr(full, ',');
                snprintf(r.name, sizeof(r.name), "%.*s", static_cast<int>(c ? c - full : strlen(full)), full);
            }
            /* the area: the full name without the name in front */
            const size_t nl = strlen(r.name);
            const char *rest = strncmp(full, r.name, nl) == 0 && full[nl] == ',' ? full + nl + 1 : full;
            while (*rest == ' ') {
                rest++;
            }
            strlcpy(r.area, rest, sizeof(r.area));
            addr_levels(cJSON_GetObjectItemCaseSensitive(it, "address"), r);
            n++;
        }
        cJSON_Delete(root);
        free(body);
    }
    ESP_LOGI(TAG, "place search: HTTP %d, %d results", status, n);
    s_res_n = n;
    s_status = status;
    s_state = status == 200 ? PHONE_PLACE_DONE : PHONE_PLACE_FAILED;
    vTaskDelete(nullptr);
}

} // namespace

extern "C" bool phone_place_parse_coords(const char *s, double *lat, double *lon)
{
    char *e;
    *lat = strtod(s, &e);
    if (e == s) {
        return false;
    }
    const char *p = e;
    while (*p == ' ' || *p == ',' || *p == ';') {
        p++;
    }
    if (p == e) {
        return false;
    }
    *lon = strtod(p, &e);
    if (e == p) {
        return false;
    }
    while (*e == ' ') {
        e++;
    }
    return *e == 0 && fabs(*lat) <= 90.0 && fabs(*lon) <= 180.0;
}

extern "C" const char *phone_place_lang(void)
{
    return phone_lang_get() == PHONE_LANG_VI ? "vi" : "en";
}

extern "C" int phone_place_get(const char *path, char *body, int len)
{
    for (;;) {
        const int64_t now = esp_timer_get_time();
        int64_t last = s_last_us.load();
        if (now - last >= GAP_US) {
            if (s_last_us.compare_exchange_strong(last, now)) {
                break;
            }
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS((GAP_US - (now - last)) / 1000 + 1));
    }
    char url[560];
    snprintf(url, sizeof(url), "%s%s", HOST, path);
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 10000;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 1024;
    cfg.user_agent = user_agent();
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    int status = 0, got = 0;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client && esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        int n;
        while (got < len - 1 && (n = esp_http_client_read(client, body + got, len - 1 - got)) > 0) {
            got += n;
        }
        status = esp_http_client_get_status_code(client);
    } else {
        ESP_LOGW(TAG, "Nominatim: request failed");
    }
    body[got] = 0;
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    /* the request and the answer hold a place: only the status and the size go to the log */
    ESP_LOGD(TAG, "Nominatim: HTTP %d, %d bytes", status, got);
    return status;
}

extern "C" bool phone_place_search_start(const char *query)
{
    int idle = PHONE_PLACE_IDLE;
    if (!s_state.compare_exchange_strong(idle, PHONE_PLACE_BUSY)) {
        return false;
    }
    strlcpy(s_query, query, sizeof(s_query));
    if (xTaskCreate(search_task, "place_find", 8192, nullptr, 3, nullptr) != pdPASS) {
        s_state = PHONE_PLACE_IDLE;
        return false;
    }
    return true;
}

extern "C" phone_place_state_t phone_place_search_take(phone_place_t *out, int max, int *n, int *status)
{
    const int st = s_state.load();
    if (st != PHONE_PLACE_DONE && st != PHONE_PLACE_FAILED) {
        return static_cast<phone_place_state_t>(st);
    }
    const int k = s_res_n < max ? s_res_n : max;
    for (int i = 0; i < k; i++) {
        out[i] = s_res[i];
    }
    *n = st == PHONE_PLACE_DONE ? k : 0;
    *status = s_status;
    s_state = PHONE_PLACE_IDLE;
    return static_cast<phone_place_state_t>(st);
}
