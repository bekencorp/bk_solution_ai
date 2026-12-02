/**
 * @file robot_dog_servo.c
 * @brief 8-channel servo driver on top of the BK7259 PWM driver.
 */

#include <common/bk_include.h>
#include <os/os.h>
#include "gpio_driver.h"
#include <driver/gpio.h>
#include "robot_dog_servo.h"

#define TAG "robot_servo"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

typedef struct {
	bool inited;
	bool started;             /* PWM output already started */
	uint16_t pulse_us;        /* last requested pulse, before offset */
	uint16_t actual_pulse_us; /* pulse actually written to the PWM */
	robot_dog_servo_cfg_t cfg;
} servo_chan_t;

static const pwm_chan_t s_pwm_chan[ROBOT_DOG_SERVO_NUM] = {
	PWM_ID_0, PWM_ID_1, PWM_ID_2, PWM_ID_3,
	PWM_ID_4, PWM_ID_5, PWM_ID_6, PWM_ID_7,
};

static const gpio_id_t s_gpio[ROBOT_DOG_SERVO_NUM] = {
	GPIO_22, GPIO_23, GPIO_24, GPIO_25,
	GPIO_26, GPIO_27, GPIO_29, GPIO_30,
};

static const gpio_dev_t s_gpio_dev[ROBOT_DOG_SERVO_NUM] = {
	GPIO_DEV_PWM0, GPIO_DEV_PWM1, GPIO_DEV_PWM2, GPIO_DEV_PWM3,
	GPIO_DEV_PWM4, GPIO_DEV_PWM5, GPIO_DEV_PWM6, GPIO_DEV_PWM7,
};

static servo_chan_t s_chan[ROBOT_DOG_SERVO_NUM];
static bool s_inited;

/* ---- metal robotic arm: 3 extra channels on PWM8~PWM10 / GPIO_2~GPIO_4 -- */
static const pwm_chan_t s_robotic_arm_pwm_chan[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM] = {
	PWM_ID_8, PWM_ID_9, PWM_ID_10,
};

static const gpio_id_t s_robotic_arm_gpio[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM] = {
	GPIO_2, GPIO_3, GPIO_4,
};

static const gpio_dev_t s_robotic_arm_gpio_dev[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM] = {
	GPIO_DEV_PWM8, GPIO_DEV_PWM9, GPIO_DEV_PWM10,
};

static servo_chan_t s_robotic_arm_chan[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM];
static bool s_robotic_arm_inited;

/* Shoulder / elbow / gripper. The arm has no locomotion limits, so the whole
 * 500~2500us servo range is allowed; the sequence tables in
 * robot_dog_robotic_arm.c stay inside it. */
static const robot_dog_servo_cfg_t s_robotic_arm_default_cfg[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM] = {
	{500, 2500, 1500, 0, false},  /* shoulder */
	{500, 2500, 1500, 0, false},  /* elbow */
	{500, 2500, 1500, 0, false},  /* gripper */
};

/* Per-joint limits and standing pulses.
 * The shin upper limit is widened from 1900 to 2000 (1100 -> 1000 on the
 * mirrored right side): the power-on lying pose itself is 2000/1000, and 1900
 * would clip folded poses such as go_prone and leave the legs longer than
 * intended. Thigh limits are unchanged. */
static const robot_dog_servo_cfg_t s_default_cfg[ROBOT_DOG_SERVO_NUM] = {
	/* left front  thigh/shin */ {500, 2300, 2127, 0, false},
	/*                                    */ {900, 2000, 1619, 0, false},
	/* left rear   thigh/shin */ {500, 2300, 2196, 0, false},
	/*                                    */ {900, 2000, 1602, 0, false},
	/* right front thigh/shin */ {700, 2500, 873,  0, false},
	/*                                    */ {1000, 2100, 1381, 0, false},
	/* right rear  thigh/shin */ {700, 2500, 804,  0, false},
	/*                                    */ {1000, 2100, 1398, 0, false},
};

/* Per-channel trim in us, all zero by default. Left and right legs are driven
 * as 3000 - pulse, so a mounting-angle error on one servo shows up in
 * two-leg-support actions (scrape_a_bow / boxing) as one side loaded and the
 * other shin hanging short. Tune here in 10us steps on the real robot:
 * right rear shin hanging -> increase [7] (pulse 1000 is fully folded, larger
 * values extend it).
 * [7] is set to +20us because the right rear shin came up short in
 * scrape_a_bow / boxing. */
