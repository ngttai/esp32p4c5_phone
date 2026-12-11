/*
 * Updater flows (PLAN_OTA.md 4.5-4.7, task 5):
 *   1. otadata has no entry for ota_0 (blank) and ota_0 holds a valid image -> boot the phone (state NEW), unless the
 *      user asked for the menu (bootloader factory key, key held at start, or a key during a 3 s notice).
 *   2. state.json request "install" -> check new.bin -> battery -> tries -> back up ota_0 -> write -> read back ->
 *      esp_ota_set_boot_partition(ota_0) -> result "installed" -> restart. Request "restore" is the same from
 *      previous.bin without the backup.
 *   3. ota_0 ABORTED/INVALID -> restore previous.bin by itself only when the updater has just written that very image
 *      (probation marker in state.json = its sha256) and previous.bin checks out and is a different image (result
 *      "restored", failed_version); otherwise the menu, which then never runs the phone by itself.
 *   4. Menu: Run phone / Install from card / Restore previous / Run this version again, or the copy-a-file instructions.
 * Writes only ota_0 (esp_partition_*) and otadata (esp_ota_set_boot_partition). Never nvs, phy_init, model.
 */
#include "upd_flow.h"

#include <ctype.h>
#include <errno.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "upd_flash.h"
#include "upd_hw.h"
#include "upd_menu.h"
#include "upd_screen.h"
#include "update_core.h"

static const char *TAG = "upd";

#define F_NEW_BIN    UPD_DIR "/new.bin"
#define F_NEW_JSON   UPD_DIR "/new.json"
#define F_PREV_BIN   UPD_DIR "/previous.bin"
#define F_PREV_PART  UPD_DIR "/previous.bin.part"
#define F_PREV_JSON  UPD_DIR "/previous.json"
#define F_STATE      UPD_DIR "/state.json"

#define MAX_TRIES        3
#define MIN_BATTERY_PCT  15
#define MENU_TIMEOUT_MS  60000
#define POWER_OFF_MS     (5 * 60 * 1000)
#define NOTICE_MS        3000
#define JSON_MAX         1024
#define MAX_FILES        10
#define NAME_LEN         64

typedef enum { A_AUTO, A_MENU, A_INSTALL_NEW, A_INSTALL_FILE, A_RESTORE, A_AUTO_RESTORE } act_t;
typedef enum { N_OK, N_RETRY, N_RUN_PHONE, N_MENU } next_t;

/* What is on flash and on the card right now; refreshed by probe() before every decision */
static struct {
    const esp_partition_t *ota0;
    bool image_ok;               /* ota_0 holds a complete, verified "phone" image */
    uint32_t image_len;
    esp_app_desc_t desc;         /* valid when image_ok */
    char ota0_version[32];       /* best effort, also for a broken image (failed_version) */
    bool has_entry;              /* otadata has a valid entry for ota_0 (false = blank otadata) */
    esp_ota_img_states_t state;  /* valid when has_entry */
    bool sd_ok;
    uc_state_t st;               /* zeroed when state.json is missing or unreadable */
} c;

static bool s_fresh_tries;       /* the user picked the action in the menu: start counting tries from 0 */
static bool s_deliberate;        /* this attempt is a menu choice or a fresh phone request (first try) */
static char s_file[NAME_LEN];    /* A_INSTALL_FILE: file name inside UPD_DIR */
static char s_failed[32];        /* A_AUTO_RESTORE: version of the aborted ota_0, captured before any write */
static char s_failed_mark[32];   /* RAM copy of the "ota_0 failed" marker, for when the card is gone (see below) */

/* ----------------------------------------------------------------------------------------------------- screen */

static void screen(const char *const *lines, int n)
{
    upd_screen_clear();
    upd_screen_text(0, "KSDIY updater");
    for (int i = 0; i < n && 2 + i < UPD_SCREEN_PROGRESS_ROW; i++) {
        upd_screen_text(2 + i, lines[i]);
    }
}

static void on_progress(int pct)
{
    char line[UPD_SCREEN_COLS + 1];
    snprintf(line, sizeof(line), "%d%%", pct);
    upd_screen_text(UPD_SCREEN_PROGRESS_ROW - 1, line);
    upd_screen_progress(pct);
}

/* writes: the step changes the card or the flash, so the screen warns against a power cut */
static void phase(const char *en, bool writes)
{
    const char *l[] = {en, "", "Do not power off", "or remove the card"};
    screen(l, writes ? 4 : 1);
    on_progress(0);
    ESP_LOGI(TAG, "phase: %s", en);
    upd_trace_phase(en);
}

static bool ota0_bad_state(void)
{
    return c.has_entry && (c.state == ESP_OTA_IMG_ABORTED || c.state == ESP_OTA_IMG_INVALID);
}

/*
 * ota_0 is known to have failed: otadata says ABORTED/INVALID, or (after otadata was cleared by step 5a, see
 * flash_from_card) state.json's failed_version names the intact image still in ota_0.
 */
