/**
 * @file robot_dog_camera.h
 * @brief MIPI CSI camera (GC2053) opened for ISP SP-channel frame capture.
 *
 * Only the capture path is ported from the beken_robot project: no display,
 * no GPU, no encoder. The SP channel produces NV12 frames that can be fed
 * straight into a model later.
 *
 * P70/P71 (CN4 pin12/13) are shared between the camera SCCB and the sonar's
 * hardware I2C0, so camera and sonar are mutually exclusive: opening the
 * camera closes the sonar, and the sonar refuses to start while the camera is
 * open.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <common/bk_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Sensor mode. GC2053 does not offer a 640x480@20 mode, and the ISP output
 * must not be larger than the sensor output. */
#define ROBOT_DOG_CAMERA_SENSOR_W      1280
#define ROBOT_DOG_CAMERA_SENSOR_H      720
#define ROBOT_DOG_CAMERA_SENSOR_FPS    20

/* MP channel: flexa (hardware buffer) output, opened because the ISP pipeline
 * expects the main path to run. Nothing consumes it in this project. */
#define ROBOT_DOG_CAMERA_MP_W          400
#define ROBOT_DOG_CAMERA_MP_H          320

/* SP channel: frame mode, read out with robot_dog_camera_read_frame(). */
#define ROBOT_DOG_CAMERA_SP_W          640
#define ROBOT_DOG_CAMERA_SP_H          480
#define ROBOT_DOG_CAMERA_SP_NV12_BYTES \
	((uint32_t)ROBOT_DOG_CAMERA_SP_W * ROBOT_DOG_CAMERA_SP_H * 3U / 2U)

#define ROBOT_DOG_CAMERA_READ_TIMEOUT_MS 1500U

/**
 * @brief Raise the board 3.3V / 2.8V peripheral rails the camera module needs.
 *
 * Idempotent. Called from ap_main() at boot, the same way beken_robot calls
 * media_board_power_on(), so the module is powered and settled well before the
 * first SCCB access.
 */
void robot_dog_camera_board_power_on(void);

/**
 * @brief Power on the camera module and open the ISP MP + SP channels.
 *
 * Closes the sonar first (shared P70/P71 pads).
 *
 * @return BK_OK on success
 */
bk_err_t robot_dog_camera_open(void);

/**
 * @brief Close the ISP channels and power the camera down.
 */
bk_err_t robot_dog_camera_close(void);

/**
 * @brief Whether the camera is currently open.
 */
bool robot_dog_camera_is_open(void);

/**
 * @brief Read one NV12 frame from the ISP SP channel.
 *
 * @param frame      Output buffer, at least @ref ROBOT_DOG_CAMERA_SP_NV12_BYTES
 * @param size       Size of @p frame in bytes
 * @param timeout_ms Read timeout in milliseconds
 *
 * @return BK_OK on success
 */
bk_err_t robot_dog_camera_read_frame(uint8_t *frame, uint32_t size, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
