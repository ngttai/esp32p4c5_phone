/*
 * update_core - pure C helpers shared by the phone app and the SD-card updater
 * firmware. No FreeRTOS / IDF headers (host-testable). Needs cJSON.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UC_UPDATER_PROTOCOL 1

/*
 * Compare firmware versions "vX.Y.Z[-beta.N][-K-g<hash>][-dirty]".
 * Returns <0, 0, >0. beta < release; a git-describe dev suffix ranks just
 * above its base tag. Unparsable strings rank lowest (compared by strcmp
 * among themselves), never crash. NULL is treated as unparsable.
 */
int uc_version_compare(const char *a, const char *b);

typedef struct {
    char version[32];
    char url[256];
    uint32_t size;
    uint8_t sha256[32];
    int min_updater;
    bool cable_only;
    char notes_vi[512];
    char notes_en[512];
} uc_channel_t;

/* Parse a channel manifest. Requires version, url, size, sha256 (64 hex). */
bool uc_channel_parse(const char *json, uc_channel_t *out);

typedef enum {
    UC_IMG_OK,
    UC_IMG_BAD_MAGIC,
    UC_IMG_WRONG_CHIP,
    UC_IMG_WRONG_REV,
    UC_IMG_WRONG_PROJECT,
    UC_IMG_TOO_SHORT,
} uc_img_result_t;

/* Validate the first bytes of an app image (needs >= 112 bytes). */
uc_img_result_t uc_image_check(const uint8_t *head, size_t len, uint16_t chip_id,
                               uint16_t chip_rev_full, const char *project);

typedef struct {
    char request[12];        /* "", "install", "restore", "file", "menu" */
    char result[16];
    char failed_version[32];
    int tries;
    /* Probation marker (state.json "probation_sha", 64 hex): sha256 of the image the updater is writing / has just
     * written to ota_0. When that image is then ABORTED (reset before the phone confirmed it) the updater restores
     * previous.bin by itself; any other ABORTED image gets the menu. The updater clears it when it starts the phone
     * by hand. Readers that only change other fields keep it (parse -> write round trip). */
    bool probation;
    uint8_t probation_sha[32];
    /* state.json "start_sha" (64 hex): sha256 of the valid image that was in ota_0 when the updater started the
     * pending install/restore (has_start = false when ota_0 held no valid image). A resumed request whose ota_0 is
     * neither this image nor the probation image was replaced by a cable flash: the updater drops the request. */
    bool has_start;
    uint8_t start_sha[32];
} uc_state_t;

/* All fields optional; missing ones are left empty/0. A "probation_sha" / "start_sha" that is not 64 hex chars is
 * ignored (probation / has_start = false) rather than failing the whole state. */
bool uc_state_parse(const char *json, uc_state_t *out);
/* Returns bytes written (excluding NUL) or -1 if len is too small. */
int uc_state_write(const uc_state_t *s, char *buf, size_t len);

/*
 * Package descriptor next to an image on the card: system/update/new.json (written by the phone after a
 * download) and system/update/previous.json (written by the updater after a backup of ota_0).
 * Format (one object, other keys ignored):
 *   {"version":"v0.4.0","size":13918656,"sha256":"<64 hex chars, lowercase when written>"}
 * version: 1..31 chars (esp_app_desc_t.version); size: 1..4294967295; sha256 of the first `size` bytes.
 */
typedef struct {
    char version[32];
    uint32_t size;
    uint8_t sha256[32];
} uc_pkg_t;

/* All three keys required. */
bool uc_pkg_parse(const char *json, uc_pkg_t *out);
/* Returns bytes written (excluding NUL) or -1 if len is too small / version empty / size 0. */
int uc_pkg_write(const uc_pkg_t *p, char *buf, size_t len);

/*
 * Should the phone offer `ch` as an update over the running version `cur`? Only when it is newer than `cur`, is not
 * `failed_version` (state.json: the updater could not run it) nor `skip_version` (the phone's own persistent
 * "do not offer" record, NVS "upd_skip") and does not need a newer updater (min_updater > UC_UPDATER_PROTOCOL).
 * NULL / empty failed_version and skip_version block nothing. cable_only manifests are offered (the page shows the
 * cable notice).
 */
bool uc_should_offer(const char *cur, const uc_channel_t *ch, const char *failed_version, const char *skip_version);

/*
 * Value of the HTTP "Range" header to continue a download that already has `have` bytes: "bytes=<have>-".
 * Returns its length, 0 when have == 0 (a plain GET, no header), -1 when buf is NULL or too small.
 */
int uc_range_header(uint32_t have, char *buf, size_t len);

/*
 * Sidecar next to new.bin.part (new.part.json): which download the partial bytes belong to. A partial file is only
 * continued when the sidecar matches the manifest entry in version, url, size and sha256 (notes and min_updater are
 * not compared). uc_part_write returns bytes written (excluding NUL) or -1.
 */
int uc_part_write(const uc_channel_t *c, char *buf, size_t len);
bool uc_part_matches(const char *json, const uc_channel_t *c);

/*
 * URL of the 16 MB merged image of the same release (for "cable_only" manifests): the app image URL
 * ".../esp32p4c5_phone-app-vX.Y.Z.bin" with "-app-" taken out of the file name. false when the file name has no
 * "-app-" or buf is too small.
 */
bool uc_full_image_url(const uc_channel_t *c, char *buf, size_t len);

#ifdef __cplusplus
}
#endif
