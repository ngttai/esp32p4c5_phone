/*
 * Plain-text status screen of the updater, drawn straight into the DSI LCD framebuffer (no LVGL, no BSP).
 * The text grid is 30 columns x 25 rows (8x16 font scaled 2x on the 480x800 panel). White on black, ASCII only.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define UPD_SCREEN_COLS 30
#define UPD_SCREEN_ROWS 25
/* Row 23 is reserved for the progress bar; text rows are 0..22 and 24. */
#define UPD_SCREEN_PROGRESS_ROW 23

/** Power the DSI PHY, init the panel, clear it to black and switch the backlight on. Not thread-safe. */
void upd_screen_init(void);

/** Replace the text of one row (0..UPD_SCREEN_ROWS-1). Non-ASCII bytes show as '?'; text is cut at 30 chars. */
void upd_screen_text(int row, const char *ascii);

/** Draw the progress bar (0..100, clamped) on UPD_SCREEN_PROGRESS_ROW. */
void upd_screen_progress(int percent);

/** Clear the whole screen to black. */
void upd_screen_clear(void);

#ifdef __cplusplus
}
#endif
