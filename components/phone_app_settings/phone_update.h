#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "update_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Phone side of the SD-card OTA scheme (the updater firmware in "factory" installs images; see PLAN_OTA.md).
 *
 * - A new image boots as PENDING_VERIFY: it confirms itself 60 s after the launcher is up (or at once on a
 *   deliberate restart / power off), else the next reset rolls back to the updater.
 * - A boot counter in RTC_NOINIT counts boots that did not live 60 s; the third one in a row goes to the updater menu.
 */

/** Top of app_main. Counts this boot; after 3 boots in a row that never reached 60 s it switches to the updater. */
void phone_update_boot_early(void);

/** The launcher is up. Starts the 60 s confirm timer; cleans up state.json and builds the notice once the card is mounted. */
void phone_update_boot_ui_ready(void);

/**
 * Call right before every esp_restart() / bsp_power_off(). Cheap, any task, never touches the card: confirms a
 * pending image at once (when the launcher is up) and clears the boot counter.
 */
void phone_update_before_restart(void);

/** Restart caused by a failure (a hung driver): neither confirms the image nor clears the boot counter. */
void phone_update_before_failure_restart(void);

/**
 * Write state.json request "menu" (no card is fine), switch the boot partition to the updater and restart.
 * Only returns (false) when it did not restart.
 */
bool phone_update_reboot_to_updater(void);
/**
 * Same with request "menu", "install" or "restore". "install" / "restore" need the card: false (no restart) when it
 * is not mounted or state.json cannot be written.
 */
bool phone_update_reboot_to_updater_req(const char *request);

/**
 * One-time notice about the last update ("Da cap nhat len vX", "Ban vX khong chay duoc, da ve ban truoc"), in the
 * current language, or NULL when there is none (yet). Taking it clears result and failed_version in state.json
 * (in the background). The string stays valid until the next call. Not for LVGL-timer hot paths.
 */
const char *phone_update_take_notice(void);

/* ------------------------------------------------------------------------------------------------------------
 * Update channel, download and install (PLAN_OTA.md 4.3-4.5, 4.8). Everything below runs in background tasks; the
 * calls never block (but phone_update_install / _install_file / _restore read a few bytes of the card and restart).
 * NVS (namespace "phone"): "upd_last" last automatic check (u32 epoch s), "upd_beta" channel (u8, phone_pref),
 * "upd_skip" version not to offer again (str, set when the updater reported it failed), "upd_offer" version the last
 * check offered (str, drives the indicator across restarts).
 * ------------------------------------------------------------------------------------------------------------ */

typedef enum {
    PHONE_UPD_OK = 0,
    PHONE_UPD_E_BUSY,           /*!< another job runs */
    PHONE_UPD_E_NO_CARD,
    PHONE_UPD_E_NO_NET,
    PHONE_UPD_E_SPACE,          /*!< less than 2 x size + 1 MB free on the card */
    PHONE_UPD_E_HTTP,           /*!< server / connection (also: cut half way; tap again to continue) */
    PHONE_UPD_E_IO,             /*!< card read / write */
    PHONE_UPD_E_SHA,            /*!< sha256 of the download differs: files deleted */
    PHONE_UPD_E_SIZE,           /*!< size differs from the manifest / does not fit ota_0 */
    PHONE_UPD_E_CANCEL,
    PHONE_UPD_E_NO_PKG,         /*!< new.bin / new.json / previous.* missing or not matching */
    PHONE_UPD_E_HEADER,         /*!< not an app image of this phone (chip, revision, project name) */
    PHONE_UPD_E_BATTERY,        /*!< battery under 30 % and no USB */
    PHONE_UPD_E_REQUEST,        /*!< state.json not written / no factory partition */
    PHONE_UPD_E_CABLE,          /*!< cable_only manifest */
    PHONE_UPD_E_MEM,
    PHONE_UPD_E_PARSE,          /*!< the channel file is not a valid manifest */
    PHONE_UPD_E_SERVER,         /*!< HTTP status >= 400 (not 416) from the server */
} phone_upd_err_t;

/** Short text of an error code (phone language); "" for 0. */
const char *phone_update_err_text(int err);

/** 0 no network, 1 Wi-Fi, 2 mobile data (4G). */
int phone_update_net_kind(void);

bool phone_update_beta(void);
/** Switch the channel: saved in NVS, the "new version" indicator and the last-check time are reset. */
void phone_update_set_beta(bool beta);

/** Start a channel check ("stable" / "beta" JSON) in a task: false while a check runs or the task cannot start. */
bool phone_update_check_start(bool beta);

