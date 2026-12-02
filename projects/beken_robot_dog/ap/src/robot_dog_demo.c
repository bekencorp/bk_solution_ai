/**
 * @file robot_dog_demo.c
 * @brief 8-servo quad demo entry.
 *
 * Boot: hold the prone pose until a wake word or CLI stand command arrives.
 * Voice commands are then accepted while the dog is awake:
 *
 *   dog sonar on|off
 *   dog cam on | off
 *   dog asr wake | state | cmd <1-16>
 *   dog stand | prone
 *   dog forward | backward | stop
 *   dog action list | all | <0-10>
 *   dog arm status
 *   dog arm 9 up | down [step_us]
 *   dog arm 10 up | down [step_us]
 *   dog arm 11 open | close [pct]
 *   dog arm grab | drop | init
 *   dog arm reach | save | <shoulder_us> <elbow_us>
 *
 * Arm boot pose: shoulder link horizontal, forearm extended, jaws closed.
 *
 * Forward is interrupted by backward/stop within one 20ms gait tick, and also
 * stops when the sonar sees an obstacle within 10cm. The forward command stays
 * pending, so the walk resumes once the obstacle clears beyond 16cm.
 */

#include <common/bk_include.h>
#include <os/os.h>
#include <os/str.h>
#include "cli.h"
#include "bk_private/bk_cli.h"
#include "robot_dog_demo.h"
#include "robot_dog_gait.h"
#include "robot_dog_kinematics.h"
#include "robot_dog_action.h"
#include "robot_dog_robotic_arm.h"
#include "robot_dog_sonar.h"
#include "robot_dog_camera.h"
#include "robot_dog_asr.h"
#include "dog_voice.h"

#define TAG "robot_dog"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define CLI_CMD_RSP_SUCCEED "CMDRSP:OK\r\n"
#define CLI_CMD_RSP_ERROR   "CMDRSP:ERROR\r\n"

#define DEMO_START_DELAY_MS    200
#define DEMO_ACTION_GAP_MS     900U
#define DEMO_SONAR_PERIOD_MS   100U
#define DEMO_CONTROL_PERIOD_MS 50U

/* Stop distance ahead of the sonar head, in millimetres. Below roughly 10cm
 * the module enters its near-field blind zone and answers 0xFFFF, the same
 * value it uses for an empty path, so the guard must sit outside it. */
#define DEMO_OBSTACLE_STOP_MM    100U
/* Hysteresis: only a sample beyond this distance clears an active block. */
#define DEMO_OBSTACLE_CLEAR_MM   160U
/* A close sample followed by no echo means the obstacle moved into the blind
 * zone; this is how long that interpretation stays valid. */
#define DEMO_OBSTACLE_HOLD_MS    2000U

#define DEMO_SONAR_THREAD_STACK 4096
#define DEMO_DOG_THREAD_STACK   16384

/* Set to 1 to keep the sonar RGB LEDs on: they are not put out at boot and the
 * distance colour feedback is enabled by default. 0 keeps them dark until
 * robot_dog_demo_sonar_led_enable(1) is called. */
#ifndef ROBOT_DOG_SONAR_LED_DEFAULT_ON
#define ROBOT_DOG_SONAR_LED_DEFAULT_ON 0
#endif

/* Motion command filled in by the CLI and consumed by the demo thread, so all
 * servo motion stays serialised in one thread. */
enum {
	DEMO_MOTION_NONE = 0,
	DEMO_MOTION_FORWARD,
	DEMO_MOTION_BACKWARD,
};

/* Robotic arm command filled in by the CLI and consumed by the demo thread,
 * for the same reason as s_motion_cmd: only one thread drives the PWMs at a
 * time. */
enum {
	DEMO_ROBOTIC_ARM_NONE = 0,
	DEMO_ROBOTIC_ARM_JOG,      /* one link, one step; or one jaw opening */
	DEMO_ROBOTIC_ARM_GRAB,
	DEMO_ROBOTIC_ARM_DROP,
	DEMO_ROBOTIC_ARM_INIT,
};

/* Action group command: nothing, one group by index, or the whole list. */
enum {
	DEMO_ACTION_NONE = 0,
	DEMO_ACTION_ONE,
	DEMO_ACTION_ALL,
};

/* Pose command, consumed by the demo thread so the CLI never writes PWMs. */
enum {
	DEMO_POSE_NONE = 0,
	DEMO_POSE_STAND,
	DEMO_POSE_PRONE,
};

/* Sentinel index meaning "the whole list" inside robot_dog_demo_actions(). */
#define DEMO_ACTION_ALL_INDEX 0xFFU

