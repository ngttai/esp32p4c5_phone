#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Crash trace kept in RTC memory across a reset: a panic (exception, abort, assert, interrupt watchdog) records
 * where it happened before ESP-IDF prints it, and a restart or power off leaves a mark. The next boot logs it
 * (TAG ph.crash), so the copy of the log on the card has it without a cable. Call once, early in app_main,
 * after phone_sdlog_init() (the lines then reach the card). */
void phone_crash_boot(void);

/* Mark a deliberate stop ("power off"): a watchdog reset that follows says the stop hung */
void phone_crash_mark(const char *what);

#ifdef __cplusplus
}
#endif
