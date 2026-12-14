/* Host-side tests for phone_wall_fmt (no IDF needed). Run: test_host/run.sh */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "phone_wall_fmt.h"

/* The PPA output size for a block, as ESP-IDF computes it (ppa_srm.c: int part + frag / 16, floored) */
static int ppa_out(int block, int steps)
{
    return (steps / 16) * block + (steps % 16) * block / 16;
}

static void check_cover(int sw, int sh)
{
    phone_wall_cover_t c;
    assert(phone_wall_cover(sw, sh, 480, 800, &c));
    /* the block lies in the picture, even sizes and offsets (PPA RGB565 rules are met with room) */
    assert(c.block_w > 0 && c.block_h > 0);
    assert(c.block_x >= 0 && c.block_y >= 0);
    assert(c.block_x + c.block_w <= sw && c.block_y + c.block_h <= sh);
    assert(c.block_w % 2 == 0 && c.block_h % 2 == 0 && c.block_x % 2 == 0);
    /* centered within 2 px */
    assert(abs((sw - c.block_w) - 2 * c.block_x) <= 2);
    assert(abs((sh - c.block_h) - 2 * c.block_y) <= 2);
    /* the PPA output is what we planned and covers the screen */
    assert(c.steps >= 1 && c.steps < 16 * 16);
    assert(ppa_out(c.block_w, c.steps) == c.out_w && ppa_out(c.block_h, c.steps) == c.out_h);
    assert(c.out_w >= 480 && c.out_h >= 800);
    /* the part cut away after scaling is small: two source pixels scaled (the even rounding), plus one */
    assert(c.out_w - 480 <= 2 * (c.steps / 16) + 3 && c.out_h - 800 <= 2 * (c.steps / 16) + 3);
    printf("  %4dx%-4d -> block %4dx%-4d at %3d,%-3d steps %3d out %dx%d\n", sw, sh, c.block_w, c.block_h,
           c.block_x, c.block_y, c.steps, c.out_w, c.out_h);
}

static void test_cover(void)
{
    puts("cover:");
    check_cover(480, 800);    /* same size: 1:1 */
    check_cover(2048, 1536);  /* 4:3 landscape camera photo */
    check_cover(1536, 2048);  /* 4:3 portrait */
    check_cover(1920, 1080);
    check_cover(2048, 2048);
    check_cover(640, 480);    /* small: scaled up */
    check_cover(320, 240);
    check_cover(482, 802);
    check_cover(1000, 1000);
    check_cover(2048, 100);   /* panorama */
    check_cover(100, 2048);
    phone_wall_cover_t c;
    assert(!phone_wall_cover(0, 800, 480, 800, &c));
    assert(!phone_wall_cover(2049, 800, 480, 800, &c));  /* over the 2048 limit */
    assert(!phone_wall_cover(16, 16, 480, 800, &c));     /* would need more than 16x */
    puts("  ok");
}

static void test_src(void)
{
    puts("src:");
    assert(phone_wall_default_index("def:0") == 0);
    assert(phone_wall_default_index("def:2") == 2);
    assert(phone_wall_default_index("def:6") == 6);
    assert(phone_wall_default_index("def:7") == -1);
    assert(phone_wall_default_index("def:") == -1);
    assert(phone_wall_default_index("def:01") == -1);
    assert(phone_wall_default_index("IMG_1.jpg") == -1);
    assert(phone_wall_src_ok("def:1"));
    assert(phone_wall_src_ok("IMG_0412.jpg"));
    assert(phone_wall_src_ok("a.JPEG"));
    assert(!phone_wall_src_ok("def:7"));
    assert(!phone_wall_src_ok("photo.png"));
    assert(!phone_wall_src_ok("../x.jpg"));
    assert(!phone_wall_src_ok("sub/x.jpg"));
    assert(!phone_wall_src_ok(".jpg"));
    assert(!phone_wall_src_ok(""));
    assert(!phone_wall_src_ok(NULL));
    char longname[PHONE_WALL_SRC_MAX + 8];
    memset(longname, 'a', sizeof(longname));
    strcpy(longname + PHONE_WALL_SRC_MAX - 2, ".jpg");  /* one over the limit */
    assert(!phone_wall_src_ok(longname));
    puts("  ok");
}