static const int16_t s_trim_us[ROBOT_DOG_SERVO_NUM] = {
	0, 0,   /* FL thigh/shin */
	0, 0,   /* RL thigh/shin */
	0, 0,   /* FR thigh/shin */
	0, 20,  /* RR thigh/shin: right rear shin +20us for the mounting angle */
};

static uint32_t servo_pulse_us_to_duty(uint16_t pulse_us)
{
	return (uint32_t)(((uint64_t)ROBOT_DOG_SERVO_COUNTER * pulse_us) / 1000000ULL);
}

static uint16_t servo_clamp_pulse(const robot_dog_servo_cfg_t *cfg, uint16_t pulse_us)
{
	if (pulse_us < cfg->min_pulse_us)
		return cfg->min_pulse_us;
	if (pulse_us > cfg->max_pulse_us)
		return cfg->max_pulse_us;
	return pulse_us;
}

static bk_err_t servo_chan_write(servo_chan_t *ch, pwm_chan_t pwm_chan,
				 uint16_t pulse_us, uint16_t *actual_us, bool clamp)
{
	pwm_period_duty_config_t pwm_cfg = {0};
	int32_t actual;
	bk_err_t ret;

	if (clamp)
		pulse_us = servo_clamp_pulse(&ch->cfg, pulse_us);

	actual = (int32_t)pulse_us + ch->cfg.offset_us;
	if (actual < (int32_t)ROBOT_DOG_SERVO_PULSE_MIN_US)
		actual = ROBOT_DOG_SERVO_PULSE_MIN_US;
	if (actual > (int32_t)ROBOT_DOG_SERVO_PULSE_MAX_US)
		actual = ROBOT_DOG_SERVO_PULSE_MAX_US;

	pwm_cfg.period_cycle = ROBOT_DOG_SERVO_PERIOD;
	pwm_cfg.duty_cycle = servo_pulse_us_to_duty((uint16_t)actual);
	pwm_cfg.psc = ROBOT_DOG_SERVO_PSC;

	ret = bk_pwm_set_period_duty(pwm_chan, &pwm_cfg);
	if (ret == BK_OK) {
		ch->pulse_us = pulse_us;
		ch->actual_pulse_us = (uint16_t)actual;
		if (actual_us != NULL)
			*actual_us = (uint16_t)actual;

		/* Start the channel on the first write so power-on stays silent. */
		if (!ch->started) {
			ret = bk_pwm_start(pwm_chan);
			if (ret != BK_OK)
				return ret;
			ch->started = true;
		}
	}

	return ret;
}

static bk_err_t servo_write_pulse_us(uint8_t idx, uint16_t pulse_us, uint16_t *actual_us,
				     bool clamp)
{
	return servo_chan_write(&s_chan[idx], s_pwm_chan[idx], pulse_us, actual_us, clamp);
}

static void servo_map_pad(gpio_id_t pad, gpio_dev_t dev)
{
	gpio_dev_unmap(pad);
	gpio_dev_map(pad, dev);
	bk_gpio_pull_down(pad);
}

static void servo_map_gpio(uint8_t idx)
{
	servo_map_pad(s_gpio[idx], s_gpio_dev[idx]);
}

static void servo_release_pad(gpio_id_t pad)
{
	/* An unmapped pad floats, so keep it driven low. */
	gpio_dev_unmap(pad);
	bk_gpio_enable_output(pad);
	bk_gpio_set_output_low(pad);
	bk_gpio_pull_down(pad);
}

static void servo_release_gpio(uint8_t idx)
{
	servo_release_pad(s_gpio[idx]);
}

void robot_dog_servo_default_config(robot_dog_servo_cfg_t cfg[ROBOT_DOG_SERVO_NUM])
{
	uint8_t i;

	for (i = 0; i < ROBOT_DOG_SERVO_NUM; i++) {
		cfg[i] = s_default_cfg[i];
		cfg[i].offset_us = s_trim_us[i];
	}
}

