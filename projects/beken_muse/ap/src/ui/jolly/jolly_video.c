/**
 * @file jolly_video.c
 * @brief SD-NAND MP4 (H.264) animation player on top of bk_video_player.
 *
 * Plays 1:/jolly/{a,b,question}.mp4 (H.264, no audio track):
 * - the mp4 parser handles the container and the HW H264 frame decoder does
 *   decoding; PP outputs RGB565 directly, so no color conversion is needed;
 * - two 320x320 RGB565 frame buffers come from the 16MB UNCODED slab (no
 *   PSRAM heap usage, no boot-time pre-allocation);
 * - zero-copy ping-pong: buffer_alloc_cb hands a free frame to the decoder
 *   and decode_complete_cb only does lock-free bookkeeping (DECODING->PENDING);
 *   the 30ms timer on the LVGL task is the sole presenter (PENDING->DISPLAYED).
 *   Decode and display each own one buffer, so there is no tearing. The LVGL
 *   task (abstract prio 4) is HIGHER native priority than the decode thread
 *   (abstract prio 6), so the decoder can never starve it; when both slots are
 *   occupied the alloc callback simply back-pressures the engine;
 * - files without an audio track run on the video clock; the engine keeps its
 *   own 24fps PTS cadence, and the manager thread seamlessly loops via
 *   play_file at EOF;
 * - when assets are missing the container is hidden and retried every 2s; the
 *   upper layer (voice_chat_page) falls back to the normal layout.
 */
#include "jolly_video.h"

#if CONFIG_MUSE_GADGET

#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "bk_posix.h"
#include "bk_partition.h"
#include "board_usb_switch.h"
#include "lv_vendor.h"
#include "ui_theme.h"         /* ui_disp_is_lvgl_thread() */

#include <components/bk_frame_buffer.h>
#include <components/media_types.h>
#include <components/bk_video_player/bk_video_player_engine.h>
#include <components/bk_video_player/bk_video_player_types.h>
#include <components/bk_video_player/container_parser/bk_video_player_mp4_parser.h>
#include <components/bk_video_player/video_decoder/bk_video_player_hw_h264_decoder.h>

#define TAG "jolly_video"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGD(...) BK_LOGD(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define JV_SCREEN_W      385        /* logical screen 385(W)x320(H): physical 320x385 portrait panel + ROTATE_90 */
#define JV_FRAME_W       384        /* video fills the logical width; 385 is odd and unsupported by H264 yuv420, 384 is only 1px off */
#define JV_FRAME_H       320
#define JV_FRAME_X       ((JV_SCREEN_W - JV_FRAME_W) / 2)   /* 0 */
#define JV_FRAME_Y       0
#define JV_FRAME_BYTES   (JV_FRAME_W * JV_FRAME_H * 2U)     /* RGB565 = 245760 */

#define JV_SLOT_CNT      2          /* ping-pong: one slot decoding, one on display */
#define JV_RETRY_MS      2000       /* retry interval when assets are missing */
/* Frame presentation is polled by an LVGL timer instead of being pushed from
 * the decode thread. 30 ms < one 24 fps frame period (41.7 ms), so at most one
 * frame waits and the added latency is imperceptible. */
#define JV_DISP_TIMER_MS 30
/* 3072 overflows on the first play_file: the full call chain play_file ->
 * mp4 parse (stack buf[512] in mp4_stco_cache_get_rel plus ~556B for
 * mp4_stco_cache_t rel[64]) -> VFS -> FATFS -> SDIO needs more than 3KB
 * (on-device UsageFault STKOF on 2026-11-10, kernel reported
 * "Current Task stack overflow: jolly_vid"). */
#define JV_CTRL_STACK    6144
#define JV_CTRL_PRIO     5

typedef enum {
    JV_SLOT_FREE = 0,   /* available for the decoder */
    JV_SLOT_DECODING,   /* owned by the engine (after alloc, before complete/free) */
    JV_SLOT_PENDING,    /* decoded, waiting for the LVGL timer to present (decode thread never touches LVGL) */
    JV_SLOT_DISPLAYED,  /* currently bound to the canvas */
} jv_slot_state_t;

typedef struct {
    uint8_t          *mem;          /* UNCODED slab frame buffer */
    jv_slot_state_t   state;
} jv_slot_t;

