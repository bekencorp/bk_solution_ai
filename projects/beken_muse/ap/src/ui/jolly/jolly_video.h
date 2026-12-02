/**
 * @file jolly_video.h
 * @brief SD-NAND MP4 (H.264) animation player: bk_video_player engine with
 *        HW H264 decoding (direct RGB565 output), rendered onto a 320x320
 *        LVGL canvas centered on the 385x320 logical screen with side margins.
 *
 * Assets: /sd0/jolly/a.mp4 (voice input), b.mp4 (reply bubble),
 * question.mp4 (waiting for reply, trimmed to a 5s loop). H.264, no audio
 * track; a/b are 320x320 and question is 384x320. When the files are missing
 * the widget stays hidden and the upper layer (voice_chat_page) falls back to
 * the normal layout automatically.
 *
 * Frame buffers come from the 16MB UNCODED slab (no PSRAM heap usage); the
 * decode thread and LVGL exchange frames via zero-copy ping-pong double
 * buffering with no tearing. Playback loops seamlessly at EOF.
 */
#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    JOLLY_CLIP_VOICE_INPUT = 0,   /* 1:/jolly/a.mp4      voice input page (microphone) */
    JOLLY_CLIP_REPLY_BUBBLE,      /* 1:/jolly/b.mp4      reply dialog page */
    JOLLY_CLIP_QUESTION,          /* 1:/jolly/question.mp4  waiting for reply (question mark) */
} jolly_clip_t;

/**
 * @brief Create the player container and start the manager thread (the
 *        engine is created and slab frame buffers are allocated internally).
 * @return 0 on success; non-zero on failure.
 */
int  jolly_video_create(lv_obj_t *parent);

/* Destroy: stop playback, stop the engine and recycle the frame buffers (the LVGL object is destroyed with its parent screen). */
void jolly_video_destroy(void);

/**
 * @brief Loop a clip; switching clips restarts playback from the beginning.
 * SD-NAND (1:) is mounted on first playback. When assets are missing the
 * container is hidden and false is returned, with an automatic retry every
 * 2s afterwards.
 */
bool jolly_video_play(jolly_clip_t clip);

/* Stop playback: hide the container and stop the engine. */
void jolly_video_stop(void);

/* Whether assets are present and playback is active (the upper layer uses this to decide whether the fallback UI is shown). */
bool jolly_video_available(void);

#ifdef __cplusplus
}
#endif
