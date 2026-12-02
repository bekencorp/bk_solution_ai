/**
 * @file robot_dog_robotic_arm.c
 * @brief Open-loop 3-DOF metal robotic arm: per-joint jog, grip and pick/drop.
 */

#include <common/bk_include.h>
#include <os/os.h>
#include "robot_dog_robotic_arm.h"

#define TAG "robotic_arm"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

/* One interpolation step per 20ms servo frame, same as the gait. */
#define ARM_RAMP_TICK_MS   20U
/* Duration of a single jog command. */
#define ARM_JOG_MS         400U
/* Idle time so the previous move has visually settled. */
#define ARM_SETTLE_MS      200U
/* Extra settle after a reach: the ramp ends when the last pulse is written, but
 * the links still need time to catch up, so the jaws are not allowed to close
 * (or open) before the arm is really at the pick/place pose. */
#define ARM_REACH_SETTLE_MS 600U
/* Slow close, so the jaws stall gently on the object instead of squeezing. */
#define ARM_GRIP_MS        2000U
#define ARM_OPEN_MS        800U
/* Closing is slower than opening so the jaws do not slam shut. */
#define ARM_CLOSE_MS       1600U
#define ARM_REACH_MS       1000U

/* Per-joint range, in pulse width.
 *
 *   shoulder 500 horizontal (lowest), up to 2500 lifted up
 *   elbow    500 extended forward,   up to 2500 folded up
 *   gripper 1000 wide open,          1500 fully closed
 *
 * Shoulder and elbow keep the whole 500~2500us range as headroom; tighten the
 * two caps once the real end stops are measured.
 *
 * dir is the pulse direction of the physical "down" jog:
 *   +1 larger pulse = down, -1 larger pulse = up.
 * Both links are mounted mirrored, so a larger pulse raises them.
 */
typedef struct {
	const char *name;
	uint16_t min_us;
	uint16_t max_us;
	uint16_t step_us;
	int8_t dir;
} arm_joint_t;

static const arm_joint_t s_joints[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM] = {
	{"shoulder", 500,  2500, 100, -1},
	{"elbow",    500,  2500, 100, -1},
	{"gripper", 1000,  1500,  50, -1},
};

/* Grip limit used by grab(): 45% of the 1000~1500us closing travel. The jaws
 * stop here, stalling on the object instead of crushing it. */
#define ARM_GRIP_LIMIT_US 1225U

/* Initial (power-on) pose: shoulder link horizontal, forearm extended forward,
 * jaws closed. grab() and drop() start and end here. */
static const uint16_t s_initial_pose[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM] = {500, 500, 1500};

/* Pick/place pose: the upper arm lifts and the forearm folds down so the jaws
 * point at an object in front of the dog. Power-on defaults; jog the arm and
 * run "dog arm reach save" to change them at runtime. */
#define ARM_REACH_SHOULDER_US 2400U
#define ARM_REACH_ELBOW_US    1700U

static volatile uint16_t s_reach_shoulder_us = ARM_REACH_SHOULDER_US;
static volatile uint16_t s_reach_elbow_us = ARM_REACH_ELBOW_US;

/* Map a servo number (9..11) to its table index, -1 when out of range. */
static int arm_joint_index(uint8_t servo)
{
	if (servo < ROBOT_DOG_ARM_SERVO_SHOULDER ||
	    servo > ROBOT_DOG_ARM_SERVO_GRIPPER)
		return -1;

	return (int)(servo - ROBOT_DOG_ARM_SERVO_SHOULDER);
}

static uint16_t arm_clamp(int idx, int32_t pulse_us)
{
	if (pulse_us < (int32_t)s_joints[idx].min_us)
		return s_joints[idx].min_us;
	if (pulse_us > (int32_t)s_joints[idx].max_us)
		return s_joints[idx].max_us;

	return (uint16_t)pulse_us;
}

bk_err_t robot_dog_robotic_arm_init(void)
{
	robot_dog_servo_cfg_t cfg[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM];
	bk_err_t ret;

	if (robot_dog_robotic_arm_servo_is_ready())
		return BK_OK;

	robot_dog_robotic_arm_servo_default_config(cfg);

	/* The servos have no feedback, so the arm is assumed to be parked at the
	 * initial pose and the first ramp starts from there. */
	ret = robot_dog_robotic_arm_servo_init(cfg, s_initial_pose);
	if (ret != BK_OK) {
		LOGE("servo init failed: %d\r\n", ret);
		return ret;
	}

	LOGI("init ok, assumed power-on pose: %s %u, %s %u, %s %u us (no feedback)\r\n",
	     s_joints[0].name, s_initial_pose[0], s_joints[1].name, s_initial_pose[1],
	     s_joints[2].name, s_initial_pose[2]);

	return BK_OK;
}

