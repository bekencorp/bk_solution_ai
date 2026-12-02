/**
 * @file robot_dog_sonar.c
 * @brief I2C ultrasonic range sensor driver for the robot_dog project.
 */

#include <common/bk_include.h>
#include <os/os.h>
#include <driver/i2c_types.h>
#include <modules/pm.h>
#include "sw_i2c.h"
#include "robot_dog_sonar.h"

#define TAG "robot_dog_sonar"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define SONAR_SCL_PIN GPIO_70
#define SONAR_SDA_PIN GPIO_71

static sw_i2c_handle_t *s_sonar_bus;
static bool s_sonar_ready;

/* P70/P71 pads are supplied by VCCGPIO, fed from the SoC 2.8V AUX LDO. The vote
 * is a per-user bitmask shared with the camera, and bk_camera_bus_disable()
 * clears that bit on camera close, so it is re-voted per access instead of once
 * at init. Voting again while the bit is already set is harmless. */
static void sonar_pad_power_on(void)
{
	pm_auxldo_ctrl_cfg_t cfg = {0};

	cfg.ldo = AUXLDOS_SEL_2P8V;
	cfg.out = PM_AUXLDO_2P8V_OUT_2P8V;
	cfg.state = PM_AUXLDO_ENABLE;
	cfg.user = PM_AUXLDO_USER_CAMERA;

	if (bk_pm_auxldo_ctrl_vote(&cfg) != BK_OK)
		LOGE("2.8v aux ldo vote failed\r\n");
}

static bk_err_t sonar_write_reg(uint8_t reg, const uint8_t *data, uint32_t len)
{
	i2c_mem_param_t param = {0};

	sonar_pad_power_on();

	param.dev_addr = ROBOT_DOG_SONAR_I2C_ADDR;
	param.mem_addr = reg;
	param.mem_addr_size = I2C_MEM_ADDR_SIZE_8BIT;
	param.data = (uint8_t *)data;
	param.data_size = len;

	return sw_i2c_memory_write(s_sonar_bus, &param);
}

static bk_err_t sonar_read_reg(uint8_t reg, uint8_t *data, uint32_t len)
{
	i2c_mem_param_t param = {0};
	uint8_t reg_addr = reg;
	bk_err_t ret;

	sonar_pad_power_on();

	/* Two transfers on purpose: the module does not answer a combined
	 * repeated-START read, it keeps the register pointer latched by the write. */
	param.dev_addr = ROBOT_DOG_SONAR_I2C_ADDR;
	param.mem_addr = reg;
	param.mem_addr_size = I2C_MEM_ADDR_SIZE_8BIT;
	param.data = &reg_addr;
	param.data_size = 0;

	ret = sw_i2c_memory_write(s_sonar_bus, &param);
	if (ret != BK_OK)
		return ret;

	return sw_i2c_master_read(s_sonar_bus, ROBOT_DOG_SONAR_I2C_ADDR, data, len,
				  ROBOT_DOG_SONAR_TIMEOUT_MS);
}

bk_err_t robot_dog_sonar_init(void)
{
	sw_i2c_config_t cfg = {0};
	uint8_t dump[9];
	bk_err_t ret;

	if (s_sonar_ready)
		return BK_OK;

	/* P70/P71 are also the camera's SCCB, which the ISP keeps writing to for
	 * exposure/gain updates while the camera streams. Running the sonar on the
	 * same software I2C driver puts both on its global bus mutex, so the two
	 * can never drive the pins in the middle of each other's transfer. A
	 * hardware I2C0 could not be serialised against it and locked up for good
	 * after the first SCL timeout. */
	sonar_pad_power_on();

	cfg.scl_pin = SONAR_SCL_PIN;
	cfg.sda_pin = SONAR_SDA_PIN;

	s_sonar_bus = sw_i2c_init(&cfg);
	if (s_sonar_bus == NULL) {
		LOGE("sw i2c init failed\r\n");
		return BK_FAIL;
	}

	s_sonar_ready = true;

	/* Probe once so a missing module shows up here, not on the first read. */
	ret = sonar_read_reg(ROBOT_DOG_SONAR_REG_DISTANCE, dump, sizeof(dump));
	if (ret != BK_OK) {
		LOGE("no answer from sonar at 0x%02x: %d\r\n",
		     (unsigned int)ROBOT_DOG_SONAR_I2C_ADDR, ret);
		robot_dog_sonar_deinit();
		return ret;
	}

	LOGI("sonar ready at 0x%02x\r\n", (unsigned int)ROBOT_DOG_SONAR_I2C_ADDR);
	LOGI("regs[00-08]: %02x %02x %02x %02x %02x %02x %02x %02x %02x\r\n",
	     dump[0], dump[1], dump[2], dump[3], dump[4],
	     dump[5], dump[6], dump[7], dump[8]);

	return BK_OK;
}

bk_err_t robot_dog_sonar_deinit(void)
{
	bk_err_t ret;

	if (!s_sonar_ready)
		return BK_OK;

	s_sonar_ready = false;
	ret = sw_i2c_deinit(s_sonar_bus);
	s_sonar_bus = NULL;

	return ret;
}

bk_err_t robot_dog_sonar_read_distance_mm(uint16_t *distance_mm)
{
	uint8_t buf[2];
	uint16_t raw;
	bk_err_t ret;

	if (!distance_mm)
		return BK_ERR_NULL_PARAM;

	if (!s_sonar_ready)
		return BK_ERR_NOT_INIT;

	ret = sonar_read_reg(ROBOT_DOG_SONAR_REG_DISTANCE, buf, sizeof(buf));
	if (ret != BK_OK)
		return ret;

	raw = (uint16_t)(buf[0] | ((uint16_t)buf[1] << 8));
	if (raw == ROBOT_DOG_SONAR_NO_ECHO) {
		*distance_mm = ROBOT_DOG_SONAR_NO_ECHO;
		return BK_ERR_NOT_FOUND;
	}

	*distance_mm = raw;
	return BK_OK;
}

bk_err_t robot_dog_sonar_set_led_rgb(uint8_t led, uint8_t r, uint8_t g, uint8_t b)
{
	uint8_t mode = ROBOT_DOG_SONAR_LED_MODE_SOLID;
	uint8_t rgb[3];
	bk_err_t ret;

	if (!s_sonar_ready)
		return BK_ERR_NOT_INIT;

	if ((led != ROBOT_DOG_SONAR_LED_ALL) && (led != ROBOT_DOG_SONAR_LED_1) &&
	    (led != ROBOT_DOG_SONAR_LED_2))
		return BK_ERR_PARAM;

	/* Leave breathing mode first, otherwise the colour registers are ignored. */
	ret = sonar_write_reg(ROBOT_DOG_SONAR_REG_LED_MODE, &mode, 1);
	if (ret != BK_OK)
		return ret;

	rgb[0] = r;
	rgb[1] = g;
	rgb[2] = b;

	if (led == ROBOT_DOG_SONAR_LED_ALL) {
		ret = sonar_write_reg(ROBOT_DOG_SONAR_REG_LED1_RGB, rgb, sizeof(rgb));
		if (ret != BK_OK)
			return ret;

		return sonar_write_reg(ROBOT_DOG_SONAR_REG_LED2_RGB, rgb, sizeof(rgb));
	}

	return sonar_write_reg((led == ROBOT_DOG_SONAR_LED_1) ?
			       ROBOT_DOG_SONAR_REG_LED1_RGB : ROBOT_DOG_SONAR_REG_LED2_RGB,
			       rgb, sizeof(rgb));
}
