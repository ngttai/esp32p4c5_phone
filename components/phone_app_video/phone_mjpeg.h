/*
 * Raw MJPEG files (.mjpeg, .mjpg): JPEG pictures written one after the other, as webcams and some boards
 * record them. No index, no sound, no frame rate. Used by the Video app and the Weather app background.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

/** The name ends in .mjpeg or .mjpg (any case) */
bool phone_mjpeg_is_raw(const char *path);

/** Moves the file to the next start of a picture (FF D8 FF) at or after its position, before end */
bool phone_mjpeg_sync(FILE *f, long end);

/**
 * Reads the next picture into in (JPEG decoder input memory, grown as needed: in_size is its size) and
 * leaves the file just after it; size is the length of the picture. A broken picture is skipped.
 * False at the end of the file (or end), or when memory runs out.
 */
bool phone_mjpeg_read(FILE *f, long end, uint8_t *&in, size_t &in_size, uint32_t &size);