static bool ota0_known_failed(void)
{
    if (ota0_bad_state()) {
        return true;
    }
    /* The markers only stand in for the ABORTED/INVALID state that step 5a erased, i.e. while an updater action is
     * in flight: otadata blank AND a request on the card. A blank otadata without a request is a cable flash, and an
     * otadata entry means the phone booted since (versions from git describe can repeat across rebuilds). */
    if (c.has_entry || !c.image_ok) {
        return false;
    }
    if (c.st.request[0] && c.st.failed_version[0] && strcmp(c.ota0_version, c.st.failed_version) == 0) {
        return true;
    }
    /* RAM mark: set by this session's tries step, cleared at step 7, so it exists only while an action is in flight.
     * It also counts when the card (and so the request) cannot be read now: that is the case it exists for. */
    return s_failed_mark[0] && (c.st.request[0] || !c.sd_ok) && strcmp(c.ota0_version, s_failed_mark) == 0;
}

/* "Run phone" is offered (and is the timeout default) when ota_0 is complete and not known to have failed */
static bool ota0_runnable(void)
{
    return c.image_ok && !ota0_known_failed();
}

/* --------------------------------------------------------------------------------------------------- probe */

static void state_load(void)
{
    memset(&c.st, 0, sizeof(c.st));
    if (!c.sd_ok) {
        return;
    }
    char *txt = NULL;
    esp_err_t err = upd_flash_read_text(F_STATE, JSON_MAX, &txt);
    if (err == ESP_ERR_NOT_FOUND) {
        /* power loss inside upd_flash_write_text between "remove state.json" and the rename */
        err = upd_flash_read_text(F_STATE ".part", JSON_MAX, &txt);
        if (err == ESP_OK) {
            ESP_LOGW(TAG, "state.json missing, using state.json.part");
        }
    }
    if (err == ESP_OK && !uc_state_parse(txt, &c.st)) {
        ESP_LOGE(TAG, "state.json unreadable, ignored");
        memset(&c.st, 0, sizeof(c.st));
    }
    free(txt);
}

static esp_err_t state_save(void)
{
    char buf[384];
    if (!c.sd_ok) {
        return UPD_ERR_SD;
    }
    if (uc_state_write(&c.st, buf, sizeof(buf)) < 0) {
        return ESP_FAIL;
    }
    esp_err_t err = upd_flash_write_text(F_STATE, buf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "state.json write failed");
        return UPD_ERR_SD;
    }
    return ESP_OK;
}

static void probe(void)
{
    c.ota0 = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    c.image_ok = c.ota0 && upd_flash_image_verify(c.ota0, &c.image_len, &c.desc) == ESP_OK;
    esp_app_desc_t d;
    c.ota0_version[0] = '\0';
    if (c.image_ok) {
        snprintf(c.ota0_version, sizeof(c.ota0_version), "%s", c.desc.version);
    } else if (c.ota0 && esp_ota_get_partition_description(c.ota0, &d) == ESP_OK) {
        snprintf(c.ota0_version, sizeof(c.ota0_version), "%s", d.version);
    }
    c.has_entry = c.ota0 && esp_ota_get_state_partition(c.ota0, &c.state) == ESP_OK;
    c.sd_ok = upd_sd_mount();
    state_load();
    static char s_last[160];
    char now[sizeof(s_last)];
    snprintf(now, sizeof(now), "ota_0 %s v=%s otadata=%s state=%d sd=%d request='%s' tries=%d",
             c.image_ok ? "valid" : "invalid", c.ota0_version, c.has_entry ? "entry" : "blank",
             c.has_entry ? (int)c.state : -1, c.sd_ok, c.st.request, c.st.tries);
    if (strcmp(now, s_last) != 0) {  /* the menu / instruction loop probes repeatedly: log changes only */
        strcpy(s_last, now);
        ESP_LOGI(TAG, "%s", now);
    }
}

/* ------------------------------------------------------------------------------------------- package checks */

/* ESP_OK, UPD_ERR_SD (I/O), or another error (absent / bad json) */
static esp_err_t pkg_load(const char *json_path, uc_pkg_t *pkg)
{
    char *txt = NULL;
    esp_err_t err = upd_flash_read_text(json_path, JSON_MAX, &txt);
    if (err == ESP_OK && !uc_pkg_parse(txt, pkg)) {
        err = ESP_ERR_INVALID_ARG;
    }
    free(txt);
    return err;
}

static bool head_ok(const char *path)
{
    uc_img_result_t r;
    return upd_flash_file_head_check(path, &r) == ESP_OK && r == UC_IMG_OK;
}

/* Quick check (no sha256): json parses, size matches, fits ota_0, header is a "phone" image for this chip */
static bool pkg_quick_ok(const char *bin, const char *json, uc_pkg_t *pkg)
{
    if (!c.sd_ok || !c.ota0 || pkg_load(json, pkg) != ESP_OK) {
        return false;
    }
    long sz = upd_flash_file_size(bin);
    return sz > 0 && (uint32_t)sz == pkg->size && pkg->size <= c.ota0->size && head_ok(bin);
}