static volatile uint8_t s_sonar_enabled;
static volatile uint8_t s_motion_cmd;
static volatile uint8_t s_pose_cmd;
static volatile uint16_t s_sonar_distance_mm = ROBOT_DOG_SONAR_NO_ECHO;
static uint8_t s_walk_direction;

static volatile uint8_t s_robotic_arm_cmd;
static volatile uint8_t s_robotic_arm_servo;
static volatile uint8_t s_robotic_arm_dir;   /* 0 up, 1 down, 2 open, 3 close */
static volatile uint16_t s_robotic_arm_step_us;
static volatile uint8_t s_robotic_arm_close_pct; /* jaws closing, 0~100% */

static volatile uint8_t s_action_cmd;
static volatile uint8_t s_action_index;

/* Obstacle guard state, updated by the sonar thread and only read by the gait
 * thread through robot_dog_demo_forward_blocked(). */
static volatile uint8_t s_sonar_blocked;
static bool s_sonar_near_seen;
static uint32_t s_sonar_near_tick;

/* Play order. stand_four_legs is left out because it is a single standing
 * frame and reads as no motion; press_up is left out because its pulses exceed
 * the joint limits of this project. */
static const char *const s_demo_actions[] = {
	"sit_dowm",
	"go_prone",
	"shake_shoulders",
	"nodding_motion",
	"handshake",
	"scrape_a_bow",
	"boxing",
	"stretch_oneself",
	"pee",
	"left_foot_kick",
	"right_foot_kick",
};

/* Run one action group, or the whole list when index is
 * DEMO_ACTION_ALL_INDEX. Each group returns to standing on its own. */
static void robot_dog_demo_actions(uint8_t index)
{
	uint16_t first = (index == DEMO_ACTION_ALL_INDEX) ? 0U : index;
	uint16_t last = (index == DEMO_ACTION_ALL_INDEX) ? ARRAY_SIZE(s_demo_actions)
							: (uint16_t)(index + 1U);
	bk_err_t ret;
	uint16_t i;

	if ((first >= ARRAY_SIZE(s_demo_actions)) || (last > ARRAY_SIZE(s_demo_actions))) {
		LOGE("action index out of range\r\n");
		return;
	}

	for (i = first; i < last; i++) {
		/* Let a CLI motion or arm command take over instead of waiting for the
		 * whole list to finish. The check sits between groups, and every group
		 * ends standing, so the abort point is always a safe pose. */
		if ((s_motion_cmd != DEMO_MOTION_NONE) ||
		    (s_robotic_arm_cmd != DEMO_ROBOTIC_ARM_NONE)) {
			LOGI("action demo aborted by CLI command\r\n");
			break;
		}

		LOGI("action %u/%u: %s\r\n", (unsigned int)(i + 1U),
		     (unsigned int)ARRAY_SIZE(s_demo_actions), s_demo_actions[i]);

		ret = robot_dog_action_run(s_demo_actions[i]);
		if (ret != BK_OK)
			LOGE("action %s failed: %d\r\n", s_demo_actions[i], ret);

		rtos_delay_milliseconds(DEMO_ACTION_GAP_MS);
	}

	if (i == last)
		LOGI("action done, holding standing pose\r\n");
}

/* Print the action group table with the index the CLI accepts. */
static void robot_dog_demo_action_list(void)
{
	uint16_t i;

	for (i = 0U; i < ARRAY_SIZE(s_demo_actions); i++)
		LOGI("  %u: %s\r\n", (unsigned int)i, s_demo_actions[i]);
}

/* LED feedback: red < 20cm, yellow 20~50cm, green >= 50cm, blue on no echo. */
static void robot_dog_demo_sonar_led(uint16_t distance_mm)
{
	if (distance_mm < 200U)
		robot_dog_sonar_set_led_rgb(ROBOT_DOG_SONAR_LED_ALL, 255, 0, 0);
	else if (distance_mm < 500U)
		robot_dog_sonar_set_led_rgb(ROBOT_DOG_SONAR_LED_ALL, 255, 255, 0);
	else
		robot_dog_sonar_set_led_rgb(ROBOT_DOG_SONAR_LED_ALL, 0, 255, 0);
}

/* Distance colour feedback is off by default; use the enable interface below
 * when the LEDs are wanted. */
static volatile uint8_t s_sonar_led_enabled = ROBOT_DOG_SONAR_LED_DEFAULT_ON;

void robot_dog_demo_sonar_led_enable(uint8_t enable)
{
	s_sonar_led_enabled = enable ? 1U : 0U;
}

uint8_t robot_dog_demo_sonar_led_is_enabled(void)
{
	return s_sonar_led_enabled;
}

