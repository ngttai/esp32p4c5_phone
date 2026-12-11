#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "update_core.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

static int test_version(void)
{
    CHECK(uc_version_compare("v0.4.0", "v0.3.0") > 0);
    CHECK(uc_version_compare("v0.3.0", "v0.4.0") < 0);
    CHECK(uc_version_compare("v0.3.0", "v0.3.0") == 0);
    CHECK(uc_version_compare("v0.3.0", "v0.3.0-beta.1") > 0);
    CHECK(uc_version_compare("v0.3.0-beta.2", "v0.3.0-beta.1") > 0);
    CHECK(uc_version_compare("v0.3.0-beta.1-1-g6125236-dirty", "v0.3.0") < 0);
    CHECK(uc_version_compare("v0.3.0-beta.1-1-g6125236-dirty", "v0.3.0-beta.1") > 0);
    CHECK(uc_version_compare("v0.3.0-beta.1-2-g5ef5176", "v0.3.0-beta.1-1-g6125236") > 0);
    CHECK(uc_version_compare("v0.3.0-beta.1-dirty", "v0.3.0-beta.1") > 0);
    CHECK(uc_version_compare("v1.10.0", "v1.9.0") > 0);
    CHECK(uc_version_compare("v0.3.0-dirty", "v0.3.0") < 0);
    CHECK(uc_version_compare("v0.3.0-1-gabc", "v0.3.0") < 0);
    CHECK(uc_version_compare("v0.3.0-1-gabc", "v0.3.0-beta.1") > 0);
    CHECK(uc_version_compare("v0.3.0-dirty", "v0.3.0-1-gabc") < 0);
    CHECK(uc_version_compare("v0.3.0-beta.1-1-gabc", "v0.3.0-beta.1") > 0);
    CHECK(uc_version_compare("v0.3.0-beta.1-1-gabc", "v0.3.0-beta.2") < 0);
    /* garbage: no crash, deterministic, antisymmetric, nonzero vs a real version */
    const char *g[] = {"", "garbage", "v", "vx.y.z", "v1..2", "v99999999999999999999.0.0", NULL};
    for (int i = 0; i < 6; i++) {
        int r = uc_version_compare(g[i], "v0.3.0");
        CHECK(r != 0);
        CHECK(r == uc_version_compare(g[i], "v0.3.0"));
        CHECK((r < 0) == (uc_version_compare("v0.3.0", g[i]) > 0));
    }
    CHECK(uc_version_compare(NULL, "v0.3.0") != 0);
    CHECK(uc_version_compare(NULL, NULL) == 0);
    return 0;
}

static const char *GOOD =
    "{\"version\":\"v0.4.0\",\"url\":\"https://example.com/phone.bin\",\"size\":1234567,"
    "\"sha256\":\"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\","
    "\"min_updater\":2,\"cable_only\":true,\"notes_vi\":\"Ban moi\",\"notes_en\":\"New\"}";

