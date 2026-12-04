#pragma once
/* Helpers for the tasks that put frames on the screen (Camera, Video, Gallery, USB camera, Second screen, Weather, Music) */
#include <stdbool.h>
#include <stdint.h>
#include "driver/ppa.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * ppa_do_scale_rotate_mirror() with a time limit. ESP-IDF waits forever for the PPA "done" interrupt in blocking
 * mode, so one lost interrupt held every later PPA user (Camera, Video, Gallery) for good, with their files and
 * memory. Here the operation runs non-blocking and is waited for up to 2 s; past that the PPA has hung and only a
 * restart brings it back, so the phone restarts (log E "PPA hung"). Does not return in that case.
 * The client's done callback is set here; op->mode and op->user_data are overwritten.
 */
esp_err_t phone_ppa_srm(ppa_client_handle_t client, ppa_srm_oper_config_t *op);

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