/* Fold one sonar sample into the obstacle guard.
 *
 * 0xFFFF means "no echo", which the module returns both for an empty path and
 * for an object inside its blind zone, so it is only taken as free space when
 * nothing close was seen recently. */
static void robot_dog_demo_sonar_update_block(uint16_t distance_mm, bool no_echo)
{
	uint32_t now = rtos_get_time();

	if (!no_echo) {
		s_sonar_near_tick = now;
		s_sonar_near_seen = (distance_mm <= DEMO_OBSTACLE_CLEAR_MM);

		if (distance_mm <= DEMO_OBSTACLE_STOP_MM) {
			s_sonar_blocked = 1;
		} else if (distance_mm > DEMO_OBSTACLE_CLEAR_MM) {
			s_sonar_blocked = 0;
		}
		/* Between stop and clear: keep the previous decision. */
		return;
	}

	if (s_sonar_blocked) {
		/* No close sample for a while: assume the object was taken away.
		 * Without this the guard would latch forever in an empty room,
		 * where every reading is no-echo. */
		if (!s_sonar_near_seen ||
		    ((uint32_t)(now - s_sonar_near_tick) > DEMO_OBSTACLE_HOLD_MS))
			s_sonar_blocked = 0;
		return;
	}

	if (s_sonar_near_seen &&
	    ((uint32_t)(now - s_sonar_near_tick) <= DEMO_OBSTACLE_HOLD_MS)) {
		s_sonar_blocked = 1;
		LOGI("no echo after a close sample, treat as obstacle\r\n");
	}
}

/* Independent task so the sonar demo keeps running (and reacts to CLI) even
 * while the demo thread is busy playing the action groups. */
static void robot_dog_demo_sonar_entry(beken_thread_arg_t arg)
{
	bool was_enabled = false;
	bool led_on = false;
	uint16_t distance_mm;
	bk_err_t ret;

	(void)arg;

	for (;;) {
		if (!s_sonar_enabled) {
			if (was_enabled) {
				robot_dog_sonar_set_led_rgb(ROBOT_DOG_SONAR_LED_ALL, 0, 0, 0);
				led_on = false;
				s_sonar_distance_mm = ROBOT_DOG_SONAR_NO_ECHO;
				s_sonar_blocked = 0;
				s_sonar_near_seen = false;
				was_enabled = false;
				LOGI("sonar demo stopped\r\n");
			}
			rtos_delay_milliseconds(DEMO_SONAR_PERIOD_MS);
			continue;
		}

		/* No-op after the first successful init. */
		ret = robot_dog_sonar_init();
		if (ret != BK_OK) {
			rtos_delay_milliseconds(1000);
			continue;
		}

		if (!was_enabled) {
			/* The module powers up with both LEDs blue; put them out unless the
			 * distance feedback is enabled. */
			if (!s_sonar_led_enabled)
				robot_dog_sonar_set_led_rgb(ROBOT_DOG_SONAR_LED_ALL, 0, 0, 0);
			was_enabled = true;
		}

		ret = robot_dog_sonar_read_distance_mm(&distance_mm);
		if (ret == BK_OK) {
			s_sonar_distance_mm = distance_mm;
			robot_dog_demo_sonar_update_block(distance_mm, false);
			LOGI("distance: %u.%u cm (raw %u)%s\r\n",
			     (unsigned int)(distance_mm / 10U),
			     (unsigned int)(distance_mm % 10U),
			     (unsigned int)distance_mm,
			     s_sonar_blocked ? " [blocked]" : "");
			if (s_sonar_led_enabled) {
				robot_dog_demo_sonar_led(distance_mm);
				led_on = true;
			}
		} else if (ret == BK_ERR_NOT_FOUND) {
			s_sonar_distance_mm = ROBOT_DOG_SONAR_NO_ECHO;
			robot_dog_demo_sonar_update_block(0U, true);
			LOGI("distance: no echo%s\r\n",
			     s_sonar_blocked ? " [blocked]" : "");
			if (s_sonar_led_enabled) {
				robot_dog_sonar_set_led_rgb(ROBOT_DOG_SONAR_LED_ALL, 0, 0, 255);
				led_on = true;
			}
		} else {
			s_sonar_distance_mm = ROBOT_DOG_SONAR_NO_ECHO;
			LOGE("sonar read failed: %d\r\n", ret);
		}

		/* Feedback disabled while ranging: put the LEDs out once instead of
		 * writing the registers on every sample. */
		if (!s_sonar_led_enabled && led_on) {
			robot_dog_sonar_set_led_rgb(ROBOT_DOG_SONAR_LED_ALL, 0, 0, 0);
			led_on = false;
		}

		rtos_delay_milliseconds(DEMO_SONAR_PERIOD_MS);
	}
}

