#include "upd_flash.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_app_format.h"
#include "esp_attr.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "hal/efuse_hal.h"
#include "psa/crypto.h"

static const char *TAG = "upd";

#define FLASH_SECTOR 4096u  /* erase unit of esp_partition_erase_range */

/* One shared chunk buffer in internal RAM (not the stack, not PSRAM: flash writes run with the cache disabled),
 * cache-line aligned so the SD driver can DMA a whole chunk without its bounce buffer */
static uint8_t s_buf[UPD_CHUNK] __attribute__((aligned(128)));

/* -------------------------------------------------------------------------------------------------------- trace */

#define TRACE_MAGIC 0x55504454u  /* "UPDT" */

typedef struct {
    uint32_t magic;
    uint32_t offset;     /* bytes done by the copy loop of `phase` */
    char phase[32];
} trace_t;

RTC_NOINIT_ATTR static trace_t s_trace;

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external pin";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "sdio";
    case ESP_RST_USB:       return "usb";
    case ESP_RST_JTAG:      return "jtag";
    case ESP_RST_EFUSE:     return "efuse";
    case ESP_RST_PWR_GLITCH: return "power glitch";
    case ESP_RST_CPU_LOCKUP: return "cpu lockup";
    default:                return "unknown";
    }
}

void upd_trace_report(void)
{
    const esp_reset_reason_t r = esp_reset_reason();
    if (s_trace.magic == TRACE_MAGIC) {
        s_trace.phase[sizeof(s_trace.phase) - 1] = '\0';
        ESP_LOGI(TAG, "reset reason %d (%s); previous boot ended in phase '%s' at offset %lu", (int)r, reset_name(r),
                 s_trace.phase, (unsigned long)s_trace.offset);
    } else {
        ESP_LOGI(TAG, "reset reason %d (%s); no trace from a previous boot", (int)r, reset_name(r));
    }
    upd_trace_phase("start");
}

void upd_trace_phase(const char *phase)
{
    s_trace.magic = TRACE_MAGIC;
    s_trace.offset = 0;
    snprintf(s_trace.phase, sizeof(s_trace.phase), "%s", phase ? phase : "");
}

/* ------------------------------------------------------------------------------------------------------- helpers */

typedef struct {
    psa_hash_operation_t op;
    upd_progress_fn cb;
    int last_pct;
} hasher_t;

static esp_err_t hash_begin(hasher_t *h, upd_progress_fn cb)
{
    /* initialised first: callers psa_hash_abort() on every error path, also when this returns early */
    h->op = psa_hash_operation_init();
    h->cb = cb;
    h->last_pct = -1;
    static bool s_psa_ok;
    if (!s_psa_ok) {
        if (psa_crypto_init() != PSA_SUCCESS) {
            ESP_LOGE(TAG, "psa_crypto_init failed");
            return ESP_FAIL;
        }
        s_psa_ok = true;
    }
    return psa_hash_setup(&h->op, PSA_ALG_SHA_256) == PSA_SUCCESS ? ESP_OK : ESP_FAIL;
}

static esp_err_t hash_update(hasher_t *h, const uint8_t *d, size_t n)
{
    return psa_hash_update(&h->op, d, n) == PSA_SUCCESS ? ESP_OK : ESP_FAIL;
}

