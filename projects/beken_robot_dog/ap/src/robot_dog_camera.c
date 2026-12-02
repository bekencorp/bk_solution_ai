/**
 * @file robot_dog_camera.c
 * @brief MIPI CSI camera capture path for the robot_dog project.
 *
 * Ported from beken_robot's multimedia_device_service/app_camera.c, trimmed
 * down to what is needed to stream NV12 frames out of the ISP SP channel:
 *
 *   board power -> camera bus -> sensor detect/init/set_format
 *               -> ISP ctlr dev/port init -> MP (flexa) -> SP (frame mode)
 *
 * There is no display, GPU, JPEG or H.264 path here.
 */

#include <common/bk_include.h>
#include <os/os.h>
#include <os/mem.h>

#include <driver/gpio.h>
#include <driver/gpio_types.h>
#include <driver/isp_base.h>
#include "gpio_driver.h"

#include <modules/pm.h>

#include <components/bk_isp_camera.h>
#include <components/bk_camera_isp_ctlr.h>
#include <components/bk_camera_configs.h>
#include <components/bk_camera_sensor.h>
#include <components/bk_camera_bus.h>

#include "robot_dog_camera.h"

#define TAG "robot_dog_camera"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

/* Same Robot V1 AI board wiring as beken_robot:
 *   P70/P71 = SCCB (shared with the sonar, both on the software I2C bus)
 *   P31     = sensor reset
 *   P59     = CSI xclk (CLK_AUXS_CIS)
 *   P32     = camera peripheral 2.8V
 *   P53     = peripheral 3.3V (NAND / CN4 rail)
 */
#define ROBOT_DOG_CAM_SCL        GPIO_70
#define ROBOT_DOG_CAM_SDA        GPIO_71
#define ROBOT_DOG_CAM_RESET      GPIO_31
#define ROBOT_DOG_CAM_XCLK       GPIO_59
#define ROBOT_DOG_CAM_I2C_ID     1

#define ROBOT_DOG_GPIO_PERIPH_3V3 GPIO_53
#define ROBOT_DOG_GPIO_PERIPH_2V8 GPIO_32

static bk_camera_bus_t *s_camera_bus;
static bk_camera_sensor_handle_t s_camera_sensor;
static bk_isp_camera_ctlr_handle_t s_camera_ctlr;
static bool s_camera_open;

bool robot_dog_camera_is_open(void)
{
	return s_camera_open;
}

void robot_dog_camera_board_power_on(void)
{
	static bool s_board_powered;

	if (s_board_powered)
		return;

	gpio_dev_unmap(ROBOT_DOG_GPIO_PERIPH_3V3);
	(void)bk_gpio_enable_output(ROBOT_DOG_GPIO_PERIPH_3V3);
	(void)bk_gpio_pull_up(ROBOT_DOG_GPIO_PERIPH_3V3);
	(void)bk_gpio_set_output_high(ROBOT_DOG_GPIO_PERIPH_3V3);

	gpio_dev_unmap(ROBOT_DOG_GPIO_PERIPH_2V8);
	(void)bk_gpio_enable_output(ROBOT_DOG_GPIO_PERIPH_2V8);
	(void)bk_gpio_pull_up(ROBOT_DOG_GPIO_PERIPH_2V8);
	(void)bk_gpio_set_output_high(ROBOT_DOG_GPIO_PERIPH_2V8);

	s_board_powered = true;
}

static bk_err_t camera_sensor_ldo_on(void)
{
	pm_auxldo_ctrl_cfg_t cfg = {0};

	cfg.ldo = AUXLDOS_SEL_1P8V;
	cfg.out = PM_AUXLDO_1P8V_OUT_1P8V;
	cfg.state = PM_AUXLDO_ENABLE;
	cfg.user = PM_AUXLDO_USER_CAMERA;
	if (bk_pm_auxldo_ctrl_vote(&cfg) != BK_OK) {
		LOGE("1.8v ldo vote failed\r\n");
		return BK_FAIL;
	}

	cfg = (pm_auxldo_ctrl_cfg_t){0};
	cfg.ldo = AUXLDOS_SEL_1P2V;
	cfg.out = PM_AUXLDO_1P2V_OUT_1P2V;
	cfg.state = PM_AUXLDO_ENABLE;
	cfg.user = PM_AUXLDO_USER_CAMERA;
	if (bk_pm_auxldo_ctrl_vote(&cfg) != BK_OK) {
		LOGE("1.2v ldo vote failed\r\n");
		return BK_FAIL;
	}

	rtos_delay_milliseconds(1);

	return BK_OK;
}

