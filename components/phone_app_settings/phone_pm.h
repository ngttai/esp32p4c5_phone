#pragma once
/* Power management: automatic light sleep while the screen is off (Kconfig PHONE_LIGHT_SLEEP).
 * The screen off path (phone_lock) pauses LVGL and puts the panel to sleep; the BSP then stops the DPI stream and the
 * DSI driver releases its locks, so the chip light-sleeps whenever no other lock is held (I2S while audio plays,
 * SD/SDIO during a transfer, the USB-Serial-JTAG while a PC is connected, phone_pm_hold()). */
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Configure PM once at boot: CPU at its default frequency (no DFS), light sleep as set in Kconfig. */
void phone_pm_init(void);

/** Light sleep since the last call: number of sleeps and total time (us); also logs the wakeup causes and sleep lengths.
 * Both 0 without CONFIG_PM_LIGHT_SLEEP_CALLBACKS. */
void phone_pm_sleep_stats(unsigned *count, long long *us);

/** Keep the chip awake (no light sleep) while true, e.g. while a USB device or host runs. Counted: each true needs a false. */
void phone_pm_hold(bool hold);

#ifdef __cplusplus
}
#endif