static bool ends_with_bin(const char *n)
{
    size_t l = strlen(n);
    return l > 4 && tolower((unsigned char)n[l - 4]) == '.' && tolower((unsigned char)n[l - 3]) == 'b' &&
           tolower((unsigned char)n[l - 2]) == 'i' && tolower((unsigned char)n[l - 1]) == 'n';
}

/* Installable files: new.bin (with a good new.json) first, then any other *.bin that passes the header check */
static int scan_files(char names[MAX_FILES][NAME_LEN])
{
    int n = 0;
    uc_pkg_t pkg;
    if (pkg_quick_ok(F_NEW_BIN, F_NEW_JSON, &pkg)) {
        strcpy(names[n++], "new.bin");
    }
    DIR *dir = c.sd_ok ? opendir(UPD_DIR) : NULL;
    if (!dir) {
        return n;
    }
    struct dirent *e;
    char path[sizeof(UPD_DIR) + 256 + 1];
    while (n < MAX_FILES && (e = readdir(dir)) != NULL) {
        if (!ends_with_bin(e->d_name) || strlen(e->d_name) >= NAME_LEN || strcasecmp(e->d_name, "new.bin") == 0 ||
            strcasecmp(e->d_name, "previous.bin") == 0) {
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", UPD_DIR, e->d_name);
        long sz = upd_flash_file_size(path);
        if (sz > 0 && (uint32_t)sz <= c.ota0->size && head_ok(path)) {
            strcpy(names[n++], e->d_name);
        }
    }
    closedir(dir);
    return n;
}

/* ------------------------------------------------------------------------------------------ error / battery */

static next_t error_menu(const char *en, const char *detail)
{
    ESP_LOGE(TAG, "error: %s (%s)", en, detail ? detail : "");
    upd_trace_phase(en);
    const char *hdr[] = {en, detail, NULL};
    const char *items[3];
    next_t map[3];
    int n = 0;
    items[n] = "Retry";
    map[n++] = N_RETRY;
    int run = -1;
    if (ota0_runnable()) {
        run = n;
        items[n] = "Run phone";
        map[n++] = N_RUN_PHONE;
    }
    items[n] = "Menu";
    map[n++] = N_MENU;
    int k = upd_menu_hdr(hdr, 3, items, n, run >= 0 ? MENU_TIMEOUT_MS : -1, run >= 0 ? run : 0);
    return map[k];
}

/* Flash writes only with USB power or >= 15 % battery (-1 = unknown blocks without USB) */
static next_t battery_gate(void)
{
    for (;;) {
        bool usb = upd_usb_present();
        int pct = upd_battery_percent();
        if (usb || pct >= MIN_BATTERY_PCT) {
            ESP_LOGI(TAG, "power ok: battery %d%% usb %d", pct, usb);
            return N_OK;
        }
        ESP_LOGE(TAG, "battery %d%% usb %d: no flash write", pct, usb);
        char l1[UPD_SCREEN_COLS + 1];
        if (pct >= 0) {
            snprintf(l1, sizeof(l1), "Battery %d%%, no USB", pct);
        } else {
            snprintf(l1, sizeof(l1), "Battery ?, no USB");
        }
        const char *hdr[] = {"Low battery (<15%):", "plug in USB", l1};
        enum { B_RETRY, B_RUN, B_MENU, B_OFF };
        const char *items[4] = {"Retry"};
        int map[4] = {B_RETRY};
        int n = 1, def, timeout;
        if (ota0_runnable()) {
            def = n;
            timeout = MENU_TIMEOUT_MS;
            items[n] = "Run phone";
            map[n++] = B_RUN;
            items[n] = "Menu";
            map[n++] = B_MENU;
        } else {
            items[n] = "Menu";
            map[n++] = B_MENU;
            def = n;
            timeout = POWER_OFF_MS;
            items[n] = "Power off";
            map[n++] = B_OFF;
        }
        switch (map[upd_menu_hdr(hdr, 3, items, n, timeout, def)]) {
        case B_RUN:
            return N_RUN_PHONE;
        case B_MENU:
            return N_MENU;
        case B_OFF: {
            /* The AXP2101 is read-only in this firmware (upd_hw.c), so no PMIC power-off: deep sleep with no wake
             * source; the power key (PMIC) / a reset brings the board back. */
            ESP_LOGW(TAG, "low battery: deep sleep");
            const char *l[] = {"Powering off (low battery)"};
            screen(l, 1);
            upd_trace_phase("deep sleep");
            upd_sd_unmount();
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_deep_sleep_start();
            break;
        }
        default:
            break;  /* retry */
        }
    }
}

/* ---------------------------------------------------------------------------------------------- run phone */

static void restart_now(void)
{
    ESP_LOGI(TAG, "restart");
    upd_trace_phase("restart");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

static void probe(void);

/* One attempt. Restarts on success; returns the error menu's answer on failure. */
static next_t run_phone_once(void)
{
    bool dirty = false;
    if (c.st.request[0]) {
        /* the user chose the phone instead of the pending request: drop it so it is not retried silently */
        c.st.request[0] = '\0';
        if (!c.st.result[0]) {
            strcpy(c.st.result, "cancelled");
        }
        dirty = true;
    }
    if (c.st.probation) {
        /* started by hand, not just installed: a reset before the phone confirms it shows the menu, no auto restore */
        c.st.probation = false;
        dirty = true;
    }
    if (dirty) {
        state_save();
    }
    const char *l[] = {"Starting phone..."};
    screen(l, 1);
    esp_err_t err = esp_ota_set_boot_partition(c.ota0);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "boot partition = ota_0 (state NEW)");
        restart_now();
    }
    ESP_LOGE(TAG, "set boot ota_0: %s", esp_err_to_name(err));
    c.image_ok = false;  /* IDF verification disagrees: do not offer it again */
    return error_menu("Cannot start phone", esp_err_to_name(err));
}

