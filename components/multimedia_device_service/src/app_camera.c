// Copyright 2020-2021 Beken
// Ported from doorbell reference project for beken_robot multimedia_device_service component.
// MIPI CSI / DVP camera + ISP controller helpers.

#include <common/bk_include.h>
#include <os/mem.h>
#include <os/str.h>
#include <os/os.h>
#include <driver/int.h>
#include <common/bk_err.h>
#if CONFIG_TP
#include <driver/drv_tp.h>
#endif

#include "app_camera.h"

#include <components/bk_isp_camera.h>
#include <components/bk_camera_isp_ctlr.h>
#include <components/bk_camera_configs.h>
#include <avdk_check.h>

#include <driver/gpio.h>
#include <driver/gpio_types.h>
#include "gpio_driver.h"

#include <driver/i2c.h>
#include <driver/mipi_csi.h>
#include <components/bk_camera_sensor.h>
#include <components/bk_camera_bus.h>

#include <sys_types.h>
#include <modules/pm.h>

#define TAG "bkmm-cam"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)
#define LOGD(...) BK_LOGD(TAG, ##__VA_ARGS__)

typedef struct {
    isp_handle_t isp_handle;
    mipi_csi_handle_t csi_handle;
    bk_camera_sensor_handle_t sensor_handle;
    bk_camera_sensor_handle_t dvp_sensor_handle;
    bk_camera_sensor_handle_t mipi_sensor_handle;
    bk_isp_camera_ctlr_handle_t camera_ctlr_handle;
} isp_csi_cam_handle_t;

static isp_csi_cam_handle_t isp_cam_handle = {0};

static camera_board_config_t *camera_board_config = NULL;

static avdk_err_t app_isp_sensor_apply_mirror(bk_camera_sensor_handle_t handle, bool hmirror, bool vflip)
{
    avdk_err_t ret;

    if (handle == NULL)
    {
        return AVDK_ERR_INVAL;
    }

    ret = bk_camera_sensor_set_hmirror(handle, hmirror);
    if (ret != AVDK_ERR_OK && ret != AVDK_ERR_UNSUPPORTED)
    {
        return ret;
    }

    ret = bk_camera_sensor_set_vflip(handle, vflip);
    if (ret != AVDK_ERR_OK && ret != AVDK_ERR_UNSUPPORTED)
    {
        return ret;
    }

    return AVDK_ERR_OK;
}

#if CONFIG_TP
static bool app_camera_tp_suspend(void)
{
    if (drv_tp_suspend() != BK_OK)
    {
        LOGW("%s, drv_tp_suspend failed\n", __func__);
        return false;
    }

    return true;
}

static void app_camera_tp_resume(bool suspended)
{
    if (!suspended)
    {
        return;
    }

    if (drv_tp_resume() != BK_OK)
    {
        LOGW("%s, drv_tp_resume failed\n", __func__);
    }
}
#endif

/**
 * @brief Vote MIPI camera AuxLDOs (1.8V iovdd + 1.2V dvdd) on/off.
 *
 * Single owner of PM_AUXLDO_USER_CAMERA. Used internally by
 * app_isp_mipi_camera_turn_on/off. Higher layers MUST NOT vote
 * PM_AUXLDO_USER_CAMERA themselves to avoid double-voting.
 */
static avdk_err_t app_mipi_camera_power_enable(bool enable)
{
    int ldo_en = enable ? PM_AUXLDO_ENABLE : PM_AUXLDO_DISABLE;
    LOGI("%s, iovdd dvdd enable: %d\n", __func__, ldo_en);

    pm_auxldo_ctrl_cfg_t auxldo_cfg = {0};
    auxldo_cfg.ldo   = AUXLDOS_SEL_1P8V;
    auxldo_cfg.out   = PM_AUXLDO_1P8V_OUT_1P8V;
    auxldo_cfg.user  = PM_AUXLDO_USER_CAMERA;
    auxldo_cfg.state = ldo_en;
    AVDK_RETURN_ON_ERROR(bk_pm_auxldo_ctrl_vote(&auxldo_cfg), TAG, "camera 1p8v ldo vote failed");

    auxldo_cfg = (pm_auxldo_ctrl_cfg_t){0};
    auxldo_cfg.ldo   = AUXLDOS_SEL_1P2V;
    auxldo_cfg.out   = PM_AUXLDO_1P2V_OUT_1P2V;
    auxldo_cfg.user  = PM_AUXLDO_USER_CAMERA;
    auxldo_cfg.state = ldo_en;
    AVDK_RETURN_ON_ERROR(bk_pm_auxldo_ctrl_vote(&auxldo_cfg), TAG, "camera 1p2v ldo vote failed");
    rtos_delay_milliseconds(1);
    return AVDK_ERR_OK;
}

