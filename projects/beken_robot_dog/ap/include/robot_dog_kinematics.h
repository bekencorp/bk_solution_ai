/**
 * @file robot_dog_kinematics.h
 * @brief Leg inverse kinematics and trot gait generation for the 8-servo quad.
 *
 * Geometry and calibration:
 *   thigh L1 = 60.5mm, shin L2 = 65.0mm,
 *   thigh pulse = a_t + 9.1us/deg * theta,
 *   shin  pulse = a_s - 19.2us/deg * phi (phi is the knee inner angle),
 *   right leg pulse = 3000 - left leg pulse (mirrored mounting).
 *   Nominal standing pulses: 2127/1619 2196/1602 873/1381 804/1398.
 *   This project compensates the centre of mass (front feet 9.5mm further
 *   forward, rear feet 2mm further back), so the actual standing pulses are
 *   2186/1609 2181/1595 814/1391 819/1405.
 */

#pragma once

#include <common/bk_include.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Leg index matches the joint order of robot_dog_servo:
 * 0/1 = front left, 2/3 = rear left, 4/5 = front right, 6/7 = rear right. */
#define ROBOT_DOG_LEG_FL 0
#define ROBOT_DOG_LEG_RL 1
#define ROBOT_DOG_LEG_FR 2
#define ROBOT_DOG_LEG_RR 3

#define ROBOT_DOG_LEG_NUM 4

/* Standing foot position relative to its hip, in mm (x forward, z up; the
 * foot is below the hip so z < 0). Front feet are 9.5mm forward of the
 * nominal point and rear feet 2mm back so the centre of mass projects closer
 * to the centre of the support polygon, and so the rear thigh channel keeps
 * pulse headroom during trot. */
#define ROBOT_DOG_KIN_FRONT_X (8.5f)
#define ROBOT_DOG_KIN_REAR_X  (-13.0f)
#define ROBOT_DOG_KIN_STAND_Z (-80.0f)

/* Forward gait: trot, 500ms period (2 steps/s), diagonal pairs in phase
 * (FL+RR, FR+RL) with 0.5 offset. DUTY 0.75 gives 25% swing (125ms); the two
 * support phases overlap by 50%, so there is always a short four-foot window
 * before and after each step. Stride 24mm, lift 8mm (higher lift pushes the
 * rear thigh pulse to its 2300us limit). */
#define ROBOT_DOG_GAIT_PERIOD_MS 500U
#define ROBOT_DOG_GAIT_TICK_MS   20U
#define ROBOT_DOG_GAIT_DUTY      0.75f
#define ROBOT_DOG_GAIT_STRIDE_MM 24.0f
#define ROBOT_DOG_GAIT_LIFT_MM   8.0f
#define ROBOT_DOG_GAIT_RAMP_MS   300U

/* Sign between the model +x axis and the real forward direction.
 * Set to -1.0f if the robot walks backwards. */
#define ROBOT_DOG_GAIT_DIR       (-1.0f)

/* Backward step length (negative). Same magnitude as forward: backward
 * traction is worse, so a shorter step just looks like stepping in place. */
#define ROBOT_DOG_GAIT_BACK_STRIDE_MM (-24.0f)

/* Backward gait uses crawl instead of trot: on a smooth surface the trot only
 * has diagonal support and the body slides and spins. Crawl lifts one leg at
 * a time (always three feet down), keeps the 500ms period and uses 0.78 duty
 * so every swing is still separated by a short four-foot window. Left/right
 * stride is symmetric (BACK_YAW_TRIM = 0) so no yaw is injected. */
#define ROBOT_DOG_GAIT_BACK_PERIOD_MS 500U
#define ROBOT_DOG_GAIT_BACK_DUTY      0.78f

/* Backward-only yaw trim, a percentage difference between left and right
 * stride (positive: right leg x(1+v), left leg x(1-v)). Tune in steps of
 * 0.005~0.01 if the robot drifts when walking backwards. Does not affect
 * forward gait. */
#define ROBOT_DOG_GAIT_BACK_YAW_TRIM 0.0f

/* Forward yaw trim, same left/right stride difference, used to cancel the
 * real robot drifting off a straight line. Positive turns left, negative
 * turns right. Theoretical yaw is about trim/46mm rad per cycle
 * (trim 0.01 -> ~1.2deg/s at a 500ms period); slip makes the real value
 * smaller. Above 0.05 re-check the thigh pulse limits. */
#define ROBOT_DOG_GAIT_YAW_TRIM  0.04f

/**
 * @brief Standing pose pulses (8 channels), resolved by IK.
 */
void robot_dog_kin_stand_pulses(uint16_t pulse_us[8]);

/**
 * @brief Single-leg inverse kinematics plus servo calibration.
 *
 * @param leg     Leg index ROBOT_DOG_LEG_xx
 * @param foot_x  Foot x relative to the hip, mm, forward positive
 * @param foot_z  Foot z relative to the hip, mm, up positive (negative in use)
 * @param pulse_us Output: pulse_us[0] = thigh, pulse_us[1] = shin, in us
 */
void robot_dog_kin_leg_pulses(uint8_t leg, float foot_x, float foot_z,
			      uint16_t pulse_us[2]);

/**
 * @brief Generate 8 gait pulses from the cycle phase (forward trot or
 *        backward crawl).
 *
 * Forward: FL and RR in phase, FR and RL in phase, 0.5 apart; the support
 * foot moves backwards under the body and the swing foot lifts and moves
 * forward.
 * Backward (negative stride): crawl phase, one leg lifted at a time, the
 * support foot moves forward so the body moves backwards.
 *
 * @param phase    Cycle phase [0,1)
 * @param stride_mm Step length in mm, positive forward, negative backward
 * @param lift_mm  Swing lift height in mm
 * @param pulse_us Output, 8 pulse widths
 */
void robot_dog_kin_trot(float phase, float stride_mm, float lift_mm,
			uint16_t pulse_us[8]);

#ifdef __cplusplus
}
#endif
