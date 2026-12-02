/* The cities of the Weather app: see phone_weather_cities.h */
#include "phone_weather_cities.h"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <vector>
#ifndef WX_CITIES_HOST_TEST
#include "esp_log.h"
#include "phone_paths.h"
#define CITIES_FILE PHONE_SD_APPDATA "/weather/cities.txt"
#else
#define ESP_LOGI(tag, ...) (printf(__VA_ARGS__), printf("\n"))
#define ESP_LOGW ESP_LOGI
#define ESP_LOGE ESP_LOGI
static int phone_sd_make_dirs(const char *) { return 0; }
#endif

namespace {

const char *TAG = "phone_wx_cities";

const WxCity BUILT_IN[] = {
    {"Hà Nội", "21.0285", "105.8542"},
    {"TP. Hồ Chí Minh", "10.8231", "106.6297"},
    {"Đà Nẵng", "16.0544", "108.2022"},
    {"Hải Phòng", "20.8449", "106.6881"},
    {"Cần Thơ", "10.0452", "105.7469"},
    {"Huế", "16.4637", "107.5909"},
    {"Nha Trang", "12.2388", "109.1967"},
    {"Đà Lạt", "11.9404", "108.4583"},
    {"Vũng Tàu", "10.4114", "107.1362"},
    {"Quy Nhơn", "13.7830", "109.2197"},
    {"Buôn Ma Thuột", "12.6667", "108.0500"},
    {"Vinh", "18.6796", "105.6813"},
    {"Hạ Long", "20.9712", "107.0448"},
    {"Phú Quốc", "10.2899", "103.9840"},
};

std::vector<WxCity> s_list;
bool s_from_card;

char *trim(char *s)
{
    while (isspace(static_cast<unsigned char>(*s))) {
        s++;
    }
    char *e = s + strlen(s);
    while (e > s && isspace(static_cast<unsigned char>(e[-1]))) {
        *--e = '\0';
    }
    return s;
}

/* The whole list into the file: a new file first, then it takes the place of the old one */
bool save(const std::vector<WxCity> &list)
{
#ifdef WX_CITIES_HOST_TEST
    const char *path = getenv("WX_CITIES_FILE");
#else
    const char *path = CITIES_FILE;
#endif
    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    phone_sd_make_dirs(path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        ESP_LOGE(TAG, "cannot write %s", tmp);
        return false;
    }
    bool ok = fputs("# Thành phố cho app Thời tiết, mỗi dòng: Tên;vĩ độ;kinh độ\n"
                    "# Cities of the Weather app, one a line: Name;latitude;longitude\n", f) >= 0;
    for (const WxCity &c : list) {
        ok = ok && fprintf(f, "%s;%s;%s\n", c.name, c.lat, c.lon) > 0;
    }
    ok = (fclose(f) == 0) && ok;
    if (ok) {
        remove(path);                           /* FAT: rename does not replace a file */
        ok = rename(tmp, path) == 0;
    }
    if (!ok) {
        ESP_LOGE(TAG, "cannot write %s", path);
        remove(tmp);
    }
    return ok;
}

} // namespace

void wx_coord_text(int v, char *out, unsigned len)
{
    char buf[24];
    snprintf(buf, sizeof(buf), "%s%d.%04d", v < 0 ? "-" : "", abs(v) / 10000, abs(v) % 10000);
    if (len) {
        const size_t n = strlen(buf) < len ? strlen(buf) : len - 1;
        memcpy(out, buf, n);
        out[n] = '\0';
    }
}