void *app_isp_handle_get(void)
{
    return isp_cam_handle.isp_handle;
}

int app_isp_camera_turn_off(void)
{
    LOGI("%s\n", __func__);

    avdk_err_t ret = AVDK_ERR_OK;

    if (bk_isp_camera_channel_state_get(isp_cam_handle.camera_ctlr_handle, ISP_SP_CHN_ID) == ISP_CHANNEL_STATE_TURN_ON)
    {
        ret = bk_isp_camera_channel_close(isp_cam_handle.camera_ctlr_handle, ISP_SP_CHN_ID);
        if (ret != AVDK_ERR_OK)
        {
            LOGE("%s, bk_isp_camera_channel_close SP failed: %d\n", __func__, ret);
            return ret;
        }
    }

    if (bk_isp_camera_channel_state_get(isp_cam_handle.camera_ctlr_handle, ISP_MP_CHN_ID) == ISP_CHANNEL_STATE_TURN_ON)
    {
        ret = bk_isp_camera_channel_close(isp_cam_handle.camera_ctlr_handle, ISP_MP_CHN_ID);
        if (ret != AVDK_ERR_OK)
        {
            LOGE("%s, bk_isp_camera_channel_close MP failed: %d\n", __func__, ret);
            return ret;
        }
    }

    if (isp_cam_handle.camera_ctlr_handle)
    {
        ret = bk_isp_camera_deinit(isp_cam_handle.camera_ctlr_handle);
        if (ret != AVDK_ERR_OK)
        {
            LOGE("%s, bk_isp_camera_deinit failed: %d\n", __func__, ret);
            return ret;
        }

        ret = bk_isp_camera_delete(isp_cam_handle.camera_ctlr_handle);
        if (ret != AVDK_ERR_OK)
        {
            LOGE("%s, bk_isp_camera_delete failed: %d\n", __func__, ret);
            return ret;
        }

        isp_cam_handle.camera_ctlr_handle = NULL;
    }

    bk_camera_bus_t *bus = bk_camera_bus_get();
    if (bus != NULL)
    {
        avdk_err_t bus_ret = bk_camera_bus_disable(bus);
        if (bus_ret != AVDK_ERR_OK)
        {
            LOGW("%s, bk_camera_bus_disable failed: %d\n", __func__, bus_ret);
        }
        bus_ret = bk_camera_bus_delete(bus);
        if (bus_ret != AVDK_ERR_OK)
        {
            LOGW("%s, bk_camera_bus_delete failed: %d\n", __func__, bus_ret);
        }
    }

    isp_cam_handle.isp_handle = NULL;
    if (isp_cam_handle.sensor_handle)
    {
        bk_camera_sensor_destroy(isp_cam_handle.sensor_handle);
        isp_cam_handle.sensor_handle = NULL;
    }
    if (isp_cam_handle.dvp_sensor_handle)
    {
        bk_camera_sensor_destroy(isp_cam_handle.dvp_sensor_handle);
        isp_cam_handle.dvp_sensor_handle = NULL;
    }
    if (isp_cam_handle.mipi_sensor_handle)
    {
        bk_camera_sensor_destroy(isp_cam_handle.mipi_sensor_handle);
        isp_cam_handle.mipi_sensor_handle = NULL;
    }

    /* Release MIPI camera AuxLDOs after the controller/bus/sensor are torn down.
     * DVP/UVC paths in this function only run when the previous turn_on was MIPI,
     * so unconditional release here is safe (idempotent vote). */
    AVDK_RETURN_ON_ERROR(app_mipi_camera_power_enable(false), TAG, "app_mipi_camera_power_enable disable");

    return AVDK_ERR_OK;
}