typedef struct {
    lv_obj_t *root;
    lv_obj_t *canvas;
    lv_timer_t *disp_timer;         /* presentation timer on the LVGL task */
    volatile int pending_idx;       /* hint of the newest PENDING slot, -1 = none; written by the decode
                                     * thread and cleared by the timer, which also scans all slots as a fallback */

    jv_slot_t slots[JV_SLOT_CNT];
    int       displayed;            /* slot currently bound to the canvas */

    bk_video_player_engine_handle_t engine;
    bool      engine_open;

    beken_thread_t ctrl_task;
    beken_semaphore_t ctrl_sem;
    volatile bool task_exit;
    volatile bool task_running;
    volatile bool want_play;        /* upper layer expects playback to be active */
    volatile bool need_replay;      /* one round finished; seamless loop required */
    volatile bool clip_changed;
    jolly_clip_t clip;
    char        path[24];           /* file path of the current clip */

    bool   mounted;
    bool   mount_owned;             /* true: mounted by this module, can be unmounted at destroy; false: adopted from someone else */
    bool   assets_ok;               /* last play attempt succeeded (assets present) */
    uint32_t last_retry;
    bool   no_assets_logged;
} jv_ctx_t;

static jv_ctx_t s_jv;

/* Tiny placeholder frame: at destroy the canvas is detached from the slab
 * frames first to avoid dangling pointers. */
static uint16_t s_dummy_fb[4 * 4];

/* clip -> file name. question.mp4 is not a single-letter name, so %c no longer works. */
static const char *const kJvClipFile[] = {
    "a.mp4",          /* JOLLY_CLIP_VOICE_INPUT */
    "b.mp4",          /* JOLLY_CLIP_REPLY_BUBBLE */
    "question.mp4",   /* JOLLY_CLIP_QUESTION */
};

static void jv_clip_path(char *out, size_t cap, jolly_clip_t clip)
{
    /* mp4lib accesses files through VFS open() (video_osi_wrapper), so the
     * VFS mount path /sd0 must be used instead of the FatFS drive prefix 1:
     * (field: f_opendir listed files but f_open "1:/jolly/a.mp4" failed;
     * switching to /sd0 fixed it). */
    if ((int)clip < 0 || (size_t)clip >= sizeof(kJvClipFile) / sizeof(kJvClipFile[0])) {
        clip = JOLLY_CLIP_VOICE_INPUT;
    }
    snprintf(out, cap, "/sd0/jolly/%s", kJvClipFile[clip]);
}

/* ---- SD-NAND ----------------------------------------------------------------*/

/*
 * Note: mp4lib file I/O goes through VFS POSIX open() (video_osi_wrapper),
 * so it must use the VFS mount point /sd0 rather than a raw FatFS drive
 * prefix (field: the files were visible at the FatFS layer but the engine's
 * open "1:/jolly/a.mp4" failed). FATFS_DEV_SDCARD sits at index 1 in the
 * VFS devices[] table, which maps to drive 1: of the same SD-NAND chip.
 * To avoid mounting the same volume with two FATFS objects (stale cache
 * inconsistency), this module only uses VFS mount/umount and never keeps
 * its own FATFS handle.
 */
/* Probe whether the VFS mount point is already usable. Must use opendir():
 * stat() on the mountpoint root maps to f_stat("1:"), which FatFS rejects
 * for the volume root, so it reports a healthy mount as inaccessible. */
static bool jv_sd0_accessible(void)
{
    DIR *dir = opendir(VFS_SD_0_PATITION_0);
    if (dir == NULL) {
        return false;
    }
    closedir(dir);
    return true;
}