static esp_err_t hash_end(hasher_t *h, uint8_t out[32])
{
    size_t len = 0;
    if (psa_hash_finish(&h->op, out, 32, &len) != PSA_SUCCESS || len != 32) {
        psa_hash_abort(&h->op);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static void progress(hasher_t *h, uint32_t done, uint32_t total)
{
    if (!h->cb || total == 0) {
        return;
    }
    int pct = (int)((uint64_t)done * 100 / total);
    if (pct != h->last_pct) {
        h->last_pct = pct;
        h->cb(pct);
    }
}

static esp_err_t file_sync_close(FILE *f)
{
    esp_err_t err = ESP_OK;
    if (fflush(f) != 0 || fsync(fileno(f)) != 0) {
        err = ESP_FAIL;
    }
    if (fclose(f) != 0) {
        err = ESP_FAIL;
    }
    return err;
}

/* ------------------------------------------------------------------------------------------------------- images */

uc_img_result_t upd_flash_head_check(const uint8_t *head, size_t len)
{
    return uc_image_check(head, len, ESP_CHIP_ID_ESP32P4, (uint16_t)efuse_hal_chip_revision(), UPD_PROJECT);
}

esp_err_t upd_flash_image_verify(const esp_partition_t *p, uint32_t *image_len, esp_app_desc_t *desc)
{
    if (!p) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_partition_pos_t pos = {.offset = p->address, .size = p->size};
    esp_image_metadata_t meta;
    memset(&meta, 0, sizeof(meta));
    esp_err_t err = esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta);
    if (err != ESP_OK) {
        return err;
    }
    if (meta.image_len == 0 || meta.image_len > p->size) {
        return ESP_ERR_INVALID_SIZE;
    }
    err = esp_partition_read(p, 0, s_buf, UPD_HEAD_LEN);
    if (err != ESP_OK) {
        return err;
    }
    uc_img_result_t r = upd_flash_head_check(s_buf, UPD_HEAD_LEN);
    if (r != UC_IMG_OK) {
        ESP_LOGE(TAG, "%s: header check %d", p->label, (int)r);
        return ESP_ERR_IMAGE_INVALID;
    }
    if (desc) {
        err = esp_ota_get_partition_description(p, desc);
        if (err != ESP_OK) {
            return err;
        }
    }
    if (image_len) {
        *image_len = meta.image_len;
    }
    return ESP_OK;
}

/* ---------------------------------------------------------------------------------------------------------- sha */

esp_err_t upd_flash_sha256_part(const esp_partition_t *p, uint32_t len, uint8_t out[32], upd_progress_fn cb)
{
    if (!p || len > p->size) {
        return ESP_ERR_INVALID_ARG;
    }
    hasher_t h;
    esp_err_t err = hash_begin(&h, cb);
    for (uint32_t off = 0; err == ESP_OK && off < len;) {
        uint32_t n = len - off > UPD_CHUNK ? UPD_CHUNK : len - off;
        err = esp_partition_read(p, off, s_buf, n);
        if (err == ESP_OK) {
            err = hash_update(&h, s_buf, n);
        }
        off += n;
        progress(&h, off, len);
    }
    if (err != ESP_OK) {
        psa_hash_abort(&h.op);
        return err;
    }
    return hash_end(&h, out);
}

esp_err_t upd_flash_sha256_file(const char *path, uint32_t len, uint8_t out[32], upd_progress_fn cb)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "open %s: errno %d", path, errno);
        return UPD_ERR_SD;
    }
    hasher_t h;
    esp_err_t err = hash_begin(&h, cb);
    for (uint32_t off = 0; err == ESP_OK && off < len;) {
        uint32_t n = len - off > UPD_CHUNK ? UPD_CHUNK : len - off;
        if (fread(s_buf, 1, n, f) != n) {
            ESP_LOGE(TAG, "read %s at %lu failed", path, (unsigned long)off);
            err = UPD_ERR_SD;
            break;
        }
        err = hash_update(&h, s_buf, n);
        off += n;
        progress(&h, off, len);
    }
    fclose(f);
    if (err != ESP_OK) {
        psa_hash_abort(&h.op);
        return err;
    }
    return hash_end(&h, out);
}

/* -------------------------------------------------------------------------------------------------------- files */

long upd_flash_file_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return -1;
    }
    return (long)st.st_size;
}

esp_err_t upd_flash_file_head_check(const char *path, uc_img_result_t *res)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : UPD_ERR_SD;
    }
    size_t n = fread(s_buf, 1, UPD_HEAD_LEN, f);
    bool io_err = ferror(f) != 0;
    fclose(f);
    if (io_err) {
        ESP_LOGE(TAG, "read %s: I/O error", path);
        return UPD_ERR_SD;
    }
    *res = upd_flash_head_check(s_buf, n);
    return ESP_OK;
}