static void camera_sensor_ldo_off(void)
{
	pm_auxldo_ctrl_cfg_t cfg = {0};

	cfg.ldo = AUXLDOS_SEL_1P8V;
	cfg.out = PM_AUXLDO_1P8V_OUT_1P8V;
	cfg.state = PM_AUXLDO_DISABLE;
	cfg.user = PM_AUXLDO_USER_CAMERA;
	bk_pm_auxldo_ctrl_vote(&cfg);

	cfg = (pm_auxldo_ctrl_cfg_t){0};
	cfg.ldo = AUXLDOS_SEL_1P2V;
	cfg.out = PM_AUXLDO_1P2V_OUT_1P2V;
	cfg.state = PM_AUXLDO_DISABLE;
	cfg.user = PM_AUXLDO_USER_CAMERA;
	bk_pm_auxldo_ctrl_vote(&cfg);
}

static bk_err_t camera_sensor_mirror(bool hmirror, bool vflip)
{
	bk_err_t ret;

	ret = bk_camera_sensor_set_hmirror(s_camera_sensor, hmirror);
	if ((ret != AVDK_ERR_OK) && (ret != AVDK_ERR_UNSUPPORTED))
		return ret;

	ret = bk_camera_sensor_set_vflip(s_camera_sensor, vflip);
	if ((ret != AVDK_ERR_OK) && (ret != AVDK_ERR_UNSUPPORTED))
		return ret;

	return BK_OK;
}

static bk_err_t camera_sensor_turn_on(bk_isp_camera_ctlr_config_t *isp_config)
{
	bk_camera_bus_config_t bus_config = CSI_CAM_BUS_I2C1_8BIT_2000TIMEOUT();
	bk_camera_sensor_config_t sensor_config = {0};
	bk_camera_sensor_format_array_t format_array = {0};
	bk_camera_sensor_format_t format;
	uint32_t i;
	bk_err_t ret;

	bus_config.pin_scl = ROBOT_DOG_CAM_SCL;
	bus_config.pin_sda = ROBOT_DOG_CAM_SDA;
	bus_config.i2c_id = ROBOT_DOG_CAM_I2C_ID;
	bus_config.pin_xclk = ROBOT_DOG_CAM_XCLK;

	sensor_config.pin_reset = ROBOT_DOG_CAM_RESET;
	sensor_config.pin_pwdn = BK_CAMERA_PIN_INVALID;

	s_camera_bus = bk_camera_bus_new(&bus_config);
	if (s_camera_bus == NULL) {
		LOGE("camera bus new failed\r\n");
		return BK_FAIL;
	}

	ret = bk_camera_bus_enable(s_camera_bus);
	if (ret != BK_OK) {
		LOGE("camera bus enable failed: %d\r\n", ret);
		return ret;
	}

	sensor_config.bus = s_camera_bus;
	s_camera_sensor = bk_camera_sensor_auto_detect(&sensor_config, CSI_CAMERA_PORT);
	if (s_camera_sensor == NULL) {
		LOGE("no camera sensor detected\r\n");
		return BK_ERR_NOT_FOUND;
	}

	ret = bk_camera_sensor_query_support_formats(s_camera_sensor, &format_array);
	if ((ret != BK_OK) || (format_array.size == 0)) {
		LOGE("query sensor formats failed: %d\r\n", ret);
		return BK_FAIL;
	}

	for (i = 0; i < format_array.size; i++) {
		if ((format_array.format_array[i].width == ROBOT_DOG_CAMERA_SENSOR_W) &&
		    (format_array.format_array[i].height == ROBOT_DOG_CAMERA_SENSOR_H) &&
		    (format_array.format_array[i].fps == ROBOT_DOG_CAMERA_SENSOR_FPS))
			break;
	}

	if (i >= format_array.size) {
		LOGE("sensor has no %dx%d@%d mode\r\n", ROBOT_DOG_CAMERA_SENSOR_W,
		     ROBOT_DOG_CAMERA_SENSOR_H, ROBOT_DOG_CAMERA_SENSOR_FPS);
		return BK_ERR_NOT_FOUND;
	}

	isp_config->input_pixel_fmt = format_array.format_array[i].output_pixel_fmt;
	isp_config->sensor_object = bk_camera_sensor_get_sensor_object(s_camera_sensor);
	if (isp_config->sensor_object == NULL) {
		LOGE("sensor object is NULL\r\n");
		return BK_FAIL;
	}

	ret = bk_camera_sensor_init(s_camera_sensor);
	if (ret != BK_OK) {
		LOGE("sensor init failed: %d\r\n", ret);
		return ret;
	}

	format.width = ROBOT_DOG_CAMERA_SENSOR_W;
	format.height = ROBOT_DOG_CAMERA_SENSOR_H;
	format.fps = ROBOT_DOG_CAMERA_SENSOR_FPS;

	/* GC2053 mirror bits must be set before the MIPI stream starts in
	 * set_format, and again afterwards to cover the mode switch. */
	ret = camera_sensor_mirror(true, false);
	if (ret != BK_OK) {
		LOGE("apply mirror failed: %d\r\n", ret);
		return ret;
	}

	ret = bk_camera_sensor_set_format(s_camera_sensor, &format);
	if (ret != BK_OK) {
		LOGE("sensor set format failed: %d\r\n", ret);
		return ret;
	}

	ret = camera_sensor_mirror(true, false);
	if (ret != BK_OK) {
		LOGE("apply mirror after set_format failed: %d\r\n", ret);
		return ret;
	}

	return BK_OK;
}