static int test_channel(void)
{
    uc_channel_t c;
    CHECK(uc_channel_parse(GOOD, &c));
    CHECK(strcmp(c.version, "v0.4.0") == 0);
    CHECK(strcmp(c.url, "https://example.com/phone.bin") == 0);
    CHECK(c.size == 1234567);
    for (int i = 0; i < 32; i++) CHECK(c.sha256[i] == i);
    CHECK(c.min_updater == 2);
    CHECK(c.cable_only);
    CHECK(strcmp(c.notes_vi, "Ban moi") == 0);
    CHECK(strcmp(c.notes_en, "New") == 0);

    CHECK(!uc_channel_parse("{\"version\":\"v1\",\"url\":\"u\",\"size\":1}", &c));        /* no sha256 */
    CHECK(!uc_channel_parse("{\"version\":\"v1\",\"url\":\"u\",\"size\":1,\"sha256\":\"zz\"}", &c));
    CHECK(!uc_channel_parse("{\"version\":\"v1\",\"url\":\"u\",\"size\":1,"
        "\"sha256\":\"gg0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\"}", &c));
    CHECK(!uc_channel_parse("not json", &c));
    CHECK(!uc_channel_parse(NULL, &c));

    /* uppercase hex accepted */
    CHECK(uc_channel_parse("{\"version\":\"v1\",\"url\":\"u\",\"size\":1,\"sha256\":"
        "\"000102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F\"}", &c));
    CHECK(c.sha256[10] == 0x0a && c.sha256[31] == 0x1f);

    /* wrong types / ranges */
#define BASE "{\"version\":\"v1\",\"url\":\"u\",\"sha256\":\"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\","
    CHECK(!uc_channel_parse(BASE "\"size\":1,\"cable_only\":1}", &c));
    CHECK(!uc_channel_parse(BASE "\"size\":1,\"cable_only\":\"true\"}", &c));
    CHECK(!uc_channel_parse(BASE "\"size\":1,\"min_updater\":\"2\"}", &c));
    CHECK(!uc_channel_parse(BASE "\"size\":1,\"min_updater\":1.5}", &c));
    CHECK(!uc_channel_parse(BASE "\"size\":1,\"min_updater\":-1}", &c));
    CHECK(!uc_channel_parse(BASE "\"size\":0}", &c));
    CHECK(!uc_channel_parse(BASE "\"size\":-5}", &c));
    CHECK(!uc_channel_parse(BASE "\"size\":1.5}", &c));
    CHECK(uc_channel_parse(BASE "\"size\":1,\"cable_only\":false,\"min_updater\":0}", &c));
    CHECK(!uc_channel_parse(BASE "\"size\":1} trailing", &c));

    /* overlong notes are truncated at a UTF-8 boundary, not rejected */
    {
        static char big[2048];
        strcpy(big, BASE "\"size\":1,\"notes_vi\":\"");
        for (int i = 0; i < 300; i++) strcat(big, "\xe1\xbb\x87"); /* U+1EC7, 3 bytes */
        strcat(big, "\",\"notes_en\":\"");
        for (int i = 0; i < 600; i++) strcat(big, "a");
        strcat(big, "\"}");
        CHECK(uc_channel_parse(big, &c));
        size_t n = strlen(c.notes_vi);
        CHECK(n == 510 && n < sizeof c.notes_vi);   /* 170 chars * 3 bytes */
        for (size_t i = 0; i < n; i += 3) {
            CHECK((unsigned char)c.notes_vi[i] == 0xe1 && (unsigned char)c.notes_vi[i+1] == 0xbb &&
                  (unsigned char)c.notes_vi[i+2] == 0x87);
        }
        CHECK(strlen(c.notes_en) == 511);
    }
    /* overlong url still rejects */
    {
        static char big[1024];
        strcpy(big, "{\"version\":\"v1\",\"size\":1,\"sha256\":\"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\",\"url\":\"");
        for (int i = 0; i < 300; i++) strcat(big, "a");
        strcat(big, "\"}");
        CHECK(!uc_channel_parse(big, &c));
    }

    const char *min =
        "{\"version\":\"v1\",\"url\":\"u\",\"size\":1,"
        "\"sha256\":\"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\"}";
    CHECK(uc_channel_parse(min, &c));
    CHECK(!c.cable_only);
    CHECK(c.min_updater == 0);
    CHECK(c.notes_vi[0] == 0 && c.notes_en[0] == 0);
    return 0;
}