int app_isp_dvp_camera_turn_on(camera_parameters_ext_t *paramters)
{
    bk_err_t ret = BK_OK;

    AVDK_GOTO_ON_FALSE(paramters, AVDK_ERR_INVAL, err, TAG, "paramters is null");
    AVDK_GOTO_ON_FALSE(camera_board_config, AVDK_ERR_INVAL, err, TAG, "camera_board_config is null");

    bk_isp_camera_ctlr_config_t isp_ctlr_config = CAM_DVP_DEFAULT_RAW8_CONFIG(paramters->camera_width, paramters->camera_height, paramters->fps);
    bk_camera_bus_t *bus = NULL;
    bk_camera_bus_config_t bus_config = DVP_CAM_BUS_I2C1_8BIT_2000TIMEOUT();
    bus_config.pin_scl = camera_board_config->mipi.pin_scl;
    bus_config.pin_sda = camera_board_config->mipi.pin_sda;
    bus_config.i2c_id = camera_board_config->mipi.i2c_id;
    bus_config.pin_xclk = camera_board_config->mipi.pin_xclk;

    bk_camera_sensor_config_t sensor_config = {
        .pin_reset = camera_board_config->mipi.pin_reset,
        .pin_pwdn = camera_board_config->mipi.pin_pwdn,
    };

    if (paramters->camera_width > camera_board_config->mipi.sensor_max_width || paramters->camera_width == 0)
    {
        paramters->camera_width = camera_board_config->mipi.sensor_max_width;
    }
    if (paramters->camera_height > camera_board_config->mipi.sensor_max_height || paramters->camera_height == 0)
    {
        paramters->camera_height = camera_board_config->mipi.sensor_max_height;
    }
    if (paramters->fps > camera_board_config->mipi.sensor_fps || paramters->fps == 0)
    {
        paramters->fps = camera_board_config->mipi.sensor_fps;
    }

    LOGI("%s width: %d, height: %d, fps: %d\n", __func__, paramters->camera_width, paramters->camera_height, paramters->fps);

    bus = bk_camera_bus_new(&bus_config);
    AVDK_GOTO_ON_FALSE(bus, AVDK_ERR_GENERIC, err, TAG, "camera bus new failed");
    AVDK_GOTO_ON_ERROR(bk_camera_bus_enable(bus), err, TAG, "camera bus enable failed");

    sensor_config.bus = bus;
    isp_cam_handle.sensor_handle = bk_camera_sensor_auto_detect(&sensor_config, DVP_CAMERA_PORT);
    AVDK_RETURN_ON_FALSE(isp_cam_handle.sensor_handle, AVDK_ERR_GENERIC, TAG, "sensor handle is NULL");

    const void *sensor_object = bk_camera_sensor_get_sensor_object(isp_cam_handle.sensor_handle);
    AVDK_RETURN_ON_FALSE(sensor_object, AVDK_ERR_GENERIC, TAG, "sensor object is NULL");
    isp_ctlr_config.sensor_object = sensor_object;

    /* Pull sensor's native output pixel format from its supported-format table
     * (declared per-device in xxx_format_array[]); the macro no longer sets it.
     * Prefer the entry matching the requested (w,h,fps); fall back to [0]. */
    {
        bk_camera_sensor_format_array_t format_array = {0};
        if (bk_camera_sensor_query_support_formats(isp_cam_handle.sensor_handle, &format_array) == AVDK_ERR_OK
            && format_array.size > 0)
        {
            uint32_t i;
            isp_ctlr_config.input_pixel_fmt = format_array.format_array[0].output_pixel_fmt;
            for (i = 0; i < format_array.size; i++)
            {
                if (format_array.format_array[i].width  == paramters->camera_width
                    && format_array.format_array[i].height == paramters->camera_height
                    && format_array.format_array[i].fps    == paramters->fps)
                {
                    isp_ctlr_config.input_pixel_fmt = format_array.format_array[i].output_pixel_fmt;
                    break;
                }
            }
        }
    }

    AVDK_RETURN_ON_ERROR(bk_camera_isp_ctlr_new(&isp_cam_handle.camera_ctlr_handle), TAG, "bk_camera_isp_ctlr_new failed");
    bk_camera_isp_ctlr_t *control = __containerof(isp_cam_handle.camera_ctlr_handle, bk_camera_isp_ctlr_t, ops);
    AVDK_RETURN_ON_FALSE(control, AVDK_ERR_GENERIC, TAG, "control is NULL");

    AVDK_GOTO_ON_ERROR(bk_isp_camera_dev_init(isp_cam_handle.camera_ctlr_handle), err, TAG, "bk_isp_camera_dev_init failed");
    isp_cam_handle.isp_handle = control->isp_handle;

    AVDK_GOTO_ON_ERROR(bk_isp_camera_port_init(isp_cam_handle.camera_ctlr_handle, &isp_ctlr_config), err, TAG, "bk_dvp_port_init failed");

    uint16_t isp_output_width = (paramters->isp_output_width != 0) ? paramters->isp_output_width : paramters->camera_width;
    uint16_t isp_output_height = (paramters->isp_output_height != 0) ? paramters->isp_output_height : paramters->camera_height;
    LOGI("ISP output: %dx%d (camera input: %dx%d)\n", isp_output_width, isp_output_height, paramters->camera_width, paramters->camera_height);

    bk_isp_camera_channel_config_t instance = CAM_MP_NV12_RB_INSTANCE_CONFIG(isp_output_width, isp_output_height);
    instance.port_id = 1;

    ret = bk_isp_camera_channel_open(isp_cam_handle.camera_ctlr_handle, ISP_MP_CHN_ID, &instance);
    if (ret != AVDK_ERR_OK)
    {
        LOGE("%s, %d, bk_isp_camera_open failed ret: %d\n", __func__, __LINE__, ret);
    }

    bk_camera_sensor_init(isp_cam_handle.sensor_handle);
    bk_camera_sensor_format_t format = {
        .width = paramters->camera_width,
        .height = paramters->camera_height,
        .fps = paramters->fps,
    };
    bk_camera_sensor_set_format(isp_cam_handle.sensor_handle, &format);

    return AVDK_ERR_OK;

err:
    return AVDK_ERR_GENERIC;
}