bk_err_t robot_dog_servo_init(const robot_dog_servo_cfg_t *cfg,
			      const uint16_t start_pulse_us[ROBOT_DOG_SERVO_NUM])
{
	pwm_init_config_t pwm_cfg = {0};
	uint8_t i;
	bk_err_t ret;

	if (s_inited)
		return BK_OK;

	for (i = 0; i < ROBOT_DOG_SERVO_NUM; i++) {
		const robot_dog_servo_cfg_t *c = (cfg != NULL) ? &cfg[i] : &s_default_cfg[i];

		if ((c->min_pulse_us >= c->max_pulse_us) ||
		    (c->max_pulse_us > ROBOT_DOG_SERVO_PULSE_MAX_US) ||
		    (c->min_pulse_us < ROBOT_DOG_SERVO_PULSE_MIN_US)) {
			LOGE("invalid cfg[%d]: pulse[%u,%u]us\r\n",
			     i, c->min_pulse_us, c->max_pulse_us);
			return BK_ERR_PARAM;
		}

		s_chan[i].cfg = *c;
		/* Only record the start pulse here. It is limited to the absolute
		 * servo range, not to the per-joint walking limits, because the
		 * official power-on pose exceeds them. */
		s_chan[i].pulse_us = (start_pulse_us != NULL) ? start_pulse_us[i]
							   : ROBOT_DOG_SERVO_NEUTRAL_US;
		if (s_chan[i].pulse_us < ROBOT_DOG_SERVO_PULSE_MIN_US)
			s_chan[i].pulse_us = ROBOT_DOG_SERVO_PULSE_MIN_US;
		if (s_chan[i].pulse_us > ROBOT_DOG_SERVO_PULSE_MAX_US)
			s_chan[i].pulse_us = ROBOT_DOG_SERVO_PULSE_MAX_US;
		s_chan[i].actual_pulse_us = s_chan[i].pulse_us;
		s_chan[i].inited = false;
		s_chan[i].started = false;
	}

	ret = bk_pwm_driver_init();
	if (ret != BK_OK) {
		LOGE("bk_pwm_driver_init failed: %d\r\n", ret);
		return ret;
	}

	pwm_cfg.period_cycle = ROBOT_DOG_SERVO_PERIOD;
	pwm_cfg.psc = ROBOT_DOG_SERVO_PSC;

	for (i = 0; i < ROBOT_DOG_SERVO_NUM; i++) {
		uint16_t actual = s_chan[i].pulse_us;
		int32_t with_offset = (int32_t)actual + s_chan[i].cfg.offset_us;

		if (with_offset < (int32_t)ROBOT_DOG_SERVO_PULSE_MIN_US)
			with_offset = ROBOT_DOG_SERVO_PULSE_MIN_US;
		if (with_offset > (int32_t)ROBOT_DOG_SERVO_PULSE_MAX_US)
			with_offset = ROBOT_DOG_SERVO_PULSE_MAX_US;
		s_chan[i].actual_pulse_us = (uint16_t)with_offset;

		pwm_cfg.duty_cycle = servo_pulse_us_to_duty((uint16_t)with_offset);

		ret = bk_pwm_init(s_pwm_chan[i], &pwm_cfg);
		if (ret != BK_OK) {
			LOGE("bk_pwm_init(chan %d) failed: %d\r\n", s_pwm_chan[i], ret);
			goto fail;
		}

		servo_map_gpio(i);

		s_chan[i].inited = true;
	}

	s_inited = true;
	LOGI("ready: %d channels, pwm0~%d on gpio%d~gpio%d, period=%u ticks, output idle\r\n",
	     ROBOT_DOG_SERVO_NUM, ROBOT_DOG_SERVO_NUM - 1,
	     s_gpio[0], s_gpio[ROBOT_DOG_SERVO_NUM - 1], ROBOT_DOG_SERVO_PERIOD);

	return BK_OK;

fail:
	while (i > 0) {
		i--;
		if (s_chan[i].inited) {
			if (s_chan[i].started)
				bk_pwm_stop(s_pwm_chan[i]);
			bk_pwm_deinit(s_pwm_chan[i]);
			servo_release_gpio(i);
			s_chan[i].inited = false;
			s_chan[i].started = false;
		}
	}
	return ret;
}

bk_err_t robot_dog_servo_deinit(void)
{
	bk_err_t ret = BK_OK;
	uint8_t i;

	if (!s_inited)
		return BK_OK;

	for (i = 0; i < ROBOT_DOG_SERVO_NUM; i++) {
		bk_err_t r;

		if (s_chan[i].started) {
			r = bk_pwm_stop(s_pwm_chan[i]);
			if (r != BK_OK && ret == BK_OK)
				ret = r;
			s_chan[i].started = false;
		}

		r = bk_pwm_deinit(s_pwm_chan[i]);

		if (r != BK_OK && ret == BK_OK)
			ret = r;

		servo_release_gpio(i);
		s_chan[i].inited = false;
	}

	s_inited = false;
	LOGI("deinit: %d\r\n", ret);

	return ret;
}

