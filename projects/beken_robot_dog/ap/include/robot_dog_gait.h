/**
 * @file robot_dog_gait.h
 * @brief Power-on pose transition and trot gait control.
 *
 * The PWM output starts at the resting pose. A wake word ramps the dog to
 * standing in 3 s, after which it can walk until asked to stop.
 */

#pragma once

#include <common/bk_include.h>
#include <stdbool.h>
#include "robot_dog_servo.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize the 8 servos and hold the resting (prone) pose. */
bk_err_t robot_dog_gait_init(void);

/** Return all joints to the standing pose. */
void robot_dog_gait_stand(void);

/** Ramp down to the resting pose, blocking for about 1.5 s. */
void robot_dog_gait_prone(void);

/** Ramp up from the current pose to standing, blocking for 3 s. */
void robot_dog_gait_stand_up(void);

/** Whether the dog is currently holding the resting pose. */
bool robot_dog_gait_is_prone(void);

/**
 * @brief Linearly interpolate all joints from the current pulses to a target pose.
 *
 * Blocks for approximately duration_ms. Used by the action runner for its
 * keyframe moves and for the transition back to the standing pose.
 *
 * @param target      Target pulse widths for the 8 joints.
 * @param duration_ms Transition time; 0 degenerates to a single step.
 */
void robot_dog_gait_move_to(const uint16_t target[ROBOT_DOG_SERVO_NUM],
			    uint32_t duration_ms);

/**
 * @brief Ramp from the current pulses back to the standing pose.
 *
 * The action tables keep the official standing pulses, while the gait uses a
 * centre-of-mass compensated stance, so the last action frame must not be
 * handed over to robot_dog_gait_stand() directly: this function smooths the
 * seam (about 9.5 mm of front-foot travel).
 *
 * The duration is adaptive: 300ms base plus 1ms per 2us of maximum joint
 * delta, capped at 900ms, so groups that end standing take about 300ms while
 * large poses such as sitting take about 600ms.
 */
void robot_dog_gait_return_to_stand(void);

/**
 * @brief Walk continuously and return to the standing pose when asked to stop.
 *
 * The gait phase keeps running across ticks, so there is no restart seam while
 * walking. should_stop() is polled once per 20ms gait tick, which makes a
 * direction change or an obstacle stop take effect within one tick.
 *
 * @param stride_mm   Step length in mm (positive forward, negative backward).
 * @param lift_mm     Foot lift height in mm.
 * @param should_stop Polled every tick; NULL walks forever.
 */
void robot_dog_gait_walk(float stride_mm, float lift_mm,
			 bool (*should_stop)(void));

#ifdef __cplusplus
}
#endif
