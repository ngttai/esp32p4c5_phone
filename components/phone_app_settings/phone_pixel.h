/*
 * Pixel format of the frames an app makes for the screen with the PPA (camera preview, video, USB camera).
 * The PPA writes them in the format of the display, so LVGL copies them as they are: an RGB565 frame on a
 * 24-bit display is converted in software on every redraw (the camera preview took core 0 to 80-90%).
 * Include only where the PPA driver is required.
 */
#pragma once

#include "driver/ppa.h"
#include "lvgl.h"

#if LV_COLOR_DEPTH == 24
#define PHONE_PX_BYTES 3
#define PHONE_PX_PPA   PPA_SRM_COLOR_MODE_RGB888
#define PHONE_PX_LV    LV_COLOR_FORMAT_RGB888
#else
#define PHONE_PX_BYTES 2
#define PHONE_PX_PPA   PPA_SRM_COLOR_MODE_RGB565
#define PHONE_PX_LV    LV_COLOR_FORMAT_RGB565
#endif
