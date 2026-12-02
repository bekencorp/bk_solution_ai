/**
 * @file robot_dog_asr.c
 * @brief Wake-word gated command handling for the robot dog.
 */

#include <common/bk_include.h>
#include <os/os.h>

#include "robot_dog_asr.h"
#include "robot_dog_action.h"
#include "robot_dog_demo.h"
#include "robot_dog_gait.h"
#include "dog_voice.h"

#define TAG "dog_asr"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define ASR_IDLE_TIMEOUT_MS 60000U
#define ASR_WAKE_MASK_MS    3000U

#define ASR_MOTION_STOP     0
#define ASR_MOTION_FORWARD  1
#define ASR_MOTION_BACKWARD 2

/* Label -> action group name, 1-based; labels 3/4/5/7 are handled directly. */
static const char *const s_action_names[] = {
	NULL,                  /* 0 unused */
	NULL,                  /* 1 wake word: NiHaoAqi */
	NULL,                  /* 2 wake word: HelloChase */
	NULL,                  /* 3 forward */
	NULL,                  /* 4 backward */
	NULL,                  /* 5 stand */
	"sit_dowm",            /* 6 sit */
	NULL,                  /* 7 prone */
	"handshake",           /* 8 handshake */
	"shake_shoulders",     /* 9 shake shoulders */
	"nodding_motion",      /* 10 nod */
	"boxing",              /* 11 boxing */
	"pee",                 /* 12 pee */
	"scrape_a_bow",        /* 13 bow */
	"left_foot_kick",      /* 14 left foot kick */
	"right_foot_kick",     /* 15 right foot kick */
	"stretch_oneself",     /* 16 stretch */
};

static volatile int s_pending_label;
static volatile uint32_t s_pending_ms;
static volatile bool s_stop_request;
static volatile bool s_walking;
static dog_state_t s_state = DOG_STATE_PRONE_IDLE;
static uint32_t s_awake_ms;
static uint32_t s_last_activity_ms;

static const char *state_name(dog_state_t state)
{
	switch (state) {
	case DOG_STATE_PRONE_IDLE:  return "PRONE_IDLE";
	case DOG_STATE_WAKING:      return "WAKING";
	case DOG_STATE_AWAKE_IDLE:  return "AWAKE_IDLE";
	case DOG_STATE_EXECUTING:   return "EXECUTING";
	case DOG_STATE_GOING_PRONE: return "GOING_PRONE";
	default:                    return "?";
	}
}

const char *robot_dog_asr_state_name(void)
{
	return state_name(s_state);
}

dog_state_t robot_dog_asr_state(void)
{
	return s_state;
}

void robot_dog_asr_request(int label)
{
	if ((label < 1) || (label > 16))
		return;

	/* Match the old walking guard at the application boundary: while the
	 * servos are moving, only stand/prone can interrupt the walk. */
	if (s_walking && (label != 5) && (label != 7))
		return;

	/* The gait polls this flag every 20 ms; the label itself is consumed by
	 * the demo thread after the walk returns. */
	if ((label == 5) || (label == 7)) {
		s_stop_request = true;
		robot_dog_demo_motion(ASR_MOTION_STOP);
	}

	s_pending_ms = rtos_get_time();
	s_pending_label = label;
}

bool robot_dog_asr_stop_requested(void)
{
	return s_stop_request;
}

void robot_dog_asr_set_walking(bool walking)
{
	s_walking = walking;
}

static void play_wake_tone(void)
{
	/* Playback is asynchronous and overlaps the stand-up ramp. */
	if (dog_voice_play_wake_tone() != BK_OK)
		LOGE("wake-up tone failed\r\n");
}

static void wake_up(uint32_t label_ms)
{
	LOGI("wake word, standing up\r\n");

	play_wake_tone();

	s_awake_ms = label_ms;
	s_state = DOG_STATE_WAKING;
	robot_dog_gait_stand_up();

	s_state = DOG_STATE_AWAKE_IDLE;
	s_last_activity_ms = rtos_get_time();
	LOGI("awake, waiting for a command\r\n");
}

static void go_prone(void)
{
	LOGI("going prone\r\n");

	s_state = DOG_STATE_GOING_PRONE;
	robot_dog_gait_prone();
	s_state = DOG_STATE_PRONE_IDLE;
}

static void run_command(int label)
{
	const char *name = s_action_names[label];

	s_state = DOG_STATE_EXECUTING;
	s_last_activity_ms = rtos_get_time();

	if (label == 7) {
		go_prone();
		return;
	}

	LOGI("run command %d\r\n", label);

	switch (label) {
	case 3:
		robot_dog_demo_motion(ASR_MOTION_FORWARD);
		break;
	case 4:
		robot_dog_demo_motion(ASR_MOTION_BACKWARD);
		break;
	case 5:
		robot_dog_demo_motion(ASR_MOTION_STOP);
		robot_dog_gait_stand();
		break;
	default:
		if ((name != NULL) && (robot_dog_action_run(name) != BK_OK))
			LOGE("action %s failed\r\n", name);
		break;
	}

	s_state = DOG_STATE_AWAKE_IDLE;
	s_last_activity_ms = rtos_get_time();
}

static void handle_label(int label, uint32_t label_ms)
{
	bool wake = (label <= 2);
	uint32_t since_wake = (uint32_t)(label_ms - s_awake_ms);

	switch (s_state) {
	case DOG_STATE_PRONE_IDLE:
	case DOG_STATE_GOING_PRONE:
		if (wake)
			wake_up(label_ms);
		else
			LOGI("label %d ignored while %s\r\n", label, state_name(s_state));
		break;

	case DOG_STATE_AWAKE_IDLE:
		if (wake) {
			if (since_wake < ASR_WAKE_MASK_MS) {
				LOGI("label %d masked after wake-up\r\n", label);
			} else {
				LOGI("wake word repeated, replay ack\r\n");
				play_wake_tone();
				s_last_activity_ms = rtos_get_time();
			}
		} else if (since_wake < ASR_WAKE_MASK_MS) {
			LOGI("label %d masked after wake-up\r\n", label);
		} else {
			run_command(label);
		}
		break;

	case DOG_STATE_WAKING:
	case DOG_STATE_EXECUTING:
	default:
		LOGI("label %d ignored while %s\r\n", label, state_name(s_state));
		break;
	}
}

void robot_dog_asr_init(void)
{
	s_pending_label = 0;
	s_pending_ms = 0;
	s_stop_request = false;
	s_walking = false;
	s_state = DOG_STATE_PRONE_IDLE;
	s_awake_ms = 0;
	s_last_activity_ms = 0;

	LOGI("asr ready, state=%s\r\n", state_name(s_state));
}

void robot_dog_asr_tick(void)
{
	int label = s_pending_label;
	uint32_t label_ms = s_pending_ms;

	if (label != 0) {
		s_pending_label = 0;
		s_stop_request = false;
		LOGI("tick: label=%d state=%s\r\n", label, state_name(s_state));
		handle_label(label, label_ms);
	}

	if ((s_state == DOG_STATE_AWAKE_IDLE) &&
	    ((uint32_t)(rtos_get_time() - s_last_activity_ms) >= ASR_IDLE_TIMEOUT_MS)) {
		LOGI("no command for %u s\r\n", (unsigned int)(ASR_IDLE_TIMEOUT_MS / 1000U));
		go_prone();
	}
}
