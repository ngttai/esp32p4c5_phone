/*
 * The clock: SNTP when "automatic time" is on, a time set by hand when it is off, a one-off sync on request,
 * and the 12/24-hour format of every clock on screen. Choices in NVS ("phone": time_auto, clock_12h).
 * The board has no RTC: a time set by hand is lost when the power is cut.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/** NVS -> state; never blocks. After phone_locale_init(). */
void phone_clock_init(void);
/** A link got an IP (Wi-Fi or 4G): SNTP starts when automatic time is on. */
void phone_clock_net_up(void);

bool phone_clock_auto(void);
void phone_clock_set_auto(bool on);
/** Local date and time set by hand; false while automatic time is on or for a date that does not exist. */
bool phone_clock_set_manual(int y, int mo, int d, int h, int mi);
/** SNTP now, once when automatic time is off; false with no network. The result: phone_clock_last_sync(). */
bool phone_clock_sync_now(void);
bool phone_clock_syncing(void);
/** Time of the last SNTP sync, 0 = none since boot. */
time_t phone_clock_last_sync(void);
/** The time came from SNTP since boot. */
bool phone_clock_synced(void);

/** Automatic time zone (NVS "tz_auto"): NITZ of the 4G network first, else Open-Meteo for the Weather location. */
bool phone_clock_tz_auto(void);
void phone_clock_set_tz_auto(bool on);
/** Zone offset the network sent (seconds east of UTC), from phone_cell; any task. */
void phone_clock_tz_from_network(int offset_s);
/** "UTC+7 (4G)", "UTC+5:30 (Open-Meteo)", "UTC+7 (chưa xác định)"; len >= 40. */
void phone_clock_tz_label(char *buf, size_t len);

bool phone_clock_is_12h(void);
void phone_clock_set_12h(bool on);
/** "14:05", or "2:05 PM" in 12-hour format; len >= 12. */
void phone_clock_hhmm(const struct tm *tm, char *buf, size_t len);

#ifdef __cplusplus
}
#endif