static bool robot_dog_demo_forward_blocked(void)
{
	return s_sonar_enabled && s_sonar_blocked;
}

/* Polled by the gait every 20ms: a new CLI command or an obstacle ahead ends
 * the current walk. */
static bool robot_dog_demo_walk_should_stop(void)
{
	if (s_motion_cmd != s_walk_direction)
		return true;

	/* A spoken stand/prone ends the walk inside this 20 ms tick. */
	if (robot_dog_asr_stop_requested())
		return true;

	return (s_walk_direction == DEMO_MOTION_FORWARD) &&
	       robot_dog_demo_forward_blocked();
}

static void robot_dog_demo_walk(uint8_t direction)
{
	float stride_mm;

	s_walk_direction = direction;
	if (direction == DEMO_MOTION_FORWARD) {
		stride_mm = ROBOT_DOG_GAIT_STRIDE_MM;
		LOGI("walk forward\r\n");
	} else {
		stride_mm = ROBOT_DOG_GAIT_BACK_STRIDE_MM;
		LOGI("walk backward\r\n");
	}

	robot_dog_asr_set_walking(true);
	robot_dog_gait_walk(stride_mm, ROBOT_DOG_GAIT_LIFT_MM,
			    robot_dog_demo_walk_should_stop);
	robot_dog_asr_set_walking(false);

	/* The stop came from the obstacle guard, not from a new command: keep the
	 * forward command pending so the walk resumes once the path is clear. */
	if ((s_motion_cmd == direction) && (direction == DEMO_MOTION_FORWARD) &&
	    robot_dog_demo_forward_blocked()) {
		if (s_sonar_distance_mm == ROBOT_DOG_SONAR_NO_ECHO) {
			LOGI("obstacle inside the blind zone, stop and stand\r\n");
		} else {
			LOGI("obstacle %u.%u cm ahead, stop and stand\r\n",
			     (unsigned int)(s_sonar_distance_mm / 10U),
			     (unsigned int)(s_sonar_distance_mm % 10U));
		}
	}
}

void robot_dog_demo_motion(uint8_t motion)
{
	if (motion == 0U) {
		s_motion_cmd = DEMO_MOTION_NONE;
		return;
	}

	if (robot_dog_gait_is_prone()) {
		LOGE("motion rejected: dog is prone\r\n");
		return;
	}

	s_motion_cmd = (motion == 1U) ? DEMO_MOTION_FORWARD : DEMO_MOTION_BACKWARD;
}

/* Run one pending robotic-arm command. Called from the demo thread only, and
 * only when the legs are idle, so the 8 leg channels and the 3 arm channels
 * never get written from two threads at once. */
static void robot_dog_demo_robotic_arm(void)
{
	uint8_t cmd = s_robotic_arm_cmd;
	bk_err_t ret;

	if (cmd == DEMO_ROBOTIC_ARM_NONE)
		return;

	s_robotic_arm_cmd = DEMO_ROBOTIC_ARM_NONE;

	/* Configured at boot; this is a no-op unless that failed. */
	ret = robot_dog_robotic_arm_init();
	if (ret != BK_OK) {
		LOGE("robotic arm init failed: %d\r\n", ret);
		return;
	}

	switch (cmd) {
	case DEMO_ROBOTIC_ARM_JOG: {
		static const char *const dir_names[] = {"up", "down", "open", "close"};
		uint8_t dir = s_robotic_arm_dir;

		if (dir >= ARRAY_SIZE(dir_names)) {
			ret = BK_ERR_PARAM;
			break;
		}

		if (s_robotic_arm_servo == ROBOT_DOG_ARM_SERVO_GRIPPER) {
			uint8_t percent = (dir == 3U) ? s_robotic_arm_close_pct : 0U;

			LOGI("robotic arm: jaws %s, closed %u%%\r\n", dir_names[dir],
			     (unsigned int)percent);
			ret = robot_dog_robotic_arm_gripper_set_closed(percent);
		} else {
			LOGI("robotic arm: servo %u %s step %u us\r\n",
			     (unsigned int)s_robotic_arm_servo, dir_names[dir],
			     (unsigned int)s_robotic_arm_step_us);
			ret = robot_dog_robotic_arm_jog(s_robotic_arm_servo, dir == 1U,
							s_robotic_arm_step_us);
		}
		break;
	}
	case DEMO_ROBOTIC_ARM_GRAB:
		LOGI("robotic arm: grab\r\n");
		ret = robot_dog_robotic_arm_grab();
		break;
	case DEMO_ROBOTIC_ARM_DROP:
		LOGI("robotic arm: drop\r\n");
		ret = robot_dog_robotic_arm_drop();
		break;
	case DEMO_ROBOTIC_ARM_INIT:
		LOGI("robotic arm: initial pose\r\n");
		ret = robot_dog_robotic_arm_initial_pose(1200U);
		break;
	default:
		ret = BK_ERR_PARAM;
		break;
	}

	if (ret != BK_OK)
		LOGE("robotic arm command failed: %d\r\n", ret);
}

