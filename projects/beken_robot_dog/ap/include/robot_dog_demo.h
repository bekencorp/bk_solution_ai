/**
 * @file robot_dog_demo.h
 * @brief Small servo demo used by ap_main.c.
 */

#pragma once

#include <common/bk_include.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Create the control threads and register the CLI commands.
 *
 * Boot flow: init the servos, play the action groups once, then hold standing.
 * The CLI afterwards provides "dog sonar on|off" and "dog forward|backward".
 */
void robot_dog_demo_start(void);

/**
 * @brief Request a walk direction from the ASR state machine.
 *
 * 0 = stop, 1 = forward, 2 = backward. Only the demo thread drives the PWMs;
 * forward/backward are refused while the dog is prone.
 */
void robot_dog_demo_motion(uint8_t motion);

/**
 * @brief Enable or disable the sonar distance colour feedback at runtime.
 *
 * Disabled by default, so the module LEDs stay off at boot and while ranging.
 * Build with ROBOT_DOG_SONAR_LED_DEFAULT_ON=1 to keep them on by default.
 * Call with \p enable = 1 to light them again: red below 20 cm, yellow from
 * 20 to 50 cm, green from 50 cm, blue when no echo comes back. Call with 0 to
 * put them out.
 */
void robot_dog_demo_sonar_led_enable(uint8_t enable);

/**
 * @brief Report whether the sonar distance colour feedback is enabled.
 *
 * @return 1 when enabled, 0 when disabled (the default).
 */
uint8_t robot_dog_demo_sonar_led_is_enabled(void);

#ifdef __cplusplus
}
#endif
