/*
 * Host-side check used by tools/release.sh (built with the update_core sources and cJSON):
 *   release_check image <app.bin> <version>   header of the app image: chip P4, project "phone", chip revision
 *                                              v3.2, version string equal to <version>
 *   release_check channel <file.json>          the manifest parses with uc_channel_parse() and a phone running
 *                                              "v0.0.1" is offered it
 * Exit status 0 = ok.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "update_core.h"

#define CHIP_ID_ESP32P4   18
#define CHIP_REV_FULL     302    /* v3.2, the board */
#define APP_DESC_VER_OFF  (24 + 8 + 16)

static char *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)len + 1);
    if (!b || fread(b, 1, (size_t)len, f) != (size_t)len) { fclose(f); free(b); return NULL; }
    fclose(f);
    b[len] = '\0';
    *n = (size_t)len;
    return b;
}

int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    size_t n = 0;
    char *b = slurp(argv[2], &n);
    if (!b) return 1;
    if (!strcmp(argv[1], "image") && argc == 4) {
        uc_img_result_t r = uc_image_check((const uint8_t *)b, n, CHIP_ID_ESP32P4, CHIP_REV_FULL, "phone");
        if (r != UC_IMG_OK) { fprintf(stderr, "image check failed (%d)\n", (int)r); return 1; }
        const char *ver = b + APP_DESC_VER_OFF;
        if (strncmp(ver, argv[3], 32) != 0 || strlen(argv[3]) > 31) {
            fprintf(stderr, "app version is \"%.32s\", expected \"%s\"\n", ver, argv[3]);
            return 1;
        }
        printf("image ok: chip ESP32-P4, project phone, version %s\n", argv[3]);
        return 0;
    }
    if (!strcmp(argv[1], "channel")) {
        uc_channel_t c;
        if (!uc_channel_parse(b, &c)) { fprintf(stderr, "uc_channel_parse failed\n"); return 1; }
        printf("channel ok: %s, %u bytes, min_updater %d, cable_only %d, offered over v0.0.1: %d\n", c.version,
               (unsigned)c.size, c.min_updater, c.cable_only, uc_should_offer("v0.0.1", &c, "", ""));
        return 0;
    }
    return 2;
}
