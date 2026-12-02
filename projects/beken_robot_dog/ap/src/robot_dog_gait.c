/**
 * @file robot_dog_gait.c
 * @brief Power-on pose transition and trot gait.
 */

#include <common/bk_include.h>
#include <os/os.h>
#include "robot_dog_gait.h"
#include "robot_dog_servo.h"
#include "robot_dog_kinematics.h"

#define TAG "robot_gait"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

/* Power-on pose. It matches the pose the robot rests in when powered off, so
 * the first frame does not snap the legs. Order: FL, RL, FR, RR
 * (thigh/shin each). */
static const uint16_t s_power_on_pose[ROBOT_DOG_SERVO_NUM] = {
	2000, 2000,   /* FL */
	2000, 2000,   /* RL */
	1000, 1000,   /* FR */
	1000, 1000,   /* RR */
};

#define ROBOT_DOG_RAMP_TICK_MS  20U     /* matches the 50Hz servo frame rate */
#define ROBOT_DOG_STAND_RAMP_MS 3000U
#define ROBOT_DOG_PRONE_RAMP_MS 1500U

/* Return-to-stand ramp duration: 300ms base plus 1ms per 2us of joint delta,
 * capped at 900ms. Small seams (~60us) still take 300ms, while large poses
 * such as sitting (~600us) take about 600ms, so the return does not snap. */
#define ROBOT_DOG_RETURN_MIN_MS 300U
#define ROBOT_DOG_RETURN_MAX_MS 900U
#define ROBOT_DOG_RETURN_US_PER_MS 2U

static uint16_t s_stand_pulse[ROBOT_DOG_SERVO_NUM];
static bool s_ready;
static bool s_prone;

/* Linearly interpolate all 8 pulse widths towards the target pose. */
static void ramp_to_pulses(const uint16_t target[ROBOT_DOG_SERVO_NUM],
			   uint32_t duration_ms)
{
	uint16_t start[ROBOT_DOG_SERVO_NUM];
	uint16_t pulse[ROBOT_DOG_SERVO_NUM];
	uint32_t steps = duration_ms / ROBOT_DOG_RAMP_TICK_MS;
	uint32_t n;
	uint8_t i;

	if (steps == 0U)
		steps = 1U;

	for (i = 0; i < ROBOT_DOG_SERVO_NUM; i++)
		robot_dog_servo_get_pulse_us(i, &start[i]);

	for (n = 1U; n <= steps; n++) {
		for (i = 0; i < ROBOT_DOG_SERVO_NUM; i++) {
			int32_t delta = (int32_t)target[i] - (int32_t)start[i];

			pulse[i] = (uint16_t)((int32_t)start[i] +
					      (delta * (int32_t)n) / (int32_t)steps);
		}

		robot_dog_servo_set_pulse_all(pulse);
		rtos_delay_milliseconds(ROBOT_DOG_RAMP_TICK_MS);
	}
}

bk_err_t robot_dog_gait_init(void)
{
	robot_dog_servo_cfg_t cfg[ROBOT_DOG_SERVO_NUM];
	bk_err_t ret;

	robot_dog_servo_default_config(cfg);
	robot_dog_kin_stand_pulses(s_stand_pulse);

	/* Configure the PWM channels only; output starts on the first write. */
	ret = robot_dog_servo_init(cfg, s_power_on_pose);
	if (ret != BK_OK) {
		LOGE("servo init failed: %d\r\n", ret);
		return ret;
	}

	s_ready = true;

	LOGI("power-on pose pulse: %u/%u %u/%u %u/%u %u/%u\r\n",
	     s_power_on_pose[0], s_power_on_pose[1], s_power_on_pose[2], s_power_on_pose[3],
	     s_power_on_pose[4], s_power_on_pose[5], s_power_on_pose[6], s_power_on_pose[7]);

	/* Keep the signal idle for 1s, then start output at the resting pose.
	 * The dog stays prone until a wake word triggers robot_dog_gait_stand_up(). */
	rtos_delay_milliseconds(1000);

	ret = robot_dog_servo_start_output();
	if (ret != BK_OK)
		LOGE("servo start failed: %d\r\n", ret);

	s_prone = true;
	LOGI("boot pose: prone, waiting for the wake word\r\n");

	return BK_OK;
}