static int app_isp_mipi_sensor_turn_on(const camera_board_config_t *config, bk_isp_camera_ctlr_config_t *isp_ctlr_config)
{
    bk_err_t ret = BK_OK;
    bk_camera_bus_t *bus = NULL;

    AVDK_GOTO_ON_FALSE(config, AVDK_ERR_INVAL, err, TAG, "config is null");

    bk_camera_bus_config_t bus_config = CSI_CAM_BUS_I2C1_8BIT_2000TIMEOUT();
    bus_config.pin_scl = config->mipi.pin_scl;
    bus_config.pin_sda = config->mipi.pin_sda;
    bus_config.i2c_id = config->mipi.i2c_id;
    bus_config.pin_xclk = config->mipi.pin_xclk;
    LOGI("%s i2c id: %d, sda: %d, scl: %d\n", __func__, bus_config.i2c_id, bus_config.pin_sda, bus_config.pin_scl);
    bk_camera_sensor_config_t sensor_config = {
        .pin_reset = config->mipi.pin_reset,
        .pin_pwdn = config->mipi.pin_pwdn,
    };

    LOGI("%s width: %d, height: %d, fps: %d\n", __func__, config->mipi.sensor_max_width, config->mipi.sensor_max_height, config->mipi.sensor_fps);

    bus = bk_camera_bus_new(&bus_config);
    AVDK_GOTO_ON_FALSE(bus, AVDK_ERR_GENERIC, err, TAG, "camera bus new failed");
    AVDK_GOTO_ON_ERROR(bk_camera_bus_enable(bus), err, TAG, "camera bus enable failed");

    sensor_config.bus = bus;
    isp_cam_handle.sensor_handle = bk_camera_sensor_auto_detect(&sensor_config, CSI_CAMERA_PORT);
    AVDK_GOTO_ON_FALSE(isp_cam_handle.sensor_handle, AVDK_ERR_GENERIC, err, TAG, "sensor handle is NULL");

    bk_camera_sensor_format_array_t format_array = {0};
    AVDK_GOTO_ON_ERROR(bk_camera_sensor_query_support_formats(isp_cam_handle.sensor_handle, &format_array), err, TAG, "bk_camera_sensor_query_support_formats failed");
    AVDK_GOTO_ON_FALSE(format_array.size > 0, AVDK_ERR_INVAL, err, TAG, "format array size is 0");

    int detect_index = 0;
    for (detect_index = 0; detect_index < format_array.size; detect_index++)
    {
        if (format_array.format_array[detect_index].width == config->mipi.sensor_max_width
            && format_array.format_array[detect_index].height == config->mipi.sensor_max_height
            && format_array.format_array[detect_index].fps == config->mipi.sensor_fps)
        {
            break;
        }
    }

    if (detect_index >= format_array.size)
    {
        LOGE("not found matching sensor format\n");
        ret = AVDK_ERR_INVAL;
        goto err;
    }

    LOGI("found format_array[%d]: %d, %d, %d\n", detect_index,
         format_array.format_array[detect_index].width,
         format_array.format_array[detect_index].height,
         format_array.format_array[detect_index].fps);

    /* Pixel format is a property of the matched sensor mode; copy it back into
     * isp_ctlr_config so the ISP port is configured for the correct raw type. */
    isp_ctlr_config->input_pixel_fmt = format_array.format_array[detect_index].output_pixel_fmt;

    const void *sensor_object = bk_camera_sensor_get_sensor_object(isp_cam_handle.sensor_handle);
    AVDK_GOTO_ON_FALSE(sensor_object, AVDK_ERR_GENERIC, err, TAG, "sensor object is NULL");
    isp_ctlr_config->sensor_object = sensor_object;

    ret = bk_camera_sensor_init(isp_cam_handle.sensor_handle);
    if (ret != AVDK_ERR_OK)
    {
        LOGE("%s, sensor init failed: %d\n", __func__, ret);
        goto err;
    }
    bk_camera_sensor_format_t format = {
        .width = config->mipi.sensor_max_width,
        .height = config->mipi.sensor_max_height,
        .fps = config->mipi.sensor_fps,
    };

    /* GC2053 mirror (reg 0x17) must be set before MIPI stream start in set_format. */
    ret = app_isp_sensor_apply_mirror(isp_cam_handle.sensor_handle,
                                      config->mipi.hmirror != 0,
                                      config->mipi.vflip != 0);
    if (ret != AVDK_ERR_OK)
    {
        LOGE("%s, apply mirror before set_format failed: %d\n", __func__, ret);
        goto err;
    }

    ret = bk_camera_sensor_set_format(isp_cam_handle.sensor_handle, &format);
    if (ret != AVDK_ERR_OK)
    {
        LOGE("%s, set_format failed: %d\n", __func__, ret);
        goto err;
    }

    ret = app_isp_sensor_apply_mirror(isp_cam_handle.sensor_handle,
                                      config->mipi.hmirror != 0,
                                      config->mipi.vflip != 0);
    if (ret != AVDK_ERR_OK)
    {
        LOGE("%s, apply mirror after set_format failed: %d\n", __func__, ret);
        goto err;
    }

    LOGI("%s hmirror=%u vflip=%u\n", __func__, config->mipi.hmirror, config->mipi.vflip);
    return AVDK_ERR_OK;

err:
    if (isp_cam_handle.sensor_handle)
    {
        bk_camera_sensor_destroy(isp_cam_handle.sensor_handle);
        isp_cam_handle.sensor_handle = NULL;
    }
    if (bus)
    {
        bk_camera_bus_disable(bus);
        bk_camera_bus_delete(bus);
    }
    return (ret != BK_OK) ? ret : AVDK_ERR_GENERIC;
}