static bool jv_mount(void)
{
    if (s_jv.mounted) {
        return true;
    }
    /* Another owner (TTS on-demand mount, audio engine, camera debug) may
     * have mounted the same volume already. Adopt it instead of mounting
     * again: a second f_mount replaces the registered FATFS object and
     * orphans the owner's open file handles. Adopted mounts are never
     * unmounted by us (see jv_unmount). */
    if (jv_sd0_accessible()) {
        s_jv.mounted = true;
        s_jv.mount_owned = false;
        LOGI("SD-NAND %s already mounted, adopt it\r\n", VFS_SD_0_PATITION_0);
        return true;
    }
    if (board_usb_switch_prepare_nand_access() != BK_OK) {
        return false;
    }
    if (board_sd_nand_power_on() != BK_OK) {
        return false;
    }
    rtos_delay_milliseconds(50);

    struct bk_fatfs_partition part;
    memset(&part, 0, sizeof(part));
    part.part_type = FATFS_DEVICE;
    part.part_dev.device_name = (void *)FATFS_DEV_SDCARD;
    part.mount_path = VFS_SD_0_PATITION_0;   /* "/sd0" */
    if (mount("SOURCE_NONE", part.mount_path, "fatfs", 0, &part) != 0) {
        return false;
    }
    s_jv.mounted = true;
    s_jv.mount_owned = true;
    LOGI("SD-NAND mounted at %s\r\n", VFS_SD_0_PATITION_0);

    /* Diagnostics: list the asset directory once (up to 8 entries). If the
     * assets were copied from a PC over USB MSC after this mount, the
     * directory view reflects this mount instant -- which is exactly what
     * the engine will see. */
    {
        DIR *dir = opendir("/sd0/jolly");
        if (dir != NULL) {
            int n = 0;
            struct dirent *ent;
            while (n < 8 && (ent = readdir(dir)) != NULL) {
                LOGI("  jolly/ %-12s %lu bytes\r\n", ent->d_name,
                     (unsigned long)ent->d_size);
                n++;
            }
            if (n == 0) {
                LOGW("  jolly/ is EMPTY\r\n");
            }
            closedir(dir);
        } else {
            LOGW("  /sd0/jolly dir missing\r\n");
        }
    }
    return true;
}

static void jv_unmount(void)
{
    if (s_jv.mounted) {
        if (s_jv.mount_owned) {
            (void)umount(VFS_SD_0_PATITION_0);
        } else {
            /* Adopted from another owner (TTS/audio/camera): unmounting
             * here would break its still-open files. */
            LOGI("skip umount of adopted %s (another owner)\r\n",
                 VFS_SD_0_PATITION_0);
        }
    }
    s_jv.mounted = false;
    s_jv.mount_owned = false;
}

/* ---- LVGL --------------------------------------------------------------------*/

/*
 * g_disp_mutex is not recursive: the LVGL task (on which page enter/teardown
 * run) already holds it, so calling lv_vendor_disp_lock() there would
 * self-deadlock -- observed as a frozen LVGL task, a full touch queue and an
 * unresponsive device (field 2026-11-04). Touching LVGL directly on the
 * LVGL task is safe; these helpers are defensive guards for that path.
 * The video decode thread never takes this lock at all: it only publishes
 * PENDING slot states and the timer on the LVGL task does every lv_* call.
 */
static void jv_disp_lock(void)
{
    if (!ui_disp_is_lvgl_thread()) {
        lv_vendor_disp_lock();
    }
}

static void jv_disp_unlock(void)
{
    if (!ui_disp_is_lvgl_thread()) {
        lv_vendor_disp_unlock();
    }
}

static void jv_show(bool show)
{
    jv_disp_lock();
    if (s_jv.root != NULL && lv_obj_is_valid(s_jv.root)) {
        if (show) {
            lv_obj_clear_flag(s_jv.root, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_jv.root, LV_OBJ_FLAG_HIDDEN);
        }
    }
    jv_disp_unlock();
}

/* ---- Engine buffer callbacks ---------------------------------------------------
 * Frame buffer lifecycle: alloc (FREE->DECODING) -> decode_complete (->PENDING,
 * pure lock-free bookkeeping; the decode thread never calls an LVGL API) ->
 * the presentation timer on the LVGL task (PENDING->DISPLAYED, old
 * DISPLAYED->FREE). The engine calls free_cb on frames it still owns when
 * decoding fails (DECODING->FREE). After complete the engine never touches
 * the buffer again; we recycle it when the slot is replaced.
 *
 * Threading follows the upstream LVGL lv_ffmpeg widget: the producer (decode
 * thread, abstract prio 6 = lower native priority) and consumer (LVGL task,
 * abstract prio 4 = higher native priority) are decoupled via volatile slot
 * states without any display lock, so the engine join in destroy cannot form
 * a wait cycle with g_disp_mutex. When both slots are occupied the alloc
 * callback returns NOMEM to back-pressure the engine (plus a 1 tick delay to
 * avoid a tight retry loop). A persistent NOMEM cannot be a priority
 * starvation -- the LVGL task outranks the decoder -- so it indicates the
 * LVGL task/timer is blocked or stopped (see the on-device diagnostics).
 * ------------------------------------------------------------------------------*/

static void jv_present_frame_locked(int idx);

