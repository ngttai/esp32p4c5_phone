#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** Speaker volume in percent (0 = silent); used by the next sound played. */
void phone_audio_set_volume(int percent);
int phone_audio_get_volume(void);
/** Play a short tone at the current volume so the user hears the setting; returns immediately. */
void phone_audio_beep(void);

/**
 * Take the speaker for a long playback (music). While it is taken, phone_audio_beep() stays silent.
 * Returns the codec handle (not opened), or NULL when the speaker is busy or not available.
 * The volume setting is still phone_audio_get_volume(): the player applies it.
 */
void *phone_audio_speaker_take(void);
void phone_audio_speaker_give(void);

/**
 * The newest player wins: a holder that can stop on request (music, radio, also in the background)
 * takes the speaker with a yield callback. phone_audio_speaker_take() then calls that callback when
 * the speaker is busy and waits up to 3 s for phone_audio_speaker_give(). The callback must only ask
 * the holder to stop (it is called from the task of the new player) and must not block.
 * Without a callback (video, assistant), the holder keeps the speaker and take() returns NULL at once.
 */
typedef void (*phone_audio_yield_cb_t)(void);

/**
 * Enough internal DMA RAM for the I2S driver to allocate the microphone buffers (2 x 32-bit frame) again?
 * Opening a codec with a frame of another size frees and allocates those buffers; when that fails,
 * esp_codec_dev still enables the half configured channel and the board panics in i2s_tx_channel_start
 * (overnight run of 2026-11-30, video recording). Call before esp_codec_dev_open() of the microphones;
 * false: do without them.
 */
bool phone_audio_mic_room(void);
void *phone_audio_speaker_take_yielding(phone_audio_yield_cb_t yield_cb);

#ifdef __cplusplus
}
#endif
