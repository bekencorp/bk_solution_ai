/**
 * @file dog_voice.h
 * @brief Offline KWS and wake-up acknowledgement tone for the robot dog.
 */

#pragma once

#include <stdbool.h>

#include <common/bk_include.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register the audio_engine ASR event handlers. Call once at boot.
 */
void dog_voice_init(void);

/**
 * @brief Start the ASR pipeline asynchronously (own thread).
 *
 * @return BK_OK when the start thread was created, error otherwise.
 */
int dog_voice_start(void);

/**
 * @brief Stop the ASR pipeline and release the audio engine.
 */
int dog_voice_stop(void);

/** Whether the recogniser is currently running. */
bool dog_voice_is_running(void);

/** Play the wake-up acknowledgement tone through the voice speaker path. */
int dog_voice_play_wake_tone(void);

#ifdef __cplusplus
}
#endif
