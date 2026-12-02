/**
 * @file robot_dog_sonar.h
 * @brief I2C ultrasonic range sensor (address 0x77) for the robot_dog project.
 *
 * The module runs the ping/echo measurement itself and exposes the result as a
 * 16-bit register, so the host only performs I2C register accesses. The two RGB
 * LEDs are driven by the same module, hence no extra GPIO is needed for them.
 *
 * Wiring: SCL = GPIO70 (CN4 pin12), SDA = GPIO71 (CN4 pin13). The same two pads
 * are the camera's SCCB, which the ISP keeps writing to (exposure/gain) while
 * the camera streams, so both drivers share the software I2C of avdk_utils and
 * its global bus mutex. Camera and sonar can therefore run at the same time.
 */

#pragma once

#include <common/bk_include.h>
#include <driver/i2c.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ROBOT_DOG_SONAR_I2C_ADDR      0x77U
#define ROBOT_DOG_SONAR_TIMEOUT_MS    100U

/* Register map of the module. */
#define ROBOT_DOG_SONAR_REG_DISTANCE  0x00U /* 2 bytes, little endian, mm */
#define ROBOT_DOG_SONAR_REG_LED_MODE  0x02U /* 0: solid colour, 1: breathing */
#define ROBOT_DOG_SONAR_REG_LED1_RGB  0x03U /* R, G, B */
#define ROBOT_DOG_SONAR_REG_LED2_RGB  0x06U /* R, G, B */

#define ROBOT_DOG_SONAR_LED_MODE_SOLID  0U

/* Raw value reported by the module when there is no echo. */
#define ROBOT_DOG_SONAR_NO_ECHO       0xFFFFU

/* LED selector for robot_dog_sonar_set_led_rgb(). */
#define ROBOT_DOG_SONAR_LED_ALL       0U
#define ROBOT_DOG_SONAR_LED_1         1U
#define ROBOT_DOG_SONAR_LED_2         2U

/**
 * @brief Init the I2C bus and probe the module.
 *
 * Safe to call more than once; a second call is a no-op.
 *
 * @return BK_OK on success, the I2C error code when the bus cannot be set up,
 *         or the read error when the module does not answer.
 */
bk_err_t robot_dog_sonar_init(void);

/**
 * @brief Release the I2C bus used by the module.
 */
bk_err_t robot_dog_sonar_deinit(void);

/**
 * @brief Read one range sample.
 *
 * The module refreshes its own measurement continuously; calling this faster
 * than every ~50ms just returns the same value.
 *
 * @param distance_mm  Receives the raw range in millimetres. On BK_ERR_NOT_FOUND
 *                     it is set to ROBOT_DOG_SONAR_NO_ECHO; on a bus error it is
 *                     left untouched.
 *
 * @return BK_OK on success, BK_ERR_NOT_FOUND when the module reports no echo,
 *         BK_ERR_NOT_INIT when robot_dog_sonar_init() has not succeeded, or an
 *         I2C error code.
 */
bk_err_t robot_dog_sonar_read_distance_mm(uint16_t *distance_mm);

/**
 * @brief Set one LED (or both) to a solid colour.
 *
 * The module is switched back to solid-colour mode first, so this also cancels
 * a breathing pattern left over from a previous run.
 *
 * @param led  ROBOT_DOG_SONAR_LED_ALL, _LED_1 or _LED_2
 * @param r    Red, 0..255
 * @param g    Green, 0..255
 * @param b    Blue, 0..255
 *
 * @return BK_OK on success, BK_ERR_PARAM for an unknown selector, an I2C error
 *         code otherwise.
 */
bk_err_t robot_dog_sonar_set_led_rgb(uint8_t led, uint8_t r, uint8_t g, uint8_t b);

#ifdef __cplusplus
}
#endif