static int app_isp_mipi_camera_mp_turn_on(const camera_board_config_t *config, bk_isp_camera_ctlr_config_t *isp_ctlr_config)
{
    bk_err_t ret = BK_OK;
    AVDK_GOTO_ON_FALSE(config, AVDK_ERR_INVAL, err, TAG, "config is null");
    AVDK_GOTO_ON_FALSE(isp_ctlr_config, AVDK_ERR_INVAL, err, TAG, "isp_ctlr_config is null");
    AVDK_GOTO_ON_FALSE(isp_ctlr_config->sensor_object, AVDK_ERR_INVAL, err, TAG, "sensor_object is null");

    AVDK_RETURN_ON_ERROR(bk_camera_isp_ctlr_new(&isp_cam_handle.camera_ctlr_handle), TAG, "bk_camera_isp_ctlr_new failed");
    bk_camera_isp_ctlr_t *control = __containerof(isp_cam_handle.camera_ctlr_handle, bk_camera_isp_ctlr_t, ops);
    AVDK_RETURN_ON_FALSE(control, AVDK_ERR_GENERIC, TAG, "control is NULL");

    AVDK_GOTO_ON_ERROR(bk_isp_camera_dev_init(isp_cam_handle.camera_ctlr_handle), err, TAG, "bk_isp_camera_dev_init failed");
    isp_cam_handle.isp_handle = control->isp_handle;

    AVDK_GOTO_ON_ERROR(bk_isp_camera_port_init(isp_cam_handle.camera_ctlr_handle, isp_ctlr_config), err, TAG, "bk_mipi_port_init failed");

    LOGI("ISP output: %dx%d (camera input: %dx%d)\n", config->isp.mp_width, config->isp.mp_height,
         config->mipi.sensor_max_width, config->mipi.sensor_max_height);

    bk_isp_camera_channel_config_t instance = CAM_MP_NV12_RB_INSTANCE_CONFIG(config->isp.mp_width, config->isp.mp_height);
    instance.port_id = ISP_MP_CHN_ID;
    instance.enable_flexa = config->isp.mp_flexa ? 1 : 0;
    instance.work_mode = config->isp.mp_flexa ? 1 : 0;
    instance.format = config->isp.mp_format;

    ret = bk_isp_camera_channel_open(isp_cam_handle.camera_ctlr_handle, ISP_MP_CHN_ID, &instance);
    if (ret != AVDK_ERR_OK)
    {
        LOGE("%s, %d, bk_isp_camera_channel_open failed ret: %d\n", __func__, __LINE__, ret);
        return ret;
    }

    return AVDK_ERR_OK;

err:
    return (ret != BK_OK) ? ret : AVDK_ERR_GENERIC;
}