bk_err_t robot_dog_servo_set_pulse_us(uint8_t idx, uint16_t pulse_us)
{
	if (idx >= ROBOT_DOG_SERVO_NUM)
		return BK_ERR_PARAM;
	if (!s_inited)
		return BK_ERR_PWM_CHAN_NOT_INIT;

	return servo_write_pulse_us(idx, pulse_us, NULL, true);
}

bk_err_t robot_dog_servo_set_pulse_all(const uint16_t pulse_us[ROBOT_DOG_SERVO_NUM])
{
	uint8_t i;

	if (pulse_us == NULL)
		return BK_ERR_NULL_PARAM;
	if (!s_inited)
		return BK_ERR_PWM_CHAN_NOT_INIT;

	for (i = 0; i < ROBOT_DOG_SERVO_NUM; i++) {
		bk_err_t ret = servo_write_pulse_us(i, pulse_us[i], NULL, true);

		if (ret != BK_OK)
			return ret;
	}

	return BK_OK;
}

bk_err_t robot_dog_servo_start_output(void)
{
	uint8_t i;

	if (!s_inited)
		return BK_ERR_PWM_CHAN_NOT_INIT;

	/* Skip the per-joint limits: the power-on pose is outside some of them. */
	for (i = 0; i < ROBOT_DOG_SERVO_NUM; i++) {
		bk_err_t ret = servo_write_pulse_us(i, s_chan[i].pulse_us, NULL, false);

		if (ret != BK_OK)
			return ret;
	}

	return BK_OK;
}

bk_err_t robot_dog_servo_set_angle(uint8_t idx, uint8_t angle)
{
	const robot_dog_servo_cfg_t *cfg;
	uint32_t span;
	uint16_t pulse_us;

	if (idx >= ROBOT_DOG_SERVO_NUM)
		return BK_ERR_PARAM;
	if (!s_inited)
		return BK_ERR_PWM_CHAN_NOT_INIT;

	if (angle > 180)
		angle = 180;

	cfg = &s_chan[idx].cfg;
	span = (uint32_t)cfg->max_pulse_us - cfg->min_pulse_us;

	if (cfg->reversed)
		pulse_us = (uint16_t)(cfg->max_pulse_us - (span * angle) / 180U);
	else
		pulse_us = (uint16_t)(cfg->min_pulse_us + (span * angle) / 180U);

	return servo_write_pulse_us(idx, pulse_us, NULL, true);
}

bk_err_t robot_dog_servo_get_pulse_us(uint8_t idx, uint16_t *pulse_us)
{
	if ((idx >= ROBOT_DOG_SERVO_NUM) || (pulse_us == NULL))
		return BK_ERR_PARAM;
	if (!s_inited)
		return BK_ERR_PWM_CHAN_NOT_INIT;

	*pulse_us = s_chan[idx].pulse_us;
	return BK_OK;
}

bool robot_dog_servo_is_ready(void)
{
	return s_inited;
}

/* ---------------------------------------------------------------------------
 * Metal robotic arm channels (PWM8~PWM10)
 * ------------------------------------------------------------------------- */

void robot_dog_robotic_arm_servo_default_config(
	robot_dog_servo_cfg_t cfg[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM])
{
	uint8_t i;

	for (i = 0; i < ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM; i++)
		cfg[i] = s_robotic_arm_default_cfg[i];
}