static int test_image(void)
{
    uint8_t buf[512];
    FILE *f = fopen(PHONE_BIN_PATH, "rb");
    CHECK(f != NULL);
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    CHECK(n == sizeof buf);

    CHECK(uc_image_check(buf, n, 18, 300, "phone") == UC_IMG_OK);
    CHECK(uc_image_check(buf, n, 18, 399, "phone") == UC_IMG_OK);
    CHECK(uc_image_check(buf, n, 18, 100, "phone") == UC_IMG_WRONG_REV);
    CHECK(uc_image_check(buf, n, 18, 400, "phone") == UC_IMG_WRONG_REV);
    CHECK(uc_image_check(buf, n, 5, 300, "phone") == UC_IMG_WRONG_CHIP);
    CHECK(uc_image_check(buf, n, 18, 300, "updater") == UC_IMG_WRONG_PROJECT);
    CHECK(uc_image_check(buf, 16, 18, 300, "phone") == UC_IMG_TOO_SHORT);
    CHECK(uc_image_check(buf, 0x20 + 60, 18, 300, "phone") == UC_IMG_TOO_SHORT);
    CHECK(uc_image_check(NULL, 512, 18, 300, "phone") == UC_IMG_TOO_SHORT);

    uint8_t t[512];
    memcpy(t, buf, sizeof t);
    t[0] = 0x00;
    CHECK(uc_image_check(t, n, 18, 300, "phone") == UC_IMG_BAD_MAGIC);
    memcpy(t, buf, sizeof t);
    t[12] = 0x05; /* chip_id byte */
    CHECK(uc_image_check(t, n, 18, 300, "phone") == UC_IMG_WRONG_CHIP);
    memcpy(t, buf, sizeof t);
    t[0x20] ^= 0xFF; /* app desc magic */
    CHECK(uc_image_check(t, n, 18, 300, "phone") == UC_IMG_BAD_MAGIC);
    return 0;
}

static int test_state(void)
{
    uc_state_t s = {0}, p, e0;
    strcpy(s.request, "install");
    strcpy(s.result, "failed");
    strcpy(s.failed_version, "v0.3.0-beta.1-1-g6125236-dirty");
    s.tries = 3;
    char buf[256];
    int n = uc_state_write(&s, buf, sizeof buf);
    CHECK(n > 0 && n < (int)sizeof buf);
    CHECK(uc_state_parse(buf, &p));
    CHECK(strcmp(s.request, p.request) == 0 && strcmp(s.result, p.result) == 0 &&
          strcmp(s.failed_version, p.failed_version) == 0 && s.tries == p.tries);
    CHECK(uc_state_parse("{\"tries\":-4}", &e0) && e0.tries == 0);
    CHECK(uc_state_write(&s, buf, 8) < 0);          /* too small */
    uc_state_t e = {0};
    CHECK(uc_state_parse("{}", &e));                /* all fields optional */
    CHECK(e.request[0] == 0 && e.tries == 0);
    CHECK(!uc_state_parse("garbage", &e));
    CHECK(!e0.probation && !p.probation);           /* absent marker */
    CHECK(strstr(buf, "probation") == NULL || n < 0); /* not written when unset */

    /* probation marker round trip (worst-case lengths must fit the updater's 384-byte buffer) */
    uc_state_t m = {0}, q;
    strcpy(m.request, "restore");
    strcpy(m.result, "gave_up");
    memset(m.failed_version, 'v', sizeof m.failed_version - 1);
    m.tries = 2147483647;
    m.probation = true;
    for (int i = 0; i < 32; i++) m.probation_sha[i] = (uint8_t)(0xA0 + i);
    m.has_start = true;
    for (int i = 0; i < 32; i++) m.start_sha[i] = (uint8_t)(0x10 + i);
    char big[384];
    n = uc_state_write(&m, big, sizeof big);
    CHECK(n > 0 && n < (int)sizeof big);
    CHECK(strstr(big, "\"probation_sha\":\"a0a1a2") != NULL);
    CHECK(uc_state_parse(big, &q));
    CHECK(q.probation && memcmp(q.probation_sha, m.probation_sha, 32) == 0 && q.tries == m.tries &&
          strcmp(q.request, m.request) == 0 && strcmp(q.failed_version, m.failed_version) == 0);
    CHECK(strstr(big, "\"start_sha\":\"101112") != NULL);
    CHECK(q.has_start && memcmp(q.start_sha, m.start_sha, 32) == 0);
    /* a reader that changes only other fields keeps the marker (what the phone does) */
    q.request[0] = '\0';
    q.tries = 0;
    CHECK(uc_state_write(&q, big, sizeof big) > 0 && uc_state_parse(big, &q) && q.probation &&
          memcmp(q.probation_sha, m.probation_sha, 32) == 0);
    /* clearing it removes it */
    q.probation = false;
    CHECK(uc_state_write(&q, big, sizeof big) > 0 && strstr(big, "probation") == NULL);
    CHECK(uc_state_parse(big, &q) && !q.probation);
    /* uppercase hex accepted; bad marker ignored, rest of the state kept */
    CHECK(uc_state_parse("{\"request\":\"install\",\"probation_sha\":"
                         "\"A0A1A2A3A4A5A6A7A8A9AAABACADAEAFB0B1B2B3B4B5B6B7B8B9BABBBCBDBEBF\"}", &q) &&
          q.probation && memcmp(q.probation_sha, m.probation_sha, 32) == 0);
    CHECK(uc_state_parse("{\"request\":\"install\",\"probation_sha\":\"a0a1\"}", &q) && !q.probation &&
          strcmp(q.request, "install") == 0);
    CHECK(uc_state_parse("{\"tries\":1,\"probation_sha\":"
                         "\"g0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebf\"}", &q) &&
          !q.probation && q.tries == 1);
    CHECK(uc_state_parse("{\"probation_sha\":5}", &q) && !q.probation);
    /* start marker: absent / bad -> has_start false, independent of the probation marker */
    CHECK(!e0.has_start && !p.has_start && strstr(buf, "start_sha") == NULL);
    CHECK(uc_state_parse("{\"request\":\"install\",\"tries\":1,\"start_sha\":\"1011\"}", &q) && !q.has_start &&
          q.tries == 1);
    q.has_start = true;
    memcpy(q.start_sha, m.start_sha, 32);
    CHECK(uc_state_write(&q, big, sizeof big) > 0 && uc_state_parse(big, &q) && q.has_start && !q.probation &&
          memcmp(q.start_sha, m.start_sha, 32) == 0);
    CHECK(UC_UPDATER_PROTOCOL == 1);
    return 0;
}