/* Returns only when esp_ota_set_boot_partition failed and the user did not choose Retry */
static void run_phone(void)
{
    while (run_phone_once() == N_RETRY) {
        probe();
    }
}

/* ------------------------------------------------------------------------------------------ install / restore */

static next_t fail(const char *en, esp_err_t err)
{
    if (err == UPD_ERR_SD) {
        /* card gone or broken: unmount so that Retry / probe() mount it again from scratch */
        ESP_LOGE(TAG, "SD error: %s", en);
        upd_sd_unmount();
        c.sd_ok = false;
        return error_menu("Reinsert card, Retry", en);
    }
    if (c.sd_ok && strcmp(c.st.result, "failed") != 0) {
        strcpy(c.st.result, "failed");
        state_save();  /* best effort */
    }
    return error_menu(en, err == ESP_OK ? NULL : esp_err_to_name(err));
}

/* Back up the valid image in ota_0 to previous.bin (+ previous.json). Never called for an invalid ota_0. */
static esp_err_t backup_ota0(void)
{
    uint8_t sha[32], chk[32];
    remove(F_PREV_PART);
    phase("Backing up current app", true);
    esp_err_t err = upd_flash_part_to_file(c.ota0, c.image_len, F_PREV_PART, sha, on_progress);
    if (err == ESP_OK) {
        phase("Checking backup", true);
        err = upd_flash_sha256_file(F_PREV_PART, c.image_len, chk, on_progress);
        if (err == ESP_OK && memcmp(sha, chk, 32) != 0) {
            ESP_LOGE(TAG, "backup read-back sha256 mismatch");
            err = ESP_ERR_INVALID_CRC;
        }
    }
    if (err != ESP_OK) {
        remove(F_PREV_PART);
        return err;
    }
    /* json first gone, then the bin: a crash in between leaves previous.bin without json = not offered */
    remove(F_PREV_JSON);
    err = upd_flash_replace(F_PREV_PART, F_PREV_BIN);
    uc_pkg_t pkg = {.size = c.image_len};
    memcpy(pkg.sha256, sha, 32);
    snprintf(pkg.version, sizeof(pkg.version), "%s", c.desc.version[0] ? c.desc.version : "unknown");
    char buf[192];
    if (err == ESP_OK) {
        err = uc_pkg_write(&pkg, buf, sizeof(buf)) > 0 ? upd_flash_write_text(F_PREV_JSON, buf) : ESP_FAIL;
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "backup done: %s, %lu bytes", pkg.version, (unsigned long)pkg.size);
    }
    return err;
}

/*
 * Write `bin` into ota_0. `pkg` (may be NULL for a file without json) gives size and sha256.
 * On success: boot partition = ota_0, state updated, restart (does not return).
 */
