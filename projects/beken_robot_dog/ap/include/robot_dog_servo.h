/**
 * @file robot_dog_servo.h
 * @brief Hobby-servo driver for the robot_dog project (BK7259 PWM).
 *
 * Legs: 8 channels, PWM0~PWM7 on GPIO_40~GPIO_47, driven as a standard 50Hz
 * PWM (500~2500us, 1500us neutral for the HPS-0618SG servo).
 * Robotic arm: 3 extra channels, PWM8~PWM10 on GPIO_48~GPIO_50, same frame
 * rate.
 *
 * Joint mapping:
 *   0/1 = left  front thigh/shin      2/3 = left  rear thigh/shin
 *   4/5 = right front thigh/shin      6/7 = right rear thigh/shin
 */

#pragma once

#include <common/bk_include.h>
#include <stdbool.h>
#include <driver/pwm.h>
#include <driver/pwm_types.h>
#include <driver/gpio.h>
#include <driver/hal/hal_gpio_types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ROBOT_DOG_SERVO_NUM  8
/* Extra channels for the 3-DOF metal robotic arm (shoulder / elbow / gripper).
 * They use PWM8~PWM10 on GPIO_48~GPIO_50, kept out of the 8-channel leg API so
 * the gait and action tables stay untouched. */
#define ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM  3

/* PWM counter clock: 320MHz / (PSC + 1) = 1.28MHz, one tick = 0.78125us */
#define ROBOT_DOG_SERVO_CLK_HZ     320000000U
#define ROBOT_DOG_SERVO_PSC        249U
#define ROBOT_DOG_SERVO_COUNTER    (ROBOT_DOG_SERVO_CLK_HZ / (ROBOT_DOG_SERVO_PSC + 1U))
#define ROBOT_DOG_SERVO_FREQ_HZ    50U
#define ROBOT_DOG_SERVO_PERIOD     (ROBOT_DOG_SERVO_COUNTER / ROBOT_DOG_SERVO_FREQ_HZ) /* 25600 */

/* Absolute pulse range of the servo. */
#define ROBOT_DOG_SERVO_PULSE_MIN_US  500U
#define ROBOT_DOG_SERVO_PULSE_MAX_US  2500U

/* Fallback start pulse when robot_dog_servo_init() is called without one. */
#define ROBOT_DOG_SERVO_NEUTRAL_US    1500U

typedef struct {
	uint16_t min_pulse_us;    /**< Pulse width at the mechanical lower limit */
	uint16_t max_pulse_us;    /**< Pulse width at the mechanical upper limit */
	uint16_t initial_pulse_us;/**< Reference standing pulse (unused by the gait) */
	int16_t  offset_us;       /**< Calibration offset added to every pulse */
	bool     reversed;        /**< true when the servo is mounted mirrored */
} robot_dog_servo_cfg_t;

/**
 * @brief Fill cfg[] with the default per-joint limits and standing pulses.
 */
void robot_dog_servo_default_config(robot_dog_servo_cfg_t cfg[ROBOT_DOG_SERVO_NUM]);

/**
 * @brief Configure the 8 PWM channels and record the start pulses.
 *
 * No output is produced here; the first call to robot_dog_servo_start_output()
 * or any set_pulse_*() starts the PWM.
 *
 * @param cfg  Per-channel config, or NULL to use the defaults.
 * @param start_pulse_us  Start pulses, or NULL for neutral.
 * @return BK_OK on success, or an error code.
 */
bk_err_t robot_dog_servo_init(const robot_dog_servo_cfg_t *cfg,
			      const uint16_t start_pulse_us[ROBOT_DOG_SERVO_NUM]);

/**
 * @brief Stop all channels and drive every signal pad low.
 */
bk_err_t robot_dog_servo_deinit(void);

/**
 * @brief Start the output with the start pulses recorded by servo_init().
 *
 * The per-joint walking limits are bypassed (absolute servo range only): the
 * official power-on pose 2000/2000/2000/2000/1000/1000/1000/1000 is outside
 * some of them and must not be clipped on the first frame.
 */
bk_err_t robot_dog_servo_start_output(void);

/**
 * @brief Drive one servo by pulse width in microseconds. The value is clamped
 *        to that channel's [min_pulse_us, max_pulse_us] range.
 */
bk_err_t robot_dog_servo_set_pulse_us(uint8_t idx, uint16_t pulse_us);

/**
 * @brief Drive all 8 servos at once; the natural entry point for a gait loop.
 */
bk_err_t robot_dog_servo_set_pulse_all(const uint16_t pulse_us[ROBOT_DOG_SERVO_NUM]);

/**
 * @brief Drive one servo by angle: 0..180 degrees is mapped linearly onto that
 *        channel's pulse range, honoring the reversed flag.
 */
bk_err_t robot_dog_servo_set_angle(uint8_t idx, uint8_t angle);

/** @brief Read back the pulse width last requested for a servo. */
bk_err_t robot_dog_servo_get_pulse_us(uint8_t idx, uint16_t *pulse_us);

/** @brief true when all channels have been initialized. */
bool robot_dog_servo_is_ready(void);

/**
 * @brief Fill cfg[] with the default robotic-arm channel configuration.
 *
 * All three arm joints use the full 500~2500us servo range; there are no
 * per-joint walking limits on the arm.
 */
void robot_dog_robotic_arm_servo_default_config(
	robot_dog_servo_cfg_t cfg[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM]);

/**
 * @brief Configure PWM8~PWM10 for the robotic arm and record the start pulses.
 *
 * Same contract as robot_dog_servo_init(): no output is produced here, the
 * first robot_dog_robotic_arm_servo_set_pulse_us() starts the channel.
 *
 * @param cfg  Per-channel config, or NULL for the defaults.
 * @param start_pulse_us  Start pulses, or NULL for neutral.
 */
bk_err_t robot_dog_robotic_arm_servo_init(
	const robot_dog_servo_cfg_t *cfg,
	const uint16_t start_pulse_us[ROBOT_DOG_ROBOTIC_ARM_SERVO_NUM]);

/** @brief Drive one arm servo by pulse width; clamped to 500~2500us. */
bk_err_t robot_dog_robotic_arm_servo_set_pulse_us(uint8_t idx, uint16_t pulse_us);

/** @brief Read back the pulse width last requested for an arm servo. */
bk_err_t robot_dog_robotic_arm_servo_get_pulse_us(uint8_t idx, uint16_t *pulse_us);

/** @brief true when the three robotic-arm channels have been initialized. */
bool robot_dog_robotic_arm_servo_is_ready(void);


#ifdef __cplusplus
}
#endif