static avdk_err_t jv_frame_alloc_cb(void *user_data, video_player_buffer_t *buffer)
{
    (void)user_data;
    if (buffer == NULL || buffer->length == 0) {
        return AVDK_ERR_INVAL;
    }
    if (buffer->length > JV_FRAME_BYTES) {
        LOGE("frame alloc too big: %lu\r\n", (unsigned long)buffer->length);
        return AVDK_ERR_NOMEM;
    }
    int free_idx = -1;
    for (int i = 0; i < JV_SLOT_CNT; i++) {
        if (s_jv.slots[i].state == JV_SLOT_FREE) {
            free_idx = i;
            break;
        }
    }

    if (free_idx < 0) {
        /* Normal backpressure, not an error: with only two slots one frame is
         * usually on screen while the other holds the frame just decoded, so a
         * newly decoded frame can find both busy. The LVGL presentation timer
         * recycles the older slot within one period (~30ms). Yield one tick so
         * the engine can requeue the packet and retry. Kept at debug level and
         * throttled because this happens routinely during steady playback.
         * Note: the Beken RTOS rule is "smaller abstraction number = higher
         * native priority", so the LVGL task (4) outranks the decoder (6) and
         * cannot be starved here. */
        static uint32_t s_alloc_warn_ms;
        uint32_t now = rtos_get_time();
        if ((uint32_t)(now - s_alloc_warn_ms) >= 1000U) {
            s_alloc_warn_ms = now;
            LOGD("frame alloc busy: slot0=%d slot1=%d displayed=%d\r\n",
                 (int)s_jv.slots[0].state, (int)s_jv.slots[1].state,
                 s_jv.displayed);
        }
        rtos_delay_milliseconds(1);
        return AVDK_ERR_NOMEM;
    }

    s_jv.slots[free_idx].state = JV_SLOT_DECODING;
    buffer->data = s_jv.slots[free_idx].mem;
    buffer->frame_buffer = NULL;
    /* user_data holds idx+1: idx=0 would be mistaken for invalid by the NULL check in the callbacks. */
    buffer->user_data = (void *)(uintptr_t)(free_idx + 1);
    static uint32_t s_alloc_log;
    if (s_alloc_log < 6U) {
        s_alloc_log++;
        LOGI("frame alloc idx=%d\r\n", free_idx);
    }
    return AVDK_ERR_OK;
}

static void jv_frame_free_cb(void *user_data, video_player_buffer_t *buffer)
{
    (void)user_data;
    if (buffer == NULL || buffer->user_data == NULL) {
        LOGW("frame_free_cb: buf=%p user_data=%p (no-op)\r\n",
             buffer, buffer ? buffer->user_data : NULL);
        return;
    }
    int idx = (int)(uintptr_t)buffer->user_data - 1;   
    LOGD("frame_free_cb: idx=%d state=%d\r\n",
         idx, (idx >= 0 && idx < JV_SLOT_CNT) ? (int)s_jv.slots[idx].state : -1);
    if (idx >= 0 && idx < JV_SLOT_CNT &&
        s_jv.slots[idx].state == JV_SLOT_DECODING) {
        s_jv.slots[idx].state = JV_SLOT_FREE;
    }
    buffer->data = NULL;
    buffer->length = 0;
}

static void jv_video_decode_complete_cb(void *user_data,
                                        const video_player_video_frame_meta_t *meta,
                                        video_player_buffer_t *buffer)
{
    (void)user_data;
    (void)meta;
    if (buffer == NULL || buffer->data == NULL || buffer->user_data == NULL) {
        return;
    }
    int idx = (int)(uintptr_t)buffer->user_data - 1;   /* alloc stored idx+1 */
    if (idx < 0 || idx >= JV_SLOT_CNT) {
        return;
    }

    if (s_jv.slots[idx].state != JV_SLOT_DECODING) {
        return;
    }
    /* Lock-free handoff only: the decode thread must never call an lv_* API
     * or take g_disp_mutex, otherwise the engine join inside
     * jolly_video_destroy() (running on the mutex-holding LVGL task) could
     * deadlock (field 2026-11-04 swipe-back freeze). The presentation timer
     * on the LVGL task is the sole consumer of PENDING slots. */
    s_jv.slots[idx].state = JV_SLOT_PENDING;
    s_jv.pending_idx = idx;
}

/* Present one PENDING slot on the canvas and rotate ping-pong ownership.
 * Caller must either hold g_disp_mutex or run on the LVGL task. A PENDING
 * left without a canvas (teardown in flight) is recycled with no LVGL call. */