static next_t flash_from_card(act_t act, const char *bin, const uc_pkg_t *pkg)
{
    const bool backup = (act == A_INSTALL_NEW || act == A_INSTALL_FILE);
    if (!c.ota0) {
        return error_menu("No ota_0 partition", NULL);
    }
    if (!c.sd_ok) {
        return fail("No SD card", UPD_ERR_SD);
    }
    long fsz = upd_flash_file_size(bin);
    if (fsz < 0) {
        if (errno == ENOENT) {
            return fail("Package file missing", ESP_ERR_NOT_FOUND);
        }
        return fail("Cannot read package", UPD_ERR_SD);
    }
    if (fsz == 0 || (pkg && (uint32_t)fsz != pkg->size)) {
        return fail("Package size mismatch", ESP_ERR_INVALID_SIZE);
    }
    const uint32_t size = (uint32_t)fsz;
    if (size > c.ota0->size) {
        return fail("Package too large", ESP_ERR_INVALID_SIZE);
    }
    uc_img_result_t hr = UC_IMG_TOO_SHORT;
    esp_err_t herr = upd_flash_file_head_check(bin, &hr);
    if (herr != ESP_OK) {
        return fail("Cannot read package", herr == ESP_ERR_NOT_FOUND ? herr : UPD_ERR_SD);
    }
    if (hr != UC_IMG_OK) {
        char d[UPD_SCREEN_COLS + 1];
        snprintf(d, sizeof(d), "uc_image_check = %d", (int)hr);
        ESP_LOGE(TAG, "%s: %s", bin, d);
        return error_menu("Not a phone app image", d);
    }

    /* 1. sha256 of the package as it is on the card now */
    uint8_t want[32], got[32];
    phase("Checking package", false);
    esp_err_t err = upd_flash_sha256_file(bin, size, want, on_progress);
    if (err != ESP_OK) {
        return fail("SD read error", err);
    }
    if (pkg && memcmp(want, pkg->sha256, 32) != 0) {
        return fail("Package corrupt (sha256)", ESP_ERR_INVALID_CRC);
    }
    if (!pkg) {
        /* a file copied by hand has no sha256 to compare: check the image itself (length, appended sha256) */
        err = upd_flash_file_image_check(bin, size, on_progress);
        if (err == UPD_ERR_SD) {
            return fail("SD read error", err);
        }
        if (err != ESP_OK) {
            return error_menu("File damaged or truncated", esp_err_to_name(err));
        }
    }
    ESP_LOGI(TAG, "package ok: %s, %lu bytes", bin, (unsigned long)size);

    /* 2. power */
    next_t bn = battery_gate();
    if (bn != N_OK) {
        return bn;
    }

    /* 3. tries, written before anything touches flash */
    if (s_fresh_tries) {
        c.st.tries = 0;
        s_fresh_tries = false;
    }
    if (c.st.tries + 1 > MAX_TRIES) {
        ESP_LOGE(TAG, "tries %d: giving up", c.st.tries);
        /* not retried on the next boot; the phone shows the result. With otadata blank (an earlier try erased it,
         * step 5a) request "file" keeps the "ota_0 failed" marker alive (ota0_known_failed needs a request), so a
         * failed image that is still intact is never the menu's timeout default; decide() shows the menu for it. */
        if (c.has_entry) {
            c.st.request[0] = '\0';
        } else {
            strcpy(c.st.request, "file");
        }
        strcpy(c.st.result, "gave_up");
        state_save();
        const char *hdr[] = {"Tried 3 times, stopped", NULL, NULL};
        const char *items[] = {"Menu"};
        upd_menu_hdr(hdr, 3, items, 1, -1, 0);
        return N_MENU;
    }
    c.st.tries++;
    /* Persist what is being done, so a power loss resumes it (decide() reads the request first) and the version
     * that failed survives a partial restore write (ota_0's app desc changes with the first chunk). */
    if (act == A_INSTALL_NEW) {
        strcpy(c.st.request, "install");
    } else if (act == A_RESTORE || act == A_AUTO_RESTORE) {
        strcpy(c.st.request, "restore");
    } else {
        /* A_INSTALL_FILE: marks the action as in flight; a resume never installs automatically (decide -> menu) */
        strcpy(c.st.request, "file");
    }
    /* Probation: this image (sha256 = want, the bytes about to be written) gets an automatic restore of previous.bin
     * if it is ABORTED before the phone confirms it. Set now, before any flash write, so a lost result save at step 7
     * still leaves it on probation. */
    c.st.probation = true;
    memcpy(c.st.probation_sha, want, 32);
    /* Start marker: the valid image ota_0 holds now. A resume accepts only this image or the probation one in ota_0;
     * anything else was flashed by cable since, and decide() drops the request instead of overwriting it. */
    c.st.has_start = false;
    if (c.image_ok) {
        phase("Checking current app", false);
        c.st.has_start = upd_flash_sha256_part(c.ota0, c.image_len, c.st.start_sha, on_progress) == ESP_OK;
    }
    /* a stale request being resumed has tries >= 2 here (the interrupted attempt already counted) */
    s_deliberate = act != A_AUTO_RESTORE && c.st.tries == 1;
    /* Step 5a erases otadata and with it the ABORTED/INVALID marker; keep "ota_0 failed" on the card instead so
     * that a retry or a resume never backs up, offers or auto-boots that image (ota0_known_failed()). */
    if (act == A_AUTO_RESTORE) {
        snprintf(c.st.failed_version, sizeof(c.st.failed_version), "%s", s_failed);
    } else if (ota0_bad_state() && c.ota0_version[0]) {
        snprintf(c.st.failed_version, sizeof(c.st.failed_version), "%s", c.ota0_version);
    }
    if (ota0_known_failed()) {
        /* also in RAM: after an SD error the card (and state.json) may be unreadable on the next probe() */
        snprintf(s_failed_mark, sizeof(s_failed_mark), "%s", c.ota0_version);
    }
    err = state_save();
    if (err != ESP_OK) {
        return fail("SD write error (state)", err);
    }

    /* 4. backup the current app: only a valid one that is not marked failed, and not when ota_0 already holds
     *    this very image (power loss after a write, before set_boot) */
    if (backup) {
        if (!c.image_ok) {
            ESP_LOGW(TAG, "ota_0 not valid: backup skipped, previous.bin kept");
        } else if (ota0_known_failed()) {
            ESP_LOGW(TAG, "ota_0 marked failed: previous.bin kept");
        } else {
            bool same = c.st.has_start && c.image_len == size && memcmp(c.st.start_sha, want, 32) == 0;
            if (same) {
                ESP_LOGW(TAG, "ota_0 already holds this image: backup skipped");
            } else {
                err = backup_ota0();
                if (err != ESP_OK) {
                    return fail("Backup failed, app untouched", err);
                }
            }
        }
    }

    /* 5a. From here on ota_0 is not runnable until verified. An otadata entry for ota_0 (VALID / NEW / ABORTED)
     *     must not outlive the erase: a power loss after the write but before step 7 could otherwise boot an image
     *     that was never read back. set_boot(factory) erases otadata (IDF), the state the phone leaves before an
     *     install; step 7 recreates it. A resume after power loss comes from state.json's request (step 3). */
    c.image_ok = false;
    if (c.has_entry) {
        const esp_partition_t *factory =
            esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
        err = factory ? esp_ota_set_boot_partition(factory) : ESP_ERR_NOT_FOUND;
        if (err != ESP_OK) {
            return fail("Cannot clear otadata", err);
        }
        c.has_entry = false;
        ESP_LOGI(TAG, "otadata cleared before writing ota_0");
    }

    /* 5b. erase + write ota_0 */
    phase("Writing flash", true);
    err = upd_flash_file_to_part(bin, size, c.ota0, got, on_progress);
    if (err == ESP_OK && memcmp(got, want, 32) != 0) {
        ESP_LOGE(TAG, "card data changed during write");
        err = ESP_ERR_INVALID_CRC;
    }
    if (err == UPD_ERR_SD) {
        return fail("SD read error while writing", err);
    }
    if (err != ESP_OK) {
        return fail("Flash write failed", err);
    }

    /* 6. read back */
    phase("Verifying flash", true);
    err = upd_flash_sha256_part(c.ota0, size, got, on_progress);
    if (err == ESP_OK && memcmp(got, want, 32) != 0) {
        ESP_LOGE(TAG, "read-back sha256 mismatch");
        err = ESP_ERR_INVALID_CRC;
    }
    if (err != ESP_OK) {
        return fail("Read-back mismatch", err);
    }
    ESP_LOGI(TAG, "ota_0 written and read back");

    /* 7. boot it (IDF verifies the image again here) */
    err = esp_ota_set_boot_partition(c.ota0);
    if (err != ESP_OK) {
        return fail("Image rejected by IDF", err);
    }
    c.st.request[0] = '\0';
    strcpy(c.st.result, backup ? "installed" : "restored");
    esp_app_desc_t nd;
    if (act == A_AUTO_RESTORE) {
        snprintf(c.st.failed_version, sizeof(c.st.failed_version), "%s", s_failed);
    } else if (s_deliberate && esp_ota_get_partition_description(c.ota0, &nd) == ESP_OK &&
               strcmp(nd.version, c.st.failed_version) == 0) {
        /* that version was chosen again on purpose: it is no longer "known failed" */
        c.st.failed_version[0] = '\0';
    }
    s_failed_mark[0] = '\0';  /* ota_0 now holds a verified image that was just chosen */
    if (state_save() != ESP_OK) {
        ESP_LOGE(TAG, "result not saved (boot partition already set)");
    }
    ESP_LOGI(TAG, "%s done", c.st.result);
    const char *l[] = {"Done. Restarting..."};
    screen(l, 1);
    restart_now();
    return N_OK;
}

