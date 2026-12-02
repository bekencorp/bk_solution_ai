/**
 * @file robot_dog_action.c
 * @brief Built-in action groups (key-frame tables) executor.
 *
 * Pulse width unit is us. Servo order is FL thigh/shin, RL thigh/shin,
 * FR thigh/shin, RR thigh/shin, the same order as the robot_dog_servo
 * channels.
 *
 * press_up has 6 pulses outside the per-joint limits (s_default_cfg in
 * robot_dog_servo.c); they are clipped by the servo layer and the motion
 * is distorted. All other groups stay within the limits.
 */

#include <common/bk_include.h>
#include <os/os.h>
#include <string.h>
#include "robot_dog_action.h"
#include "robot_dog_gait.h"
#include "robot_dog_kinematics.h"
#include "robot_dog_servo.h"

#define TAG "robot_action"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)

typedef struct {
	uint16_t duration_ms;                  /* transition time of this frame */
	uint16_t pulse_us[ROBOT_DOG_SERVO_NUM]; /* target pulse width */
} robot_dog_action_frame_t;

typedef struct {
	const char *name;
	const robot_dog_action_frame_t *frames;
	uint8_t frame_count;
	uint16_t hold_ms;  /* hold time of the final pose before going back */
} robot_dog_action_group_t;

#define ACTION_FRAME(dur, ...) \
	{ .duration_ms = (uint16_t)(dur), .pulse_us = { __VA_ARGS__ } }

#define ACTION_GROUP(name, frames, hold) \
	{ name, frames, ARRAY_SIZE(frames), (uint16_t)(hold) }

/* Foot-coordinate frame: x forward, z up, relative to each hip, in mm.
 * Resolved to pulses at runtime by robot_dog_kin_leg_pulses(). */
typedef struct {
	uint16_t duration_ms;
	float foot_x[ROBOT_DOG_LEG_NUM];
	float foot_z[ROBOT_DOG_LEG_NUM];
} robot_dog_action_pose_t;

typedef struct {
	const char *name;
	const robot_dog_action_pose_t *poses;
	uint8_t frame_count;
	uint16_t hold_ms;
} robot_dog_action_pose_group_t;

/* Order: FL(x,z) RL(x,z) FR(x,z) RR(x,z) */
#define POSE_FRAME(dur, flx, flz, rlx, rlz, frx, frz, rrx, rrz) \
	{ .duration_ms = (uint16_t)(dur), \
	  .foot_x = { flx, rlx, frx, rrx }, \
	  .foot_z = { flz, rlz, frz, rrz } }

#define POSE_GROUP(name, poses, hold) \
	{ name, poses, ARRAY_SIZE(poses), (uint16_t)(hold) }

/* ==================== foot-coordinate poses (IK at runtime) ==================== */

/* Reachable geometry (hard limits from the IK plus joint limits, read this
 * before editing any value below):
 *   shin 900..2000us limits r = sqrt(x^2 + z^2) to 62..107mm;
 *   thigh 2300us limits theta to 71.2deg (front) and 56.0deg (rear), so a
 *   rear foot can only reach about 16mm in front of its hip.
 * Hip height bottoms out around 47..57mm (the power-on lying pose), so a
 * real "belly on the table" pose is not reachable. */

/* Lie down: reproduces the power-on lying geometry - front (-27,-57),
 * rear (-41,-48), which solves to 2000/2000/2000/2000/1000/1000/1000/1000.
 * Front hip 57mm, rear hip 48mm, body pitched up about 4.3deg. */
static const robot_dog_action_pose_t s_go_prone_pose[] = {
	POSE_FRAME(600,  -4.0f, -74.0f, -18.0f, -75.0f,  -4.0f, -74.0f, -18.0f, -75.0f),
	POSE_FRAME(600, -16.0f, -65.0f, -30.0f, -62.0f, -16.0f, -65.0f, -30.0f, -62.0f),
	POSE_FRAME(700, -27.0f, -57.0f, -41.0f, -48.0f, -27.0f, -57.0f, -41.0f, -48.0f),
};

/* Shoulder shake: alternate the left and right hip height so the body rolls
 * side to side. Both feet of one side swing down (larger |z|, hip goes up)
 * while the other side tucks up (smaller |z|, hip goes down); all four feet
 * stay on the ground. x keeps the standing value (front 8.5, rear -13).
 * z -85 / -75 gives about 6deg of roll, slow enough to read as a shoulder
 * shake instead of a hop. */