static void jv_present_frame_locked(int idx)
{
    if (idx < 0 || idx >= JV_SLOT_CNT ||
        s_jv.slots[idx].state != JV_SLOT_PENDING) {
        return;
    }
    if (s_jv.canvas == NULL || !lv_obj_is_valid(s_jv.canvas)) {
        s_jv.slots[idx].state = JV_SLOT_FREE;
        return;
    }

    lv_canvas_set_buffer(s_jv.canvas, s_jv.slots[idx].mem,
                         JV_FRAME_W, JV_FRAME_H, LV_COLOR_FORMAT_RGB565);
    int old = s_jv.displayed;
    s_jv.slots[idx].state = JV_SLOT_DISPLAYED;
    s_jv.displayed = idx;
    if (old >= 0 && old != idx &&
        s_jv.slots[old].state == JV_SLOT_DISPLAYED) {
        s_jv.slots[old].state = JV_SLOT_FREE;
    }
    lv_obj_invalidate(s_jv.canvas);
}

/* Sole frame consumer, running on the LVGL task inside lv_task_handler
 * (g_disp_mutex already held, so no explicit locking). Scan every slot
 * rather than trusting pending_idx alone: two frames can complete between
 * timer ticks, and a single hint would strand the older PENDING slot. */
static void jv_disp_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    if (s_jv.pending_idx < 0) {
        return;
    }
    s_jv.pending_idx = -1;
    for (int i = 0; i < JV_SLOT_CNT; i++) {
        if (s_jv.slots[i].state == JV_SLOT_PENDING) {
            jv_present_frame_locked(i);
        }
    }
}

/* Bitstream packet buffers: CODED slab (same approach as video_player_example). */
static avdk_err_t jv_packet_alloc_cb(void *user_data, video_player_buffer_t *buffer)
{
    (void)user_data;
    if (buffer == NULL || buffer->length == 0) {
        return AVDK_ERR_INVAL;
    }
    const uint32_t alloc_size = (buffer->length + 2048U + 63U) & ~63U;
    void *p = bk_frame_buffer_malloc(MEM_SLAB_HEAP_CODED, alloc_size);
    if (p == NULL) {
        LOGE("packet alloc failed: len=%lu\r\n", (unsigned long)buffer->length);
        buffer->data = NULL;
        buffer->length = 0;
        return AVDK_ERR_NOMEM;
    }
    buffer->data = (uint8_t *)p;
    buffer->frame_buffer = p;
    buffer->user_data = NULL;
    return AVDK_ERR_OK;
}

static void jv_packet_free_cb(void *user_data, video_player_buffer_t *buffer)
{
    (void)user_data;
    if (buffer != NULL && buffer->frame_buffer != NULL) {
        bk_frame_buffer_free(buffer->frame_buffer);
        buffer->frame_buffer = NULL;
        buffer->data = NULL;
        buffer->length = 0;
    }
}

/* Audio stubs: the assets have no audio track, so these callbacks never run,
 * but the engine validation requires them to be non-NULL. */
static avdk_err_t jv_audio_alloc_cb(void *user_data, video_player_buffer_t *buffer)
{
    (void)user_data;
    if (buffer == NULL || buffer->length == 0) {
        return AVDK_ERR_INVAL;
    }
    buffer->data = (uint8_t *)os_malloc(buffer->length);
    if (buffer->data == NULL) {
        buffer->length = 0;
        return AVDK_ERR_NOMEM;
    }
    return AVDK_ERR_OK;
}

static void jv_audio_free_cb(void *user_data, video_player_buffer_t *buffer)
{
    (void)user_data;
    if (buffer != NULL && buffer->data != NULL) {
        os_free(buffer->data);
        buffer->data = NULL;
        buffer->length = 0;
    }
}

static void jv_audio_decode_complete_cb(void *user_data,
                                        const video_player_audio_packet_meta_t *meta,
                                        video_player_buffer_t *buffer)
{
    (void)user_data;
    (void)meta;
    (void)buffer;
    /* No audio track: this never fires; even if it did, drop the frame (stay silent). */
}

static void jv_finished_cb(void *user_data, const char *file_path)
{
    (void)user_data;
    (void)file_path;
    /* One round finished: ask the manager thread to loop seamlessly (play_file must not be called from this context). */
    s_jv.need_replay = true;
    if (s_jv.ctrl_sem != NULL) {
        rtos_set_semaphore(&s_jv.ctrl_sem);
    }
}

