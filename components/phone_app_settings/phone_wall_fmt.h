/*
 * Pure wallpaper helpers (no IDF): the PPA cover crop, wallpaper source names, the cache file header,
 * and the lock screen blur. Host-tested by test_host/run.sh; used by phone_wallpaper.cpp.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PHONE_WALL_DEFAULTS     7       /* "def:0" (the ESP-Brookesia wallpaper), "def:1" .. "def:6" (JPEG) */
#define PHONE_WALL_CACHE_VER    4       /* in the cache hash: raise it when the built pictures change */
#define PHONE_WALL_SRC_MAX      64      /* a source name is shorter than this */
#define PHONE_WALL_MAX_SIDE     2048    /* larger photos are refused, as in Gallery */
#define PHONE_WALL_HEADER_SIZE  16

/**
 * Scale and crop for the PPA so that a sw x sh picture covers dw x dh, centered:
 * the PPA reads block_w x block_h at (block_x, block_y), scales it by steps / 16 into out_w x out_h
 * (at least dw x dh, so the caller keeps the centered dw x dh of it).
 */
typedef struct {
    int block_x, block_y, block_w, block_h;
    int steps;              /* scale in 1/16, 1 .. 255 */
    int out_w, out_h;       /* PPA output, as ESP-IDF computes it */
} phone_wall_cover_t;

/* false when a side is 0 or over PHONE_WALL_MAX_SIDE, or the picture would need a scale of 16 or more */
bool phone_wall_cover(int sw, int sh, int dw, int dh, phone_wall_cover_t *c);

/* N for "def:N" (0 .. PHONE_WALL_DEFAULTS - 1), else -1 */
int phone_wall_default_index(const char *src);
/* "def:N", or a plain DCIM file name ending in .jpg / .jpeg (no folder, not hidden) */
bool phone_wall_src_ok(const char *src);

/* FNV-1a of the source name and the blur flag: what a cache file was built from */
uint32_t phone_wall_hash(const char *src, bool blur);
/* "PWAL", u16 w, u16 h, u32 hash, u32 0 (little endian) */
void phone_wall_header_write(uint8_t out[PHONE_WALL_HEADER_SIZE], int w, int h, uint32_t hash);
bool phone_wall_header_check(const uint8_t in[PHONE_WALL_HEADER_SIZE], int w, int h, uint32_t hash);

/* Three box blurs of radius 12 (close to a Gaussian) over w x h pixels of 3 bytes; tmp holds max(w, h) * 3 */
void phone_wall_blur_rgb888(uint8_t *px, int w, int h, uint8_t *tmp);
/* w x h pixels of B, G, R bytes kept at pct % and packed to RGB565 with a 4x4 ordered dither (no bands in
 * gradients); y0 = row of the first one on screen, for the dither phase. out may be the same memory as bgr
 * (each pixel is read ahead of where it is written). */
void phone_wall_darken_to_rgb565(const uint8_t *bgr, uint16_t *out, int w, int h, int y0, int pct);

#ifdef __cplusplus
}
#endif
