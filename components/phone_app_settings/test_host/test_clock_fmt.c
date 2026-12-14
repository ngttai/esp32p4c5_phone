/* Host-side tests for phone_clock_fmt (no IDF needed). Run: test_host/run.sh */
#define _GNU_SOURCE
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "phone_clock_fmt.h"

/* the POSIX string really gives that offset: local hour of 2026-12-12 06:00 UTC */
static void check_tz(int off, const char *want)
{
    char tz[32];
    phone_clock_posix_from_offset(off, tz, sizeof(tz));
    if (strcmp(tz, want)) { printf("posix %d: got %s want %s\n", off, tz, want); exit(1); }
    setenv("TZ", tz, 1); tzset();
    time_t t = 1797055200; /* 2026-12-12 06:00:00 UTC */
    struct tm lt; localtime_r(&t, &lt);
    int got = (lt.tm_mday - 12) * 24 * 60 + (lt.tm_hour * 60 + lt.tm_min) - 6 * 60;
    if (got * 60 != off) { printf("TZ %s gives %+d min, want %+d\n", tz, got, off / 60); exit(1); }
    printf("  %-14s -> UTC%+.2f ok (06:00Z = %02d:%02d)\n", tz, off / 3600.0, lt.tm_hour, lt.tm_min);
}

static void test_posix_from_offset(void)
{
    puts("posix_from_offset (checked with localtime):");
    check_tz(25200, "<+07>-7");
    check_tz(-12600, "<-0330>3:30");
    check_tz(19800, "<+0530>-5:30");
    check_tz(20700, "<+0545>-5:45");
    check_tz(0, "<+00>0");
    check_tz(-36000, "<-10>10");
    check_tz(45900, "<+1245>-12:45");

    /* too small a buffer still gives a terminated string */
    char tiny[4];
    phone_clock_posix_from_offset(25200, tiny, sizeof(tiny));
    assert(strlen(tiny) == 3);
}

static void test_parse_nitz(void)
{
    puts("parse_nitz:");
    int o;
    assert(phone_clock_parse_nitz("+CTZE: \"+28\",0,\"2026/12/12,06:00:00\"", &o) && o == 25200);
    assert(phone_clock_parse_nitz("+CTZV: +28", &o) && o == 25200);
    assert(phone_clock_parse_nitz("+CCLK: \"26/12/12,13:05:00+28\"", &o) && o == 25200);
    assert(phone_clock_parse_nitz("+CTZE: \"-20\"", &o) && o == -18000);
    assert(phone_clock_parse_nitz("+CTZE: \"+23\"", &o) && o == 20700);
    assert(!phone_clock_parse_nitz("garbage", &o));
    assert(!phone_clock_parse_nitz("+CCLK: \"26/12/12,13:05:00\"", &o));
    assert(!phone_clock_parse_nitz("+CTZE: \"+99\"", &o));
    assert(!phone_clock_parse_nitz("+CTZV:", &o));
    assert(!phone_clock_parse_nitz("", &o));
    puts("  ok");
}

static void test_to_12h(void)
{
    puts("to_12h:");
    bool pm;
    assert(phone_clock_to_12h(0, &pm) == 12 && !pm);
    assert(phone_clock_to_12h(1, &pm) == 1 && !pm);
    assert(phone_clock_to_12h(11, &pm) == 11 && !pm);
    assert(phone_clock_to_12h(12, &pm) == 12 && pm);
    assert(phone_clock_to_12h(13, &pm) == 1 && pm);
    assert(phone_clock_to_12h(23, &pm) == 11 && pm);
    puts("  ok");
}

static void test_valid_date(void)
{
    puts("valid_date:");
    assert(phone_clock_valid_date(2028, 2, 29));
    assert(!phone_clock_valid_date(2027, 2, 29));
    assert(!phone_clock_valid_date(2026, 4, 31));
    assert(phone_clock_valid_date(2026, 12, 31));
    assert(!phone_clock_valid_date(2024, 1, 1));
    assert(!phone_clock_valid_date(2100, 1, 1));
    assert(!phone_clock_valid_date(2026, 13, 1));
    assert(!phone_clock_valid_date(2026, 1, 0));
    puts("  ok");
}

int main(void)
{
    test_posix_from_offset();
    test_parse_nitz();
    test_to_12h();
    test_valid_date();
    puts("all clock_fmt tests passed");
    return 0;
}
