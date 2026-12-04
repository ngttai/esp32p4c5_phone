/* Meteocons weather icons (RGB565A8). Made by tools/gen_meteocons.py: do not edit.
 * Meteocons by Bas Milius, MIT license (meteocons/LICENSE). */
#pragma once
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    METEO_CLEAR_DAY,
    METEO_CLEAR_NIGHT,
    METEO_MOSTLY_CLEAR_DAY,
    METEO_MOSTLY_CLEAR_NIGHT,
    METEO_PARTLY_CLOUDY_DAY,
    METEO_PARTLY_CLOUDY_NIGHT,
    METEO_OVERCAST,
    METEO_FOG,
    METEO_DRIZZLE,
    METEO_EXTREME_DRIZZLE,
    METEO_SLEET,
    METEO_RAIN,
    METEO_EXTREME_RAIN,
    METEO_SNOW,
    METEO_EXTREME_SNOW,
    METEO_PARTLY_CLOUDY_DAY_RAIN,
    METEO_PARTLY_CLOUDY_NIGHT_RAIN,
    METEO_PARTLY_CLOUDY_DAY_SNOW,
    METEO_PARTLY_CLOUDY_NIGHT_SNOW,
    METEO_THUNDERSTORMS_DAY_RAIN,
    METEO_THUNDERSTORMS_NIGHT_RAIN,
    METEO_THUNDERSTORMS_DAY_HAIL,
    METEO_THUNDERSTORMS_NIGHT_HAIL,
    METEO_NOT_AVAILABLE,
    METEO_COUNT,
} meteo_icon_t;

extern const lv_image_dsc_t meteocons_120[METEO_COUNT];
extern const lv_image_dsc_t meteocons_56[METEO_COUNT];

#ifdef __cplusplus
}
#endif
