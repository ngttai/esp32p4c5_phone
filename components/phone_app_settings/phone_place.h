#pragma once

/*
 * Places on OpenStreetMap's Nominatim (https://nominatim.openstreetmap.org), used by Weather:
 * a search of a place by name or address, the GET of any Nominatim request, and a "latitude, longitude" typed by hand.
 * Usage policy of Nominatim: one User-Agent that names the firmware, one request a second at most for all the apps
 * together, no search while typing (only when the user asks). What is typed is sent to Nominatim; it stays out of
 * the log at INFO level, as the places found.
 */
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PHONE_PLACE_RESULTS 5
#define PHONE_PLACE_QUERY_MAX 128   /*!< bytes of a search, with its ending 0 */

typedef struct {
    char name[64];              /*!< "Quận 1" */
    char area[160];             /*!< the rest of the full name: "Thành phố Hồ Chí Minh, Việt Nam" */
    char local[96];             /*!< ward or district from the address parts ("Phường Long Trường"), "" when none */
    char city[96];              /*!< city, else province or state ("Thành phố Hồ Chí Minh"), "" when none */
    double lat, lon;
} phone_place_t;

typedef enum {
    PHONE_PLACE_IDLE,
    PHONE_PLACE_BUSY,
    PHONE_PLACE_DONE,           /*!< answered: 0 to PHONE_PLACE_RESULTS places */
    PHONE_PLACE_FAILED,         /*!< no answer, or an HTTP error */
} phone_place_state_t;

/** "10.7769, 106.7009" (comma, semicolon or spaces between): true with a valid latitude and longitude */
bool phone_place_parse_coords(const char *s, double *lat, double *lon);

/** "vi" or "en", the phone language, for accept-language */
const char *phone_place_lang(void);

/** GET `path` (from "/", with its query) on Nominatim into `body` (len bytes, ended by 0), after the gap since the
 *  last request of any app. HTTP status, 0 without an answer. Task context only (it waits and blocks). */
int phone_place_get(const char *path, char *body, int len);

/** Start a search of `query` in a task of its own: false while one runs or the task cannot start. Never blocks. */
bool phone_place_search_start(const char *query);

/** The search state. DONE or FAILED are given once: the places go to `out` (up to `max`, count in *n) with the HTTP
 *  status in *status, then the state is IDLE again. BUSY / IDLE leave the outputs alone. */
phone_place_state_t phone_place_search_take(phone_place_t *out, int max, int *n, int *status);

#ifdef __cplusplus
}
#endif