static void robot_dog_demo_entry(beken_thread_arg_t arg)
{
	bk_err_t ret;

	(void)arg;

	rtos_delay_milliseconds(DEMO_START_DELAY_MS);

	ret = robot_dog_gait_init();
	if (ret != BK_OK) {
		LOGE("gait init failed: %d\r\n", ret);
		rtos_delete_thread(NULL);
		return;
	}

	/* Configure the arm channels as well, still without output, so that
	 * "dog arm status" works from boot and the first arm command does not have
	 * to do the setup. */
	ret = robot_dog_robotic_arm_init();
	if (ret != BK_OK)
		LOGE("robotic arm init failed: %d\r\n", ret);

	/* Drive the arm to its initial pose (shoulder link horizontal, forearm
	 * extended, jaws closed). The servos have no feedback, so this holds the
	 * pose the arm is assumed to be parked in. */
	ret = robot_dog_robotic_arm_initial_pose(2000U);
	if (ret != BK_OK)
		LOGE("robotic arm initial pose failed: %d\r\n", ret);

	/* Boot ends here: prone and idle until the wake word (or a CLI command). */
	LOGI("boot done, prone, waiting for the wake word\r\n");

	(void)dog_voice_start();
	for (;;) {
		uint8_t action;
		uint8_t pose;
		uint8_t command;

		robot_dog_asr_tick();

		action = s_action_cmd;
		pose = s_pose_cmd;

		if (pose != DEMO_POSE_NONE) {
			s_pose_cmd = DEMO_POSE_NONE;
			if (pose == DEMO_POSE_STAND)
				robot_dog_gait_stand_up();
			else
				robot_dog_gait_prone();
			continue;
		}

		if (action != DEMO_ACTION_NONE) {
			uint8_t index = s_action_index;

			s_action_cmd = DEMO_ACTION_NONE;
			robot_dog_demo_actions((action == DEMO_ACTION_ALL) ? DEMO_ACTION_ALL_INDEX
									  : index);
			continue;
		}

		command = s_motion_cmd;

		/* Hold the standing pose while an obstacle is still ahead. The
		 * forward command stays pending and resumes once it clears. */
		if ((command == DEMO_MOTION_FORWARD) &&
		    robot_dog_demo_forward_blocked())
			command = DEMO_MOTION_NONE;

		if (command != DEMO_MOTION_NONE)
			robot_dog_demo_walk(command);
		else
			robot_dog_demo_robotic_arm();

		rtos_delay_milliseconds(DEMO_CONTROL_PERIOD_MS);
	}
}

static void cli_dog_print_usage(void)
{
	LOGI("usage: dog sonar on|off\r\n");
	LOGI("       dog cam on | off\r\n");
	LOGI("       dog asr wake | state | cmd <1-16>\r\n");
	LOGI("       dog stand | prone\r\n");
	LOGI("       dog forward | backward | stop\r\n");
	LOGI("       dog action list | all | <index>\r\n");
	LOGI("       dog arm 9|10 up|down [step_us]\r\n");
	LOGI("       dog arm 11 open | close [pct]\r\n");
	LOGI("       dog arm grab | drop | init\r\n");
	LOGI("       dog arm reach | save | <shoulder_us> <elbow_us>\r\n");
	LOGI("       dog arm status\r\n");
	LOGI("       dog voice on | off | status\r\n");
}

/* Camera on/off only. Camera and sonar share P70/P71 through the software I2C
 * bus mutex, so neither has to be stopped for the other. */
static void cli_dog_cam(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
	bk_err_t ret;

	if (argc != 3) {
		cli_dog_print_usage();
		cmd_printf("%s", CLI_CMD_RSP_ERROR);
		return;
	}

	if (os_strcmp(argv[2], "on") == 0) {
		ret = robot_dog_camera_open();

		if (ret != BK_OK) {
			LOGE("camera open failed: %d\r\n", ret);
			cmd_printf("%s", CLI_CMD_RSP_ERROR);
			return;
		}
		cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
		return;
	}

	if (os_strcmp(argv[2], "off") == 0) {
		ret = robot_dog_camera_close();

		if (ret != BK_OK) {
			LOGE("camera close failed: %d\r\n", ret);
			cmd_printf("%s", CLI_CMD_RSP_ERROR);
			return;
		}
		cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
		return;
	}

	cli_dog_print_usage();
	cmd_printf("%s", CLI_CMD_RSP_ERROR);
}

