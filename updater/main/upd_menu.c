#include "upd_menu.h"

#include <stdio.h>

#include "esp_timer.h"

#include "upd_hw.h"
#include "upd_screen.h"

#define MENU_FIRST_ROW 6
#define MENU_HINT_ROW  21
#define MENU_COUNT_ROW 24

static void draw_items(const char **items, int n, int sel)
{
    char line[UPD_SCREEN_COLS + 1];
    for (int i = 0; i < n; i++) {
        snprintf(line, sizeof(line), "%c %.27s", i == sel ? '>' : ' ', items[i]);
        upd_screen_text(MENU_FIRST_ROW + i, line);
    }
}

int upd_menu(const char **items, int n, int timeout_ms, int default_item)
{
    return upd_menu_hdr(NULL, 0, items, n, timeout_ms, default_item);
}

int upd_menu_hdr(const char *const *header, int nheader, const char **items, int n, int timeout_ms,
                 int default_item)
{
    if (n > UPD_MENU_MAX_ITEMS) {
        n = UPD_MENU_MAX_ITEMS;
    }
    if (n < 1) {
        return 0;
    }
    const int def = (default_item >= 0 && default_item < n) ? default_item : 0;
    int sel = def;

    upd_screen_clear();
    upd_screen_text(0, "KSDIY updater");
    for (int i = 0; header && i < nheader && i < UPD_MENU_HDR_LINES; i++) {
        if (header[i]) {
            upd_screen_text(1 + i, header[i]);
        }
    }
    upd_screen_text(MENU_FIRST_ROW - 2, "Choose:");
    upd_screen_text(MENU_HINT_ROW, "Vol+/-: move");
    upd_screen_text(MENU_HINT_ROW + 1, "Hold 1 s: select");
    draw_items(items, n, sel);

    int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    int shown_s = -1;
    for (;;) {
        if (timeout_ms >= 0) {
            int64_t left_us = deadline_us - esp_timer_get_time();
            int left_s = left_us > 0 ? (int)((left_us + 999999) / 1000000) : 0;
            if (left_s != shown_s) {
                char line[UPD_SCREEN_COLS + 1];
                snprintf(line, sizeof(line), "Auto in %ds", left_s);
                upd_screen_text(MENU_COUNT_ROW, line);
                shown_s = left_s;
            }
            if (left_us <= 0) {
                return def;
            }
        }
        int key = upd_key_wait(timeout_ms >= 0 ? 250 : 1000);
        switch (key) {
        case UPD_KEY_UP:
            sel = (sel + n - 1) % n;
            draw_items(items, n, sel);
            deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
            break;
        case UPD_KEY_DOWN:
            sel = (sel + 1) % n;
            draw_items(items, n, sel);
            deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
            break;
        case UPD_KEY_HOLD_UP:
        case UPD_KEY_HOLD_DOWN:
            return sel;
        default:
            break;
        }
    }
}