bool robot_dog_robotic_arm_is_ready(void)
{
	return robot_dog_robotic_arm_servo_is_ready();
}

bk_err_t robot_dog_robotic_arm_get_pulse(uint8_t servo, uint16_t *pulse_us)
{
	int idx = arm_joint_index(servo);

	if ((idx < 0) || (pulse_us == NULL))
		return BK_ERR_PARAM;

	return robot_dog_robotic_arm_servo_get_pulse_us((uint8_t)idx, pulse_us);
}

void robot_dog_robotic_arm_reach_get(uint16_t *shoulder_us, uint16_t *elbow_us)
{
	if (shoulder_us != NULL)
		*shoulder_us = s_reach_shoulder_us;
	if (elbow_us != NULL)
		*elbow_us = s_reach_elbow_us;
}

bk_err_t robot_dog_robotic_arm_reach_set(uint16_t shoulder_us, uint16_t elbow_us)
{
	if ((shoulder_us < s_joints[0].min_us) || (shoulder_us > s_joints[0].max_us) ||
	    (elbow_us < s_joints[1].min_us) || (elbow_us > s_joints[1].max_us))
		return BK_ERR_PARAM;

	s_reach_shoulder_us = shoulder_us;
	s_reach_elbow_us = elbow_us;

	LOGI("reach pose set: shoulder %u, elbow %u us\r\n",
	     (unsigned int)shoulder_us, (unsigned int)elbow_us);

	return BK_OK;
}

bk_err_t robot_dog_robotic_arm_reach_save_current(void)
{
	uint16_t shoulder;
	uint16_t elbow;
	bk_err_t ret;

	ret = robot_dog_robotic_arm_get_pulse(ROBOT_DOG_ARM_SERVO_SHOULDER, &shoulder);
	if (ret != BK_OK)
		return ret;
	ret = robot_dog_robotic_arm_get_pulse(ROBOT_DOG_ARM_SERVO_ELBOW, &elbow);
	if (ret != BK_OK)
		return ret;

	return robot_dog_robotic_arm_reach_set(shoulder, elbow);
}

/* Ramp every joint to target[], each over its own duration. A channel is only
 * written when its pulse changes, so a one-joint command cannot drag the other
 * joints to a stale value. force_start writes every channel on the first tick,
 * which is how the boot pose gets output when the assumed pose equals it. */
static bk_err_t arm_move_pose(const uint16_t target[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM],
			      const uint32_t duration_ms[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM],
			      bool force_start)
{
	uint16_t start[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM];
	uint16_t pulse[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM];
	uint16_t written[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM];
	uint32_t steps[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM];
	uint32_t max_steps = 1U;
	uint32_t n;
	uint8_t i;
	bk_err_t ret;

	if (!robot_dog_robotic_arm_servo_is_ready())
		return BK_ERR_PWM_CHAN_NOT_INIT;

	for (i = 0; i < ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM; i++) {
		ret = robot_dog_robotic_arm_servo_get_pulse_us(i, &start[i]);
		if (ret != BK_OK)
			return ret;

		written[i] = start[i];
		steps[i] = duration_ms[i] / ARM_RAMP_TICK_MS;
		if (steps[i] == 0U)
			steps[i] = 1U;
		if (steps[i] > max_steps)
			max_steps = steps[i];
	}

	/* Nothing to ramp when every target already matches the current pose, so
	 * a grab/drop step is not padded with a full duration of no-op ticks. */
	if (!force_start) {
		bool same = true;

		for (i = 0; i < ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM; i++) {
			if (target[i] != start[i]) {
				same = false;
				break;
			}
		}
		if (same)
			return BK_OK;
	}

	for (n = 1U; n <= max_steps; n++) {
		for (i = 0; i < ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM; i++) {
			int32_t delta = (int32_t)target[i] - (int32_t)start[i];

			if (n >= steps[i])
				pulse[i] = target[i];
			else
				pulse[i] = (uint16_t)((int32_t)start[i] +
						      (delta * (int32_t)n) / (int32_t)steps[i]);
		}

		for (i = 0; i < ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM; i++) {
			if ((pulse[i] == written[i]) && !(force_start && (n == 1U)))
				continue;

			ret = robot_dog_robotic_arm_servo_set_pulse_us(i, pulse[i]);
			if (ret != BK_OK)
				return ret;
			written[i] = pulse[i];
		}

		if (n < max_steps)
			rtos_delay_milliseconds(ARM_RAMP_TICK_MS);
	}

	return BK_OK;
}

