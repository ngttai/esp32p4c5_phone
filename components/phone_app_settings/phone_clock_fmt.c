#include "phone_clock_fmt.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void phone_clock_posix_from_offset(int offset_s, char *out, size_t len)
{
    if (!out || !len) {
        return;
    }
    const char sign = offset_s < 0 ? '-' : '+';
    const int mins = abs(offset_s) / 60, h = mins / 60, m = mins % 60;
    /* POSIX counts west as positive, so UTC+7 is "-7" after the name */
    const char *rule_sign = offset_s > 0 ? "-" : "";
    if (m) {
        snprintf(out, len, "<%c%02d%02d>%s%d:%02d", sign, h, m, rule_sign, h, m);
    } else {
        snprintf(out, len, "<%c%02d>%s%d", sign, h, rule_sign, h);
    }
}

bool phone_clock_parse_nitz(const char *line, int *offset_s)
{
    if (!line || !offset_s) {
        return false;
    }
    const char *p = strstr(line, "+CTZE:");
    if (!p) {
        p = strstr(line, "+CTZV:");
    }
    if (p) {
        p += 6;
    } else if ((p = strstr(line, "+CCLK:")) != NULL) {
        /* the zone follows the seconds: "...,hh:mm:ss+28" */
        const char *colon = strrchr(p, ':');
        if (!colon || strlen(colon) < 3) {
            return false;
        }
        p = colon + 3;
    } else {
        return false;
    }
    while (*p == ' ' || *p == '"') {
        p++;
    }
    if ((*p != '+' && *p != '-') || !isdigit((unsigned char)p[1])) {
        return false;
    }
    const int quarters = atoi(p);
    if (quarters < -48 || quarters > 56) { /* UTC-12 .. UTC+14 */
        return false;
    }
    *offset_s = quarters * 15 * 60;
    return true;
}

int phone_clock_to_12h(int hour24, bool *is_pm)
{
    if (is_pm) {
        *is_pm = hour24 >= 12;
    }
    const int h = hour24 % 12;
    return h ? h : 12;
}

bool phone_clock_valid_date(int y, int m, int d)
{
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (y < 2025 || y > 2099 || m < 1 || m > 12 || d < 1) {
        return false;
    }
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return d <= days[m - 1] + (m == 2 && leap);
}
