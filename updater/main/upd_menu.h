/*
 * Key-driven menu on the updater screen (design 4.7). Volume up/down move the highlighted item (wrapping),
 * holding either key for 1 s selects it, and with no key activity for timeout_ms the default item is chosen.
 * Text is white on black, so the highlighted item is marked with a leading '>'.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** Max items shown (rows 6..19). Extra items are ignored. */
#define UPD_MENU_MAX_ITEMS 14

/**
 * Show `items` (ASCII, n >= 1) and return the chosen index. `default_item` is the initial highlight and the result
 * when `timeout_ms` passes with no key. The caller decides which items exist. Clears the screen first.
 */
int upd_menu(const char **items, int n, int timeout_ms, int default_item);

/** Number of header lines upd_menu_hdr() can show (rows 1..3). */
#define UPD_MENU_HDR_LINES 3

/** Same as upd_menu(), with up to UPD_MENU_HDR_LINES lines of text (NULL entries skipped) above the items. */
int upd_menu_hdr(const char *const *header, int nheader, const char **items, int n, int timeout_ms,
                 int default_item);

#ifdef __cplusplus
}
#endif