bk_err_t robot_dog_robotic_arm_move(uint8_t servo, uint16_t pulse_us,
				    uint32_t duration_ms)
{
	uint16_t target[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM];
	uint32_t duration[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM] = {0};
	int idx = arm_joint_index(servo);
	uint8_t i;
	bk_err_t ret;

	if (idx < 0)
		return BK_ERR_PARAM;
	if (!robot_dog_robotic_arm_servo_is_ready())
		return BK_ERR_PWM_CHAN_NOT_INIT;

	/* The other two joints hold their current pulse (duration 0). */
	for (i = 0; i < ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM; i++) {
		ret = robot_dog_robotic_arm_servo_get_pulse_us(i, &target[i]);
		if (ret != BK_OK)
			return ret;
	}

	target[idx] = arm_clamp(idx, pulse_us);
	duration[idx] = duration_ms;

	return arm_move_pose(target, duration, false);
}

/* Ramp the two links and the jaws to the given pulses in one coordinated
 * motion, so a reach and a jaw move look like a single action. */
static bk_err_t arm_move_links_and_jaw(uint16_t shoulder_us, uint16_t elbow_us,
				       uint16_t gripper_us, uint32_t duration_ms)
{
	uint16_t target[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM];
	uint32_t duration[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM] = {0};
	uint8_t i;
	bk_err_t ret;

	for (i = 0; i < ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM; i++) {
		ret = robot_dog_robotic_arm_servo_get_pulse_us(i, &target[i]);
		if (ret != BK_OK)
			return ret;
	}

	target[0] = arm_clamp(0, shoulder_us);
	target[1] = arm_clamp(1, elbow_us);
	target[2] = arm_clamp(2, gripper_us);
	duration[0] = duration_ms;
	duration[1] = duration_ms;
	duration[2] = duration_ms;

	return arm_move_pose(target, duration, false);
}

/* Move the two links, leaving the jaws where they are. */
static bk_err_t arm_move_links(uint16_t shoulder_us, uint16_t elbow_us,
			       uint32_t duration_ms)
{
	uint16_t gripper;
	bk_err_t ret;

	ret = robot_dog_robotic_arm_servo_get_pulse_us(2, &gripper);
	if (ret != BK_OK)
		return ret;

	return arm_move_links_and_jaw(shoulder_us, elbow_us, gripper, duration_ms);
}

bk_err_t robot_dog_robotic_arm_jog(uint8_t servo, bool down, uint16_t step_us)
{
	int idx = arm_joint_index(servo);
	uint16_t current;
	int32_t target;
	int32_t delta;
	bk_err_t ret;

	/* The jaws are positioned by percentage, see gripper_set_closed(). */
	if ((idx < 0) || (idx == 2))
		return BK_ERR_PARAM;

	if (step_us == 0U)
		step_us = s_joints[idx].step_us;

	ret = robot_dog_robotic_arm_get_pulse(servo, &current);
	if (ret != BK_OK)
		return ret;

	/* dir maps "down" to whichever pulse direction that joint uses. */
	delta = (int32_t)step_us * (int32_t)s_joints[idx].dir;
	if (!down)
		delta = -delta;

	target = arm_clamp(idx, (int32_t)current + delta);

	LOGI("jog %s %s: %u -> %d us\r\n", s_joints[idx].name,
	     down ? "down" : "up", current, (int)target);

	return robot_dog_robotic_arm_move(servo, (uint16_t)target, ARM_JOG_MS);
}

/* The jaws are wired the other way round: the small pulse opens them, so the
 * closing percentage counts up from the open end. */
bk_err_t robot_dog_robotic_arm_gripper_set_closed(uint8_t percent)
{
	uint16_t closed_us = s_joints[2].max_us;
	uint16_t open_us = s_joints[2].min_us;
	uint32_t duration_ms = (percent == 0U) ? ARM_OPEN_MS : ARM_CLOSE_MS;
	uint16_t pulse;

	if (percent > 100U)
		percent = 100U;

	pulse = (uint16_t)(open_us +
			   ((uint32_t)(closed_us - open_us) * percent) / 100U);

	LOGI("gripper close %u%%: %u us over %u ms\r\n", (unsigned int)percent,
	     (unsigned int)pulse, (unsigned int)duration_ms);

	return robot_dog_robotic_arm_move(ROBOT_DOG_ARM_SERVO_GRIPPER, pulse, duration_ms);
}