static void test_header(void)
{
    puts("header:");
    const uint32_t h1 = phone_wall_hash("IMG_1.jpg", false);
    assert(h1 != phone_wall_hash("IMG_1.jpg", true));
    assert(h1 != phone_wall_hash("IMG_2.jpg", false));
    assert(h1 == phone_wall_hash("IMG_1.jpg", false));
    uint8_t hdr[PHONE_WALL_HEADER_SIZE];
    phone_wall_header_write(hdr, 480, 800, h1);
    assert(memcmp(hdr, "PWAL", 4) == 0);
    assert(phone_wall_header_check(hdr, 480, 800, h1));
    assert(!phone_wall_header_check(hdr, 480, 800, h1 ^ 1));
    assert(!phone_wall_header_check(hdr, 800, 480, h1));
    hdr[0] = 'X';
    assert(!phone_wall_header_check(hdr, 480, 800, h1));
    puts("  ok");
}

static void test_blur(void)
{
    puts("blur:");
    enum { W = 64, H = 40 };
    static uint8_t px[W * H * 3];
    uint8_t tmp[(W > H ? W : H) * 3];
    /* flat colour stays flat */
    for (int i = 0; i < W * H; i++) {
        px[i * 3] = 10; px[i * 3 + 1] = 100; px[i * 3 + 2] = 200;
    }
    phone_wall_blur_rgb888(px, W, H, tmp);
    for (int i = 0; i < W * H * 3; i += 3) {
        assert(px[i] == 10 && px[i + 1] == 100 && px[i + 2] == 200);
    }
    /* a bright 9x9 square spreads past its edge and loses its peak */
    memset(px, 0, sizeof(px));
    for (int y = H / 2 - 4; y <= H / 2 + 4; y++) {
        memset(px + (y * W + W / 2 - 4) * 3, 255, 9 * 3);
    }
    const int c = (H / 2 * W + W / 2) * 3;
    phone_wall_blur_rgb888(px, W, H, tmp);
    assert(px[c] < 255 && px[c] > 0);
    assert(px[c + 8 * 3] > 0);  /* 4 px outside the square */
    /* darken + pack: BGR bytes -> RGB565 at 65 % */
    uint8_t one[3] = {255, 255, 255};  /* B, G, R */
    uint16_t out;
    phone_wall_darken_to_rgb565(one, &out, 1, 1, 0, 65);     /* dither 0 at (0, 0) */
    assert(out == (uint16_t)(((165 >> 3) << 11) | ((165 >> 2) << 5) | (165 >> 3)));
    uint8_t red[3] = {0, 0, 255};
    phone_wall_darken_to_rgb565(red, &out, 1, 1, 0, 100);
    assert(out == 0xF800);
    uint8_t white[3] = {255, 255, 255};
    phone_wall_darken_to_rgb565(white, &out, 1, 1, 1, 100);  /* dither 12: no overflow past white */
    assert(out == 0xFFFF);
    /* dither: a flat 100 (between the 5-bit steps 96 and 104) averages back to 100 over a 4x4 tile */
    uint8_t flat[16 * 3];
    uint16_t tile[16];
    memset(flat, 100, sizeof(flat));
    phone_wall_darken_to_rgb565(flat, tile, 4, 4, 0, 100);
    int sum = 0, lo = 0;
    for (int i = 0; i < 16; i++) {
        const int r = (tile[i] >> 11) << 3;
        sum += r;
        lo += r == 96;
        assert(r == 96 || r == 104);
    }
    assert(sum == 100 * 16 && lo == 8);
    /* in place: packed over its own bytes */
    memset(flat, 200, sizeof(flat));
    phone_wall_darken_to_rgb565(flat, (uint16_t *)flat, 4, 4, 0, 100);
    assert((((uint16_t *)flat)[0] >> 11) << 3 == 200);
    puts("  ok");
}

int main(void)
{
    test_cover();
    test_src();
    test_header();
    test_blur();
    puts("all wall_fmt tests passed");
    return 0;
}
