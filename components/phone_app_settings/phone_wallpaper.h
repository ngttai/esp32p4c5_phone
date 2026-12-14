/*
 * Wallpapers of the home screen and the lock screen.
 *
 * A source is "def:0" (the ESP-Brookesia wallpaper), "def:1" / "def:2" (built in) or a JPEG file name in DCIM.
 * It is decoded by the JPEG hardware, scaled and center-cropped by the PPA to cover the screen (RGB565, 480x800),
 * blurred and darkened for the lock screen when asked, and kept on the card (appdata/settings/wall_*.bin) so that
 * a boot reads it back instead of decoding again. Choices are kept in NVS ("phone": wall_home, wall_lock, wall_blur).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"
#include "phone_wall_fmt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { PHONE_WALL_HOME, PHONE_WALL_LOCK } phone_wall_target_t;

/**
 * Choose a source. For the lock screen "" means the same as the home screen. Built in a worker task; done(ok),
 * when given, is called in the LVGL task. On failure the image in use stays. false when the source is not a valid
 * name or a request is already waiting.
 */
bool phone_wallpaper_set(phone_wall_target_t t, const char *src, void (*done)(bool ok));
/** The chosen source ("" for the lock screen = same as home). */
void phone_wallpaper_get(phone_wall_target_t t, char *src, size_t len);
/** Blur (and darken) the lock screen picture; rebuilt in the worker task. */
void phone_wallpaper_set_blur(bool on);
bool phone_wallpaper_blur(void);
/** True when the chosen photo could not be read at boot (the default is shown instead). */
bool phone_wallpaper_missing(phone_wall_target_t t);

/** RGB565 480x800 ready to draw, NULL until built (lock: already blurred when blur is on). Call under the LVGL lock. */
const lv_image_dsc_t *phone_wallpaper_image(phone_wall_target_t t);

/**
 * A w x h RGB565 picture of a JPEG source ("def:1", "def:2" or a DCIM name), center-cropped to cover it, for a
 * picker; blocking (decode + scale), so called from a worker task. Free with heap_caps_free(); null on failure.
 */
uint8_t *phone_wallpaper_thumb(const char *src, int w, int h);

/** Boot: read the cached pictures in a task, else build them again, else fall back to "def:0". */
void phone_wallpaper_start(void);
/** Called in the LVGL context (display lock held) when an image changed; up to 4 callbacks. */
void phone_wallpaper_on_change(void (*cb)(phone_wall_target_t t));

#ifdef __cplusplus
}
#endif
