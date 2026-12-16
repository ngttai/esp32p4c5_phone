#pragma once
/* Helpers for the tasks that put frames on the screen (Camera, Video, Gallery, USB camera, Second screen, Weather, Music) */
#include <stdbool.h>
#include <stdint.h>
#include "driver/ppa.h"
#include "driver/jpeg_decode.h"
#include "driver/jpeg_encode.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * ppa_do_scale_rotate_mirror() with a time limit. ESP-IDF waits forever for the PPA "done" interrupt in blocking
 * mode, so one lost interrupt held every later PPA user (Camera, Video, Gallery) for good, with their files and
 * memory. Here the operation runs non-blocking and is waited for up to 2 s; past that the PPA has hung and only a
 * restart brings it back, so the phone restarts (log E "PPA hung"). Does not return in that case.
 * The client's done callback is set here; op->mode and op->user_data are overwritten.
 * Runs under the 2D-DMA lock (see phone_jpeg_decode).
 */
esp_err_t phone_ppa_srm(ppa_client_handle_t client, ppa_srm_oper_config_t *op);

/**
 * jpeg_decoder_process() / jpeg_encoder_process() under the 2D-DMA lock. The JPEG codec and the PPA both move
 * their pixels through the 2D-DMA, and two transfers at once (Gallery thumbnails behind the Camera preview) broke
 * one of them: an AXI read error (axi_err rid_err_cnt 1), then a PPA that never finished (restart) or a decode
 * time-out. Every app runs its JPEG and PPA work through these, and the LVGL adapter's frame buffer copy is
 * wrapped onto the same lock (phone_frame.cpp), so only one 2D-DMA transfer runs at a time.
 */
esp_err_t phone_jpeg_decode(jpeg_decoder_handle_t dec, const jpeg_decode_cfg_t *cfg, const uint8_t *in, uint32_t in_size,
                            uint8_t *out, uint32_t out_size, uint32_t *len);
esp_err_t phone_jpeg_encode(jpeg_encoder_handle_t enc, const jpeg_encode_cfg_t *cfg, const uint8_t *in, uint32_t in_size,
                            uint8_t *out, uint32_t out_size, uint32_t *len);

/**
 * bsp_display_lock(timeout_ms) for frame tasks that drop the frame when LVGL is busy. Failures are counted
 * (phone_frame_lock_fails) instead of logged: the esp_lvgl:adapter log is off (log_levels_init).
 */
bool phone_frame_lock(uint32_t timeout_ms);
/** Times phone_frame_lock() gave up since boot (perf_bench: lvgl_lock_fail). */
uint32_t phone_frame_lock_fails(void);

#ifdef __cplusplus
}
#endif
