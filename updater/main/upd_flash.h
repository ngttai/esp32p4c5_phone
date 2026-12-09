/*
 * Flash and SD-card primitives of the updater (design 4.4-4.6): SHA-256 of a file or a partition, copy
 * partition -> file and file -> partition in 64 KB chunks, full app-image verification, small text files written
 * through "<name>.part" + rename. No UI and no policy here: the flows live in upd_flow.c.
 *
 * Only the partition handed in is ever erased/written; callers pass ota_0 only.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_partition.h"
#include "update_core.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UPD_DIR            "/sdcard/system/update"
#define UPD_PROJECT        "phone"
#define UPD_CHUNK          (64 * 1024)
#define UPD_HEAD_LEN       512   /* bytes read for uc_image_check */

/** Returned by every function below when the SD card / FAT failed (open, read, write, sync, rename). Other errors
 *  are flash (esp_partition_*) or crypto errors. Callers unmount the card on this one so that Retry remounts. */
#define UPD_ERR_SD         (ESP_ERR_INVALID_STATE + 0x7000)

/** Progress callback, 0..100. Called only when the percentage changes. May be NULL. */
typedef void (*upd_progress_fn)(int pct);

/** uc_image_check() against the running chip (ESP_CHIP_ID_ESP32P4, efuse revision) and project "phone". */
uc_img_result_t upd_flash_head_check(const uint8_t *head, size_t len);

/**
 * Is there a complete, valid "phone" app in partition `p`? esp_image_verify(ESP_IMAGE_VERIFY) (segments, checksum,
 * appended SHA-256) plus upd_flash_head_check() on its first bytes. On success fills `image_len` (whole image incl.
 * the appended hash) and `desc` (either may be NULL).
 */
esp_err_t upd_flash_image_verify(const esp_partition_t *p, uint32_t *image_len, esp_app_desc_t *desc);

/** SHA-256 of the first `len` bytes of partition `p`. */
esp_err_t upd_flash_sha256_part(const esp_partition_t *p, uint32_t len, uint8_t out[32], upd_progress_fn cb);

/** SHA-256 of the first `len` bytes of file `path` (error if the file is shorter). */
esp_err_t upd_flash_sha256_file(const char *path, uint32_t len, uint8_t out[32], upd_progress_fn cb);

/** File size in bytes, or -1 when the file cannot be stat'ed (errno tells ENOENT from an I/O error). */
long upd_flash_file_size(const char *path);

/**
 * Read the first UPD_HEAD_LEN bytes of `path` and run upd_flash_head_check() into `res`.
 * Returns ESP_OK (res valid), ESP_ERR_NOT_FOUND (no such file) or UPD_ERR_SD (open/read I/O error).
 */
esp_err_t upd_flash_file_head_check(const char *path, uc_img_result_t *res);

/**
 * Whole-image check of a file that has no json (and so no sha256 to compare): walks the segment headers to get the
 * image length, which must equal `size`, and checks the SHA-256 the build appends to the image. Catches a truncated
 * or damaged file before anything is written to flash.
 * Returns ESP_OK, ESP_ERR_INVALID_SIZE (length does not match: truncated or padded), ESP_ERR_NOT_SUPPORTED (image
 * has no appended SHA-256), ESP_ERR_INVALID_CRC (appended SHA-256 mismatch) or UPD_ERR_SD.
 */
esp_err_t upd_flash_file_image_check(const char *path, uint32_t size, upd_progress_fn cb);

/**
 * Copy the first `len` bytes of partition `p` into a new file `path` (truncated), fsync and close it.
 * `sha_out` gets the SHA-256 of the bytes read from flash. The file is removed again on error.
 */
esp_err_t upd_flash_part_to_file(const esp_partition_t *p, uint32_t len, const char *path, uint8_t sha_out[32],
                                 upd_progress_fn cb);

/**
 * Erase (4 KB aligned) and write the first `len` bytes of `path` into partition `p` from offset 0, chunk by chunk.
 * `sha_out` gets the SHA-256 of the bytes read from the file (= the bytes written). The image is NOT verified here.
 */
esp_err_t upd_flash_file_to_part(const char *path, uint32_t len, const esp_partition_t *p, uint8_t sha_out[32],
                                 upd_progress_fn cb);

/**
 * Read a small text file (< max bytes) into a malloc'd NUL-terminated buffer (*out, caller frees).
 * Returns ESP_OK, ESP_ERR_NOT_FOUND (no such file), ESP_ERR_INVALID_SIZE (empty / too big), ESP_ERR_NO_MEM or
 * UPD_ERR_SD (I/O error).
 */
esp_err_t upd_flash_read_text(const char *path, size_t max, char **out);

/**
 * Trace kept in RTC_NOINIT memory (magic-checked) so that the next boot can tell where an unexpected reset hit:
 * the last phase name and the byte offset reached by the copy loops below (offset 0 outside them).
 * upd_trace_report() logs the previous boot's trace with esp_reset_reason() and starts a fresh one.
 */
void upd_trace_report(void);
void upd_trace_phase(const char *phase);

/** Write `text` to "<path>.part", fsync, then replace `path` with it (remove + rename: FAT cannot rename over). */
esp_err_t upd_flash_write_text(const char *path, const char *text);

/** Rename `src` to `dst`; only when dst already exists is it removed first (FAT cannot rename over a file). */
esp_err_t upd_flash_replace(const char *src, const char *dst);

#ifdef __cplusplus
}
#endif