static void cli_dog_cmd(char *pcWriteBuffer, int xWriteBufferLen, int argc, char **argv)
{
	if (argc < 2 || os_strcmp(argv[1], "help") == 0) {
		cli_dog_print_usage();
		cmd_printf("%s", CLI_CMD_RSP_ERROR);
		return;
	}

	if (os_strcmp(argv[1], "sonar") == 0) {
		if (argc == 3 && os_strcmp(argv[2], "on") == 0) {
			/* Camera and sonar share the bus safely, no need to stop the camera. */
			s_sonar_enabled = 1;
			LOGI("sonar demo on\r\n");
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
		} else if (argc == 3 && os_strcmp(argv[2], "off") == 0) {
			s_sonar_enabled = 0;
			LOGI("sonar demo off\r\n");
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
		} else {
			cli_dog_print_usage();
			cmd_printf("%s", CLI_CMD_RSP_ERROR);
		}
		return;
	}

	if (os_strcmp(argv[1], "voice") == 0) {
		if (argc == 3 && os_strcmp(argv[2], "on") == 0) {
			if (dog_voice_start() != BK_OK) {
				LOGE("voice start failed\r\n");
				cmd_printf("%s", CLI_CMD_RSP_ERROR);
				return;
			}
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
			return;
		}

		if (argc == 3 && os_strcmp(argv[2], "off") == 0) {
			(void)dog_voice_stop();
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
			return;
		}

		if (argc == 2 || (argc == 3 && os_strcmp(argv[2], "status") == 0)) {
			LOGI("voice: %s\r\n", dog_voice_is_running() ? "on" : "off");
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
			return;
		}

		cli_dog_print_usage();
		cmd_printf("%s", CLI_CMD_RSP_ERROR);
		return;
	}

	if (os_strcmp(argv[1], "cam") == 0) {
		cli_dog_cam(pcWriteBuffer, xWriteBufferLen, argc, argv);
		return;
	}

	if (os_strcmp(argv[1], "action") == 0) {
		/* Action groups drive the same 8 leg channels as the gait. */
		if (argc == 3 && os_strcmp(argv[2], "list") == 0) {
			robot_dog_demo_action_list();
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
			return;
		}

		if ((s_motion_cmd != DEMO_MOTION_NONE) ||
		    (s_robotic_arm_cmd != DEMO_ROBOTIC_ARM_NONE)) {
			LOGE("action rejected: stop walking / finish the arm command first\r\n");
			cmd_printf("%s", CLI_CMD_RSP_ERROR);
			return;
		}

		if (argc == 3 && os_strcmp(argv[2], "all") == 0) {
			s_action_cmd = DEMO_ACTION_ALL;
			LOGI("command: action all\r\n");
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
			return;
		}

		if (argc == 3) {
			uint32_t index = os_strtoul(argv[2], NULL, 10);

			if (index < ARRAY_SIZE(s_demo_actions)) {
				s_action_index = (uint8_t)index;
				s_action_cmd = DEMO_ACTION_ONE;
				LOGI("command: action %u\r\n", (unsigned int)index);
				cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
				return;
			}
		}

		cli_dog_print_usage();
		cmd_printf("%s", CLI_CMD_RSP_ERROR);
		return;
	}

	if (os_strcmp(argv[1], "arm") == 0) {
		/* The robotic arm and the gait share one thread and the same PWM
		 * driver, so an arm command issued mid-walk would only fire after the
		 * dog stops. */
		if ((s_motion_cmd != DEMO_MOTION_NONE) && (argc >= 3) &&
		    (os_strcmp(argv[2], "status") != 0)) {
			LOGE("arm command rejected: stop the dog first\r\n");
			cmd_printf("%s", CLI_CMD_RSP_ERROR);
			return;
		}

		if (argc == 3 && os_strcmp(argv[2], "status") == 0) {
			static const char *const names[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM] = {
				"shoulder", "elbow", "gripper"
			};
			uint16_t pulse;
			uint8_t i;

			if (!robot_dog_robotic_arm_is_ready()) {
				LOGI("robotic arm not initialised\r\n");
				cmd_printf("%s", CLI_CMD_RSP_ERROR);
				return;
			}

			/* Commanded pulses only: the servos have no feedback line. */
			for (i = 0; i < ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM; i++) {
				if (robot_dog_robotic_arm_get_pulse(
					    (uint8_t)(ROBOT_DOG_ARM_SERVO_SHOULDER + i),
					    &pulse) == BK_OK)
					LOGI("servo %u (%s): %u us (commanded)\r\n",
					     (unsigned int)(ROBOT_DOG_ARM_SERVO_SHOULDER + i),
					     names[i], (unsigned int)pulse);
			}
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
			return;
		}

		/* dog arm reach: read, capture or set the pose grab/drop reach through.
		 * "save" takes the current shoulder/elbow pulses, so the pose can be
		 * tuned with jog commands and kept until the next reboot. */
		if (argc >= 3 && os_strcmp(argv[2], "reach") == 0) {
			uint16_t shoulder;
			uint16_t elbow;
			bk_err_t ret = BK_OK;

			if (argc == 4 && os_strcmp(argv[3], "save") == 0) {
				ret = robot_dog_robotic_arm_reach_save_current();
			} else if (argc == 5) {
				ret = robot_dog_robotic_arm_reach_set(
					(uint16_t)os_strtoul(argv[3], NULL, 10),
					(uint16_t)os_strtoul(argv[4], NULL, 10));
			} else if (argc != 3) {
				cli_dog_print_usage();
				cmd_printf("%s", CLI_CMD_RSP_ERROR);
				return;
			}

			if (ret != BK_OK) {
				LOGE("reach pose rejected: %d\r\n", ret);
				cmd_printf("%s", CLI_CMD_RSP_ERROR);
				return;
			}

			robot_dog_robotic_arm_reach_get(&shoulder, &elbow);
			LOGI("reach pose: shoulder %u, elbow %u us\r\n",
			     (unsigned int)shoulder, (unsigned int)elbow);
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
			return;
		}

		/* dog arm 9|10 up|down [step_us] and dog arm 11 open | close [pct] */
		if (argc == 4 || argc == 5) {
			uint32_t servo = os_strtoul(argv[2], NULL, 10);
			uint32_t arg = (argc == 5) ? os_strtoul(argv[4], NULL, 10) : 0U;
			uint8_t dir;

			if ((servo < ROBOT_DOG_ARM_SERVO_SHOULDER) ||
			    (servo > ROBOT_DOG_ARM_SERVO_GRIPPER)) {
				cli_dog_print_usage();
				cmd_printf("%s", CLI_CMD_RSP_ERROR);
				return;
			}

			if (servo == ROBOT_DOG_ARM_SERVO_GRIPPER) {
				/* The jaws rest open, so a percentage only makes sense
				 * when closing: 0 = open, 100 = fully closed. */
				if (os_strcmp(argv[3], "open") == 0) {
					dir = 2U;
					arg = 0U;
				} else if (os_strcmp(argv[3], "close") == 0) {
					dir = 3U;
					/* Without a percentage, close all the way. */
					if (argc == 4)
						arg = 100U;
					if (arg > 100U)
						arg = 100U;
				} else {
					dir = 0xFFU;
				}
			} else if ((arg > 500U) ||
				   ((os_strcmp(argv[3], "up") != 0) &&
				    (os_strcmp(argv[3], "down") != 0))) {
				dir = 0xFFU;
			} else {
				dir = (os_strcmp(argv[3], "down") == 0) ? 1U : 0U;
			}

			if (dir == 0xFFU) {
				cli_dog_print_usage();
				cmd_printf("%s", CLI_CMD_RSP_ERROR);
				return;
			}

			s_robotic_arm_servo = (uint8_t)servo;
			s_robotic_arm_dir = dir;
			s_robotic_arm_step_us = (uint16_t)arg;
			if (servo == ROBOT_DOG_ARM_SERVO_GRIPPER)
				s_robotic_arm_close_pct = (uint8_t)arg;
			s_robotic_arm_cmd = DEMO_ROBOTIC_ARM_JOG;
			LOGI("command: arm %u %s %u\r\n", (unsigned int)servo, argv[3],
			     (unsigned int)arg);
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
			return;
		}

		if (argc == 3) {
			static const struct {
				const char *name;
				uint8_t cmd;
			} cmds[] = {
				{"grab",    DEMO_ROBOTIC_ARM_GRAB},
				{"drop",    DEMO_ROBOTIC_ARM_DROP},
				{"init",    DEMO_ROBOTIC_ARM_INIT},
			};
			uint8_t i;

			for (i = 0; i < ARRAY_SIZE(cmds); i++) {
				if (os_strcmp(argv[2], cmds[i].name) == 0) {
					s_robotic_arm_cmd = cmds[i].cmd;
					LOGI("command: arm %s\r\n", cmds[i].name);
					cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
					return;
				}
			}
		}

		cli_dog_print_usage();
		cmd_printf("%s", CLI_CMD_RSP_ERROR);
		return;
	}

	if (os_strcmp(argv[1], "asr") == 0) {
		/* Offline check of the state machine, no microphone needed. */
		if ((argc == 3) && (os_strcmp(argv[2], "state") == 0)) {
			LOGI("asr state: %s\r\n", robot_dog_asr_state_name());
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
			return;
		}

		if ((argc == 3) && (os_strcmp(argv[2], "wake") == 0)) {
			robot_dog_asr_request(1);
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
			return;
		}

		if ((argc == 4) && (os_strcmp(argv[2], "cmd") == 0)) {
			uint32_t label = os_strtoul(argv[3], NULL, 10);

			if ((label < 1U) || (label > 16U)) {
				cli_dog_print_usage();
				cmd_printf("%s", CLI_CMD_RSP_ERROR);
				return;
			}

			robot_dog_asr_request((int)label);
			cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
			return;
		}

		cli_dog_print_usage();
		cmd_printf("%s", CLI_CMD_RSP_ERROR);
		return;
	}

	if ((os_strcmp(argv[1], "stand") == 0) || (os_strcmp(argv[1], "prone") == 0)) {
		bool want_stand = (os_strcmp(argv[1], "stand") == 0);

		if ((s_motion_cmd != DEMO_MOTION_NONE) ||
		    (s_action_cmd != DEMO_ACTION_NONE) ||
		    (s_robotic_arm_cmd != DEMO_ROBOTIC_ARM_NONE)) {
			LOGE("pose rejected: stop walking / finish the running command first\r\n");
			cmd_printf("%s", CLI_CMD_RSP_ERROR);
			return;
		}

		s_pose_cmd = want_stand ? DEMO_POSE_STAND : DEMO_POSE_PRONE;
		LOGI("command: %s\r\n", want_stand ? "stand" : "prone");
		cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
		return;
	}

	if (os_strcmp(argv[1], "forward") == 0) {
		if (robot_dog_gait_is_prone()) {
			LOGE("dog is prone, run 'dog stand' first\r\n");
			cmd_printf("%s", CLI_CMD_RSP_ERROR);
			return;
		}

		s_motion_cmd = DEMO_MOTION_FORWARD;
		LOGI("command: forward\r\n");
		cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
		return;
	}

	if (os_strcmp(argv[1], "backward") == 0) {
		if (robot_dog_gait_is_prone()) {
			LOGE("dog is prone, run 'dog stand' first\r\n");
			cmd_printf("%s", CLI_CMD_RSP_ERROR);
			return;
		}

		s_motion_cmd = DEMO_MOTION_BACKWARD;
		LOGI("command: backward\r\n");
		cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
		return;
	}

	if (os_strcmp(argv[1], "stop") == 0) {
		s_motion_cmd = DEMO_MOTION_NONE;
		LOGI("command: stop\r\n");
		cmd_printf("%s", CLI_CMD_RSP_SUCCEED);
		return;
	}

	cli_dog_print_usage();
	cmd_printf("%s", CLI_CMD_RSP_ERROR);
}