static next_t do_action(act_t act)
{
    uc_pkg_t pkg;
    char path[sizeof(UPD_DIR) + NAME_LEN + 1];
    switch (act) {
    case A_INSTALL_NEW:
        if (!c.sd_ok) {
            return fail("No SD card", UPD_ERR_SD);
        }
        esp_err_t perr = pkg_load(F_NEW_JSON, &pkg);
        if (perr != ESP_OK) {
            return fail("Cannot read new.json", perr == UPD_ERR_SD ? UPD_ERR_SD : ESP_ERR_NOT_FOUND);
        }
        return flash_from_card(act, F_NEW_BIN, &pkg);
    case A_INSTALL_FILE:
        snprintf(path, sizeof(path), "%s/%s", UPD_DIR, s_file);
        return flash_from_card(act, path, NULL);
    case A_RESTORE:
    case A_AUTO_RESTORE:
        if (!c.sd_ok) {
            return fail("No SD card", UPD_ERR_SD);
        }
        esp_err_t prerr = pkg_load(F_PREV_JSON, &pkg);
        if (prerr != ESP_OK) {
            return fail("Cannot read previous.json", prerr == UPD_ERR_SD ? UPD_ERR_SD : ESP_ERR_NOT_FOUND);
        }
        return flash_from_card(act, F_PREV_BIN, &pkg);
    default:
        return N_MENU;
    }
}

/* ----------------------------------------------------------------------------------------------------- menu */