static const robot_dog_action_pose_t s_shake_shoulders_pose[] = {
	POSE_FRAME(400,  8.5f, -80.0f, -13.0f, -80.0f,  8.5f, -80.0f, -13.0f, -80.0f),
	POSE_FRAME(400,  8.5f, -85.0f, -13.0f, -85.0f,  8.5f, -75.0f, -13.0f, -75.0f),
	POSE_FRAME(400,  8.5f, -75.0f, -13.0f, -75.0f,  8.5f, -85.0f, -13.0f, -85.0f),
	POSE_FRAME(400,  8.5f, -85.0f, -13.0f, -85.0f,  8.5f, -75.0f, -13.0f, -75.0f),
	POSE_FRAME(400,  8.5f, -75.0f, -13.0f, -75.0f,  8.5f, -85.0f, -13.0f, -85.0f),
	POSE_FRAME(400,  8.5f, -85.0f, -13.0f, -85.0f,  8.5f, -75.0f, -13.0f, -75.0f),
	POSE_FRAME(400,  8.5f, -75.0f, -13.0f, -75.0f,  8.5f, -85.0f, -13.0f, -85.0f),
	POSE_FRAME(400,  8.5f, -80.0f, -13.0f, -80.0f,  8.5f, -80.0f, -13.0f, -80.0f),
};