int app_isp_mipi_camera_turn_on(const camera_board_config_t *config)
{
    bk_err_t ret = BK_OK;
#if CONFIG_TP
    bool tp_suspended = false;
#endif

    AVDK_RETURN_ON_FALSE((isp_cam_handle.camera_ctlr_handle == NULL), AVDK_ERR_BUSY, TAG, "camera already turned on");
    AVDK_GOTO_ON_FALSE(config, AVDK_ERR_INVAL, err, TAG, "config is null");

    /* Power-on MIPI sensor rails BEFORE bus/sensor probe (sensor I2C/reset
     * needs iovdd, sensor core needs dvdd). */
    AVDK_RETURN_ON_ERROR(app_mipi_camera_power_enable(true), TAG, "app_mipi_camera_power_enable enable");

    bk_isp_camera_ctlr_config_t isp_ctlr_config = CAM_CSI_DEFAULT_RAW10_CONFIG(config->mipi.sensor_max_width, config->mipi.sensor_max_height, config->mipi.sensor_fps);

#if CONFIG_TP
    tp_suspended = app_camera_tp_suspend();
#endif

    ret = app_isp_mipi_sensor_turn_on(config, &isp_ctlr_config);
    if (ret != AVDK_ERR_OK)
    {
        goto resume_tp;
    }

    ret = app_isp_mipi_camera_mp_turn_on(config, &isp_ctlr_config);
    if (ret != AVDK_ERR_OK)
    {
        goto fail;
    }

resume_tp:
#if CONFIG_TP
    app_camera_tp_resume(tp_suspended);
#endif
    return ret;

fail:
#if CONFIG_TP
    app_camera_tp_resume(tp_suspended);
#endif
    (void)app_isp_camera_turn_off();
    return ret;

err:
    return AVDK_ERR_GENERIC;
}