/* No item applies: show the instructions and poll the card / keys. Returns when something may have changed. */
static void instructions(void)
{
    const char *l[] = {"No app to run.", "",
                       "Copy the app file to the", "card: system/update/, or", "flash the 16 MB image by", "USB cable.",
                       "", "Press a key to check again"};
    screen(l, sizeof(l) / sizeof(l[0]));
    ESP_LOGI(TAG, "nothing to run or install: instructions");
    upd_key_wait(5000);
}

static act_t menu(void)
{
    static char names[MAX_FILES][NAME_LEN];
    uc_pkg_t pkg;
    const int nfiles = c.ota0 ? scan_files(names) : 0;
    const bool prev_ok = pkg_quick_ok(F_PREV_BIN, F_PREV_JSON, &pkg);
    /* a failed but intact ota_0 can be started again by an explicit choice (never by the timeout: not runnable) */
    const bool retry_new = ota0_known_failed() && c.image_ok;

    enum { M_RUN, M_INSTALL, M_RESTORE, M_RETRY_NEW };
    const char *items[4];
    int map[4], n = 0, def = 0, timeout = -1;
    if (ota0_runnable()) {
        def = n;
        timeout = MENU_TIMEOUT_MS;
        items[n] = "Run phone";
        map[n++] = M_RUN;
    }
    if (nfiles > 0) {
        items[n] = "Install from card";
        map[n++] = M_INSTALL;
    }
    if (prev_ok) {
        items[n] = "Restore previous";
        map[n++] = M_RESTORE;
    }
    if (retry_new) {
        items[n] = "Run this version again";
        map[n++] = M_RETRY_NEW;
    }
    if (n == 0) {
        instructions();
        return A_MENU;
    }
    char ver[UPD_SCREEN_COLS + 1];
    snprintf(ver, sizeof(ver), "Phone: %.22s", c.ota0_version[0] ? c.ota0_version : "-");
    const char *hdr[] = {ver, ota0_known_failed() ? "Stopped before 60 s check" : NULL, NULL};
    upd_trace_phase("menu");
    int k = map[upd_menu_hdr(hdr, 3, items, n, timeout, def)];
    ESP_LOGI(TAG, "menu: %d", k);
    switch (k) {
    case M_RUN:
    case M_RETRY_NEW:
        run_phone();  /* returns only on failure */
        return A_MENU;
    case M_INSTALL: {
        int f = 0;
        if (nfiles > 1) {
            const char *fi[MAX_FILES + 1];
            for (int i = 0; i < nfiles; i++) {
                fi[i] = names[i];
            }
            fi[nfiles] = "< Back";
            const char *h[] = {"Choose file", NULL, NULL};
            f = upd_menu_hdr(h, 1, fi, nfiles + 1, -1, 0);
            if (f == nfiles) {
                return A_MENU;
            }
        }
        s_fresh_tries = true;
        if (strcmp(names[f], "new.bin") == 0) {
            return A_INSTALL_NEW;
        }
        snprintf(s_file, sizeof(s_file), "%s", names[f]);
        return A_INSTALL_FILE;
    }
    case M_RESTORE:
        s_fresh_tries = true;
        return A_RESTORE;
    default:
        return A_MENU;
    }
}

/* ------------------------------------------------------------------------------------------------ automatic */

/* Version recorded as failed for an auto restore: ota_0's own app desc while the image is intact; after a partial
 * restore write it already shows previous.bin's, so then keep what is on the card. */
static void capture_failed_version(void)
{
    if (c.image_ok || !c.st.failed_version[0]) {
        snprintf(s_failed, sizeof(s_failed), "%s", c.ota0_version);
    } else {
        snprintf(s_failed, sizeof(s_failed), "%s", c.st.failed_version);
    }
}

/*
 * ota_0 is ABORTED/INVALID: reset or failure before the phone confirmed it. previous.bin is written back by itself only
 * when the updater has just written this very image (probation marker = its sha256; set for install, file and restore
 * actions, cleared when the phone is started by hand) and previous.bin checks out and is a different image. Anything
 * else (a good image started by hand and reset during its trial, previous.bin == this image, no previous.bin) gets
 * the menu, where this image is not runnable, so nothing is started or written without a choice.
 */
/* The image on probation failed and is not restored by itself: record it for the phone (notice, not offered again)
 * and spend the marker, so the next boot goes straight to the menu without writing again. Best effort. */
static void record_probation_failed(void)
{
    c.st.request[0] = '\0';
    c.st.probation = false;
    snprintf(c.st.failed_version, sizeof(c.st.failed_version), "%s", c.ota0_version);
    strcpy(c.st.result, "failed");
    state_save();
}

