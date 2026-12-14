/*
 * Pure clock helpers (no IDF): POSIX TZ strings from a UTC offset, NITZ parsing,
 * 12-hour conversion and date checks. Host-tested by test_host/run.sh.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* UTC offset in seconds (east positive) to a fixed POSIX TZ: 25200 -> "<+07>-7", -12600 -> "<-0330>3:30" */
void phone_clock_posix_from_offset(int offset_s, char *out, size_t len);

/* Zone (quarter hours) of a "+CTZE: \"+28\"...", "+CTZV: +28" or "+CCLK: \"yy/MM/dd,hh:mm:ss+28\"" line,
 * as seconds east of UTC; false when the line has none */
bool phone_clock_parse_nitz(const char *line, int *offset_s);

/* 0 -> 12 AM, 12 -> 12 PM, 13 -> 1 PM */
int phone_clock_to_12h(int hour24, bool *is_pm);

/* Day exists (leap years counted) and the year is 2025..2099 */
bool phone_clock_valid_date(int y, int m, int d);

#ifdef __cplusplus
}
#endif