bool wx_coord_parse(const char *s, int limit, int &out)
{
    /* by hand: digits, one dot, up to 4 decimals used (more are dropped, not rounded) */
    const char *p = s;
    const bool neg = *p == '-';
    if (*p == '-' || *p == '+') {
        p++;
    }
    long whole = 0, frac = 0;
    int digits = 0, decimals = 0;
    for (; isdigit(static_cast<unsigned char>(*p)); p++, digits++) {
        whole = whole * 10 + (*p - '0');
        if (whole > limit) {
            return false;
        }
    }
    if (*p == '.') {
        for (p++; isdigit(static_cast<unsigned char>(*p)); p++) {
            if (decimals < 4) {
                frac = frac * 10 + (*p - '0');
                decimals++;
            }
            digits++;
        }
    }
    if (*p != '\0' || digits == 0) {
        return false;
    }
    for (; decimals < 4; decimals++) {
        frac *= 10;
    }
    const long v = whole * 10000 + frac;
    if (v > static_cast<long>(limit) * 10000) {
        return false;
    }
    out = static_cast<int>(neg ? -v : v);
    return true;
}

bool wx_city_parse(const char *line, WxCity &c)
{
    char buf[160];
    if (strlen(line) >= sizeof(buf)) {
        return false;
    }
    strcpy(buf, line);
    char *s = trim(buf);
    if (*s == '\0' || *s == '#') {
        return false;
    }
    /* the last two fields are the coordinates, so a name may hold ";" */
    char *b = strrchr(s, ';');
    if (!b) {
        return false;
    }
    *b = '\0';
    char *a = strrchr(s, ';');
    if (!a) {
        return false;
    }
    *a = '\0';
    const char *name = trim(s);
    int lat, lon;
    if (!*name || strlen(name) >= sizeof(c.name) || !wx_coord_parse(trim(a + 1), 90, lat) ||
            !wx_coord_parse(trim(b + 1), 180, lon)) {
        return false;
    }
    strcpy(c.name, name);
    wx_coord_text(lat, c.lat, sizeof(c.lat));
    wx_coord_text(lon, c.lon, sizeof(c.lon));
    return true;
}

const WxCity *wx_cities_built_in(int *n)
{
    *n = sizeof(BUILT_IN) / sizeof(BUILT_IN[0]);
    return BUILT_IN;
}

void wx_cities_load(void)
{
#ifdef WX_CITIES_HOST_TEST
    const char *path = getenv("WX_CITIES_FILE");
#else
    const char *path = CITIES_FILE;
#endif
    s_list.clear();
    s_from_card = false;
    FILE *f = fopen(path, "r");
    if (f) {
        char line[200];
        int bad = 0;
        while (fgets(line, sizeof(line), f) && static_cast<int>(s_list.size()) < WX_CITIES_MAX) {
            WxCity c;
            if (wx_city_parse(line, c)) {
                s_list.push_back(c);
            } else {
                const char *t = line;
                while (isspace(static_cast<unsigned char>(*t))) {
                    t++;
                }
                bad += *t && *t != '#';
            }
        }
        fclose(f);
        s_from_card = true;
        ESP_LOGI(TAG, "%d cities from the card, %d bad lines", static_cast<int>(s_list.size()), bad);
    }
    if (!s_from_card) {
        s_list.assign(std::begin(BUILT_IN), std::end(BUILT_IN));
    }
}

bool wx_cities_from_card(void)
{
    return s_from_card;
}

int wx_cities_count(void)
{
    return static_cast<int>(s_list.size());
}

const WxCity &wx_city_at(int i)
{
    return s_list[i];
}

int wx_cities_find(const char *lat, const char *lon)
{
    for (size_t i = 0; i < s_list.size(); i++) {
        if (strcmp(s_list[i].lat, lat) == 0 && strcmp(s_list[i].lon, lon) == 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool wx_cities_add(const WxCity &c)
{
    if (static_cast<int>(s_list.size()) >= WX_CITIES_MAX) {
        return false;
    }
    std::vector<WxCity> next = s_list;
    next.push_back(c);
    if (!save(next)) {
        return false;
    }
    s_list.swap(next);
    s_from_card = true;
    return true;
}

bool wx_cities_remove(int i)
{
    if (i < 0 || i >= static_cast<int>(s_list.size())) {
        return false;
    }
    std::vector<WxCity> next = s_list;
    next.erase(next.begin() + i);
    if (!save(next)) {
        return false;
    }
    s_list.swap(next);
    s_from_card = true;
    return true;
}
