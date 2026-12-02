/**
 * @file robot_dog_kinematics.c
 * @brief Leg inverse kinematics and trot gait generation.
 */

#include <common/bk_include.h>
#include <math.h>
#include "robot_dog_kinematics.h"

#define TAG "robot_kin"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)

/* ======================= link geometry ======================= */
#define KIN_L1 60.5f /* thigh */
#define KIN_L2 65.0f /* shin */

#define KIN_R_MIN ((KIN_L1 > KIN_L2 ? KIN_L1 - KIN_L2 : KIN_L2 - KIN_L1) + 0.5f)
#define KIN_R_MAX (KIN_L1 + KIN_L2 - 0.5f)

#define KIN_RAD_TO_DEG 57.2957795f
#define KIN_PI         3.14159265f

/* ======================= servo calibration ======================= */
/* thigh_pulse = a_thigh + K_THIGH * theta(deg)
 * shin_pulse  = a_shin  + K_SHIN  * phi(deg)
 * Fitted from the nominal standing pulses 2127/1619 (front) and
 * 2196/1602 (rear). */
#define KIN_THIGH_US_PER_DEG 9.1f
#define KIN_SHIN_US_PER_DEG  (-19.2f)

typedef struct {
	float x0;      /* standing foot x relative to the hip, mm */
	float a_thigh; /* thigh pulse intercept */
	float a_shin;  /* shin pulse intercept */
} kin_leg_cal_t;

/* Index 0 = front legs, 1 = rear legs. Left and right share the geometry;
 * the right leg is mirrored as 3000 - pulse. */
static const kin_leg_cal_t s_cal[2] = {
	{ROBOT_DOG_KIN_FRONT_X, 1651.907f, 3138.145f},
	{ROBOT_DOG_KIN_REAR_X,  1790.033f, 3138.212f},
};

static const uint8_t s_cal_index[ROBOT_DOG_LEG_NUM] = {
	0, /* FL */
	1, /* RL */
	0, /* FR */
	1, /* RR */
};

static const bool s_is_right[ROBOT_DOG_LEG_NUM] = {
	false, false, true, true
};

/* Forward trot phase: diagonal legs in phase, 0.5 apart.
 * FL + RR at phase 0.00, FR + RL at 0.50. With DUTY = 0.75 the swing window
 * of each group is [0.75, 1.00), so the groups alternate.
 * Swing windows: FL 0.75~1.00, RL 0.25~0.50, FR 0.25~0.50, RR 0.75~1.00. */
static const float s_leg_phase[ROBOT_DOG_LEG_NUM] = {
	0.00f, /* FL */
	0.50f, /* RL */
	0.50f, /* FR */
	0.00f, /* RR */
};

/* Backward crawl phase: one leg at a time, always three feet down.
 * Swing order RL(0.03~0.25) -> FR(0.28~0.50) -> RR(0.53~0.75) -> FL(0.78~1.00),
 * diagonally alternating, so the centre of mass stays inside the support
 * triangle. Trot only has diagonal support and spins the body on a smooth
 * surface, hence crawl for backward motion. */
static const float s_leg_phase_back[ROBOT_DOG_LEG_NUM] = {
	0.00f, /* FL: 0.78~1.00 */
	0.75f, /* RL: 0.03~0.25 */
	0.50f, /* FR: 0.28~0.50 */
	0.25f, /* RR: 0.53~0.75 */
};

