/*
 * Moving background of the Weather app: a raw MJPEG loop (/sdcard/appdata/weather/<state>.mjpeg, made by
 * tools/weather_bg/gen.py) decoded by the hardware JPEG decoder straight into one of two frame buffers that
 * an LVGL image behind the page shows. All calls from the LVGL task (lock held).
 */
#pragma once

#include "lvgl.h"

/** Plays path behind the page in img (sized to the app area), or keeps playing it when it already does.
 *  False when the file is missing or the player cannot start (img then shows nothing). */
bool phone_weather_bg_play(lv_obj_t *img, const char *path);

/** Stops the player and frees its memory; the image shows nothing */
void phone_weather_bg_stop(void);

/** Whether a background plays (the cards of the page are see-through then) */
bool phone_weather_bg_on(void);

/** Pauses while the page is not seen (another app, the city picker); the lock screen and the quick
 *  settings panel pause it by themselves */
void phone_weather_bg_set_visible(bool visible);