static int test_pkg(void)
{
    uc_pkg_t p = {0}, q;
    strcpy(p.version, "v0.4.0-beta.1-3-gabcdef0-dirty");
    p.size = 4294967295u;
    for (int i = 0; i < 32; i++) p.sha256[i] = (uint8_t)(0xA0 + i);
    char buf[256];
    int n = uc_pkg_write(&p, buf, sizeof buf);
    CHECK(n > 0 && (size_t)n == strlen(buf));
    CHECK(strstr(buf, "\"sha256\":\"a0a1a2a3") != NULL);      /* lowercase hex */
    CHECK(strstr(buf, "\"size\":4294967295") != NULL);         /* no exponent */
    CHECK(uc_pkg_parse(buf, &q));
    CHECK(strcmp(q.version, p.version) == 0 && q.size == p.size && memcmp(q.sha256, p.sha256, 32) == 0);
    CHECK(uc_pkg_write(&p, buf, 16) < 0);                       /* too small */
    uc_pkg_t z = p;
    z.size = 0;
    CHECK(uc_pkg_write(&z, buf, sizeof buf) < 0);
    z = p;
    z.version[0] = 0;
    CHECK(uc_pkg_write(&z, buf, sizeof buf) < 0);
    z = p;
    memset(z.version, 'a', sizeof z.version);                   /* not NUL-terminated */
    CHECK(uc_pkg_write(&z, buf, sizeof buf) < 0);
    CHECK(uc_pkg_write(NULL, buf, sizeof buf) < 0);

#define SHA "\"sha256\":\"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\""
    CHECK(uc_pkg_parse("{\"version\":\"v1.0.0\",\"size\":13918656," SHA ",\"extra\":1}", &q));
    CHECK(q.size == 13918656 && q.sha256[31] == 0x1f && strcmp(q.version, "v1.0.0") == 0);
    CHECK(!uc_pkg_parse("{\"size\":1," SHA "}", &q));                        /* no version */
    CHECK(!uc_pkg_parse("{\"version\":\"\",\"size\":1," SHA "}", &q));      /* empty version */
    CHECK(!uc_pkg_parse("{\"version\":\"v1\"," SHA "}", &q));                /* no size */
    CHECK(!uc_pkg_parse("{\"version\":\"v1\",\"size\":0," SHA "}", &q));
    CHECK(!uc_pkg_parse("{\"version\":\"v1\",\"size\":1.5," SHA "}", &q));
    CHECK(!uc_pkg_parse("{\"version\":\"v1\",\"size\":\"1\"," SHA "}", &q));
    CHECK(!uc_pkg_parse("{\"version\":\"v1\",\"size\":4294967296," SHA "}", &q));
    CHECK(!uc_pkg_parse("{\"version\":\"v1\",\"size\":1}", &q));            /* no sha */
    CHECK(!uc_pkg_parse("{\"version\":\"v1\",\"size\":1,\"sha256\":\"00\"}", &q));
    CHECK(!uc_pkg_parse("{\"version\":\"0123456789012345678901234567890123\",\"size\":1," SHA "}", &q));
    CHECK(!uc_pkg_parse("[1]", &q));
    CHECK(!uc_pkg_parse("garbage", &q));
    CHECK(!uc_pkg_parse(NULL, &q));
#undef SHA
    return 0;
}