int app_isp_camera_sp_channel_turn_on(const camera_board_config_t *config)
{
    bk_err_t ret = BK_OK;
    AVDK_GOTO_ON_FALSE(config, AVDK_ERR_INVAL, err, TAG, "config is null");

    LOGI("ISP sp channel output: %dx%d\n", config->isp.sp_width, config->isp.sp_height);

    bk_isp_camera_channel_config_t instance = CAM_MP_NV12_RB_INSTANCE_CONFIG(config->isp.sp_width, config->isp.sp_height);
    instance.port_id = 0;
    instance.enable_flexa = 0;
    instance.work_mode = 0;
    instance.buf_cnt = APP_ISP_SP_BUF_CNT;
    instance.width = config->isp.sp_width;
    instance.height = config->isp.sp_height;
    instance.format = config->isp.sp_format;

    ret = bk_isp_camera_channel_open(isp_cam_handle.camera_ctlr_handle, ISP_SP_CHN_ID, &instance);
    if (ret != AVDK_ERR_OK)
    {
        LOGE("%s, %d, bk_isp_camera_channel_open failed ret: %d\n", __func__, __LINE__, ret);
        return ret;
    }

    return AVDK_ERR_OK;

err:
    return AVDK_ERR_GENERIC;
}

int app_isp_camera_sp_channel_turn_off(void)
{
    if (isp_cam_handle.camera_ctlr_handle == NULL)
    {
        return AVDK_ERR_OK;
    }

    if (bk_isp_camera_channel_state_get(isp_cam_handle.camera_ctlr_handle,
                                        ISP_SP_CHN_ID) != ISP_CHANNEL_STATE_TURN_ON)
    {
        return AVDK_ERR_OK;
    }

    int ret = bk_isp_camera_channel_close(isp_cam_handle.camera_ctlr_handle, ISP_SP_CHN_ID);
    if (ret != AVDK_ERR_OK)
    {
        LOGE("%s, %d, sp channel close failed ret: %d\n", __func__, __LINE__, ret);
    }
    return ret;
}

int app_isp_camera_channel_read(uint8_t channel, uint8_t *frame, uint32_t size, uint32_t timeout)
{
    if (channel == APP_ISP_MP_CHN_ID)
    {
        return bk_isp_camera_read(isp_cam_handle.camera_ctlr_handle, ISP_MP_CHN_ID, frame, size, timeout);
    }
    else if (channel == APP_ISP_SP_CHN_ID)
    {
        return bk_isp_camera_read(isp_cam_handle.camera_ctlr_handle, ISP_SP_CHN_ID, frame, size, timeout);
    }
    LOGE("%s, %d, invalid channel: %d\n", __func__, __LINE__, channel);
    return AVDK_ERR_INVAL;
}

bool app_isp_camera_state_get(void)
{
    return isp_cam_handle.camera_ctlr_handle != NULL;
}

int app_camera_board_config_set(camera_board_config_t *config)
{
    AVDK_RETURN_ON_FALSE(config, AVDK_ERR_INVAL, TAG, "config is NULL");

    if (camera_board_config == NULL)
    {
        camera_board_config = os_malloc(sizeof(camera_board_config_t));
        AVDK_RETURN_ON_FALSE(camera_board_config, AVDK_ERR_GENERIC, TAG, "camera_board_config malloc failed");
    }

    os_memcpy(camera_board_config, config, sizeof(camera_board_config_t));

    return AVDK_ERR_OK;
}

camera_board_config_t *app_camera_board_config_get(void)
{
    return camera_board_config;
}
