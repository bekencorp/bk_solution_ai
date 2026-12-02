/**
 * @file robot_dog_action.h
 * @brief Built-in action group (key-frame table) executor.
 *
 * Each group holds the final pose, then ramps back to this project's
 * standing pose (centre-of-mass compensated); the frame tables themselves
 * are not modified.
 */

#pragma once

#include <common/bk_include.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Run a built-in action group by name (blocking).
 *
 * Every frame linearly interpolates the 8 joints over its duration at a 20ms
 * tick, matching the 50Hz servo refresh. After the last frame the final pose
 * is held (200~1200ms depending on the group), then the pose ramps back to
 * standing with an adaptive duration: 300ms base, up to 900ms for large
 * pose differences.
 *
 * The caller must not run this concurrently with robot_dog_gait_walk():
 * both drive PWM directly and this module does no locking.
 *
 * @param name Action group name, e.g. "sit_dowm", "handshake".
 * @return BK_OK on completion; BK_ERR_PARAM if the name is unknown;
 *         BK_ERR_PWM_CHAN_NOT_INIT if the servos are not initialised yet.
 */
bk_err_t robot_dog_action_run(const char *name);

#ifdef __cplusplus
}
#endif