enum {
    PHONE_UPD_CHECK_IDLE = 0,       /*!< nothing to take */
    PHONE_UPD_CHECK_BUSY = 1,
    PHONE_UPD_CHECK_NEWER = 2,      /*!< newer than the running image and offered */
    PHONE_UPD_CHECK_CURRENT = 3,    /*!< not newer: up to date */
    PHONE_UPD_CHECK_BLOCKED = 4,    /*!< newer, but not offered: failed before / skipped / needs a newer updater */
    PHONE_UPD_CHECK_FAILED = -1,    /*!< no answer or an HTTP error */
    PHONE_UPD_CHECK_BAD = -2,       /*!< answer is not a manifest */
};
/** The check result, given once (then IDLE): NEWER / CURRENT / BLOCKED fill *out; FAILED / BAD / BUSY / IDLE do not. */
int phone_update_check_take(uc_channel_t *out);

/** Start downloading c to system/update/new.bin.part (continued with Range when the sidecar matches), sha256 as it
 *  goes; then new.bin + new.json. false when a download runs or the task cannot start (c is copied). */
bool phone_update_download_start(const uc_channel_t *c);
/** 0..100 while running and 100 when new.bin is complete and verified; negative = -(phone_upd_err_t) of the last
 *  download (until the next start); 0 before any. */
int phone_update_download_progress(void);
bool phone_update_download_busy(void);
/** Stop a running download; the partial file stays for a later continue. */
void phone_update_download_cancel(void);

/** Scan of system/update/ (task). Taken once, like the channel check. */
typedef struct {
    char name[44];
    uint32_t size;
    bool ok;                    /*!< header passes uc_image_check for this chip and "phone" */
} phone_update_bin_t;
typedef struct {
    bool card;                  /*!< a card was mounted when the scan ran */
    bool new_ok;                /*!< new.bin + new.json, size matches, header ok: can be installed */
    bool new_failed;            /*!< new_version is the one the updater reported failed (NVS "upd_skip") */
    int new_err;                /*!< phone_upd_err_t when not (0 when there is no new.bin at all) */
    char new_version[32];
    uint32_t new_size;
    bool prev_ok;               /*!< previous.bin + previous.json */
    char prev_version[32];
    int n;
    phone_update_bin_t bins[6]; /*!< other *.bin files (copied by hand) */
} phone_update_scan_t;
bool phone_update_scan_start(void);
/** true once, with the result in *out, after a scan finished. */
bool phone_update_scan_take(phone_update_scan_t *out);

/** Install new.bin: checks the package and the battery (>= 30 % or USB), writes state.json "install", restarts.
 *  Returns 0 never in practice (the phone restarts); else a phone_upd_err_t. */
int phone_update_install(void);
/** A *.bin copied by hand: checks its header, then goes to the updater menu (request "menu"); the user picks
 *  "Install from card" there. Same return as phone_update_install. */
int phone_update_install_file(const char *name);
/** previous.bin back (request "restore"). Same return. */
int phone_update_restore(void);

/** A new version was offered by the last check, or a notice waits: dot on the Settings row. */
bool phone_update_indicator(void);
/** What the Settings row shows: a result notice not seen yet first, then a new version. */
typedef enum {
    PHONE_UPD_IND_NONE = 0,
    PHONE_UPD_IND_VERIFYING,    /*!< the new image runs on trial (first 60 s), not confirmed yet */
    PHONE_UPD_IND_NEW,          /*!< the last check found a newer version */
    PHONE_UPD_IND_INSTALLED,    /*!< notice: updated */
    PHONE_UPD_IND_RESTORED,     /*!< notice: the new version failed, previous restored */
    PHONE_UPD_IND_FAILED,       /*!< notice: the update failed / gave up */
} phone_update_ind_t;
phone_update_ind_t phone_update_indicator_kind(void);
/** Seconds left before the running image is confirmed (0..60), or -1 when it is not on trial. Any task. */
int phone_update_verify_seconds_left(void);
/** A notice waits (built by the housekeeping, not taken yet) or is kept for the page. Consumes nothing; cheap, any task. */
bool phone_update_notice_pending(void);
/** For the page only, when it renders the text: takes phone_update_take_notice() (which clears state.json result and
 *  failed_version) and keeps the text; NULL when none. Safe from any task. */
const char *phone_update_notice_peek(void);
/** The page showed it. */
void phone_update_notice_dismiss(void);

#ifdef __cplusplus
}
#endif