bk_err_t robot_dog_robotic_arm_gripper_open(void)
{
	return robot_dog_robotic_arm_gripper_set_closed(0U);
}

bk_err_t robot_dog_robotic_arm_gripper_grip(void)
{
	return robot_dog_robotic_arm_move(ROBOT_DOG_ARM_SERVO_GRIPPER,
					  ARM_GRIP_LIMIT_US, ARM_GRIP_MS);
}

bk_err_t robot_dog_robotic_arm_initial_pose(uint32_t duration_ms)
{
	uint32_t duration[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM];

	duration[0] = duration_ms;
	duration[1] = duration_ms;
	duration[2] = duration_ms;

	/* Force the first write so the boot pose is actually output even when the
	 * assumed power-on pose already equals it. */
	return arm_move_pose(s_initial_pose, duration, true);
}

bk_err_t robot_dog_robotic_arm_grab(void)
{
	bk_err_t ret;

	if (!robot_dog_robotic_arm_servo_is_ready())
		return BK_ERR_PWM_CHAN_NOT_INIT;

	/* 1. reach and open: the upper arm and the forearm extend while the jaws
	 * open, so there is no separate jaw move before the approach. */
	ret = arm_move_links_and_jaw(s_reach_shoulder_us, s_reach_elbow_us,
				     s_joints[2].min_us, ARM_REACH_MS);
	if (ret != BK_OK)
		return ret;
	/* Wait for the links to arrive before the jaws close. */
	rtos_delay_milliseconds(ARM_REACH_SETTLE_MS);

	/* 2. close slowly up to the grip limit, never past it. */
	ret = robot_dog_robotic_arm_gripper_grip();
	if (ret != BK_OK)
		return ret;
	rtos_delay_milliseconds(ARM_SETTLE_MS);

	/* 3. carry the object back to the initial pose; the jaws stay at the grip
	 * limit so the object is still held when the move ends. */
	ret = arm_move_links(s_initial_pose[0], s_initial_pose[1], ARM_REACH_MS);
	if (ret != BK_OK)
		return ret;

	LOGI("grab done, jaws holding at %u us\r\n", (unsigned int)ARM_GRIP_LIMIT_US);

	return BK_OK;
}

bk_err_t robot_dog_robotic_arm_drop(void)
{
	uint16_t shoulder;
	uint16_t elbow;
	uint16_t mid_shoulder;
	uint16_t mid_elbow;
	bk_err_t ret;

	if (!robot_dog_robotic_arm_servo_is_ready())
		return BK_ERR_PWM_CHAN_NOT_INIT;

	/* 1. carry the object out to the place pose with the jaws still closed, so
	 * it is not released until the arm has arrived. */
	ret = arm_move_links(s_reach_shoulder_us, s_reach_elbow_us, ARM_REACH_MS);
	if (ret != BK_OK)
		return ret;
	/* Wait for the links to arrive before the jaws open. */
	rtos_delay_milliseconds(ARM_REACH_SETTLE_MS);

	/* 2. open the jaws fully on arrival and leave them open. */
	ret = robot_dog_robotic_arm_gripper_open();
	if (ret != BK_OK)
		return ret;
	rtos_delay_milliseconds(ARM_SETTLE_MS);

	/* 3. start back with the jaws still open, up to half of the return. */
	ret = robot_dog_robotic_arm_get_pulse(ROBOT_DOG_ARM_SERVO_SHOULDER, &shoulder);
	if (ret != BK_OK)
		return ret;
	ret = robot_dog_robotic_arm_get_pulse(ROBOT_DOG_ARM_SERVO_ELBOW, &elbow);
	if (ret != BK_OK)
		return ret;

	mid_shoulder = (uint16_t)(((uint32_t)shoulder + s_initial_pose[0]) / 2U);
	mid_elbow = (uint16_t)(((uint32_t)elbow + s_initial_pose[1]) / 2U);

	ret = arm_move_links(mid_shoulder, mid_elbow, ARM_REACH_MS / 2U);
	if (ret != BK_OK)
		return ret;

	/* 4. finish the return while the jaws close back to the initial pulse, so
	 * both arrive together. */
	ret = arm_move_links_and_jaw(s_initial_pose[0], s_initial_pose[1],
				     s_initial_pose[2], ARM_REACH_MS / 2U);
	if (ret != BK_OK)
		return ret;

	LOGI("drop done\r\n");

	return BK_OK;
}
