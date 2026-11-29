/*
 * AVI writer for the Camera app: Motion JPEG video and 16-bit mono PCM sound from the microphones, the format
 * the Video app plays with the hardware JPEG decoder. Video frames are given by the caller; the sound is read by
 * its own task and interleaved here. One recording at a time; open / frame / close from one task.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** Create the file and start the microphones (silent when they cannot be opened). */
bool phone_avi_open(const char *path, int width, int height);
/** Append one JPEG frame, after the sound gathered so far. False on a write error (close then). */
bool phone_avi_frame(const uint8_t *jpg, size_t len);
/** Finish the file (index and header). `seconds` gives the recorded time; false when the file is not usable. */
bool phone_avi_close(uint32_t *seconds);
/** Where the first frame is in the file (for a thumbnail later), 0 before one was written. */
void phone_avi_first_frame(uint32_t *offset, uint32_t *len);
