/*
 * Wallpaper picker of Settings: the built-in pictures, then the photos of DCIM in a grid of three columns.
 * Thumbnails are made one at a time in a worker task, only for the rows near the screen, and freed when far.
 * All calls in the LVGL context.
 */
#pragma once

#include "lvgl.h"
#include "phone_wallpaper.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Fill page (a Settings page whose first child is its title) with the picker for target t.
 * applied() is called once a choice is in use (Settings then goes back to the wallpaper page).
 */
void phone_wall_picker_open(lv_obj_t *page, phone_wall_target_t t, void (*applied)(void));
/** Free the thumbnails and the tiles; the worker ends on its own. Safe when not open. */
void phone_wall_picker_close(void);

#ifdef __cplusplus
}
#endif