static bk_err_t camera_isp_turn_on(bk_isp_camera_ctlr_config_t *isp_config)
{
	bk_isp_camera_channel_config_t instance;
	bk_err_t ret;

	ret = bk_camera_isp_ctlr_new(&s_camera_ctlr);
	if (ret != BK_OK) {
		LOGE("isp ctlr new failed: %d\r\n", ret);
		return ret;
	}

	ret = bk_isp_camera_dev_init(s_camera_ctlr);
	if (ret != BK_OK) {
		LOGE("isp dev init failed: %d\r\n", ret);
		return ret;
	}

	ret = bk_isp_camera_port_init(s_camera_ctlr, isp_config);
	if (ret != BK_OK) {
		LOGE("isp port init failed: %d\r\n", ret);
		return ret;
	}

	instance = (bk_isp_camera_channel_config_t)CAM_MP_NV12_RB_INSTANCE_CONFIG(
		ROBOT_DOG_CAMERA_MP_W, ROBOT_DOG_CAMERA_MP_H);
	instance.port_id = ISP_MP_CHN_ID;
	instance.enable_flexa = 1;
	instance.work_mode = 1;
	instance.format = BK_PIXEL_FORMAT_NV12;

	ret = bk_isp_camera_channel_open(s_camera_ctlr, ISP_MP_CHN_ID, &instance);
	if (ret != BK_OK) {
		LOGE("MP channel open failed: %d\r\n", ret);
		return ret;
	}

	instance = (bk_isp_camera_channel_config_t)CAM_MP_NV12_RB_INSTANCE_CONFIG(
		ROBOT_DOG_CAMERA_SP_W, ROBOT_DOG_CAMERA_SP_H);
	instance.port_id = ISP_MIPI_PORT_ID;
	instance.enable_flexa = 0;
	instance.work_mode = 0;
	instance.buf_cnt = 2;
	instance.format = BK_PIXEL_FORMAT_NV12;

	ret = bk_isp_camera_channel_open(s_camera_ctlr, ISP_SP_CHN_ID, &instance);
	if (ret != BK_OK) {
		LOGE("SP channel open failed: %d\r\n", ret);
		return ret;
	}

	return BK_OK;
}