esp_err_t upd_flash_file_image_check(const char *path, uint32_t size, upd_progress_fn cb)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "open %s: errno %d", path, errno);
        return UPD_ERR_SD;
    }
    /* image length as esp_image_verify() computes it: header, segments, checksum byte padded to 16, hash */
    esp_image_header_t hdr;
    esp_err_t err = ESP_OK;
    uint32_t pos = sizeof(hdr);
    if (fread(&hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        err = ESP_ERR_INVALID_SIZE;
    } else if (hdr.segment_count == 0 || hdr.segment_count > ESP_IMAGE_MAX_SEGMENTS) {
        err = ESP_ERR_INVALID_SIZE;
    }
    for (int i = 0; err == ESP_OK && i < hdr.segment_count; i++) {
        esp_image_segment_header_t seg;
        if (pos + sizeof(seg) > size || fseek(f, pos, SEEK_SET) != 0 || fread(&seg, 1, sizeof(seg), f) != sizeof(seg)) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        if (seg.data_len > size - pos - sizeof(seg)) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        pos += sizeof(seg) + seg.data_len;
    }
    if (ferror(f)) {
        err = UPD_ERR_SD;
    }
    fclose(f);
    if (err == ESP_OK && !hdr.hash_appended) {
        err = ESP_ERR_NOT_SUPPORTED;
    }
    if (err == ESP_OK) {
        pos = ((pos + 1) + 15u) & ~15u;
        if ((uint64_t)pos + 32 != size) {
            err = ESP_ERR_INVALID_SIZE;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s: image check %s (file %lu bytes)", path, esp_err_to_name(err), (unsigned long)size);
        return err;
    }
    uint8_t got[32], want[32];
    err = upd_flash_sha256_file(path, pos, got, cb);
    if (err != ESP_OK) {
        return err;
    }
    f = fopen(path, "rb");
    if (!f) {
        return UPD_ERR_SD;
    }
    bool rd = fseek(f, pos, SEEK_SET) == 0 && fread(want, 1, 32, f) == 32;
    fclose(f);
    if (!rd) {
        return UPD_ERR_SD;
    }
    if (memcmp(got, want, 32) != 0) {
        ESP_LOGE(TAG, "%s: appended sha256 mismatch", path);
        return ESP_ERR_INVALID_CRC;
    }
    return ESP_OK;
}

esp_err_t upd_flash_part_to_file(const esp_partition_t *p, uint32_t len, const char *path, uint8_t sha_out[32],
                                 upd_progress_fn cb)
{
    if (!p || len > p->size) {
        return ESP_ERR_INVALID_ARG;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        ESP_LOGE(TAG, "create %s: errno %d", path, errno);
        return UPD_ERR_SD;
    }
    hasher_t h;
    esp_err_t err = hash_begin(&h, cb);
    for (uint32_t off = 0; err == ESP_OK && off < len;) {
        uint32_t n = len - off > UPD_CHUNK ? UPD_CHUNK : len - off;
        err = esp_partition_read(p, off, s_buf, n);
        if (err == ESP_OK) {
            err = hash_update(&h, s_buf, n);
        }
        if (err == ESP_OK && fwrite(s_buf, 1, n, f) != n) {
            ESP_LOGE(TAG, "write %s at %lu: errno %d", path, (unsigned long)off, errno);
            err = UPD_ERR_SD;
        }
        off += n;
        s_trace.offset = off;
        progress(&h, off, len);
    }
    if (file_sync_close(f) != ESP_OK && err == ESP_OK) {
        ESP_LOGE(TAG, "close %s failed", path);
        err = UPD_ERR_SD;
    }
    if (err != ESP_OK) {
        psa_hash_abort(&h.op);
        remove(path);
        return err;
    }
    return hash_end(&h, sha_out);
}

esp_err_t upd_flash_file_to_part(const char *path, uint32_t len, const esp_partition_t *p, uint8_t sha_out[32],
                                 upd_progress_fn cb)
{
    if (!p || len == 0 || len > p->size) {
        return ESP_ERR_INVALID_ARG;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "open %s: errno %d", path, errno);
        return UPD_ERR_SD;
    }
    hasher_t h;
    esp_err_t err = hash_begin(&h, cb);
    for (uint32_t off = 0; err == ESP_OK && off < len;) {
        uint32_t n = len - off > UPD_CHUNK ? UPD_CHUNK : len - off;
        if (fread(s_buf, 1, n, f) != n) {
            ESP_LOGE(TAG, "read %s at %lu failed", path, (unsigned long)off);
            err = UPD_ERR_SD;
            break;
        }
        err = hash_update(&h, s_buf, n);
        /* erase the sectors this chunk covers (chunk offsets are 64 KB aligned; the last one rounds up to 4 KB) */
        uint32_t erase_len = (n + FLASH_SECTOR - 1) & ~(uint32_t)(FLASH_SECTOR - 1);
        if (err == ESP_OK) {
            err = esp_partition_erase_range(p, off, erase_len);
        }
        if (err == ESP_OK) {
            err = esp_partition_write(p, off, s_buf, n);
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "flash %s at 0x%lx: %s", p->label, (unsigned long)off, esp_err_to_name(err));
        }
        off += n;
        s_trace.offset = off;
        progress(&h, off, len);
    }
    fclose(f);
    if (err != ESP_OK) {
        psa_hash_abort(&h.op);
        return err;
    }
    return hash_end(&h, sha_out);
}