/* ============================ action groups ============================ */
static const robot_dog_action_frame_t s_stand_four_legs[] = {
	ACTION_FRAME(1000, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
};

static const robot_dog_action_frame_t s_sit_dowm[] = {
	ACTION_FRAME(1000, 2100, 1000, 2300, 1900, 900, 2000, 700, 1100),
};

/* ============================ interactive groups ============================ */
static const robot_dog_action_frame_t s_handshake[] = {
	ACTION_FRAME(500, 1963, 1452, 2032, 1452, 877, 1231, 784, 1231),
	ACTION_FRAME(500, 700,  900,  2032, 1452, 877, 1231, 784, 1231),
	ACTION_FRAME(400, 700,  1200, 2032, 1452, 877, 1231, 784, 1231),
	ACTION_FRAME(400, 700,  900,  2032, 1452, 877, 1231, 784, 1231),
	ACTION_FRAME(400, 700,  1200, 2032, 1452, 877, 1231, 784, 1231),
	ACTION_FRAME(700, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
};

static const robot_dog_action_frame_t s_scrape_a_bow[] = {
	ACTION_FRAME(800,  2100, 1000, 2300, 1900, 900,  2000, 700,  1100),
	ACTION_FRAME(800,  2100, 1000, 1500, 1300, 900,  2000, 1500, 1700),
	ACTION_FRAME(1000, 2100, 1000, 1950, 1300, 800,  2000, 1050, 1700),
	ACTION_FRAME(700,  1500, 1700, 1950, 1300, 1500, 1300, 1050, 1700),
	ACTION_FRAME(500,  2000, 1700, 1950, 1300, 1000, 1300, 1050, 1700),
	ACTION_FRAME(500,  1500, 1700, 1950, 1300, 1500, 1300, 1050, 1700),
	ACTION_FRAME(500,  2000, 1700, 1950, 1300, 1000, 1300, 1050, 1700),
	ACTION_FRAME(800,  2100, 1300, 1950, 1300, 900,  1700, 1050, 1700),
	ACTION_FRAME(800,  2100, 1300, 1500, 1300, 900,  1700, 1500, 1700),
	ACTION_FRAME(600,  2100, 1000, 2300, 1900, 900,  2000, 700,  1100),
	ACTION_FRAME(800,  2127, 1619, 2196, 1602, 873,  1381, 804,  1398),
};

static const robot_dog_action_frame_t s_nodding_motion[] = {
	ACTION_FRAME(500, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
	ACTION_FRAME(300, 2200, 1800, 2127, 1619, 800, 1200, 873, 1381),
	ACTION_FRAME(300, 2000, 1600, 2127, 1619, 1000, 1400, 873, 1381),
	ACTION_FRAME(300, 2200, 1800, 2127, 1619, 800, 1200, 873, 1381),
	ACTION_FRAME(300, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
};

/* ============================ performance groups ============================ */
/* Build rear-leg support gradually, then settle for 500ms before moving
 * the front legs so the body does not pitch forward while still unstable. */
static const robot_dog_action_frame_t s_boxing[] = {
	ACTION_FRAME(1200, 2100, 1000, 2300, 1900, 900,  2000, 700,  1100),
	ACTION_FRAME(1200, 2100, 1000, 1500, 1300, 900,  2000, 1500, 1700),
	ACTION_FRAME(1200, 2100, 1000, 1950, 1300, 800,  2000, 1050, 1700),
	ACTION_FRAME(500,  2100, 1000, 1950, 1300, 800,  2000, 1050, 1700),
	ACTION_FRAME(500, 2200, 1500, 1950, 1300, 1400, 2100, 1050, 1700),
	ACTION_FRAME(300, 1600, 900,  1950, 1300, 800,  1500, 1050, 1700),
	ACTION_FRAME(300, 2200, 1500, 1950, 1300, 1400, 2100, 1050, 1700),
	ACTION_FRAME(300, 1600, 900,  1950, 1300, 800,  1500, 1050, 1700),
	ACTION_FRAME(500, 2100, 1000, 1950, 1300, 800,  2000, 1050, 1700),
	ACTION_FRAME(800, 2100, 1000, 1500, 1300, 900,  2000, 1500, 1700),
	ACTION_FRAME(800, 2100, 1000, 2300, 1900, 900,  2000, 700,  1100),
	ACTION_FRAME(1000, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
};

static const robot_dog_action_frame_t s_stretch_oneself[] = {
	ACTION_FRAME(1000, 700,  900, 1500, 1000, 2300, 2100, 1500, 2000),
	ACTION_FRAME(500,  700,  900, 1500, 1000, 2300, 2100, 1500, 2000),
	ACTION_FRAME(1000, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
};

static const robot_dog_action_frame_t s_pee[] = {
	ACTION_FRAME(500, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
	ACTION_FRAME(500, 1903, 1334, 1966, 1334, 832, 1142, 727, 1142),
	ACTION_FRAME(500, 1903, 1334, 2300, 900,  832, 1142, 727, 1142),
	ACTION_FRAME(500, 1903, 1334, 2300, 900,  832, 1142, 727, 1142),
	ACTION_FRAME(500, 1903, 1334, 1966, 1334, 832, 1142, 727, 1142),
	ACTION_FRAME(500, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
};

static const robot_dog_action_frame_t s_press_up[] = {
	ACTION_FRAME(500, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
	ACTION_FRAME(500, 2050, 1000, 2500, 2000, 950, 2000, 500, 1000),
	ACTION_FRAME(500, 2500, 1900, 2500, 2000, 500, 1100, 500, 1000),
	ACTION_FRAME(500, 2050, 1000, 2500, 2000, 950, 2000, 500, 1000),
	ACTION_FRAME(500, 2500, 1900, 2500, 2000, 500, 1100, 500, 1000),
	ACTION_FRAME(500, 2050, 1000, 2500, 2000, 950, 2000, 500, 1000),
	ACTION_FRAME(500, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
};

static const robot_dog_action_frame_t s_left_foot_kick[] = {
	ACTION_FRAME(500, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
	ACTION_FRAME(400, 1963, 1452, 2032, 1452, 877, 1231, 784, 1231),
	ACTION_FRAME(200, 2300, 1900, 2032, 1452, 877, 1231, 784, 1231),
	ACTION_FRAME(200, 1300, 1300, 2032, 1452, 877, 1231, 784, 1231),
	ACTION_FRAME(300, 1963, 1452, 2032, 1452, 877, 1231, 784, 1231),
	ACTION_FRAME(500, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
};

static const robot_dog_action_frame_t s_right_foot_kick[] = {
	ACTION_FRAME(500, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
	ACTION_FRAME(400, 2099, 1721, 2187, 1721, 1008, 1490, 936, 1490),
	ACTION_FRAME(200, 2099, 1721, 2187, 1721, 700,  1100, 936, 1490),
	ACTION_FRAME(200, 2099, 1721, 2187, 1721, 1800, 1700, 936, 1490),
	ACTION_FRAME(300, 2099, 1721, 2187, 1721, 1008, 1490, 936, 1490),
	ACTION_FRAME(500, 2127, 1619, 2196, 1602, 873, 1381, 804, 1398),
};

/* hold_ms: poses that end away from standing (sit, lie) hold longer so the
 * pose reads clearly; groups that end standing hold only briefly. */
static const robot_dog_action_group_t s_actions[] = {
	ACTION_GROUP("stand_four_legs", s_stand_four_legs, 200),
	ACTION_GROUP("sit_dowm",        s_sit_dowm,        800),
	ACTION_GROUP("handshake",       s_handshake,       300),
	ACTION_GROUP("scrape_a_bow",    s_scrape_a_bow,    300),
	ACTION_GROUP("nodding_motion",  s_nodding_motion,  200),
	ACTION_GROUP("boxing",          s_boxing,          300),
	ACTION_GROUP("stretch_oneself", s_stretch_oneself, 500),
	ACTION_GROUP("pee",             s_pee,             500),
	ACTION_GROUP("press_up",        s_press_up,        200),
	ACTION_GROUP("left_foot_kick",  s_left_foot_kick,  300),
	ACTION_GROUP("right_foot_kick", s_right_foot_kick, 300),
};

/* Groups defined in foot coordinates and resolved to pulses by IK. */
static const robot_dog_action_pose_group_t s_pose_actions[] = {
	POSE_GROUP("go_prone",       s_go_prone_pose,       1200),
	POSE_GROUP("shake_shoulders", s_shake_shoulders_pose, 200),
};

/* Foot-coordinate frame -> 8 pulses, then run through the same ramp. */
static void run_pose_frame(const robot_dog_action_pose_t *pose)
{
	uint16_t pulse[ROBOT_DOG_SERVO_NUM];
	uint8_t i;

	for (i = 0U; i < ROBOT_DOG_LEG_NUM; i++)
		robot_dog_kin_leg_pulses(i, pose->foot_x[i], pose->foot_z[i],
					 &pulse[2 * i]);

	/* Log the resolved pulses so an out-of-range target shows up here. */
	LOGI("pose %ums -> %u/%u %u/%u %u/%u %u/%u\r\n", pose->duration_ms,
	     pulse[0], pulse[1], pulse[2], pulse[3],
	     pulse[4], pulse[5], pulse[6], pulse[7]);

	robot_dog_gait_move_to(pulse, pose->duration_ms);
}

/* Hold the final pose, then ramp back to standing with a duration scaled by
 * the pose distance. The tables end at the nominal standing pulses while this
 * project's standing pose is centre-of-mass compensated, so a hard switch
 * would jump in one frame. */
static void action_finish(const char *name, uint16_t hold_ms)
{
	if (hold_ms > 0U)
		rtos_delay_milliseconds(hold_ms);

	robot_dog_gait_return_to_stand();

	LOGI("%s done, back to stand\r\n", name);
}

bk_err_t robot_dog_action_run(const char *name)
{
	const robot_dog_action_group_t *grp = NULL;
	const robot_dog_action_pose_group_t *pgrp = NULL;
	uint32_t total_ms = 0U;
	uint16_t i;

	if (name == NULL)
		return BK_ERR_NULL_PARAM;
	if (!robot_dog_servo_is_ready())
		return BK_ERR_PWM_CHAN_NOT_INIT;

	for (i = 0U; i < ARRAY_SIZE(s_actions); i++) {
		if (strcmp(name, s_actions[i].name) == 0) {
			grp = &s_actions[i];
			break;
		}
	}

	if (grp == NULL) {
		for (i = 0U; i < ARRAY_SIZE(s_pose_actions); i++) {
			if (strcmp(name, s_pose_actions[i].name) == 0) {
				pgrp = &s_pose_actions[i];
				break;
			}
		}
	}

	if ((grp == NULL) && (pgrp == NULL)) {
		LOGW("unknown action: %s\r\n", name);
		return BK_ERR_PARAM;
	}

	if (grp != NULL) {
		for (i = 0U; i < grp->frame_count; i++)
			total_ms += grp->frames[i].duration_ms;

		LOGI("run %s: %u frames, %ums, hold %ums\r\n", grp->name,
		     (unsigned int)grp->frame_count, (unsigned int)total_ms,
		     (unsigned int)grp->hold_ms);

		for (i = 0U; i < grp->frame_count; i++)
			robot_dog_gait_move_to(grp->frames[i].pulse_us,
					       grp->frames[i].duration_ms);

		action_finish(grp->name, grp->hold_ms);
		return BK_OK;
	}

	for (i = 0U; i < pgrp->frame_count; i++)
		total_ms += pgrp->poses[i].duration_ms;

	LOGI("run %s (IK): %u frames, %ums, hold %ums\r\n", pgrp->name,
	     (unsigned int)pgrp->frame_count, (unsigned int)total_ms,
	     (unsigned int)pgrp->hold_ms);

	for (i = 0U; i < pgrp->frame_count; i++)
		run_pose_frame(&pgrp->poses[i]);

	action_finish(pgrp->name, pgrp->hold_ms);
	return BK_OK;
}
