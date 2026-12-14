#include "phone_wall_fmt.h"

#include <string.h>
#include <strings.h>

#define BLUR_RADIUS 12
#define BLUR_PASSES 3

/* Output size of a block scaled by steps / 16, as ESP-IDF's ppa_srm.c computes it */
static int ppa_out(int block, int steps)
{
    return (steps / 16) * block + (steps % 16) * block / 16;
}

/* Smallest even block whose scaled size reaches want, or 0 when the picture side is too short */
static int even_block(int side, int want, int steps)
{
    int b = (16 * want + steps - 1) / steps;
    b = (b + 1) & ~1;
    if (b > (side & ~1)) {
        return 0;
    }
    while (ppa_out(b, steps) < want) {  /* the int part and the fraction floor separately */
        b += 2;
        if (b > (side & ~1)) {
            return 0;
        }
    }
    return b;
}

bool phone_wall_cover(int sw, int sh, int dw, int dh, phone_wall_cover_t *c)
{
    if (!c || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || sw > PHONE_WALL_MAX_SIDE || sh > PHONE_WALL_MAX_SIDE) {
        return false;
    }
    const int sx = (16 * dw + sw - 1) / sw;
    const int sy = (16 * dh + sh - 1) / sh;
    for (int steps = sx > sy ? sx : sy; steps < 16 * 16; steps++) {
        const int bw = even_block(sw, dw, steps);
        const int bh = even_block(sh, dh, steps);
        if (!bw || !bh) {
            continue;
        }
        c->steps = steps;
        c->block_w = bw;
        c->block_h = bh;
        c->block_x = ((sw - bw) / 2) & ~1;
        c->block_y = (sh - bh) / 2;
        c->out_w = ppa_out(bw, steps);
        c->out_h = ppa_out(bh, steps);
        return true;
    }
    return false;
}

int phone_wall_default_index(const char *src)
{
    if (!src || strncmp(src, "def:", 4) != 0 || src[4] < '0' || src[4] > '9' || src[5] != '\0') {
        return -1;
    }
    const int n = src[4] - '0';
    return n < PHONE_WALL_DEFAULTS ? n : -1;
}

bool phone_wall_src_ok(const char *src)
{
    if (!src || !*src) {
        return false;
    }
    if (phone_wall_default_index(src) >= 0) {
        return true;
    }
    const size_t len = strlen(src);
    if (len >= PHONE_WALL_SRC_MAX || src[0] == '.' || strchr(src, '/') || strchr(src, '\\')) {
        return false;
    }
    const char *dot = strrchr(src, '.');
    return dot && dot != src && (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0);
}

uint32_t phone_wall_hash(const char *src, bool blur)
{
    uint32_t h = 2166136261u;
    for (const char *p = src ? src : ""; *p; p++) {
        h = (h ^ (uint8_t)*p) * 16777619u;
    }
    h = (h ^ (blur ? 1u : 0u)) * 16777619u;
    return (h ^ PHONE_WALL_CACHE_VER) * 16777619u;
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

void phone_wall_header_write(uint8_t out[PHONE_WALL_HEADER_SIZE], int w, int h, uint32_t hash)
{
    memcpy(out, "PWAL", 4);
    put16(out + 4, (uint32_t)w);
    put16(out + 6, (uint32_t)h);
    put32(out + 8, hash);
    put32(out + 12, 0);
}

bool phone_wall_header_check(const uint8_t in[PHONE_WALL_HEADER_SIZE], int w, int h, uint32_t hash)
{
    uint8_t want[PHONE_WALL_HEADER_SIZE];
    phone_wall_header_write(want, w, h, hash);
    return memcmp(in, want, 12) == 0;  /* the reserved word is not checked */
}

/* One box blur pass over n pixels of 3 bytes, step bytes apart, with edge clamping */
static void box_blur_line(uint8_t *px, int n, int step, uint8_t *tmp)
{
    for (int i = 0; i < n; i++) {
        memcpy(tmp + i * 3, px + i * step, 3);
    }
    const int win = 2 * BLUR_RADIUS + 1;
    for (int c = 0; c < 3; c++) {
        int sum = 0;
        for (int k = -BLUR_RADIUS; k <= BLUR_RADIUS; k++) {
            const int j = k < 0 ? 0 : (k > n - 1 ? n - 1 : k);
            sum += tmp[j * 3 + c];
        }
        for (int i = 0; i < n; i++) {
            px[i * step + c] = (uint8_t)(sum / win);
            const int add = i + BLUR_RADIUS + 1 < n - 1 ? i + BLUR_RADIUS + 1 : n - 1;
            const int sub = i - BLUR_RADIUS > 0 ? i - BLUR_RADIUS : 0;
            sum += tmp[add * 3 + c] - tmp[sub * 3 + c];
        }
    }
}

void phone_wall_blur_rgb888(uint8_t *px, int w, int h, uint8_t *tmp)
{
    const int stride = w * 3;
    for (int pass = 0; pass < BLUR_PASSES; pass++) {
        for (int y = 0; y < h; y++) {
            box_blur_line(px + y * stride, w, 3, tmp);
        }
        for (int x = 0; x < w; x++) {
            box_blur_line(px + x * 3, h, stride, tmp);
        }
    }
}

void phone_wall_darken_to_rgb565(const uint8_t *bgr, uint16_t *out, int w, int h, int y0, int pct)
{
    static const uint8_t bayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    size_t i = 0;
    for (int y = 0; y < h; y++) {
        const uint8_t *row = bayer[(y0 + y) & 3];
        for (int x = 0; x < w; x++, i++) {
            const int t = row[x & 3];               /* 0..15: half a 5-bit step at most, a quarter of 6-bit */
            int b = bgr[i * 3] * pct / 100 + (t >> 1);
            int g = bgr[i * 3 + 1] * pct / 100 + (t >> 2);
            int r = bgr[i * 3 + 2] * pct / 100 + (t >> 1);
            b = b > 255 ? 255 : b;
            g = g > 255 ? 255 : g;
            r = r > 255 ? 255 : r;
            out[i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
}