static void camera_isp_turn_off(void)
{
	if (s_camera_ctlr == NULL)
		return;

	if (bk_isp_camera_channel_state_get(s_camera_ctlr, ISP_SP_CHN_ID) ==
	    ISP_CHANNEL_STATE_TURN_ON)
		bk_isp_camera_channel_close(s_camera_ctlr, ISP_SP_CHN_ID);

	if (bk_isp_camera_channel_state_get(s_camera_ctlr, ISP_MP_CHN_ID) ==
	    ISP_CHANNEL_STATE_TURN_ON)
		bk_isp_camera_channel_close(s_camera_ctlr, ISP_MP_CHN_ID);

	bk_isp_camera_deinit(s_camera_ctlr);
	bk_isp_camera_delete(s_camera_ctlr);
	s_camera_ctlr = NULL;
}

static void camera_sensor_turn_off(void)
{
	if (s_camera_bus != NULL) {
		bk_camera_bus_disable(s_camera_bus);
		bk_camera_bus_delete(s_camera_bus);
		s_camera_bus = NULL;
	}

	if (s_camera_sensor != NULL) {
		bk_camera_sensor_destroy(s_camera_sensor);
		s_camera_sensor = NULL;
	}
}

bk_err_t robot_dog_camera_open(void)
{
	bk_isp_camera_ctlr_config_t isp_config;
	bk_err_t ret;

	if (s_camera_open) {
		LOGI("camera already open\r\n");
		return BK_OK;
	}

	robot_dog_camera_board_power_on();

	rtos_delay_milliseconds(100);

	ret = camera_sensor_ldo_on();
	if (ret != BK_OK)
		goto err_power;

	isp_config = (bk_isp_camera_ctlr_config_t)CAM_CSI_DEFAULT_RAW10_CONFIG(
		ROBOT_DOG_CAMERA_SENSOR_W, ROBOT_DOG_CAMERA_SENSOR_H,
		ROBOT_DOG_CAMERA_SENSOR_FPS);

	ret = camera_sensor_turn_on(&isp_config);
	if (ret != BK_OK)
		goto err_sensor;

	ret = camera_isp_turn_on(&isp_config);
	if (ret != BK_OK) {
		camera_isp_turn_off();
		goto err_sensor;
	}

	s_camera_open = true;
	LOGI("camera open: sensor %dx%d@%d, MP %dx%d, SP %dx%d NV12\r\n",
	     ROBOT_DOG_CAMERA_SENSOR_W, ROBOT_DOG_CAMERA_SENSOR_H,
	     ROBOT_DOG_CAMERA_SENSOR_FPS, ROBOT_DOG_CAMERA_MP_W,
	     ROBOT_DOG_CAMERA_MP_H, ROBOT_DOG_CAMERA_SP_W, ROBOT_DOG_CAMERA_SP_H);

	return BK_OK;

err_sensor:
	camera_sensor_turn_off();
err_power:
	camera_sensor_ldo_off();
	return ret;
}

bk_err_t robot_dog_camera_close(void)
{
	if (!s_camera_open) {
		LOGI("camera already closed\r\n");
		return BK_OK;
	}

	camera_isp_turn_off();
	camera_sensor_turn_off();
	camera_sensor_ldo_off();

	s_camera_open = false;
	LOGI("camera closed\r\n");

	return BK_OK;
}

bk_err_t robot_dog_camera_read_frame(uint8_t *frame, uint32_t size, uint32_t timeout_ms)
{
	if (!s_camera_open || (s_camera_ctlr == NULL))
		return BK_ERR_NOT_INIT;

	if ((frame == NULL) || (size < ROBOT_DOG_CAMERA_SP_NV12_BYTES))
		return BK_ERR_PARAM;

	return bk_isp_camera_read(s_camera_ctlr, ISP_SP_CHN_ID, frame, size, timeout_ms);
}
