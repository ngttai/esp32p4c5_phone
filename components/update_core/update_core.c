#include "update_core.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"

/* ---------------------------------------------------------------- version */

typedef struct {
    bool ok;
    unsigned long x, y, z;
    int release;     /* 0 = -beta.N, 1 = plain release */
    unsigned long beta_n;
    int dev;         /* git-describe suffix (-K-g<hash> and/or -dirty) */
    unsigned long k; /* commits since tag */
} ver_t;

static bool parse_num(const char **p, unsigned long *out)
{
    const char *s = *p;
    if (!isdigit((unsigned char)*s)) return false;
    unsigned long v = 0;
    while (isdigit((unsigned char)*s)) {
        if (v > 100000000UL) return false;  /* overflow guard */
        v = v * 10 + (unsigned long)(*s - '0');
        s++;
    }
    *out = v;
    *p = s;
    return true;
}

static bool eat(const char **p, const char *lit)
{
    size_t n = strlen(lit);
    if (strncmp(*p, lit, n) != 0) return false;
    *p += n;
    return true;
}

static ver_t ver_parse(const char *s)
{
    ver_t v;
    memset(&v, 0, sizeof v);
    if (!s) return v;
    if (!eat(&s, "v") && !eat(&s, "V")) return v;
    if (!parse_num(&s, &v.x) || !eat(&s, ".") || !parse_num(&s, &v.y) ||
        !eat(&s, ".") || !parse_num(&s, &v.z)) return v;
    v.release = 1;
    if (eat(&s, "-beta.")) {
        v.release = 0;
        if (!parse_num(&s, &v.beta_n)) return v;
    }
    /* optional -K-g<hex> */
    const char *save = s;
    if (eat(&s, "-") && parse_num(&s, &v.k) && eat(&s, "-g") && isxdigit((unsigned char)*s)) {
        while (isxdigit((unsigned char)*s)) s++;
        v.dev = 1;
    } else {
        s = save;
        v.k = 0;
    }
    if (eat(&s, "-dirty")) v.dev = 1;
    if (*s != '\0') return v;  /* trailing junk -> unparsable */
    v.ok = true;
    return v;
}

static int cmp_ul(unsigned long a, unsigned long b)
{
    return (a > b) - (a < b);
}

int uc_version_compare(const char *a, const char *b)
{
    ver_t va = ver_parse(a), vb = ver_parse(b);
    if (!va.ok || !vb.ok) {
        if (!va.ok && !vb.ok) {
            if (a == b) return 0;
            if (!a) return -1;
            if (!b) return 1;
            int c = strcmp(a, b);
            return (c > 0) - (c < 0);
        }
        return va.ok ? 1 : -1;
    }
    int c;
    if ((c = cmp_ul(va.x, vb.x))) return c;
    if ((c = cmp_ul(va.y, vb.y))) return c;
    if ((c = cmp_ul(va.z, vb.z))) return c;
    /* tier: beta < release+dev-suffix < plain release */
    int ta = va.release ? (va.dev ? 1 : 2) : 0;
    int tb = vb.release ? (vb.dev ? 1 : 2) : 0;
    if ((c = ta - tb)) return c;
    if (ta == 0 && (c = cmp_ul(va.beta_n, vb.beta_n))) return c;
    if ((c = va.dev - vb.dev)) return c;
    return cmp_ul(va.k, vb.k);
}

/* ---------------------------------------------------------------- channel */