static bk_err_t robot_dog_demo_cli_init(void)
{
	static const struct cli_command s_dog_commands[] = {
		{"dog", "dog sonar on|off | cam on|off | voice on|off|status | asr wake|state|cmd | stand|prone | forward | backward | stop | arm ...", cli_dog_cmd},
	};

	return (cli_register_commands(s_dog_commands, ARRAY_SIZE(s_dog_commands)) == 0) ?
	       BK_OK : BK_FAIL;
}

void robot_dog_demo_start(void)
{
	bk_err_t ret;

	ret = robot_dog_demo_cli_init();
	if (ret != BK_OK)
		LOGE("register dog cli failed: %d\r\n", ret);

	dog_voice_init();
	robot_dog_asr_init();
	/* The sonar module lights both RGB LEDs blue as soon as it is powered, so
	 * put them out here instead of waiting for "dog sonar on". A missing module
	 * only skips this; the sonar thread retries when the demo is enabled. */
	if (robot_dog_sonar_init() == BK_OK && !s_sonar_led_enabled)
		robot_dog_sonar_set_led_rgb(ROBOT_DOG_SONAR_LED_ALL, 0, 0, 0);

	ret = rtos_create_thread(NULL, BEKEN_DEFAULT_WORKER_PRIORITY, "dog_sonar",
				 (beken_thread_function_t)robot_dog_demo_sonar_entry,
				 DEMO_SONAR_THREAD_STACK, NULL);
	if (ret != kNoErr)
		LOGE("create sonar thread failed: %d\r\n", ret);

	ret = rtos_create_thread(NULL, BEKEN_DEFAULT_WORKER_PRIORITY, "robot_dog",
				 (beken_thread_function_t)robot_dog_demo_entry,
				 DEMO_DOG_THREAD_STACK, NULL);
	if (ret != kNoErr)
		LOGE("create demo thread failed: %d\r\n", ret);
}
