/*
 * The few EXIF fields the Gallery shows in its photo info sheet: camera, exposure, date and place.
 * Only reads; every offset is checked against the buffer, so any file is safe to pass.
 */
#pragma once

#include <cstddef>
#include <cstdint>

struct GalleryExif {
    bool found;                 // the file has an EXIF block (the fields below may still be empty)
    char make[32];
    char model[48];
    char date[20];              // "YYYY:MM:DD HH:MM:SS": DateTimeOriginal, else DateTime
    uint32_t exposure[2];       // seconds as num / den; den 0 = none
    uint32_t f_number[2];
    uint32_t focal[2];          // mm
    int iso;                    // 0 = none
    int orientation;            // 1..8, 0 = none
    bool has_gps;
    double lat, lon;            // degrees, south and west negative
    int width, height;          // from the frame header (with or without EXIF); 0 = not found
};

/** Parse the start of a JPEG held in memory (EXIF and frame header). True when it has EXIF. */
bool gallery_exif_parse(const uint8_t *data, size_t len, GalleryExif &out);

/** Read the start of a JPEG file (128 KB) and parse it. True when it has EXIF. */
bool gallery_exif_read(const char *path, GalleryExif &out);
