/*
 * Phone side of the SD-card OTA scheme: confirm a new image, crash-loop counter, deliberate reboot into the updater,
 * state.json housekeeping, one-time notice (part 1); update channel check, resumable download to the card, install /
 * restore requests, once-a-day automatic check (part 2, from "Update channel" below). See phone_update.h, PLAN_OTA.md.
 */
#include "phone_update.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <mutex>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include "bsp/esp-bsp.h"
#include "driver/sdmmc_host.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_image_format.h"
#include "hal/efuse_hal.h"
#include "nvs.h"
#include "psa/crypto.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "phone_locale.h"
#include "phone_net.h"
#include "phone_paths.h"
#include "phone_pm.h"
#include "phone_power.h"
#include "phone_storage.h"
#include "update_core.h"

#define TAG "ph.update"

namespace {

constexpr uint32_t RTC_MAGIC = 0x55504431;          /* "UPD1" */
constexpr uint32_t MAX_BOOTS = 3;                   /* this many boots in a row that never reached CONFIRM_US */
constexpr int64_t CONFIRM_US = 60LL * 1000 * 1000;
constexpr int CARD_WAIT_MS = 40000;
constexpr size_t STATE_MAX = 1024;

#define F_STATE     PHONE_SD_UPDATE "/state.json"
#define F_STATE_PART PHONE_SD_UPDATE "/state.json.part"
#define F_NEW_BIN   PHONE_SD_UPDATE "/new.bin"
#define F_NEW_PART  PHONE_SD_UPDATE "/new.bin.part"
#define F_NEW_JSON  PHONE_SD_UPDATE "/new.json"
#define F_NEW_PART_JSON PHONE_SD_UPDATE "/new.part.json"   /* which download new.bin.part belongs to */
#define F_PREV_BIN  PHONE_SD_UPDATE "/previous.bin"
#define F_PREV_JSON PHONE_SD_UPDATE "/previous.json"

struct boot_rtc_t {
    uint32_t magic;
    uint32_t boots;
    uint32_t phase;             /* PHASE_MOUNTING while the crash-loop path mounts the card and writes state.json */
};
constexpr uint32_t PHASE_NONE = 0;
constexpr uint32_t PHASE_MOUNTING = 1;
/* survives a software reset; garbage after power-on (checked by the magic and the reset reason) */
RTC_NOINIT_ATTR boot_rtc_t s_rtc;

std::atomic<bool> s_pending{false};          /* running image is PENDING_VERIFY and not confirmed yet */
std::atomic<int64_t> s_confirm_at_us{0};           /* esp_timer time of the 60 s confirm while s_pending */
std::atomic<bool> s_pending_at_boot{false};  /* the image was PENDING_VERIFY when the launcher came up */
std::timed_mutex s_confirm_lock;            /* held while the otadata write of a confirm is running */
/* a restart waits this long for a confirm another task is writing: covers a worst-case otadata sector erase + write */
constexpr int CONFIRM_WAIT_RESTART_MS = 2000;
constexpr int CONFIRM_WAIT_TIMER_MS = 200;
constexpr const char *HOLD_WHO = "update";   /* phone_storage_hold name */
std::atomic<bool> s_ui_ready{false};
std::atomic<bool> s_hk_started{false};
std::atomic<bool> s_reboot_requested{false}; /* a request was written: housekeeping must not touch state.json */
std::mutex s_file_lock;                     /* state.json read-modify-write */
esp_timer_handle_t s_timer;

enum notice_kind_t { NOTICE_NONE, NOTICE_INSTALLED, NOTICE_RESTORED, NOTICE_FAILED, NOTICE_GAVE_UP };
portMUX_TYPE s_notice_mux = portMUX_INITIALIZER_UNLOCKED;
notice_kind_t s_notice_kind = NOTICE_NONE;
std::atomic<int> s_notice_taken_kind{NOTICE_NONE};   /* kind of the last notice taken (text in s_notice_text) */
char s_notice_ver[32];                      /* the version the text names */
char s_notice_text[160];

void clear_counter()
{
    s_rtc.magic = RTC_MAGIC;
    s_rtc.boots = 0;
    s_rtc.phase = PHASE_NONE;
}

/* only these resets count as "the previous boot died"; anything else (power-on, brownout, pin, USB, JTAG,
 * deep sleep, ...) starts the count again */
bool is_crash_reset(esp_reset_reason_t r)
{
    return r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT ||
           r == ESP_RST_SW || r == ESP_RST_CPU_LOCKUP;
}

/* ---- state.json on the card ---- */

bool read_text(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = '\0';
    return n > 0;
}

/* state.json, else state.json.part (power loss between remove and rename, same rule as the updater);
 * false when neither parses (st is zeroed) */
bool read_state(uc_state_t *st)
{
    char buf[STATE_MAX];
    memset(st, 0, sizeof(*st));
    if (read_text(F_STATE, buf, sizeof(buf)) && uc_state_parse(buf, st)) {
        return true;
    }
    memset(st, 0, sizeof(*st));
    if (read_text(F_STATE_PART, buf, sizeof(buf)) && uc_state_parse(buf, st)) {
        ESP_LOGW(TAG, "state.json missing, using state.json.part");
        return true;
    }
    memset(st, 0, sizeof(*st));
    return false;
}

/* data -> part_path + fsync, then replace path (remove the destination only when it exists) */
esp_err_t write_file_atomic(const char *path, const char *part_path, const char *data, size_t n)
{
    if (phone_sd_make_dirs(path) != 0) {
        ESP_LOGE(TAG, "cannot create %s: errno %d", PHONE_SD_UPDATE, errno);
        return ESP_FAIL;
    }
    FILE *f = fopen(part_path, "wb");
    if (!f) {
        ESP_LOGE(TAG, "create %s: errno %d", part_path, errno);
        return ESP_FAIL;
    }
    bool ok = fwrite(data, 1, n, f) == n && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) {
        ok = false;
    }
    if (!ok) {
        ESP_LOGE(TAG, "write %s failed", part_path);
        remove(part_path);
        return ESP_FAIL;
    }
    if (rename(part_path, path) == 0) {
        return ESP_OK;
    }
    struct stat sb;
    if (stat(path, &sb) != 0) {
        ESP_LOGE(TAG, "rename %s: errno %d", path, errno);
        return ESP_FAIL;
    }
    if (remove(path) != 0 || rename(part_path, path) != 0) {
        ESP_LOGE(TAG, "replace %s: errno %d", path, errno);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* state.json.part + fsync + replace */
esp_err_t write_state(const uc_state_t *st)
{
    char buf[STATE_MAX];
    int n = uc_state_write(st, buf, sizeof(buf));
    if (n < 0) {
        return ESP_ERR_INVALID_SIZE;
    }
    return write_file_atomic(F_STATE, F_STATE_PART, buf, static_cast<size_t>(n));
}

/* request set, tries 0, result cleared, failed_version kept. Caller holds s_file_lock where tasks race. */
esp_err_t write_request(const char *request)
{
    uc_state_t st;
    read_state(&st);
    snprintf(st.request, sizeof(st.request), "%s", request);
    st.tries = 0;
    st.result[0] = '\0';
    return write_state(&st);
}

bool card_mounted()
{
    return phone_storage_get(nullptr, nullptr) == PHONE_STORAGE_MOUNTED;
}

bool is_pending(const esp_partition_t *running)
{
    esp_ota_img_states_t s;
    return running && esp_ota_get_state_partition(running, &s) == ESP_OK && s == ESP_OTA_IMG_PENDING_VERIFY;
}

/* an image the bootloader would not keep: not ours to clean up after */
bool is_bad(const esp_partition_t *running)
{
    esp_ota_img_states_t s;
    return running && esp_ota_get_state_partition(running, &s) == ESP_OK &&
           (s == ESP_OTA_IMG_INVALID || s == ESP_OTA_IMG_ABORTED);
}

/* true when the image is confirmed or never needed it; false when the confirm failed (or timed out waiting for
 * another task that is confirming): the caller then neither clears the counter nor starts housekeeping.
 * wait_ms: how long to wait for a confirm another task is writing (a restart must not cut that write) */
bool confirm_now(const char *who, int wait_ms)
{
    if (!s_confirm_lock.try_lock_for(std::chrono::milliseconds(wait_ms))) {
        ESP_LOGW(TAG, "confirm (%s): another confirm still running after %d ms", who, wait_ms);
        return !s_pending;
    }
    bool ok = true;
    if (s_pending) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            s_pending = false;
            ESP_LOGI(TAG, "new image confirmed (%s)", who);
        } else {
            ESP_LOGE(TAG, "confirm failed: %s", esp_err_to_name(err));
            ok = false;
        }
    }
    s_confirm_lock.unlock();
    return ok;
}