static void jv_error_cb(void *user_data, avdk_err_t error)
{
    (void)user_data;
    LOGW("engine async error=%d\r\n", (int)error);
}

/* ---- Engine -------------------------------------------------------------------*/

static int jv_engine_create(void)
{
    bk_video_player_config_t cfg;
    os_memset(&cfg, 0, sizeof(cfg));

    cfg.video.parser_to_decode_buffer_count = 2;
    cfg.video.decode_to_output_buffer_count = 2;
    cfg.video.packet_buffer_alloc_cb = jv_packet_alloc_cb;
    cfg.video.packet_buffer_free_cb = jv_packet_free_cb;
    cfg.video.buffer_alloc_cb = jv_frame_alloc_cb;
    cfg.video.buffer_free_cb = jv_frame_free_cb;
    cfg.video.decode_complete_cb = jv_video_decode_complete_cb;
    cfg.video.output_format = PIXEL_FMT_RGB565;
    cfg.video.rotate_degree = 0;
    cfg.video.display_width = 0;    /* keep the source 320x320, no PP scaling */
    cfg.video.display_height = 0;

    cfg.audio.parser_to_decode_buffer_count = 2;
    cfg.audio.decode_to_output_buffer_count = 2;
    cfg.audio.buffer_alloc_cb = jv_audio_alloc_cb;
    cfg.audio.buffer_free_cb = jv_audio_free_cb;
    cfg.audio.decode_complete_cb = jv_audio_decode_complete_cb;

    cfg.playback_finished_cb = jv_finished_cb;
    cfg.error_cb = jv_error_cb;
    cfg.user_data = NULL;

    avdk_err_t ret = bk_video_player_engine_new(&s_jv.engine, &cfg);
    if (ret != AVDK_ERR_OK || s_jv.engine == NULL) {
        LOGE("engine_new failed, ret=%d\r\n", (int)ret);
        return -1;
    }

    ret = bk_video_player_engine_register_container_parser(
        s_jv.engine, bk_video_player_get_mp4_parser_ops());
    if (ret != AVDK_ERR_OK) {
        LOGE("register mp4 parser failed, ret=%d\r\n", (int)ret);
        goto fail;
    }
    ret = bk_video_player_engine_register_video_decoder(
        s_jv.engine, bk_video_player_get_hw_h264_decoder_frame_ops());
    if (ret != AVDK_ERR_OK) {
        LOGE("register h264 frame decoder failed, ret=%d\r\n", (int)ret);
        goto fail;
    }

    ret = bk_video_player_engine_open(s_jv.engine);
    if (ret != AVDK_ERR_OK) {
        LOGE("engine_open failed, ret=%d\r\n", (int)ret);
        goto fail;
    }
    s_jv.engine_open = true;
    return 0;

fail:
    bk_video_player_engine_delete(s_jv.engine);
    s_jv.engine = NULL;
    return -1;
}

static void jv_engine_destroy(void)
{
    if (s_jv.engine == NULL) {
        return;
    }
    if (s_jv.want_play) {
        (void)bk_video_player_engine_stop(s_jv.engine);
    }
    if (s_jv.engine_open) {
        (void)bk_video_player_engine_close(s_jv.engine);
        s_jv.engine_open = false;
    }
    (void)bk_video_player_engine_delete(s_jv.engine);
    s_jv.engine = NULL;
}

/* ---- Manager thread: mount, start playback, loop, missing-asset retry --------*/

static bool jv_engine_start_clip(void)
{
    avdk_err_t ret = bk_video_player_engine_play_file(s_jv.engine, s_jv.path);
    if (ret != AVDK_ERR_OK) {
        return false;
    }
    s_jv.assets_ok = true;
    s_jv.no_assets_logged = false;
    return true;
}

