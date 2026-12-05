/*
 * The cities of the Weather app: a text file on the card, PHONE_SD_APPDATA "/weather/cities.txt", one city
 * a line, "Name;latitude;longitude" ("#" starts a comment line). Without the file the built-in list is used;
 * the first change made on the phone (a city added or removed) writes the whole list to the file.
 * Coordinates are kept as text with 4 decimals: the request URL is built without float formatting.
 */
#pragma once

struct WxCity {
    char name[128];         // UTF-8, a Vietnamese letter takes 2 or 3 bytes: "Võ Văn Hát, Phường Long Trường, ..."
    char lat[12];
    char lon[12];
};

constexpr int WX_CITIES_MAX = 60;

/** The built-in cities (the list when the card has no file), count into *n. */
const WxCity *wx_cities_built_in(int *n);
/** Read the list: the file on the card when there is one, else the built-in cities. */
void wx_cities_load(void);
/** true: the list came from the file on the card. */
bool wx_cities_from_card(void);
int wx_cities_count(void);
const WxCity &wx_city_at(int i);
/** Index of the city at these coordinates, -1 none. */
int wx_cities_find(const char *lat, const char *lon);
/** Add at the end and write the file; false when the file could not be written (the list is unchanged then). */
bool wx_cities_add(const WxCity &c);
/** Remove and write the file; false when the file could not be written (the list is unchanged then). */
bool wx_cities_remove(int i);

/** One line of the file into c; false for a comment, an empty or a bad line. */
bool wx_city_parse(const char *line, WxCity &c);
/** Degrees as text with 4 decimals ("10.8231"), from degrees x 10000. */
void wx_coord_text(int v, char *out, unsigned len);
/** Text degrees ("10.82", "-3.5") to degrees x 10000; false when it is not a number in [-limit, limit]. */
bool wx_coord_parse(const char *s, int limit, int &out);