static act_t aborted_action(void)
{
    if (!c.st.probation || !c.image_ok) {
        ESP_LOGW(TAG, "ota_0 (%s) failed, not on probation: menu", c.ota0_version);
        return A_MENU;
    }
    uint8_t sha[32];
    phase("Checking failed app", false);
    esp_err_t err = upd_flash_sha256_part(c.ota0, c.image_len, sha, on_progress);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "sha256 of ota_0: %s: menu", esp_err_to_name(err));
        return A_MENU;
    }
    if (memcmp(sha, c.st.probation_sha, 32) != 0) {
        ESP_LOGW(TAG, "ota_0 (%s) failed, not the image on probation: menu", c.ota0_version);
        return A_MENU;
    }
    uc_pkg_t prev;
    if (!pkg_quick_ok(F_PREV_BIN, F_PREV_JSON, &prev)) {
        ESP_LOGW(TAG, "ota_0 (%s) failed, no previous.bin: menu", c.ota0_version);
        record_probation_failed();
        return A_MENU;
    }
    if (prev.size == c.image_len && memcmp(prev.sha256, sha, 32) == 0) {
        ESP_LOGW(TAG, "ota_0 (%s) failed and previous.bin is the same image: menu", c.ota0_version);
        record_probation_failed();
        return A_MENU;
    }
    capture_failed_version();
    ESP_LOGW(TAG, "ota_0 (%s) failed on probation: restoring %s", s_failed, prev.version);
    return A_AUTO_RESTORE;  /* request/failed_version are persisted at its tries step */
}

/*
 * A pending install/restore that the updater already started (tries > 0) while ota_0 now holds a valid image that is
 * neither the one it started from (start marker) nor the one it was writing (probation marker): someone flashed ota_0
 * by cable after the attempt was cut (rescue with flash_args / the 16 MB image, flash_dev.sh). A fresh phone request
 * (tries 0) and an image known to have failed are not this case.
 */
static bool request_replaced_by_cable(void)
{
    if ((strcmp(c.st.request, "install") != 0 && strcmp(c.st.request, "restore") != 0) || c.st.tries <= 0 ||
        !c.image_ok || ota0_known_failed()) {
        return false;
    }
    uint8_t sha[32];
    phase("Checking current app", false);
    if (upd_flash_sha256_part(c.ota0, c.image_len, sha, on_progress) != ESP_OK) {
        ESP_LOGE(TAG, "sha256 of ota_0 failed: request kept");
        return false;
    }
    if ((c.st.probation && memcmp(sha, c.st.probation_sha, 32) == 0) ||
        (c.st.has_start && memcmp(sha, c.st.start_sha, 32) == 0)) {
        return false;  /* the image the attempt started from or was writing: a power loss, resume it */
    }
    return true;
}

static act_t decide(void)
{
    /* First, before any request: a leftover request (result not saved after an install, or an attempt cut before
     * step 5a) must never reinstall the image that has just failed. */
    if (ota0_bad_state()) {
        return aborted_action();
    }
    if (request_replaced_by_cable()) {
        /* never overwrite a cable rescue with a leftover install, nor restore over it without a backup */
        ESP_LOGW(TAG, "request '%s' (try %d): ota_0 (%s) was flashed by cable since, request dropped",
                 c.st.request, c.st.tries, c.ota0_version);
        c.st.request[0] = '\0';
        c.st.tries = 0;
        c.st.probation = false;
        c.st.has_start = false;
        strcpy(c.st.result, "cancelled");
        state_save();  /* best effort: if it is lost, the same check runs again next boot */
    }
    if (strcmp(c.st.request, "install") == 0) {
        return A_INSTALL_NEW;
    }
    if (strcmp(c.st.request, "restore") == 0) {
        return A_RESTORE;
    }
    if (strcmp(c.st.request, "file") == 0) {
        ESP_LOGW(TAG, "interrupted file install: menu");
        return A_MENU;
    }
    if (strcmp(c.st.request, "menu") == 0) {
        c.st.request[0] = '\0';
        state_save();
        return A_MENU;
    }
    if (!c.has_entry && c.image_ok && !ota0_known_failed()) {
        /* blank otadata + valid phone: first boot after a cable flash, unless the user wants the menu */
        const char *l[] = {"Starting phone...", "", "Press a key for menu"};
        screen(l, 3);
        if (upd_key_wait(NOTICE_MS) != 0) {
            ESP_LOGI(TAG, "key during notice: menu");
            return A_MENU;
        }
        run_phone();  /* returns only on failure */
    }
    return A_MENU;
}

void upd_flow_run(bool manual)
{
    act_t act = manual ? A_MENU : A_AUTO;
    bool clear_marker = manual;
    for (;;) {
        probe();
        if (clear_marker) {
            clear_marker = false;
            if (c.st.probation) {
                /* entered by hand (Vol+): what the menu then starts is not "just installed" */
                ESP_LOGI(TAG, "manual entry: probation marker cleared");
                c.st.probation = false;
                state_save();
            }
        }
        switch (act) {
        case A_AUTO:
            act = decide();
            break;
        case A_MENU:
            act = menu();
            break;
        default: {
            next_t n = do_action(act);  /* returns only on failure */
            if (n == N_RUN_PHONE) {
                probe();
                if (ota0_runnable()) {
                    run_phone();
                }
                act = A_MENU;
            } else if (n == N_MENU) {
                act = A_MENU;
            }
            /* N_RETRY: same action again from the start */
            break;
        }
        }
    }
}