/* ---- Task 7: offer decision, Range header, resumable-download sidecar ---- */

static uc_channel_t mk_ch(const char *ver, int min_updater, bool cable)
{
    uc_channel_t c;
    memset(&c, 0, sizeof c);
    snprintf(c.version, sizeof c.version, "%s", ver);
    snprintf(c.url, sizeof c.url, "https://example.com/%s.bin", ver);
    c.size = 13918656;
    for (int i = 0; i < 32; i++) c.sha256[i] = (uint8_t)(i * 7 + 1);
    c.min_updater = min_updater;
    c.cable_only = cable;
    return c;
}

static int test_offer(void)
{
    uc_channel_t c = mk_ch("v0.4.0", 1, false);
    CHECK(uc_should_offer("v0.3.0", &c, "", ""));
    CHECK(uc_should_offer("v0.3.0", &c, NULL, NULL));
    CHECK(!uc_should_offer("v0.4.0", &c, "", ""));                 /* same */
    CHECK(!uc_should_offer("v0.5.0", &c, "", ""));                 /* older */
    CHECK(uc_should_offer("v0.4.0-dirty", &c, "", ""));  /* dev build of the same number is older: offer */
    CHECK(!uc_should_offer("v0.3.0", &c, "v0.4.0", ""));           /* failed on the card */
    CHECK(!uc_should_offer("v0.3.0", &c, "", "v0.4.0"));           /* the phone's own "do not offer" */
    CHECK(uc_should_offer("v0.3.0", &c, "v0.3.5", "v0.3.9"));      /* other versions do not block */
    uc_channel_t hi = mk_ch("v0.4.0", UC_UPDATER_PROTOCOL + 1, false);
    CHECK(!uc_should_offer("v0.3.0", &hi, "", ""));                /* needs a newer updater */
    uc_channel_t eq = mk_ch("v0.4.0", UC_UPDATER_PROTOCOL, false);
    CHECK(uc_should_offer("v0.3.0", &eq, "", ""));
    uc_channel_t cab = mk_ch("v0.4.0", 1, true);
    CHECK(uc_should_offer("v0.3.0", &cab, "", ""));                /* cable-only is still news */
    CHECK(!uc_should_offer("v0.3.0", NULL, "", ""));
    CHECK(uc_should_offer(NULL, &c, "", ""));                     /* unparsable current ranks lowest */
    uc_channel_t beta = mk_ch("v0.4.0-beta.1", 1, false);
    CHECK(uc_should_offer("v0.3.0", &beta, "", ""));
    CHECK(!uc_should_offer("v0.4.0", &beta, "", ""));
    return 0;
}