esp_err_t upd_flash_read_text(const char *path, size_t max, char **out)
{
    *out = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : UPD_ERR_SD;
    }
    char *buf = malloc(max);
    if (!buf) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    size_t n = fread(buf, 1, max - 1, f);
    bool more = fgetc(f) != EOF;
    bool io_err = ferror(f) != 0;
    fclose(f);
    if (io_err) {
        free(buf);
        ESP_LOGE(TAG, "read %s: I/O error", path);
        return UPD_ERR_SD;
    }
    if (n == 0 || more) {
        free(buf);
        return ESP_ERR_INVALID_SIZE;
    }
    buf[n] = '\0';
    *out = buf;
    return ESP_OK;
}

esp_err_t upd_flash_replace(const char *src, const char *dst)
{
    if (rename(src, dst) == 0) {
        return ESP_OK;
    }
    const int e = errno;
    struct stat st;
    if (e != EEXIST && stat(dst, &st) != 0) {
        /* not "destination exists": keep dst untouched */
        ESP_LOGE(TAG, "rename %s -> %s: errno %d", src, dst, e);
        return UPD_ERR_SD;
    }
    /* FatFs refuses to rename over an existing file */
    if (remove(dst) != 0) {
        ESP_LOGE(TAG, "remove %s: errno %d", dst, errno);
        return UPD_ERR_SD;
    }
    if (rename(src, dst) != 0) {
        ESP_LOGE(TAG, "rename %s -> %s: errno %d", src, dst, errno);
        return UPD_ERR_SD;
    }
    return ESP_OK;
}

esp_err_t upd_flash_write_text(const char *path, const char *text)
{
    char tmp[96];
    if (snprintf(tmp, sizeof(tmp), "%s.part", path) >= (int)sizeof(tmp)) {
        return ESP_ERR_INVALID_ARG;
    }
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        ESP_LOGE(TAG, "create %s: errno %d", tmp, errno);
        return UPD_ERR_SD;
    }
    size_t n = strlen(text);
    bool ok = fwrite(text, 1, n, f) == n;
    if (file_sync_close(f) != ESP_OK) {
        ok = false;
    }
    if (!ok) {
        ESP_LOGE(TAG, "write %s failed", tmp);
        remove(tmp);
        return UPD_ERR_SD;
    }
    return upd_flash_replace(tmp, path);
}
