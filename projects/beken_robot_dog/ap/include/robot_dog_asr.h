/**
 * @file robot_dog_asr.h
 * @brief Command-word state machine for the robot dog.
 *
 * Only a wake word (label 1/2) leaves the prone state; the 14 command words
 * (labels 3..16) are accepted only while awake. 60 s without a command sends
 * the dog back to the prone pose.
 */

#pragma once

#include <common/bk_include.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	DOG_STATE_PRONE_IDLE = 0,
	DOG_STATE_WAKING,
	DOG_STATE_AWAKE_IDLE,
	DOG_STATE_EXECUTING,
	DOG_STATE_GOING_PRONE,
} dog_state_t;

/** Reset the state machine once at boot. */
void robot_dog_asr_init(void);

/** Post a recognised label (1..16) from the ASR task or CLI. */
void robot_dog_asr_request(int label);

/** Consume the pending label and run the idle timeout in the demo thread. */
void robot_dog_asr_tick(void);

/** True while a stop-type label (5 stand / 7 prone) is waiting. */
bool robot_dog_asr_stop_requested(void);

/** While walking, accept only the stand/prone stop commands. */
void robot_dog_asr_set_walking(bool walking);

dog_state_t robot_dog_asr_state(void);
const char *robot_dog_asr_state_name(void);

#ifdef __cplusplus
}
#endif