/* truncate: cut overlong strings at a UTF-8 character boundary instead of failing */
static bool copy_str(const cJSON *obj, const char *key, char *dst, size_t cap, bool required, bool truncate)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(it) || !it->valuestring) {
        dst[0] = '\0';
        return !required;
    }
    size_t n = strlen(it->valuestring);
    if (n >= cap) {
        if (!truncate) return false;
        n = cap - 1;
        while (n > 0 && ((unsigned char)it->valuestring[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, it->valuestring, n);
    dst[n] = '\0';
    return true;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* "size": integer 1..UINT32_MAX */
static bool get_size(const cJSON *root, uint32_t *out)
{
    const cJSON *sz = cJSON_GetObjectItemCaseSensitive(root, "size");
    if (!cJSON_IsNumber(sz) || !(sz->valuedouble >= 1 && sz->valuedouble <= 4294967295.0) ||
        sz->valuedouble != (double)(uint32_t)sz->valuedouble) return false;
    *out = (uint32_t)sz->valuedouble;
    return true;
}

/* `key`: exactly 64 hex chars, either case. `out` may be partly written when this returns false. */
static bool get_sha256_key(const cJSON *root, const char *key, uint8_t out[32])
{
    const cJSON *h = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsString(h) || !h->valuestring || strlen(h->valuestring) != 64) return false;
    for (int i = 0; i < 32; i++) {
        int hi = hex_val(h->valuestring[2 * i]), lo = hex_val(h->valuestring[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

/* "sha256": exactly 64 hex chars, either case */
static bool get_sha256(const cJSON *root, uint8_t out[32])
{
    return get_sha256_key(root, "sha256", out);
}

/* 32 bytes -> 64 lowercase hex chars + NUL */
static void sha_hex(const uint8_t sha[32], char hex[65])
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        hex[2 * i] = hx[sha[i] >> 4];
        hex[2 * i + 1] = hx[sha[i] & 0xF];
    }
    hex[64] = '\0';
}

bool uc_channel_parse(const char *json, uc_channel_t *out)
{
    if (!json || !out) return false;
    cJSON *root = cJSON_ParseWithOpts(json, NULL, 1);
    if (!root) return false;
    uc_channel_t c;
    memset(&c, 0, sizeof c);
    bool ok = cJSON_IsObject(root) &&
              copy_str(root, "version", c.version, sizeof c.version, true, false) &&
              copy_str(root, "url", c.url, sizeof c.url, true, false) &&
              copy_str(root, "notes_vi", c.notes_vi, sizeof c.notes_vi, false, true) &&
              copy_str(root, "notes_en", c.notes_en, sizeof c.notes_en, false, true);
    if (ok) ok = get_size(root, &c.size) && get_sha256(root, c.sha256);
    if (ok) {
        const cJSON *mu = cJSON_GetObjectItemCaseSensitive(root, "min_updater");
        if (mu) {
            ok = cJSON_IsNumber(mu) && mu->valuedouble >= 0 && mu->valuedouble <= 1000000 &&
                 mu->valuedouble == (double)(int)mu->valuedouble;
            if (ok) c.min_updater = (int)mu->valuedouble;
        }
        const cJSON *co = cJSON_GetObjectItemCaseSensitive(root, "cable_only");
        if (co) {
            ok = ok && cJSON_IsBool(co);
            c.cable_only = cJSON_IsTrue(co);
        }
    }
    cJSON_Delete(root);
    if (!ok) return false;
    *out = c;
    return true;
}

/* ------------------------------------------------------------------ image */

/* Layouts per ESP-IDF 6.1 esp_app_format.h / esp_app_desc.h (little-endian). */
#define IMG_MAGIC          0xE9
#define APP_DESC_MAGIC     0xABCD5432u
#define IMG_HDR_SIZE       24
#define SEG_HDR_SIZE       8
#define APP_DESC_OFF       (IMG_HDR_SIZE + SEG_HDR_SIZE)
#define APP_DESC_PROJ_OFF  48   /* magic4 secure4 reserv1 8 version32 */
#define APP_DESC_PROJ_LEN  32
#define MIN_HEAD_LEN       (APP_DESC_OFF + APP_DESC_PROJ_OFF + APP_DESC_PROJ_LEN)

#define HDR_CHIP_ID_OFF    12
#define HDR_MIN_REV_OFF    15   /* min_chip_rev_full */
#define HDR_MAX_REV_OFF    17   /* max_chip_rev_full */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uc_img_result_t uc_image_check(const uint8_t *head, size_t len, uint16_t chip_id,
                               uint16_t chip_rev_full, const char *project)
{
    if (!head || len < MIN_HEAD_LEN) return UC_IMG_TOO_SHORT;
    if (head[0] != IMG_MAGIC) return UC_IMG_BAD_MAGIC;
    if (rd32(head + APP_DESC_OFF) != APP_DESC_MAGIC) return UC_IMG_BAD_MAGIC;
    if (rd16(head + HDR_CHIP_ID_OFF) != chip_id) return UC_IMG_WRONG_CHIP;
    uint16_t min_rev = rd16(head + HDR_MIN_REV_OFF);
    uint16_t max_rev = rd16(head + HDR_MAX_REV_OFF);
    if (chip_rev_full < min_rev) return UC_IMG_WRONG_REV;
    /* 0xFFFF means "unset" in IDF's bootloader_common check */
    if (max_rev != 0xFFFF && chip_rev_full > max_rev) return UC_IMG_WRONG_REV;

    const char *name = (const char *)head + APP_DESC_OFF + APP_DESC_PROJ_OFF;
    size_t nlen = strnlen(name, APP_DESC_PROJ_LEN);
    if (!project || nlen == APP_DESC_PROJ_LEN || strlen(project) != nlen ||
        memcmp(name, project, nlen) != 0) return UC_IMG_WRONG_PROJECT;
    return UC_IMG_OK;
}

/* ------------------------------------------------------------------ state */

bool uc_state_parse(const char *json, uc_state_t *out)
{
    if (!json || !out) return false;
    cJSON *root = cJSON_ParseWithOpts(json, NULL, 1);
    if (!root) return false;
    uc_state_t s;
    memset(&s, 0, sizeof s);
    bool ok = cJSON_IsObject(root) &&
              copy_str(root, "request", s.request, sizeof s.request, false, false) &&
              copy_str(root, "result", s.result, sizeof s.result, false, false) &&
              copy_str(root, "failed_version", s.failed_version, sizeof s.failed_version, false, false);
    if (ok) {
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "tries");
        if (cJSON_IsNumber(t)) s.tries = t->valueint < 0 ? 0 : t->valueint;
        s.probation = get_sha256_key(root, "probation_sha", s.probation_sha);
        if (!s.probation) memset(s.probation_sha, 0, sizeof s.probation_sha);
        s.has_start = get_sha256_key(root, "start_sha", s.start_sha);
        if (!s.has_start) memset(s.start_sha, 0, sizeof s.start_sha);
    }
    cJSON_Delete(root);
    if (!ok) return false;
    *out = s;
    return true;
}

int uc_state_write(const uc_state_t *s, char *buf, size_t len)
{
    if (!s || !buf || len == 0) return -1;
    cJSON *o = cJSON_CreateObject();
    if (!o) return -1;
    bool added = cJSON_AddStringToObject(o, "request", s->request) &&
                 cJSON_AddStringToObject(o, "result", s->result) &&
                 cJSON_AddStringToObject(o, "failed_version", s->failed_version) &&
                 cJSON_AddNumberToObject(o, "tries", s->tries);
    if (added && s->probation) {
        char hex[65];
        sha_hex(s->probation_sha, hex);
        added = cJSON_AddStringToObject(o, "probation_sha", hex) != NULL;
    }
    if (added && s->has_start) {
        char hex[65];
        sha_hex(s->start_sha, hex);
        added = cJSON_AddStringToObject(o, "start_sha", hex) != NULL;
    }
    char *txt = added ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);
    if (!txt) return -1;
    size_t n = strlen(txt);
    int rc = -1;
    if (n < len) {
        memcpy(buf, txt, n + 1);
        rc = (int)n;
    }
    cJSON_free(txt);
    return rc;
}

/* -------------------------------------------------------------------- pkg */

bool uc_pkg_parse(const char *json, uc_pkg_t *out)
{
    if (!json || !out) return false;
    cJSON *root = cJSON_ParseWithOpts(json, NULL, 1);
    if (!root) return false;
    uc_pkg_t p;
    memset(&p, 0, sizeof p);
    bool ok = cJSON_IsObject(root) &&
              copy_str(root, "version", p.version, sizeof p.version, true, false) &&
              p.version[0] != '\0' && get_size(root, &p.size) && get_sha256(root, p.sha256);
    cJSON_Delete(root);
    if (!ok) return false;
    *out = p;
    return true;
}

int uc_pkg_write(const uc_pkg_t *p, char *buf, size_t len)
{
    if (!p || !buf || len == 0 || p->size == 0) return -1;
    size_t vlen = strnlen(p->version, sizeof p->version);
    if (vlen == 0 || vlen == sizeof p->version) return -1;
    char hex[65];
    sha_hex(p->sha256, hex);
    cJSON *o = cJSON_CreateObject();
    if (!o) return -1;
    bool added = cJSON_AddStringToObject(o, "version", p->version) &&
                 cJSON_AddNumberToObject(o, "size", (double)p->size) &&
                 cJSON_AddStringToObject(o, "sha256", hex);
    char *txt = added ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);
    if (!txt) return -1;
    size_t n = strlen(txt);
    int rc = -1;
    if (n < len) {
        memcpy(buf, txt, n + 1);
        rc = (int)n;
    }
    cJSON_free(txt);
    return rc;
}