static int test_range(void)
{
    char b[32];
    CHECK(uc_range_header(0, b, sizeof b) == 0);                   /* nothing yet: no header */
    CHECK(uc_range_header(1, b, sizeof b) == 8 && strcmp(b, "bytes=1-") == 0);
    CHECK(uc_range_header(13918656u, b, sizeof b) > 0 && strcmp(b, "bytes=13918656-") == 0);
    CHECK(uc_range_header(4294967295u, b, sizeof b) > 0 && strcmp(b, "bytes=4294967295-") == 0);
    CHECK(uc_range_header(12345, b, 8) == -1);                     /* too small */
    CHECK(uc_range_header(12345, NULL, 8) == -1);
    CHECK(uc_range_header(12345, b, 0) == -1);
    return 0;
}

static int test_part(void)
{
    uc_channel_t a = mk_ch("v0.4.0", 1, false);
    char js[600];
    int n = uc_part_write(&a, js, sizeof js);
    CHECK(n > 0 && (size_t)n == strlen(js));
    CHECK(uc_part_matches(js, &a));
    uc_channel_t b = a;
    snprintf(b.notes_vi, sizeof b.notes_vi, "other notes");   /* notes do not matter */
    b.min_updater = 3;
    CHECK(uc_part_matches(js, &b));
    b = a; b.version[5] = '1';          CHECK(!uc_part_matches(js, &b));
    b = a; b.url[10] = 'X';             CHECK(!uc_part_matches(js, &b));
    b = a; b.size += 1;                 CHECK(!uc_part_matches(js, &b));
    b = a; b.sha256[31] ^= 1;           CHECK(!uc_part_matches(js, &b));
    CHECK(!uc_part_matches("", &a));
    CHECK(!uc_part_matches("{}", &a));
    CHECK(!uc_part_matches("not json", &a));
    CHECK(!uc_part_matches(NULL, &a));
    CHECK(!uc_part_matches(js, NULL));
    CHECK(uc_part_write(&a, js, 10) == -1);
    return 0;
}

static int test_full_url(void)
{
    uc_channel_t c = mk_ch("v0.4.0", 1, true);
    char b[300];
    snprintf(c.url, sizeof c.url, "https://github.com/ngttai/esp32p4c5_phone/releases/download/v0.4.0/esp32p4c5_phone-app-v0.4.0.bin");
    CHECK(uc_full_image_url(&c, b, sizeof b));
    CHECK(strcmp(b, "https://github.com/ngttai/esp32p4c5_phone/releases/download/v0.4.0/esp32p4c5_phone-v0.4.0.bin") == 0);
    CHECK(!uc_full_image_url(&c, b, 20));                          /* too small */
    snprintf(c.url, sizeof c.url, "https://example.com/other.bin");
    CHECK(!uc_full_image_url(&c, b, sizeof b));                    /* no "-app-" in the file name */
    snprintf(c.url, sizeof c.url, "https://example.com/dir-app-x/other.bin");
    CHECK(!uc_full_image_url(&c, b, sizeof b));                    /* only the file name counts */
    CHECK(!uc_full_image_url(NULL, b, sizeof b));
    return 0;
}

int main(void)
{
    int rc = 0;
    rc |= test_version(); printf("version %s\n", rc ? "FAIL" : "PASS");
    rc |= test_channel(); printf("channel done rc=%d\n", rc);
    rc |= test_image();   printf("image done rc=%d\n", rc);
    rc |= test_state();   printf("state done rc=%d\n", rc);
    rc |= test_pkg();     printf("pkg done rc=%d\n", rc);
    rc |= test_offer();   printf("offer done rc=%d\n", rc);
    rc |= test_range();   printf("range done rc=%d\n", rc);
    rc |= test_part();    printf("part done rc=%d\n", rc);
    rc |= test_full_url(); printf("full_url done rc=%d\n", rc);
    printf(rc ? "FAILED\n" : "ALL PASS\n");
    return rc;
}