static float clampf(float v, float lo, float hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

/* Planar two-link IK: returns the thigh angle theta from vertical and the knee
 * inner angle phi, in degrees. foot_x is positive forward, foot_z positive up
 * (negative when the foot is below the hip). */
static void leg_ik(float foot_x, float foot_z, float *theta_deg, float *phi_deg)
{
	float r = sqrtf(foot_x * foot_x + foot_z * foot_z);
	float cos_phi, cos_alpha;

	r = clampf(r, KIN_R_MIN, KIN_R_MAX);

	cos_phi = (KIN_L1 * KIN_L1 + KIN_L2 * KIN_L2 - r * r) /
		  (2.0f * KIN_L1 * KIN_L2);
	cos_alpha = (r * r + KIN_L1 * KIN_L1 - KIN_L2 * KIN_L2) /
		    (2.0f * r * KIN_L1);

	*phi_deg = acosf(clampf(cos_phi, -1.0f, 1.0f)) * KIN_RAD_TO_DEG;
	*theta_deg = (atan2f(foot_x, -foot_z) +
		      acosf(clampf(cos_alpha, -1.0f, 1.0f))) * KIN_RAD_TO_DEG;
}

/* Compute the pulse from the left-leg calibration, then mirror the right leg
 * as 3000 - pulse (opposite mounting direction). */
static void leg_pulses(uint8_t leg, float foot_x, float foot_z,
		       uint16_t pulse_us[2])
{
	const kin_leg_cal_t *cal = &s_cal[s_cal_index[leg]];
	float theta_deg, phi_deg;

	leg_ik(foot_x, foot_z, &theta_deg, &phi_deg);

	pulse_us[0] = (uint16_t)lroundf(cal->a_thigh +
					KIN_THIGH_US_PER_DEG * theta_deg);
	pulse_us[1] = (uint16_t)lroundf(cal->a_shin +
					KIN_SHIN_US_PER_DEG * phi_deg);

	if (s_is_right[leg]) {
		pulse_us[0] = (uint16_t)(3000 - pulse_us[0]);
		pulse_us[1] = (uint16_t)(3000 - pulse_us[1]);
	}
}

void robot_dog_kin_leg_pulses(uint8_t leg, float foot_x, float foot_z,
			      uint16_t pulse_us[2])
{
	if ((leg >= ROBOT_DOG_LEG_NUM) || (pulse_us == NULL))
		return;

	leg_pulses(leg, foot_x, foot_z, pulse_us);
}

void robot_dog_kin_stand_pulses(uint16_t pulse_us[8])
{
	float x, z;
	uint8_t i;

	if (pulse_us == NULL)
		return;

	for (i = 0; i < ROBOT_DOG_LEG_NUM; i++) {
		x = s_cal[s_cal_index[i]].x0;
		z = ROBOT_DOG_KIN_STAND_Z;
		leg_pulses(i, x, z, &pulse_us[2 * i]);
	}
}

/* Swing phase: cosine-smooth the foot from the rear limit to the front limit
 * while lifting it. */
static float swing_offset(float u, float stride, float lift, float *dz)
{
	float s = 0.5f - 0.5f * cosf(KIN_PI * u);

	*dz = lift * sinf(KIN_PI * u);
	return -0.5f * stride + stride * s;
}

void robot_dog_kin_trot(float phase, float stride_mm, float lift_mm,
			uint16_t pulse_us[8])
{
	uint8_t i;
	float trim;
	bool backward = (stride_mm < 0.0f);
	/* Backward uses crawl (one leg lifted, DUTY 0.78), forward keeps trot
	 * (0.75) unchanged; the stride sign selects between them, so the forward
	 * pulse sequence stays frame-for-frame identical. */
	float duty = backward ? ROBOT_DOG_GAIT_BACK_DUTY : ROBOT_DOG_GAIT_DUTY;
	const float *leg_phase = backward ? s_leg_phase_back : s_leg_phase;

	if (pulse_us == NULL)
		return;

	/* Left/right stride trim: right x(1+trim), left x(1-trim), cancelling the
	 * real robot drifting off a straight line. Forward scales the trim with
	 * stride, so amp = 0 at start and end introduces no left/right offset in
	 * the standing pose. Backward uses its own trim because the forward 0.04
	 * was tuned for the opposite thrust direction and would spin the body. */
	if (backward) {
		trim = clampf(ROBOT_DOG_GAIT_BACK_YAW_TRIM, -1.0f, 1.0f);
	} else {
		trim = ROBOT_DOG_GAIT_YAW_TRIM *
		       ((ROBOT_DOG_GAIT_STRIDE_MM > 0.0f) ?
			(stride_mm / ROBOT_DOG_GAIT_STRIDE_MM) : 0.0f);
		trim = clampf(trim, -1.0f, 1.0f);
	}

	for (i = 0; i < ROBOT_DOG_LEG_NUM; i++) {
		float ph = phase + leg_phase[i];
		/* Model +x may be opposite to the real forward direction; flipped by
		 * ROBOT_DOG_GAIT_DIR. */
		float leg_stride = stride_mm *
				   (1.0f + (s_is_right[i] ? trim : -trim)) *
				   ROBOT_DOG_GAIT_DIR;
		float dx, dz;

		while (ph >= 1.0f)
			ph -= 1.0f;
		while (ph < 0.0f)
			ph += 1.0f;

		if (ph < duty) {
			/* Support phase: the foot moves backwards at constant speed
			 * relative to the body, pushing the body forward. */
			float u = ph / duty;

			dx = 0.5f * leg_stride - leg_stride * u;
			dz = 0.0f;
		} else {
			float u = (ph - duty) / (1.0f - duty);

			dx = swing_offset(u, leg_stride, lift_mm, &dz);
		}

		leg_pulses(i, s_cal[s_cal_index[i]].x0 + dx,
			   ROBOT_DOG_KIN_STAND_Z + dz, &pulse_us[2 * i]);
	}
}