static void jv_ctrl_main(void *arg)
{
    (void)arg;
    bool engine_playing = false;

    s_jv.task_running = true;
    LOGI("ctrl task started\r\n");

    while (!s_jv.task_exit) {
        (void)rtos_get_semaphore(&s_jv.ctrl_sem, 100);

        if (!s_jv.want_play) {
            if (engine_playing) {
                (void)bk_video_player_engine_stop(s_jv.engine);
                engine_playing = false;
            }
            continue;
        }

        if (!jv_mount()) {
            rtos_delay_milliseconds(200);
            continue;
        }

        /* First start / clip switch / EOF loop / scheduled retry after failure */
        bool want_restart = false;
        if (!engine_playing) {
            if (s_jv.assets_ok || s_jv.last_retry == 0U ||
                (uint32_t)(rtos_get_time() - s_jv.last_retry) >= JV_RETRY_MS) {
                want_restart = true;
            }
        } else if (s_jv.clip_changed) {
            want_restart = true;   /* clip switch: requires a full restart (set_file_path) */
        } else if (s_jv.need_replay) {
            /* EOF loop of the same file: seek(0) takes the SDK seek_inplace
             * path -- parser/decoder/threads are all kept and only the
             * session is reset. The previous play_file teardown/rebuild
             * (once every ~10s) stalled voice uplink for 3-6s during
             * rebuild; the backlog filled the chunk pool and truncated
             * recordings (on-device 2026-11-06). */
            s_jv.need_replay = false;
            avdk_err_t sret = bk_video_player_engine_seek(s_jv.engine, 0);
            if (sret == AVDK_ERR_OK) {
                continue;
            }
            LOGW("seek rewind failed (%d); fall back to full restart\r\n",
                 (int)sret);
            want_restart = true;
        }

        if (!want_restart) {
            continue;
        }
        s_jv.clip_changed = false;
        s_jv.need_replay = false;

        if (jv_engine_start_clip()) {
            if (!engine_playing) {
                jv_show(true);
            }
            engine_playing = true;
        } else {
            if (!s_jv.no_assets_logged) {
                LOGW("play %s failed (missing assets?)\r\n", s_jv.path);
                s_jv.no_assets_logged = true;
            }
            s_jv.assets_ok = false;
            s_jv.last_retry = rtos_get_time();
            engine_playing = false;
            jv_show(false);
            /* Unmount the volume: the assets may have been copied from a PC
             * over USB MSC after this mount, and the stale FatFS directory
             * view would not show the new files. Force a fresh mount on the
             * next retry. */
            jv_unmount();
        }
    }

    if (engine_playing) {
        (void)bk_video_player_engine_stop(s_jv.engine);
    }
    s_jv.task_running = false;
    rtos_delete_thread(NULL);
}

/* ---- Public API ---------------------------------------------------------------*/