void robot_dog_gait_stand(void)
{
	if (!s_ready)
		return;

	s_prone = false;
	robot_dog_servo_set_pulse_all(s_stand_pulse);
}

void robot_dog_gait_prone(void)
{
	if (!s_ready)
		return;

	ramp_to_pulses(s_power_on_pose, ROBOT_DOG_PRONE_RAMP_MS);
	s_prone = true;
}

void robot_dog_gait_stand_up(void)
{
	if (!s_ready)
		return;

	ramp_to_pulses(s_stand_pulse, ROBOT_DOG_STAND_RAMP_MS);
	s_prone = false;
}

bool robot_dog_gait_is_prone(void)
{
	return s_prone;
}

void robot_dog_gait_move_to(const uint16_t target[ROBOT_DOG_SERVO_NUM],
			    uint32_t duration_ms)
{
	if (!s_ready || (target == NULL))
		return;

	ramp_to_pulses(target, duration_ms);
}

void robot_dog_gait_return_to_stand(void)
{
	uint16_t pulse = 0U;
	uint32_t max_delta = 0U;
	uint32_t duration_ms;
	uint32_t delta;
	uint8_t i;

	if (!s_ready)
		return;

	for (i = 0; i < ROBOT_DOG_SERVO_NUM; i++) {
		robot_dog_servo_get_pulse_us(i, &pulse);
		delta = (pulse > s_stand_pulse[i]) ?
			(uint32_t)(pulse - s_stand_pulse[i]) :
			(uint32_t)(s_stand_pulse[i] - pulse);
		if (delta > max_delta)
			max_delta = delta;
	}

	duration_ms = ROBOT_DOG_RETURN_MIN_MS + max_delta / ROBOT_DOG_RETURN_US_PER_MS;
	if (duration_ms > ROBOT_DOG_RETURN_MAX_MS)
		duration_ms = ROBOT_DOG_RETURN_MAX_MS;

	ramp_to_pulses(s_stand_pulse, duration_ms);
	s_prone = false;
}

void robot_dog_gait_walk(float stride_mm, float lift_mm,
			 bool (*should_stop)(void))
{
	uint16_t pulse[ROBOT_DOG_SERVO_NUM];
	float phase = 0.0f;
	uint32_t elapsed = 0U;
	/* Forward and backward use separate periods/duties, selected by the same
	 * sign of stride_mm in both this function and robot_dog_kin_trot(). */
	float period_ms = (stride_mm < 0.0f) ?
			  (float)ROBOT_DOG_GAIT_BACK_PERIOD_MS :
			  (float)ROBOT_DOG_GAIT_PERIOD_MS;

	if (!s_ready)
		return;

	for (;;) {
		/* Fade stride and lift in over 300ms to avoid a first-frame jump. */
		float amp = 1.0f;

		if ((should_stop != NULL) && should_stop())
			break;

		if (elapsed < ROBOT_DOG_GAIT_RAMP_MS)
			amp = (float)elapsed / (float)ROBOT_DOG_GAIT_RAMP_MS;

		robot_dog_kin_trot(phase, stride_mm * amp, lift_mm * amp, pulse);
		robot_dog_servo_set_pulse_all(pulse);

		phase += (float)ROBOT_DOG_GAIT_TICK_MS / period_ms;
		if (phase >= 1.0f)
			phase -= 1.0f;

		elapsed += ROBOT_DOG_GAIT_TICK_MS;
		rtos_delay_milliseconds(ROBOT_DOG_GAIT_TICK_MS);
	}

	/* Return to the standing pose instead of stopping mid-cycle. */
	ramp_to_pulses(s_stand_pulse, 300U);
	s_prone = false;
}