/* ------------------------------------------------------------------ download helpers */

bool uc_should_offer(const char *cur, const uc_channel_t *ch, const char *failed_version, const char *skip_version)
{
    if (!ch || ch->version[0] == '\0') return false;
    if (uc_version_compare(ch->version, cur) <= 0) return false;
    if (failed_version && failed_version[0] && strcmp(ch->version, failed_version) == 0) return false;
    if (skip_version && skip_version[0] && strcmp(ch->version, skip_version) == 0) return false;
    if (ch->min_updater > UC_UPDATER_PROTOCOL) return false;
    return true;
}

int uc_range_header(uint32_t have, char *buf, size_t len)
{
    if (!buf || len == 0) return -1;
    if (have == 0) {
        buf[0] = '\0';
        return 0;
    }
    int n = snprintf(buf, len, "bytes=%lu-", (unsigned long)have);
    if (n < 0 || (size_t)n >= len) {
        buf[0] = '\0';
        return -1;
    }
    return n;
}

int uc_part_write(const uc_channel_t *c, char *buf, size_t len)
{
    if (!c || !buf || len == 0 || c->size == 0) return -1;
    static const char hx[] = "0123456789abcdef";
    char hex[65];
    for (int i = 0; i < 32; i++) {
        hex[2 * i] = hx[c->sha256[i] >> 4];
        hex[2 * i + 1] = hx[c->sha256[i] & 0xF];
    }
    hex[64] = '\0';
    cJSON *o = cJSON_CreateObject();
    if (!o) return -1;
    bool added = cJSON_AddStringToObject(o, "version", c->version) &&
                 cJSON_AddStringToObject(o, "url", c->url) &&
                 cJSON_AddNumberToObject(o, "size", (double)c->size) &&
                 cJSON_AddStringToObject(o, "sha256", hex);
    char *txt = added ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);
    if (!txt) return -1;
    size_t n = strlen(txt);
    int rc = -1;
    if (n < len) {
        memcpy(buf, txt, n + 1);
        rc = (int)n;
    }
    cJSON_free(txt);
    return rc;
}

bool uc_part_matches(const char *json, const uc_channel_t *c)
{
    uc_channel_t p;
    if (!json || !c || !uc_channel_parse(json, &p)) return false;
    return strcmp(p.version, c->version) == 0 && strcmp(p.url, c->url) == 0 && p.size == c->size &&
           memcmp(p.sha256, c->sha256, 32) == 0;
}

bool uc_full_image_url(const uc_channel_t *c, char *buf, size_t len)
{
    if (!c || !buf || len == 0) return false;
    const char *slash = strrchr(c->url, '/');
    const char *name = slash ? slash + 1 : c->url;
    const char *app = strstr(name, "-app-");
    if (!app) return false;
    size_t head = (size_t)(app - c->url);          /* up to and excluding "-app-" */
    const char *tail = app + 4;                    /* keeps the "-" after "app" */
    size_t need = head + strlen(tail) + 1;
    if (need > len) return false;
    memcpy(buf, c->url, head);
    memcpy(buf + head, tail, strlen(tail) + 1);
    return true;
}
