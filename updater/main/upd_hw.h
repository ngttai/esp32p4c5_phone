/*
 * Hardware access of the updater without the board BSP: SD card, AXP2101 (read only) and the two keys.
 * Every hardware fact is copied from managed_components/esp32p4c5_bsp (see upd_hw.c for the citations).
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UPD_SD_MOUNT_POINT "/sdcard"

/* Return values of upd_key_wait() */
#define UPD_KEY_UP        1  /* Volume up, short press, returned on RELEASE */
#define UPD_KEY_DOWN      2  /* Volume down, short press, returned on RELEASE */
#define UPD_KEY_HOLD_UP   3  /* Volume up held for UPD_KEY_HOLD_MS, returned once while still held */
#define UPD_KEY_HOLD_DOWN 4  /* Volume down held for UPD_KEY_HOLD_MS, returned once while still held */
#define UPD_KEY_HOLD_MS   1000

/**
 * Mount the SD card FAT at UPD_SD_MOUNT_POINT. Never formats. Returns true when mounted. When already mounted it
 * checks that the card still answers (sdmmc_get_status); a pulled/swapped card is unmounted and mounted again.
 */
bool upd_sd_mount(void);

/**
 * Unmount the card and release its LDO (after an SD error, so the next upd_sd_mount() starts over). Idempotent.
 * The handles, the LDO and the flag are always released (IDF frees the card even on error); returns false when the
 * VFS unmount reported an error (logged).
 */
bool upd_sd_unmount(void);

/** Battery charge 0..100 from the AXP2101 fuel gauge, or -1 when there is no battery or the PMIC does not answer. */
int upd_battery_percent(void);

/** True when the AXP2101 VBUS-good status bit is set (not the ADC voltage). False also when the PMIC does not answer. */
bool upd_usb_present(void);

/**
 * Poll the volume keys (debounced). Returns UPD_KEY_UP / UPD_KEY_DOWN on the release of a short press,
 * UPD_KEY_HOLD_UP / UPD_KEY_HOLD_DOWN once when a key has been held for UPD_KEY_HOLD_MS (the later release gives
 * no further event), or 0 when timeout_ms expired with no key activity (timeout_ms < 0 waits forever).
 * A key that is already down when the call starts is ignored until it is released. The timeout is only
 * checked while both keys are up, so a press in progress is always finished first.
 */
int upd_key_wait(int timeout_ms);

/** Raw (undebounced, no wait) level of the two keys right now: true when either key is held down. */
bool upd_keys_raw_down(void);

#ifdef __cplusplus
}
#endif