int jolly_video_create(lv_obj_t *parent)
{
    if (s_jv.root != NULL) {
        return 0;
    }
    memset(&s_jv, 0, sizeof(s_jv));
    s_jv.pending_idx = -1;

    /* Frame buffers come from the 16MB UNCODED slab, not the PSRAM heap; clean up all blocks on failure. */
    for (int i = 0; i < JV_SLOT_CNT; i++) {
        s_jv.slots[i].mem = (uint8_t *)bk_frame_buffer_malloc(
            MEM_SLAB_HEAP_UNCODED, JV_FRAME_BYTES);
        if (s_jv.slots[i].mem == NULL) {
            LOGE("slab alloc failed (slot %d)\r\n", i);
            for (int j = 0; j < i; j++) {
                bk_frame_buffer_free(s_jv.slots[j].mem);
                s_jv.slots[j].mem = NULL;
            }
            return -1;
        }
        memset(s_jv.slots[i].mem, 0, JV_FRAME_BYTES);
    }
    /* Canvas initially bound to slot0; slot1 stays free. */
    s_jv.slots[0].state = JV_SLOT_DISPLAYED;
    s_jv.slots[1].state = JV_SLOT_FREE;
    s_jv.displayed = 0;
    s_jv.clip = JOLLY_CLIP_VOICE_INPUT;
    jv_clip_path(s_jv.path, sizeof(s_jv.path), s_jv.clip);

    lv_obj_t *root = lv_obj_create(parent);
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, JV_SCREEN_W, JV_FRAME_H);
    lv_obj_set_pos(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    s_jv.root = root;

    lv_obj_t *canvas = lv_canvas_create(root);
    lv_canvas_set_buffer(canvas, s_jv.slots[0].mem, JV_FRAME_W, JV_FRAME_H,
                         LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(canvas, JV_FRAME_X, JV_FRAME_Y);
    lv_obj_clear_flag(canvas, LV_OBJ_FLAG_CLICKABLE);
    s_jv.canvas = canvas;

    jv_show(false);   /* hidden by default; shown only after playback starts successfully */

    if (rtos_init_semaphore(&s_jv.ctrl_sem, 1) != BK_OK) {
        LOGE("sem init failed\r\n");
        goto fail_mem;
    }

    if (jv_engine_create() != 0) {
        goto fail_sem;
    }

    if (rtos_create_thread(&s_jv.ctrl_task, JV_CTRL_PRIO, "jolly_vid",
                           jv_ctrl_main, JV_CTRL_STACK, NULL) != BK_OK) {
        LOGE("ctrl task create failed\r\n");
        goto fail_engine;
    }

    /* Sole presentation path: this timer on the LVGL task drains PENDING
     * slots onto the canvas. The decode thread only publishes PENDING and
     * never touches LVGL, so no display lock is involved. */
    s_jv.disp_timer = lv_timer_create(jv_disp_timer_cb, JV_DISP_TIMER_MS, NULL);
    if (s_jv.disp_timer == NULL) {
        LOGE("disp timer create failed\r\n");
        s_jv.task_exit = true;
        rtos_set_semaphore(&s_jv.ctrl_sem);
        goto fail_engine;
    }
    return 0;

fail_engine:
    jv_engine_destroy();
fail_sem:
    rtos_deinit_semaphore(&s_jv.ctrl_sem);
    s_jv.ctrl_sem = NULL;
fail_mem:
    for (int i = 0; i < JV_SLOT_CNT; i++) {
        if (s_jv.slots[i].mem != NULL) {
            bk_frame_buffer_free(s_jv.slots[i].mem);
            s_jv.slots[i].mem = NULL;
        }
    }
    s_jv.root = NULL;
    s_jv.canvas = NULL;
    return -2;
}

void jolly_video_destroy(void)
{
    /* Stop the presentation timer first, then join the engine. The decode
     * thread only does lock-free bookkeeping and never takes g_disp_mutex,
     * so this join cannot deadlock against the mutex held by the LVGL task
     * (field 2026-11-04 swipe-back freeze). */
    if (s_jv.disp_timer != NULL) {
        lv_timer_delete(s_jv.disp_timer);
        s_jv.disp_timer = NULL;
    }
    s_jv.pending_idx = -1;

    s_jv.want_play = false;
    s_jv.task_exit = true;
    if (s_jv.ctrl_sem != NULL) {
        rtos_set_semaphore(&s_jv.ctrl_sem);
    }
    for (int i = 0; i < 100 && s_jv.task_running; i++) {
        rtos_delay_milliseconds(20);
    }
    jv_engine_destroy();

    if (s_jv.ctrl_sem != NULL) {
        rtos_deinit_semaphore(&s_jv.ctrl_sem);
        s_jv.ctrl_sem = NULL;
    }
    if (s_jv.mounted) {
        jv_unmount();
    }

    /* Rebind the canvas to the static placeholder frame before freeing the
     * slab; the LVGL object itself is destroyed with its parent screen. */
    jv_disp_lock();
    if (s_jv.canvas != NULL && lv_obj_is_valid(s_jv.canvas)) {
        lv_canvas_set_buffer(s_jv.canvas, s_dummy_fb, 4, 4,
                             LV_COLOR_FORMAT_RGB565);
    }
    jv_disp_unlock();

    bk_frame_buffer_free(s_jv.slots[0].mem);
    bk_frame_buffer_free(s_jv.slots[1].mem);
    memset(&s_jv, 0, sizeof(s_jv));
}

bool jolly_video_play(jolly_clip_t clip)
{
    if (s_jv.root == NULL) {
        return false;
    }
    if (s_jv.clip != clip) {
        s_jv.clip = clip;
        jv_clip_path(s_jv.path, sizeof(s_jv.path), clip);
        s_jv.clip_changed = true;
    }
    s_jv.want_play = true;
    if (s_jv.ctrl_sem != NULL) {
        rtos_set_semaphore(&s_jv.ctrl_sem);
    }
    return s_jv.assets_ok;
}

void jolly_video_stop(void)
{
    s_jv.want_play = false;
    s_jv.need_replay = false;
    jv_show(false);
}

bool jolly_video_available(void)
{
    return s_jv.root != NULL && s_jv.want_play && s_jv.assets_ok;
}

#else /* !CONFIG_MUSE_GADGET */

int  jolly_video_create(lv_obj_t *parent) { (void)parent; return -1; }
void jolly_video_destroy(void) {}
bool jolly_video_play(jolly_clip_t clip) { (void)clip; return false; }
void jolly_video_stop(void) {}
bool jolly_video_available(void) { return false; }

#endif /* CONFIG_MUSE_GADGET */
