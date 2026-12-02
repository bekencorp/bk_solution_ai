/**
 * @file robot_dog_robotic_arm.h
 * @brief Open-loop control of the 3-DOF metal robotic arm (S9 / S10 / S11).
 *
 * The arm servos have no position feedback line, so this module can only
 * report the pulse width it last commanded, never where the arm physically is.
 * Every move is a linear pulse ramp in 20ms ticks, clamped to the safe range
 * of that joint.
 *
 * The caller must not run this concurrently with robot_dog_gait_walk() or an
 * action group; the demo thread serialises them.
 */

#pragma once

#include <common/bk_include.h>
#include <stdbool.h>
#include "robot_dog_servo.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Servo numbers as printed next to the controller ports. */
#define ROBOT_DOG_ARM_SERVO_SHOULDER  9U
#define ROBOT_DOG_ARM_SERVO_ELBOW     10U
#define ROBOT_DOG_ARM_SERVO_GRIPPER   11U

/**
 * @brief Configure the three arm PWM channels and record the assumed pose.
 *
 * No output is produced here; the first move starts the channels. Because
 * there is no feedback, the arm is assumed to be parked at the initial pose
 * (shoulder link horizontal, forearm extended forward, jaws closed) and that
 * assumption is what the first ramp starts from.
 */
bk_err_t robot_dog_robotic_arm_init(void);

/** @brief true after robot_dog_robotic_arm_init() succeeded. */
bool robot_dog_robotic_arm_is_ready(void);

/**
 * @brief Last commanded pulse of one joint; there is no physical feedback.
 *
 * @param servo    9, 10 or 11.
 * @param pulse_us Receives the pulse width last written to that channel.
 */
bk_err_t robot_dog_robotic_arm_get_pulse(uint8_t servo, uint16_t *pulse_us);

/**
 * @brief Nudge one arm link by one step.
 *
 * The joint moves one step in the physical direction asked for ("down" /
 * "up"), whatever pulse direction that joint happens to be mounted in. The
 * result is clamped to the joint's range, so a command issued at the end of
 * travel is a no-op instead of a stall. The jaws are not driven through here;
 * use robot_dog_robotic_arm_gripper_set_closed().
 *
 * @param servo     9 (shoulder) or 10 (elbow).
 * @param down      true = down, false = up.
 * @param step_us   Pulse delta, 0 selects the joint's default step.
 */
bk_err_t robot_dog_robotic_arm_jog(uint8_t servo, bool down, uint16_t step_us);

/** @brief Move one joint to an absolute pulse, ramped over duration_ms. */
bk_err_t robot_dog_robotic_arm_move(uint8_t servo, uint16_t pulse_us,
				    uint32_t duration_ms);

/**
 * @brief Close the jaws by a given amount.
 *
 * The jaws rest fully open and only move towards closed when gripping, so the
 * command is a closing percentage: 0 = fully open (1000us), 100 = fully closed
 * (1500us). Any intermediate value holds, which is how an object of a given
 * width is picked up.
 *
 * @param percent Closing in percent, clamped to 0~100.
 */
bk_err_t robot_dog_robotic_arm_gripper_set_closed(uint8_t percent);

/**
 * @brief Read the pick/place pose used by grab() and drop().
 *
 * @param shoulder_us Receives the upper-arm pulse, may be NULL.
 * @param elbow_us    Receives the forearm pulse, may be NULL.
 */
void robot_dog_robotic_arm_reach_get(uint16_t *shoulder_us, uint16_t *elbow_us);

/**
 * @brief Set the pick/place pose used by grab() and drop().
 *
 * Values outside the joint range are rejected. RAM only; the power-on default
 * is in the .c file.
 */
bk_err_t robot_dog_robotic_arm_reach_set(uint16_t shoulder_us, uint16_t elbow_us);

/**
 * @brief Capture the current shoulder/elbow pulses as the pick/place pose.
 *
 * Jog the arm into the wanted pose, run this, and grab()/drop() will reach
 * there without a reflash.
 */
bk_err_t robot_dog_robotic_arm_reach_save_current(void);

/** @brief Open the gripper to its widest position. */
bk_err_t robot_dog_robotic_arm_gripper_open(void);

/**
 * @brief Close the gripper slowly, stopping at the grip limit.
 *
 * The jaws are never commanded past the grip limit (1225us, 45% closed) while
 * holding an object, and they approach it slowly, so they stall gently on the
 * object instead of crushing it. A real force limit needs current sensing or a
 * limit switch on the jaws.
 */
bk_err_t robot_dog_robotic_arm_gripper_grip(void);

/** @brief Ramp all three joints back to the initial (power-on) pose. */
bk_err_t robot_dog_robotic_arm_initial_pose(uint32_t duration_ms);

/**
 * @brief Pick something up and return to the initial pose.
 *
 * Extend the upper arm and forearm while opening the jaws in the same motion,
 * close slowly up to the grip limit, then carry the object back to the initial
 * pose. The jaws stay at the grip limit, so the object is still held when the
 * sequence ends.
 */
bk_err_t robot_dog_robotic_arm_grab(void);

/**
 * @brief Put something down and return to the initial pose.
 *
 * Carry the object out to the place pose with the jaws still closed, open them
 * on arrival and keep them open for the first half of the return, then close
 * them while the arm finishes the return to the initial pose.
 */
bk_err_t robot_dog_robotic_arm_drop(void);

#ifdef __cplusplus
}
#endif