/* ---- notice ---- */

void set_notice(notice_kind_t kind, const char *ver)
{
    taskENTER_CRITICAL(&s_notice_mux);
    s_notice_kind = kind;
    snprintf(s_notice_ver, sizeof(s_notice_ver), "%s", ver ? ver : "");
    taskEXIT_CRITICAL(&s_notice_mux);
}

void remove_if_exists(const char *path)
{
    struct stat sb;
    if (stat(path, &sb) == 0 && remove(path) != 0) {
        ESP_LOGW(TAG, "remove %s: errno %d", path, errno);
    }
}

bool wait_card()
{
    for (int waited = 0; waited < CARD_WAIT_MS; waited += 500) {
        phone_storage_state_t s = phone_storage_get(nullptr, nullptr);
        if (s == PHONE_STORAGE_MOUNTED) {
            return true;
        }
        if (s != PHONE_STORAGE_CHECKING) {
            return false;               /* no card, disabled, lent to a PC */
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    return false;
}

/* new.json describes the running image (it was just installed from the card) */
bool new_pkg_is_running()
{
    char buf[STATE_MAX];
    uc_pkg_t pkg;
    return read_text(F_NEW_JSON, buf, sizeof(buf)) && uc_pkg_parse(buf, &pkg) &&
           strcmp(pkg.version, esp_app_get_description()->version) == 0;
}

/* One-shot task, only while the image is confirmed. Rules (phone-reqs.md): clear any request, tries 0, probation
 * marker, result
 * "installed" when this boot is the install, delete new.* only when it is the running image, keep failed_version
 * until the notice was taken. */
void housekeeping_task(void *)
{
    if (wait_card()) {
        phone_storage_hold(HOLD_WHO);
        std::lock_guard<std::mutex> g(s_file_lock);
        uc_state_t st;
        if (!s_reboot_requested && !s_pending && read_state(&st)) {
            const bool match = new_pkg_is_running();
            bool dirty = false;
            if (st.request[0]) {
                const bool install = strcmp(st.request, "install") == 0;
                const bool file = strcmp(st.request, "file") == 0;
                ESP_LOGI(TAG, "confirmed: clearing request '%s'", st.request);
                if (!st.result[0] && (install || file) && (match || (install && s_pending_at_boot))) {
                    snprintf(st.result, sizeof(st.result), "installed");
                }
                st.request[0] = '\0';
                dirty = true;
            }
            if (st.tries != 0) {
                st.tries = 0;
                dirty = true;
            }
            if (st.probation) {
                /* confirmed: the updater's "just installed" marker is spent; a stale one must not auto-restore a
                 * later hand-started run of this image */
                st.probation = false;
                dirty = true;
            }
            if (dirty && write_state(&st) != ESP_OK) {
                ESP_LOGE(TAG, "state.json not updated");
            }
            if (match) {
                remove_if_exists(F_NEW_BIN);
                remove_if_exists(F_NEW_PART);
                remove_if_exists(F_NEW_JSON);
            }
            const char *running = esp_app_get_description()->version;
            if (strcmp(st.result, "installed") == 0) {
                set_notice(NOTICE_INSTALLED, running);
            } else if (strcmp(st.result, "restored") == 0) {
                set_notice(NOTICE_RESTORED, st.failed_version[0] ? st.failed_version : running);
            } else if (strcmp(st.result, "failed") == 0) {
                set_notice(NOTICE_FAILED, st.failed_version);
            } else if (strcmp(st.result, "gave_up") == 0) {
                set_notice(NOTICE_GAVE_UP, st.failed_version);
            }
            ESP_LOGI(TAG, "state: result '%s' failed_version '%s'", st.result, st.failed_version);
        }
        phone_storage_release(HOLD_WHO);
    } else {
        ESP_LOGI(TAG, "no card: state.json housekeeping skipped");
    }
    vTaskDelete(nullptr);
}

void start_housekeeping()
{
    if (s_hk_started.exchange(true)) {
        return;
    }
    if (xTaskCreate(housekeeping_task, "upd_house", 6144, nullptr, 3, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "housekeeping task not created");
    }
}

void skip_remember(const char *version);   /* part 2: NVS "upd_skip" */

/* after the notice was taken: result and failed_version are no longer needed. arg: heap copy of the version the
 * updater could not run ("" none): it goes to the phone's own "do not offer" record first (NVS, no card needed),
 * because the card copy is cleared right after. */
void clear_notice_task(void *arg)
{
    char *failed = static_cast<char *>(arg);
    if (failed) {
        if (failed[0]) {
            skip_remember(failed);
        }
        free(failed);
    }
    if (wait_card()) {
        phone_storage_hold(HOLD_WHO);
        std::lock_guard<std::mutex> g(s_file_lock);
        uc_state_t st;
        if (!s_reboot_requested && read_state(&st) && (st.result[0] || st.failed_version[0])) {
            st.result[0] = '\0';
            st.failed_version[0] = '\0';
            if (write_state(&st) != ESP_OK) {
                ESP_LOGE(TAG, "notice not cleared in state.json");
            }
        }
        phone_storage_release(HOLD_WHO);
    }
    vTaskDelete(nullptr);
}

/* esp_timer task: no file I/O here */
void confirm_timer_cb(void *)
{
    if (!confirm_now("60 s", CONFIRM_WAIT_TIMER_MS)) {
        return;                         /* still pending: keep the counter, no housekeeping */
    }
    clear_counter();
    start_housekeeping();
}

bool switch_to_updater()
{
    const esp_partition_t *factory =
        esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
    if (!factory) {
        ESP_LOGE(TAG, "no factory partition");
        return false;
    }
    phone_update_before_restart();
    esp_err_t err = esp_ota_set_boot_partition(factory);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set boot partition: %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGW(TAG, "restart into the updater");
    vTaskDelay(pdMS_TO_TICKS(200));     /* the log reaches the card */
    esp_restart();
    return true;
}

} // namespace

extern "C" void phone_update_boot_early(void)
{
    const esp_reset_reason_t reason = esp_reset_reason();
    if (s_rtc.magic != RTC_MAGIC || !is_crash_reset(reason)) {
        clear_counter();                /* garbage, or the last boot did not die */
    }
    s_rtc.boots++;
    ESP_LOGI(TAG, "boot %u of %u before the 60 s mark (reset reason %d)", static_cast<unsigned>(s_rtc.boots),
             static_cast<unsigned>(MAX_BOOTS), static_cast<int>(reason));
    if (s_rtc.boots < MAX_BOOTS) {
        return;
    }

    /* crash loop: the updater menu. The card is not mounted yet; one early attempt, only on this path
     * (mounting it needs ~100 ms and happens once more, in phone_storage, on every normal boot).
     * The counter stays >= MAX and PHASE_MOUNTING is set until the mount and the write are over: if the SD stack
     * itself crashes the phone here, the next boot skips the mount and goes straight to the updater. */
    ESP_LOGE(TAG, "%u boots in a row without reaching 60 s: updater menu", static_cast<unsigned>(s_rtc.boots));
    bool wrote = false;
    if (s_rtc.phase == PHASE_MOUNTING) {
        ESP_LOGE(TAG, "the early card mount did not finish last time: skipped");
    } else {
        s_rtc.phase = PHASE_MOUNTING;
        sdmmc_host_set_counted_writes(SDMMC_HOST_SLOT_0, true);
        if (bsp_sdcard_mount() == ESP_OK) {
            wrote = write_request("menu") == ESP_OK;
            bsp_sdcard_unmount();
        }
        s_rtc.phase = PHASE_NONE;
    }
    ESP_LOGW(TAG, "request 'menu' %s", wrote ? "written" : "NOT written (no card?): the updater shows a notice first");
    clear_counter();
    if (!switch_to_updater()) {
        ESP_LOGE(TAG, "cannot switch, booting the phone");
    }
}

namespace { void auto_start(); }   /* part 2 */

extern "C" void phone_update_boot_ui_ready(void)
{
    if (s_ui_ready.exchange(true)) {
        return;
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    const bool pending = is_pending(running);
    s_confirm_at_us = esp_timer_get_time() + CONFIRM_US;
    s_pending = pending;
    s_pending_at_boot = pending;
    ESP_LOGI(TAG, "launcher up, image %s", pending ? "pending verify: confirm in 60 s" : "confirmed");

    const esp_timer_create_args_t args = {
        .callback = confirm_timer_cb,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "upd_confirm",
        .skip_unhandled_events = false,
    };
    if (esp_timer_create(&args, &s_timer) != ESP_OK || esp_timer_start_once(s_timer, CONFIRM_US) != ESP_OK) {
        ESP_LOGE(TAG, "confirm timer not started");
    }
#ifdef CONFIG_PHONE_UPDATE_CRASH_TEST
    {
        static esp_timer_handle_t s_crash_timer;
        const esp_timer_create_args_t cargs = {
            .callback = [](void *) {
                ESP_LOGE(TAG, "crash test: abort() before the confirm");
                abort();
            },
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "upd_crash",
            .skip_unhandled_events = false,
        };
        if (esp_timer_create(&cargs, &s_crash_timer) != ESP_OK ||
            esp_timer_start_once(s_crash_timer, 20LL * 1000 * 1000) != ESP_OK) {
            ESP_LOGE(TAG, "crash test timer not started");
        }
    }
#endif
    if (!pending && !is_bad(running)) {
        start_housekeeping();           /* confirmed on an earlier boot (or flashed by cable) */
    }
    auto_start();
}

extern "C" void phone_update_before_restart(void)
{
    if (s_ui_ready && !confirm_now("restart", CONFIRM_WAIT_RESTART_MS)) {
        return;                         /* confirm failed: the next reset rolls back, the counter keeps counting */
    }
    clear_counter();
}

extern "C" void phone_update_before_failure_restart(void)
{
    /* a restart because something broke: no confirm, the counter keeps counting */
    ESP_LOGW(TAG, "failure restart: image not confirmed, counter kept (%u)", static_cast<unsigned>(s_rtc.boots));
}

extern "C" bool phone_update_reboot_to_updater_req(const char *request)
{
    if (!request || (strcmp(request, "menu") && strcmp(request, "install") && strcmp(request, "restore"))) {
        ESP_LOGE(TAG, "bad request");
        return false;
    }
    const bool needs_card = strcmp(request, "menu") != 0;
    if (card_mounted()) {
        std::lock_guard<std::mutex> g(s_file_lock);
        if (write_request(request) != ESP_OK) {
            ESP_LOGE(TAG, "request '%s' not written", request);
            if (needs_card) {
                return false;
            }
        } else {
            s_reboot_requested = true;
        }
    } else if (needs_card) {
        ESP_LOGE(TAG, "request '%s' needs the card", request);
        return false;
    }
    return switch_to_updater();
}

extern "C" bool phone_update_reboot_to_updater(void)
{
    return phone_update_reboot_to_updater_req("menu");
}

extern "C" bool phone_update_notice_pending(void)
{
    taskENTER_CRITICAL(&s_notice_mux);
    const bool pending = s_notice_kind != NOTICE_NONE;
    taskEXIT_CRITICAL(&s_notice_mux);
    return pending;
}

extern "C" const char *phone_update_take_notice(void)
{
    notice_kind_t kind;
    char ver[sizeof(s_notice_ver)];
    taskENTER_CRITICAL(&s_notice_mux);
    kind = s_notice_kind;
    memcpy(ver, s_notice_ver, sizeof(ver));
    s_notice_kind = NOTICE_NONE;
    taskEXIT_CRITICAL(&s_notice_mux);
    if (kind == NOTICE_NONE) {
        return nullptr;
    }
    s_notice_taken_kind = kind;
    switch (kind) {
    case NOTICE_INSTALLED:
        snprintf(s_notice_text, sizeof(s_notice_text), phone_tr("Đã cập nhật lên %s", "Updated to %s"), ver);
        break;
    case NOTICE_RESTORED:
        snprintf(s_notice_text, sizeof(s_notice_text),
                 phone_tr("Bản %s không chạy được, đã về bản trước", "%s failed, restored previous"), ver);
        break;
    case NOTICE_FAILED:
        if (ver[0]) {
            snprintf(s_notice_text, sizeof(s_notice_text), phone_tr("Cập nhật thất bại (%s)", "Update failed (%s)"), ver);
        } else {
            snprintf(s_notice_text, sizeof(s_notice_text), "%s", phone_tr("Cập nhật thất bại", "Update failed"));
        }
        break;
    default:
        snprintf(s_notice_text, sizeof(s_notice_text), "%s",
                 phone_tr("Cập nhật thất bại sau nhiều lần thử", "Update failed after several tries"));
        break;
    }
    ESP_LOGI(TAG, "notice: %s", s_notice_text);
    /* a failed / restored / gave-up notice names the version that did not run: never offer it again by itself
     * (the running version is no news either: RESTORED falls back to it when the card named nothing) */
    char *failed = nullptr;
    if (kind != NOTICE_INSTALLED && ver[0] && strcmp(ver, esp_app_get_description()->version) != 0) {
        failed = strdup(ver);
    }
    if (xTaskCreate(clear_notice_task, "upd_clear", 6144, failed ? failed : strdup(""), 3, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "notice clear task not created");
    }
    return s_notice_text;
}

/* =====================================================================================================================
 * Update channel, download, install, automatic check
 * ===================================================================================================================== */

namespace {

constexpr const char *CHANNEL_URL_FMT = "https://raw.githubusercontent.com/ngttai/esp32p4c5_phone/main/update/%s.json";
/* distinct literals: phone_storage_hold() compares the pointers, so a shared one would release another task's hold */
constexpr const char *HOLD_DL = "upd-dl";
#ifdef CONFIG_PHONE_UPDATE_URL_OVERRIDE
constexpr const char *HOLD_CHK = "upd-chk";
constexpr const char *CHANNEL_OVERRIDE_FILE = PHONE_SD_UPDATE "/channel_url.txt";   /* test-only hook */
#endif
constexpr const char *HOLD_SCAN = "upd-scan";
constexpr size_t CHANNEL_MAX = 6 * 1024;
constexpr size_t DL_CHUNK = 32 * 1024;
constexpr uint64_t SPACE_EXTRA = 1024 * 1024;
constexpr int BATTERY_MIN_PCT = 30;
constexpr uint32_t AUTO_PERIOD_S = 24 * 3600;
constexpr time_t TIME_VALID_AFTER = 1700000000;         /* 2023-11: the clock was set by SNTP */
constexpr int64_t AUTO_FIRST_US = 45LL * 1000 * 1000;   /* the notice is polled after this much uptime */
constexpr int64_t AUTO_RETRY_US = 30LL * 60 * 1000 * 1000;

/* ---- NVS (namespace "phone", same as phone_pref) ---- */

uint32_t nvs_last_get()
{
    nvs_handle_t h;
    uint32_t v = 0;
    if (nvs_open("phone", NVS_READONLY, &h) != ESP_OK) {
        return 0;
    }
    if (nvs_get_u32(h, "upd_last", &v) != ESP_OK) {
        v = 0;
    }
    nvs_close(h);
    return v;
}

std::atomic<uint32_t> *last_cache_ptr();
void nvs_last_set(uint32_t v)
{
    last_cache_ptr()->store(v);
    nvs_handle_t h;
    if (nvs_open("phone", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, "upd_last", v);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool nvs_str_get(const char *key, char *out, size_t len)
{
    out[0] = '\0';
    nvs_handle_t h;
    if (nvs_open("phone", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t n = len;
    bool ok = nvs_get_str(h, key, out, &n) == ESP_OK;
    nvs_close(h);
    if (!ok) {
        out[0] = '\0';
    }
    return ok;
}

void nvs_str_set(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open("phone", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (val && val[0]) {
        nvs_set_str(h, key, val);
    } else {
        nvs_erase_key(h, key);
    }
    nvs_commit(h);
    nvs_close(h);
}

void skip_remember(const char *version)
{
    nvs_str_set("upd_skip", version);
    ESP_LOGI(TAG, "version %s will not be offered by itself", version);
}

std::atomic<bool> s_offer{false};               /* the last check offered a newer version */
std::atomic<bool> s_notice_unseen{false};
std::mutex s_notice_lock;
char s_notice_keep[160];

/* ---- running image ---- */

bool image_head_ok(const uint8_t *head, size_t n, uc_img_result_t *why)
{
    const uc_img_result_t r = uc_image_check(head, n, ESP_CHIP_ID_ESP32P4, static_cast<uint16_t>(efuse_hal_chip_revision()),
                                             "phone");
    if (why) {
        *why = r;
    }
    return r == UC_IMG_OK;
}

/* header check of a file on the card: 0 ok, E_NO_PKG when it cannot be opened (a short read fails the check: E_HEADER) */
int file_head_check(const char *path)
{
    uint8_t head[256];
    FILE *f = fopen(path, "rb");
    if (!f) {
        return PHONE_UPD_E_NO_PKG;
    }
    const size_t n = fread(head, 1, sizeof(head), f);
    fclose(f);
    return image_head_ok(head, n, nullptr) ? PHONE_UPD_OK : PHONE_UPD_E_HEADER;
}

bool file_size(const char *path, uint32_t *size)
{
    struct stat sb;
    if (stat(path, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_size < 0) {
        return false;
    }
    *size = static_cast<uint32_t>(sb.st_size);
    return true;
}

/* ---- network ---- */

const char *user_agent()
{
    static char ua[64];
    if (!ua[0]) {
        snprintf(ua, sizeof(ua), "KSDIY-Phone/%s (update)", esp_app_get_description()->version);
    }
    return ua;
}

bool time_valid()
{
    phone_net_status_t st = {};
    phone_net_get_status(&st);
    return st.time_synced && time(nullptr) > TIME_VALID_AFTER;
}

bool is_redirect(int status)
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

/* GET url (Range from `from` when > 0), following redirects (GitHub release assets go to another host), up to the
 * response headers: the body is read with esp_http_client_read(). false = no connection / too many redirects. */
bool http_open(const char *url, uint32_t from, esp_http_client_handle_t *out, int *status, int64_t *len)
{
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 20000;
    cfg.buffer_size = 4096;         /* the redirect Location of a release asset is long (signed query) */
    cfg.buffer_size_tx = 3072;
    cfg.user_agent = user_agent();
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return false;
    }
    char range[32];
    if (uc_range_header(from, range, sizeof(range)) > 0) {
        esp_http_client_set_header(c, "Range", range);
    }
    const bool started_https = strncasecmp(url, "https://", 8) == 0;
    for (int hop = 0; hop < 6; hop++) {
        if (esp_http_client_open(c, 0) != ESP_OK) {
            break;
        }
        *len = esp_http_client_fetch_headers(c);
        *status = esp_http_client_get_status_code(c);
        if (!is_redirect(*status)) {
            *out = c;
            return true;
        }
        if (esp_http_client_set_redirection(c) != ESP_OK) {
            break;
        }
        if (started_https) {                    /* no HTTPS -> HTTP downgrade; a plain http start may go anywhere */
            char next[16] = "";
            esp_http_client_get_url(c, next, sizeof(next));
            if (strncasecmp(next, "http://", 7) == 0) {
                ESP_LOGW(TAG, "redirect to plain http refused");
                break;
            }
        }
        char drain[256];
        while (esp_http_client_read(c, drain, sizeof(drain)) > 0) {
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return false;
}

void http_close(esp_http_client_handle_t c)
{
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
}

/* ---- the channel check ---- */

std::atomic<bool> s_check_run{false};           /* a check owns the connection (manual or automatic) */
enum { CHK_IDLE, CHK_BUSY, CHK_DONE };
std::atomic<int> s_chk_state{CHK_IDLE};
bool s_chk_beta;
uc_channel_t s_chk_ch;                          /* written by the task before DONE */
int s_chk_verdict;                              /* PHONE_UPD_CHECK_* */

/* fetch + parse + judge. Returns PHONE_UPD_CHECK_NEWER / CURRENT / BLOCKED / FAILED / BAD. */
int run_check(bool beta, uc_channel_t *ch)
{
    for (int i = 0; s_check_run.exchange(true); i++) {      /* one at a time */
        if (i > 100) {
            return PHONE_UPD_CHECK_FAILED;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    int verdict = PHONE_UPD_CHECK_FAILED;
    phone_pm_hold(true);
    char url[256];
    snprintf(url, sizeof(url), CHANNEL_URL_FMT, beta ? "beta" : "stable");
#ifdef CONFIG_PHONE_UPDATE_URL_OVERRIDE
    {   /* test builds only: channel_url.txt on the card replaces the channel URL (plain http allowed) */
        char line[256] = "";
        {
            std::lock_guard<std::mutex> g(s_file_lock);
            if (card_mounted()) {
                phone_storage_hold(HOLD_CHK);
                FILE *f = fopen(CHANNEL_OVERRIDE_FILE, "rb");
                if (f) {
                    if (!fgets(line, sizeof(line), f)) {
                        line[0] = '\0';
                    }
                    fclose(f);
                }
                phone_storage_release(HOLD_CHK);
            }
        }
        size_t n = strlen(line);
        while (n > 0 && isspace(static_cast<unsigned char>(line[n - 1]))) {
            line[--n] = '\0';
        }
        const char *start = line;
        while (*start && isspace(static_cast<unsigned char>(*start))) {
            start++;
        }
        if (*start) {
            snprintf(url, sizeof(url), "%s", start);
            ESP_LOGW(TAG, "channel URL overridden by card file: %s", url);
        }
    }
#endif
    char *body = static_cast<char *>(heap_caps_malloc(CHANNEL_MAX, MALLOC_CAP_SPIRAM));
    esp_http_client_handle_t c = nullptr;
    int status = 0;
    int64_t len = 0;
    if (body && http_open(url, 0, &c, &status, &len)) {
        size_t got = 0;
        int n;
        while (got < CHANNEL_MAX - 1 && (n = esp_http_client_read(c, body + got, CHANNEL_MAX - 1 - got)) > 0) {
            got += static_cast<size_t>(n);
        }
        body[got] = '\0';
        http_close(c);
        if (status != 200) {
            ESP_LOGW(TAG, "channel %s: HTTP %d", beta ? "beta" : "stable", status);
        } else if (!uc_channel_parse(body, ch)) {
            ESP_LOGW(TAG, "channel %s: not a manifest", beta ? "beta" : "stable");
            verdict = PHONE_UPD_CHECK_BAD;
        } else {
            char failed[32] = "", skip[32];
            {
                std::lock_guard<std::mutex> g(s_file_lock);
                uc_state_t st;
                if (card_mounted() && read_state(&st)) {
                    snprintf(failed, sizeof(failed), "%s", st.failed_version);
                }
            }
            nvs_str_get("upd_skip", skip, sizeof(skip));
            const char *cur = esp_app_get_description()->version;
            if (uc_version_compare(ch->version, cur) <= 0) {
                verdict = PHONE_UPD_CHECK_CURRENT;
            } else if (uc_should_offer(cur, ch, failed, skip)) {
                verdict = PHONE_UPD_CHECK_NEWER;
            } else {
                verdict = PHONE_UPD_CHECK_BLOCKED;
            }
            if (verdict == PHONE_UPD_CHECK_NEWER) {
                nvs_str_set("upd_offer", ch->version);
            } else {
                nvs_str_set("upd_offer", "");
            }
            s_offer = verdict == PHONE_UPD_CHECK_NEWER;
            ESP_LOGI(TAG, "channel %s: %s (verdict %d)", beta ? "beta" : "stable", ch->version, verdict);
        }
    } else {
        ESP_LOGW(TAG, "channel %s: no answer", beta ? "beta" : "stable");
    }
    free(body);
    phone_pm_hold(false);
    s_check_run = false;
    return verdict;
}

void check_task(void *)
{
    s_chk_verdict = run_check(s_chk_beta, &s_chk_ch);
    s_chk_state = CHK_DONE;
    vTaskDelete(nullptr);
}

/* ---- the download ---- */

std::atomic<bool> s_dl_busy{false};
std::atomic<bool> s_dl_cancel{false};
std::atomic<int> s_dl_pct{0};
std::atomic<int> s_dl_err{0};
uc_channel_t s_dl_ch;                           /* copy taken by phone_update_download_start() */

struct Sha {
    psa_hash_operation_t op;
    bool open;
};

bool sha_begin(Sha *h)
{
    static bool s_psa_ok;
    if (!s_psa_ok) {
        if (psa_crypto_init() != PSA_SUCCESS) {
            return false;
        }
        s_psa_ok = true;
    }
    h->op = psa_hash_operation_init();
    h->open = psa_hash_setup(&h->op, PSA_ALG_SHA_256) == PSA_SUCCESS;
    return h->open;
}

void sha_abort(Sha *h)
{
    if (h->open) {
        psa_hash_abort(&h->op);
        h->open = false;
    }
}

bool sha_end(Sha *h, uint8_t out[32])
{
    size_t n = 0;
    const bool ok = psa_hash_finish(&h->op, out, 32, &n) == PSA_SUCCESS && n == 32;
    h->open = false;
    return ok;
}

void remove_all_new()
{
    remove_if_exists(F_NEW_JSON);
    remove_if_exists(F_NEW_BIN);
    remove_if_exists(F_NEW_PART);
    remove_if_exists(F_NEW_PART_JSON);
}

/* new.json + new.bin already are this download */
bool already_downloaded(const uc_channel_t *c)
{
    char buf[STATE_MAX];
    uc_pkg_t pkg;
    uint32_t sz;
    return read_text(F_NEW_JSON, buf, sizeof(buf)) && uc_pkg_parse(buf, &pkg) && strcmp(pkg.version, c->version) == 0 &&
           pkg.size == c->size && memcmp(pkg.sha256, c->sha256, 32) == 0 && file_size(F_NEW_BIN, &sz) && sz == c->size;
}

/* sha256 of the first `have` bytes of the partial file; the hash stays open for the rest */
int hash_existing(Sha *h, uint8_t *buf, size_t cap, uint32_t have)
{
    FILE *f = fopen(F_NEW_PART, "rb");
    if (!f) {
        return PHONE_UPD_E_IO;
    }
    uint32_t left = have;
    int err = PHONE_UPD_OK;
    while (left > 0) {
        const size_t want = left < cap ? left : cap;
        if (fread(buf, 1, want, f) != want || psa_hash_update(&h->op, buf, want) != PSA_SUCCESS) {
            err = PHONE_UPD_E_IO;
            break;
        }
        left -= static_cast<uint32_t>(want);
        if (s_dl_cancel) {
            err = PHONE_UPD_E_CANCEL;
            break;
        }
    }
    fclose(f);
    return err;
}

int do_download(const uc_channel_t *c)
{
    if (c->cable_only) {
        return PHONE_UPD_E_CABLE;
    }
    const esp_partition_t *slot = esp_ota_get_next_update_partition(nullptr);
    if (c->size == 0 || !slot || c->size > slot->size) {
        return PHONE_UPD_E_SIZE;
    }
    uint64_t total = 0, free_b = 0;
    if (phone_storage_get(&total, &free_b) != PHONE_STORAGE_MOUNTED) {
        return PHONE_UPD_E_NO_CARD;
    }
    if (phone_update_net_kind() == 0) {
        return PHONE_UPD_E_NO_NET;
    }
    if (phone_sd_make_dirs(F_NEW_PART) != 0) {
        return PHONE_UPD_E_IO;
    }
    if (already_downloaded(c)) {
        ESP_LOGI(TAG, "%s is on the card already", c->version);
        return PHONE_UPD_OK;
    }

    uint8_t *buf = static_cast<uint8_t *>(heap_caps_malloc(DL_CHUNK, MALLOC_CAP_SPIRAM));
    if (!buf) {
        return PHONE_UPD_E_MEM;
    }
    Sha sha = {};
    int err = PHONE_UPD_OK;
    esp_http_client_handle_t http = nullptr;
    FILE *out = nullptr;
    uint32_t have = 0;                          /* bytes of the partial file that are good */

    /* a package that is not this download is stale; so is anything half done for another one. A matching
     * partial file keeps its new.json: a crash after new.json and before the rename leaves a state that the
     * next run finishes (re-hash, rename) */
    remove_if_exists(F_NEW_BIN);
    char side[STATE_MAX];
    uint32_t part_size = 0;
    const bool resume = read_text(F_NEW_PART_JSON, side, sizeof(side)) && uc_part_matches(side, c) &&
                        file_size(F_NEW_PART, &part_size) && part_size > 0 && part_size <= c->size;
    if (!resume) {
        remove_if_exists(F_NEW_JSON);
    }
    /* free space after the deletions; the bytes the partial file already holds are not needed again */
    const uint64_t need = 2ULL * c->size + SPACE_EXTRA - (resume ? part_size : 0);
    if (phone_storage_get(&total, &free_b) != PHONE_STORAGE_MOUNTED || free_b < need) {
        ESP_LOGW(TAG, "card space: %llu free, %llu needed", static_cast<unsigned long long>(free_b),
                 static_cast<unsigned long long>(need));
        free(buf);
        return PHONE_UPD_E_SPACE;
    }
    if (resume) {
        have = part_size;
    } else {
        remove_if_exists(F_NEW_PART);
        int n = uc_part_write(c, side, sizeof(side));
        if (n < 0 || write_file_atomic(F_NEW_PART_JSON, PHONE_SD_UPDATE "/new.part.json.tmp", side, static_cast<size_t>(n)) != ESP_OK) {
            free(buf);
            return PHONE_UPD_E_IO;
        }
    }
    ESP_LOGI(TAG, "download %s: %u bytes, %s from %u", c->version, static_cast<unsigned>(c->size),
             resume ? "continue" : "fresh", static_cast<unsigned>(have));

    if (!sha_begin(&sha)) {
        free(buf);
        return PHONE_UPD_E_MEM;
    }
    if (have > 0 && (err = hash_existing(&sha, buf, DL_CHUNK, have)) != PHONE_UPD_OK) {
        sha_abort(&sha);
        free(buf);
        return err;
    }
    s_dl_pct = static_cast<int>(static_cast<uint64_t>(have) * 99 / c->size);

    if (have < c->size) {
        int status = 0;
        int64_t len = 0;
        if (!http_open(c->url, have, &http, &status, &len)) {
            err = PHONE_UPD_E_HTTP;
        } else if (have > 0 && status == 200) {
            /* the server ignored Range: start again from zero with this body */
            ESP_LOGW(TAG, "no Range support (HTTP 200): restart from zero");
            sha_abort(&sha);
            have = 0;
            s_dl_pct = 0;
            if (!sha_begin(&sha)) {
                err = PHONE_UPD_E_MEM;
            }
        } else if (status != (have > 0 ? 206 : 200)) {
            ESP_LOGW(TAG, "download: HTTP %d", status);
            err = (status >= 400 && status != 416) ? PHONE_UPD_E_SERVER : PHONE_UPD_E_HTTP;
            if (status == 416) {
                /* the partial file does not fit the file on the server any more: the next try starts from zero */
                remove_if_exists(F_NEW_PART);
                remove_if_exists(F_NEW_PART_JSON);
            }
        }
        if (err == PHONE_UPD_OK && len > 0 && static_cast<uint64_t>(len) != static_cast<uint64_t>(c->size) - have) {
            ESP_LOGW(TAG, "download: body of %lld bytes, expected %u", static_cast<long long>(len),
                     static_cast<unsigned>(c->size - have));
            err = PHONE_UPD_E_SIZE;
        }
        if (err == PHONE_UPD_OK) {
            out = fopen(F_NEW_PART, have > 0 ? "ab" : "wb");
            if (!out) {
                ESP_LOGE(TAG, "open new.bin.part: errno %d", errno);
                err = PHONE_UPD_E_IO;
            }
        }
        uint32_t got = have;
        uint32_t synced = have;
        while (err == PHONE_UPD_OK && got < c->size) {
            if (s_dl_cancel) {
                err = PHONE_UPD_E_CANCEL;
                break;
            }
            const int n = esp_http_client_read(http, reinterpret_cast<char *>(buf), DL_CHUNK);
            if (n < 0) {
                err = PHONE_UPD_E_HTTP;         /* cut (Wi-Fi gone): what is on the card is kept */
                break;
            }
            if (n == 0) {
                if (esp_http_client_is_complete_data_received(http)) {
                    break;
                }
                err = PHONE_UPD_E_HTTP;
                break;
            }
            if (got + static_cast<uint32_t>(n) > c->size) {
                err = PHONE_UPD_E_SIZE;
                break;
            }
            if (fwrite(buf, 1, static_cast<size_t>(n), out) != static_cast<size_t>(n) ||
                psa_hash_update(&sha.op, buf, static_cast<size_t>(n)) != PSA_SUCCESS) {
                err = PHONE_UPD_E_IO;
                break;
            }
            got += static_cast<uint32_t>(n);
            if (got - synced >= 2 * 1024 * 1024) {
                if (fflush(out) != 0 || fsync(fileno(out)) != 0) {   /* a power loss keeps the progress so far */
                    err = PHONE_UPD_E_IO;
                    break;
                }
                synced = got;
            }
            s_dl_pct = static_cast<int>(static_cast<uint64_t>(got) * 99 / c->size);
        }
        if (err == PHONE_UPD_OK && got != c->size) {
            err = PHONE_UPD_E_HTTP;             /* the stream ended early */
        }
        if (out) {
            if (fflush(out) != 0 || fsync(fileno(out)) != 0) {
                if (err == PHONE_UPD_OK) {
                    err = PHONE_UPD_E_IO;
                }
            }
            if (fclose(out) != 0 && err == PHONE_UPD_OK) {
                err = PHONE_UPD_E_IO;
            }
        }
        if (http) {
            http_close(http);
        }
    }

    if (err != PHONE_UPD_OK) {
        sha_abort(&sha);
        free(buf);
        ESP_LOGW(TAG, "download stopped: error %d (new.bin.part kept for a continue)", err);
        return err;
    }

    uint8_t digest[32];
    if (!sha_end(&sha, digest)) {
        free(buf);
        return PHONE_UPD_E_MEM;
    }
    free(buf);
    if (memcmp(digest, c->sha256, 32) != 0) {
        ESP_LOGE(TAG, "sha256 mismatch: deleting the download");
        remove_all_new();
        return PHONE_UPD_E_SHA;
    }
    /* new.json first, then the rename: a crash between them leaves the complete part + its sidecar, which the next
     * run re-hashes and renames; a failed new.json write keeps the complete part */
    uc_pkg_t pkg;
    memset(&pkg, 0, sizeof(pkg));
    snprintf(pkg.version, sizeof(pkg.version), "%s", c->version);
    pkg.size = c->size;
    memcpy(pkg.sha256, c->sha256, 32);
    char js[STATE_MAX];
    const int n = uc_pkg_write(&pkg, js, sizeof(js));
    if (n < 0 || write_file_atomic(F_NEW_JSON, PHONE_SD_UPDATE "/new.json.part", js, static_cast<size_t>(n)) != ESP_OK) {
        return PHONE_UPD_E_IO;
    }
    if (rename(F_NEW_PART, F_NEW_BIN) != 0) {
        ESP_LOGE(TAG, "rename new.bin: errno %d", errno);
        return PHONE_UPD_E_IO;
    }
    remove_if_exists(F_NEW_PART_JSON);
    ESP_LOGI(TAG, "download %s complete, sha256 ok", c->version);
    return PHONE_UPD_OK;
}

void download_task(void *)
{
    phone_pm_hold(true);                        /* no light sleep while the screen is off */
    phone_storage_hold(HOLD_DL);                /* the card cannot be lent to USB */
    const int err = do_download(&s_dl_ch);
    phone_storage_release(HOLD_DL);
    phone_pm_hold(false);
    s_dl_err = err;
    s_dl_pct = err == PHONE_UPD_OK ? 100 : s_dl_pct.load();
    s_dl_busy = false;
    vTaskDelete(nullptr);
}

/* ---- scan of system/update/ ---- */

enum { SCAN_IDLE, SCAN_BUSY, SCAN_DONE };
std::atomic<int> s_scan_state{SCAN_IDLE};
phone_update_scan_t s_scan;

bool has_bin_suffix(const char *name)
{
    const size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".bin") == 0;
}

/* new.bin + new.json: 0 when ready to install (pkg filled), else the reason */
int validate_new(uc_pkg_t *pkg)
{
    char buf[STATE_MAX];
    uint32_t sz;
    if (!file_size(F_NEW_BIN, &sz)) {
        return PHONE_UPD_E_NO_PKG;
    }
    if (!read_text(F_NEW_JSON, buf, sizeof(buf)) || !uc_pkg_parse(buf, pkg)) {
        return PHONE_UPD_E_NO_PKG;
    }
    if (sz != pkg->size) {
        return PHONE_UPD_E_SIZE;
    }
    return file_head_check(F_NEW_BIN);
}

void scan_task(void *)
{
    phone_storage_hold(HOLD_SCAN);
    phone_update_scan_t *r = &s_scan;
    memset(r, 0, sizeof(*r));
    r->card = card_mounted();
    if (r->card) {
        uc_pkg_t pkg;
        struct stat sb;
        if (stat(F_NEW_BIN, &sb) == 0) {
            memset(&pkg, 0, sizeof(pkg));
            r->new_err = validate_new(&pkg);
            r->new_ok = r->new_err == PHONE_UPD_OK;
            snprintf(r->new_version, sizeof(r->new_version), "%s", pkg.version);
            r->new_size = pkg.size;
            char skip[32];
            r->new_failed = r->new_ok && nvs_str_get("upd_skip", skip, sizeof(skip)) && skip[0] &&
                            strcmp(skip, pkg.version) == 0;
        }
        char buf[STATE_MAX];
        memset(&pkg, 0, sizeof(pkg));
        if (stat(F_PREV_BIN, &sb) == 0 && read_text(F_PREV_JSON, buf, sizeof(buf)) && uc_pkg_parse(buf, &pkg)) {
            r->prev_ok = true;
            snprintf(r->prev_version, sizeof(r->prev_version), "%s", pkg.version);
        }
        DIR *d = opendir(PHONE_SD_UPDATE);
        while (d && r->n < static_cast<int>(sizeof(r->bins) / sizeof(r->bins[0]))) {
            const struct dirent *e = readdir(d);
            if (!e) {
                break;
            }
            if (!has_bin_suffix(e->d_name) || strcasecmp(e->d_name, "new.bin") == 0 ||
                strcasecmp(e->d_name, "previous.bin") == 0 || strlen(e->d_name) >= sizeof(r->bins[0].name)) {
                continue;
            }
            char path[128];
            snprintf(path, sizeof(path), "%s/%s", PHONE_SD_UPDATE, e->d_name);
            phone_update_bin_t *b = &r->bins[r->n];
            uint32_t sz = 0;
            if (!file_size(path, &sz)) {
                continue;
            }
            snprintf(b->name, sizeof(b->name), "%s", e->d_name);
            b->size = sz;
            b->ok = file_head_check(path) == PHONE_UPD_OK;
            r->n++;
        }
        if (d) {
            closedir(d);
        }
    }
    phone_storage_release(HOLD_SCAN);
    s_scan_state = SCAN_DONE;
    vTaskDelete(nullptr);
}

/* ---- requests to the updater ---- */

/* battery >= 30 % or USB; no reading counts as no */
bool power_ok()
{
    bsp_battery_info_t b;
    if (!phone_power_get_battery(&b)) {
        return false;
    }
    return b.vbus_present || (b.state != BSP_BATTERY_ABSENT && b.percent >= BATTERY_MIN_PCT);
}

/* ---- automatic check: one a day, Wi-Fi only, only sets the indicator ---- */

std::atomic<bool> s_auto_run{false};
std::atomic<uint32_t> s_last_cache{0};          /* upd_last, kept in RAM for the timer callback */
std::atomic<int64_t> s_auto_retry_at_us{0};     /* esp_timer time: set by the check task, read by the timer callback */
esp_timer_handle_t s_auto_timer;

std::atomic<uint32_t> *last_cache_ptr()
{
    return &s_last_cache;
}

void auto_check_task(void *)
{
    uc_channel_t *ch = static_cast<uc_channel_t *>(heap_caps_malloc(sizeof(uc_channel_t), MALLOC_CAP_SPIRAM));
    if (ch) {
        const int v = run_check(phone_pref_get("upd_beta", 0) != 0, ch);
        if (v == PHONE_UPD_CHECK_FAILED || v == PHONE_UPD_CHECK_BAD) {
            s_auto_retry_at_us = esp_timer_get_time() + AUTO_RETRY_US;
        } else {
            nvs_last_set(static_cast<uint32_t>(time(nullptr)));
        }
        free(ch);
    }
    s_auto_run = false;
    vTaskDelete(nullptr);
}

/* esp_timer task, every 30 s: cheap tests only, the work goes to a task of its own */
void auto_timer_cb(void *)
{
    const int64_t up = esp_timer_get_time();
    if (up < AUTO_FIRST_US) {
        return;
    }
    /* the notice is only looked at (the dot lights from phone_update_notice_pending()); the page takes it */
    if (s_auto_run || s_dl_busy || up < s_auto_retry_at_us || !time_valid() || phone_update_net_kind() != 1) {
        return;                                 /* never on 4G, never while downloading, not before the clock is set */
    }
    const uint32_t now = static_cast<uint32_t>(time(nullptr));
    const uint32_t last = s_last_cache.load();      /* mirror of NVS upd_last: no flash read in this callback */
    if (last != 0 && now >= last && now - last < AUTO_PERIOD_S) {
        return;
    }
    if (s_auto_run.exchange(true)) {
        return;                                 /* NVS and the check itself run in the task */
    }
    if (xTaskCreate(auto_check_task, "upd_auto", 10240, nullptr, 1, nullptr) != pdPASS) {
        s_auto_run = false;
    }
}

void auto_start()
{
    s_last_cache = nvs_last_get();
    char offered[32], skip[32];
    nvs_str_get("upd_offer", offered, sizeof(offered));
    nvs_str_get("upd_skip", skip, sizeof(skip));
    /* the last check found a newer version and it is not installed yet (a restart in between keeps the dot) */
    if (offered[0] && strcmp(offered, skip) != 0 && uc_version_compare(offered, esp_app_get_description()->version) > 0) {
        s_offer = true;
    }
    const esp_timer_create_args_t args = {
        .callback = auto_timer_cb,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "upd_auto",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &s_auto_timer) != ESP_OK || esp_timer_start_periodic(s_auto_timer, 30LL * 1000 * 1000) != ESP_OK) {
        ESP_LOGE(TAG, "automatic check timer not started");
    }
}

int request_updater(const char *request)
{
    return phone_update_reboot_to_updater_req(request) ? PHONE_UPD_OK : PHONE_UPD_E_REQUEST;
}

} // namespace

extern "C" const char *phone_update_err_text(int err)
{
    switch (err) {
    case PHONE_UPD_OK:
        return "";
    case PHONE_UPD_E_BUSY:
        return phone_tr("Đang bận, thử lại sau", "Busy, try again later");
    case PHONE_UPD_E_NO_CARD:
        return phone_tr("Chưa có thẻ nhớ", "No memory card");
    case PHONE_UPD_E_NO_NET:
        return phone_tr("Không có mạng", "No network");
    case PHONE_UPD_E_SPACE:
        return phone_tr("Thẻ nhớ không đủ chỗ trống", "Not enough free space on the card");
    case PHONE_UPD_E_HTTP:
        return phone_tr("Lỗi mạng, bấm Tải về để tiếp tục", "Network error, tap Download to continue");
    case PHONE_UPD_E_SERVER:
        return phone_tr("Máy chủ báo lỗi, thử lại sau", "The server returned an error, try again later");
    case PHONE_UPD_E_IO:
        return phone_tr("Lỗi ghi hoặc đọc thẻ nhớ", "Card read or write error");
    case PHONE_UPD_E_SHA:
        return phone_tr("Gói tải về sai mã sha256, đã xóa", "Download failed the sha256 check, deleted");
    case PHONE_UPD_E_SIZE:
        return phone_tr("Kích thước gói không đúng", "Wrong package size");
    case PHONE_UPD_E_CANCEL:
        return phone_tr("Đã dừng, bấm Tải về để tiếp tục", "Stopped, tap Download to continue");
    case PHONE_UPD_E_NO_PKG:
        return phone_tr("Chưa có gói hợp lệ trên thẻ", "No valid package on the card");
    case PHONE_UPD_E_HEADER:
        return phone_tr("Không phải bản app của máy này", "Not an app image for this phone");
    case PHONE_UPD_E_BATTERY:
        return phone_tr("Pin dưới 30%, hãy cắm USB", "Battery under 30%, plug in USB");
    case PHONE_UPD_E_REQUEST:
        return phone_tr("Không chuyển được sang trình cập nhật", "Cannot switch to the updater");
    case PHONE_UPD_E_CABLE:
        return phone_tr("Bản này cần cài qua cáp USB", "This version must be installed by cable");
    case PHONE_UPD_E_MEM:
        return phone_tr("Thiếu bộ nhớ", "Out of memory");
    case PHONE_UPD_E_PARSE:
        return phone_tr("Danh sách bản cập nhật không đọc được", "Cannot read the update list");
    default:
        return phone_tr("Lỗi không rõ", "Unknown error");
    }
}

extern "C" int phone_update_net_kind(void)
{
    phone_net_status_t st = {};
    phone_net_get_status(&st);
    if (st.wifi_connected) {
        return 1;
    }
    return phone_net_online() ? 2 : 0;
}

extern "C" bool phone_update_beta(void)
{
    return phone_pref_get("upd_beta", 0) != 0;
}

extern "C" void phone_update_set_beta(bool beta)
{
    phone_pref_set("upd_beta", beta ? 1 : 0);
    nvs_last_set(0);                    /* the other channel is checked at the next chance */
    nvs_str_set("upd_offer", "");
    s_offer = false;
}

extern "C" bool phone_update_check_start(bool beta)
{
    int idle = CHK_IDLE;
    if (!s_chk_state.compare_exchange_strong(idle, CHK_BUSY)) {
        return false;
    }
    s_chk_beta = beta;
    if (xTaskCreate(check_task, "upd_check", 10240, nullptr, 2, nullptr) != pdPASS) {
        s_chk_state = CHK_IDLE;
        return false;
    }
    return true;
}

extern "C" int phone_update_check_take(uc_channel_t *out)
{
    const int st = s_chk_state.load();
    if (st == CHK_IDLE) {
        return PHONE_UPD_CHECK_IDLE;
    }
    if (st == CHK_BUSY) {
        return PHONE_UPD_CHECK_BUSY;
    }
    const int v = s_chk_verdict;
    if (v > 0 && out) {
        *out = s_chk_ch;
    }
    s_chk_state = CHK_IDLE;
    return v;
}

extern "C" bool phone_update_download_start(const uc_channel_t *c)
{
    if (!c || c->size == 0) {
        return false;
    }
    bool idle = false;
    if (!s_dl_busy.compare_exchange_strong(idle, true)) {
        return false;
    }
    s_dl_ch = *c;
    s_dl_cancel = false;
    s_dl_pct = 0;
    s_dl_err = 0;
    if (xTaskCreate(download_task, "upd_dl", 12288, nullptr, 2, nullptr) != pdPASS) {
        s_dl_busy = false;
        return false;
    }
    return true;
}

extern "C" int phone_update_download_progress(void)
{
    const int err = s_dl_err.load();
    return err != 0 ? -err : s_dl_pct.load();
}

extern "C" bool phone_update_download_busy(void)
{
    return s_dl_busy.load();
}

extern "C" void phone_update_download_cancel(void)
{
    s_dl_cancel = true;
}

extern "C" bool phone_update_scan_start(void)
{
    int idle = SCAN_IDLE;
    if (!s_scan_state.compare_exchange_strong(idle, SCAN_BUSY)) {
        return false;
    }
    if (xTaskCreate(scan_task, "upd_scan", 6144, nullptr, 2, nullptr) != pdPASS) {
        s_scan_state = SCAN_IDLE;
        return false;
    }
    return true;
}

extern "C" bool phone_update_scan_take(phone_update_scan_t *out)
{
    if (s_scan_state.load() != SCAN_DONE) {
        return false;
    }
    *out = s_scan;
    s_scan_state = SCAN_IDLE;
    return true;
}

extern "C" int phone_update_install(void)
{
    if (!card_mounted()) {
        return PHONE_UPD_E_NO_CARD;
    }
    uc_pkg_t pkg;
    const int err = validate_new(&pkg);
    if (err != PHONE_UPD_OK) {
        return err;
    }
    if (!power_ok()) {
        return PHONE_UPD_E_BATTERY;
    }
    ESP_LOGW(TAG, "install %s", pkg.version);
    return request_updater("install");
}

extern "C" int phone_update_install_file(const char *name)
{
    if (!name || !name[0] || strchr(name, '/') || !has_bin_suffix(name)) {
        return PHONE_UPD_E_NO_PKG;
    }
    if (!card_mounted()) {
        return PHONE_UPD_E_NO_CARD;
    }
    char path[128];
    snprintf(path, sizeof(path), "%s/%s", PHONE_SD_UPDATE, name);
    const int err = file_head_check(path);
    if (err != PHONE_UPD_OK) {
        return err;
    }
    if (!power_ok()) {
        return PHONE_UPD_E_BATTERY;
    }
    ESP_LOGW(TAG, "install from file: updater menu");
    return request_updater("menu");             /* the user picks "Install from card" there */
}

extern "C" int phone_update_restore(void)
{
    if (!card_mounted()) {
        return PHONE_UPD_E_NO_CARD;
    }
    uint32_t sz;
    char buf[STATE_MAX];
    uc_pkg_t pkg;
    if (!file_size(F_PREV_BIN, &sz) || !read_text(F_PREV_JSON, buf, sizeof(buf)) || !uc_pkg_parse(buf, &pkg)) {
        return PHONE_UPD_E_NO_PKG;
    }
    if (!power_ok()) {
        return PHONE_UPD_E_BATTERY;
    }
    ESP_LOGW(TAG, "restore previous %s", pkg.version);
    return request_updater("restore");
}

extern "C" bool phone_update_indicator(void)
{
    return phone_update_indicator_kind() != PHONE_UPD_IND_NONE;
}

extern "C" int phone_update_verify_seconds_left(void)
{
    if (!s_pending.load()) {
        return -1;
    }
    const int64_t left = s_confirm_at_us.load() - esp_timer_get_time();
    return left <= 0 ? 0 : static_cast<int>((left + 999999) / 1000000);
}

extern "C" phone_update_ind_t phone_update_indicator_kind(void)
{
    if (s_pending.load()) {
        return PHONE_UPD_IND_VERIFYING;
    }
    taskENTER_CRITICAL(&s_notice_mux);
    int kind = s_notice_kind;
    taskEXIT_CRITICAL(&s_notice_mux);
    if (kind == NOTICE_NONE && s_notice_unseen.load()) {
        kind = s_notice_taken_kind.load();
    }
    switch (kind) {
    case NOTICE_INSTALLED:
        return PHONE_UPD_IND_INSTALLED;
    case NOTICE_RESTORED:
        return PHONE_UPD_IND_RESTORED;
    case NOTICE_FAILED:
    case NOTICE_GAVE_UP:
        return PHONE_UPD_IND_FAILED;
    default:
        return s_offer.load() ? PHONE_UPD_IND_NEW : PHONE_UPD_IND_NONE;
    }
}

extern "C" const char *phone_update_notice_peek(void)
{
    std::lock_guard<std::mutex> g(s_notice_lock);
    if (!s_notice_keep[0]) {
        const char *t = phone_update_take_notice();
        if (t) {
            snprintf(s_notice_keep, sizeof(s_notice_keep), "%s", t);
            s_notice_unseen = true;
        }
    }
    return s_notice_keep[0] ? s_notice_keep : nullptr;
}

extern "C" void phone_update_notice_dismiss(void)
{
    std::lock_guard<std::mutex> g(s_notice_lock);
    s_notice_keep[0] = '\0';
    s_notice_unseen = false;
}