bk_err_t robot_dog_robotic_arm_servo_init(
	const robot_dog_servo_cfg_t *cfg,
	const uint16_t start_pulse_us[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM])
{
	pwm_init_config_t pwm_cfg = {0};
	uint8_t i;
	bk_err_t ret;

	if (s_robotic_arm_inited)
		return BK_OK;

	for (i = 0; i < ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM; i++) {
		const robot_dog_servo_cfg_t *c = (cfg != NULL) ? &cfg[i] : &s_robotic_arm_default_cfg[i];

		if ((c->min_pulse_us >= c->max_pulse_us) ||
		    (c->max_pulse_us > ROBOT_DOG_SERVO_PULSE_MAX_US) ||
		    (c->min_pulse_us < ROBOT_DOG_SERVO_PULSE_MIN_US)) {
			LOGE("invalid arm cfg[%d]: pulse[%u,%u]us\r\n",
			     i, c->min_pulse_us, c->max_pulse_us);
			return BK_ERR_PARAM;
		}

		s_robotic_arm_chan[i].cfg = *c;
		s_robotic_arm_chan[i].pulse_us = (start_pulse_us != NULL) ? start_pulse_us[i]
								    : ROBOT_DOG_SERVO_NEUTRAL_US;
		if (s_robotic_arm_chan[i].pulse_us < ROBOT_DOG_SERVO_PULSE_MIN_US)
			s_robotic_arm_chan[i].pulse_us = ROBOT_DOG_SERVO_PULSE_MIN_US;
		if (s_robotic_arm_chan[i].pulse_us > ROBOT_DOG_SERVO_PULSE_MAX_US)
			s_robotic_arm_chan[i].pulse_us = ROBOT_DOG_SERVO_PULSE_MAX_US;
		s_robotic_arm_chan[i].actual_pulse_us = s_robotic_arm_chan[i].pulse_us;
		s_robotic_arm_chan[i].inited = false;
		s_robotic_arm_chan[i].started = false;
	}

	/* No-op when the leg channels already brought the driver up. */
	ret = bk_pwm_driver_init();
	if (ret != BK_OK) {
		LOGE("bk_pwm_driver_init failed: %d\r\n", ret);
		return ret;
	}

	pwm_cfg.period_cycle = ROBOT_DOG_SERVO_PERIOD;
	pwm_cfg.psc = ROBOT_DOG_SERVO_PSC;

	for (i = 0; i < ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM; i++) {
		int32_t with_offset = (int32_t)s_robotic_arm_chan[i].pulse_us +
				      s_robotic_arm_chan[i].cfg.offset_us;

		if (with_offset < (int32_t)ROBOT_DOG_SERVO_PULSE_MIN_US)
			with_offset = ROBOT_DOG_SERVO_PULSE_MIN_US;
		if (with_offset > (int32_t)ROBOT_DOG_SERVO_PULSE_MAX_US)
			with_offset = ROBOT_DOG_SERVO_PULSE_MAX_US;
		s_robotic_arm_chan[i].actual_pulse_us = (uint16_t)with_offset;

		pwm_cfg.duty_cycle = servo_pulse_us_to_duty((uint16_t)with_offset);

		ret = bk_pwm_init(s_robotic_arm_pwm_chan[i], &pwm_cfg);
		if (ret != BK_OK) {
			LOGE("bk_pwm_init(arm chan %d) failed: %d\r\n",
			     s_robotic_arm_pwm_chan[i], ret);
			goto fail;
		}

		servo_map_pad(s_robotic_arm_gpio[i], s_robotic_arm_gpio_dev[i]);

		s_robotic_arm_chan[i].inited = true;
	}

	s_robotic_arm_inited = true;
	LOGI("robotic arm ready: %d channels, pwm8~pwm10 on gpio%d~gpio%d, output idle\r\n",
	     ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM, s_robotic_arm_gpio[0],
	     s_robotic_arm_gpio[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM - 1]);

	return BK_OK;

fail:
	while (i > 0) {
		i--;
		if (s_robotic_arm_chan[i].inited) {
			if (s_robotic_arm_chan[i].started)
				bk_pwm_stop(s_robotic_arm_pwm_chan[i]);
			bk_pwm_deinit(s_robotic_arm_pwm_chan[i]);
			servo_release_pad(s_robotic_arm_gpio[i]);
			s_robotic_arm_chan[i].inited = false;
			s_robotic_arm_chan[i].started = false;
		}
	}
	return ret;
}

bk_err_t robot_dog_robotic_arm_servo_set_pulse_us(uint8_t idx, uint16_t pulse_us)
{
	if (idx >= ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM)
		return BK_ERR_PARAM;
	if (!s_robotic_arm_inited)
		return BK_ERR_PWM_CHAN_NOT_INIT;

	return servo_chan_write(&s_robotic_arm_chan[idx], s_robotic_arm_pwm_chan[idx],
				pulse_us, NULL, true);
}

bk_err_t robot_dog_robotic_arm_servo_get_pulse_us(uint8_t idx, uint16_t *pulse_us)
{
	if ((idx >= ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM) || (pulse_us == NULL))
		return BK_ERR_PARAM;
	if (!s_robotic_arm_inited)
		return BK_ERR_PWM_CHAN_NOT_INIT;

	*pulse_us = s_robotic_arm_chan[idx].pulse_us;
	return BK_OK;
}

bool robot_dog_robotic_arm_servo_is_ready(void)
{
	return s_robotic_arm_inited;
}
