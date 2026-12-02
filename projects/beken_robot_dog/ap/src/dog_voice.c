/**
 * @file dog_voice.c
 * @brief Offline KWS for the robot dog (beken_robot style).
 *
 * Same flow as the beken_robot command-word page, without audio_engine:
 *   voice service opens the on-board DMIC and runs AEC v3 in hardware mode,
 *   bk_asr_service borrows the voice AEC output (ASR_SERVICE_NO_MIC), and the
 *   17-class 20261126 command model is selected before the recognition task
 *   starts. The model is linked into flash (libkws_model.a) and a cache-aligned
 *   PSRAM copy is used at runtime. Recognised labels are posted to the robot
 *   dog command state machine; no model-processing implementation lives here.
 */

#include "dog_voice.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <common/bk_include.h>
#include <common/bk_err.h>
#include <components/log.h>
#include <os/os.h>
#include <os/mem.h>

#include <driver/gpio.h>
#include "gpio_driver.h"

#include <components/bk_asr_service.h>
#include <components/bk_asr_service_types.h>
#include <components/bk_audio_asr_service.h>
#include <components/bk_audio_asr_service_types.h>
#include <components/bk_voice_service.h>
#include <components/bk_voice_service_types.h>
#include <components/bk_voice_read_service.h>
#include <components/bk_voice_read_service_types.h>
#include <components/bk_player_service.h>
#include <components/bk_player_service_types.h>
#include <components/bk_audio/audio_pipeline/audio_element.h>
#include <components/bk_audio/audio_pipeline/rb_port.h>
#include <components/bk_audio/audio_streams/onboard_speaker_stream_v2.h>

#include "bk_kws_asr.h"
#include "robot_dog_asr.h"
#if CONFIG_BEKEN_KWS_MODEL_FROM_UDISK
#include "bk_posix.h"
#include "bk_partition.h"
#endif

#define TAG "dog_voice"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)

#define DOG_VOICE_THREAD_STACK   (8 * 1024)
#define DOG_VOICE_ASR_STACK      (25 * 1024)
#define DOG_VOICE_SAMPLE_RATE    16000
#define DOG_VOICE_FRAME_SIZE     (DOG_VOICE_SAMPLE_RATE * 2 * 20 / 1000) /* 20ms */
#define DOG_VOICE_MAX_READ_SIZE  1280
#define DOG_VOICE_TONE_RB_SIZE   (8 * 1024)

#if CONFIG_BEKEN_KWS_MODEL_FROM_UDISK
/* Same Robot V1 AI kit as beken_robot: NAND_VDD gate and Type-C mux. */
#define DOG_VOICE_NAND_VDD_GPIO  53
#define DOG_VOICE_USB_SW_GPIO    54
#define DOG_VOICE_USB_SW_UART    0

#define DOG_VOICE_CMD_MODEL_PATH \
	VFS_SD_0_PATITION_0 "/kws_model/bk_kws_commands.tflite"

#ifndef SEEK_SET
#define SEEK_SET 0
#endif
#ifndef SEEK_END
#define SEEK_END 2
#endif

extern int bk_vfs_open(const char *path, int oflag);
extern int bk_vfs_close(int fd);
extern ssize_t bk_vfs_read(int fd, void *buf, size_t count);
extern off_t bk_vfs_lseek(int fd, off_t offset, int whence);
#endif /* CONFIG_BEKEN_KWS_MODEL_FROM_UDISK */

static beken_thread_t s_voice_thread;
static volatile bool s_voice_starting;
static volatile bool s_voice_running;

static asr_handle_t s_asr_handle;
static aud_asr_handle_t s_aud_asr_handle;
static voice_handle_t s_voice_handle;
static voice_read_handle_t s_voice_read_handle;
static bk_player_handle_t s_tone_player;
static audio_port_handle_t s_tone_output;

extern const uint8_t dog_wake_tone_mp3[];
extern const uint32_t dog_wake_tone_mp3_len;

/* bk_tflite_asr_recog() writes a label pointer and a score through these. */
static const char *s_asr_text;
static float s_asr_score;

#if CONFIG_BEKEN_KWS_MODEL_FROM_UDISK
/* The AP FatFS cannot see the on-board SD-NAND until NAND_VDD is on and the
 * Type-C mux is off the BK7259 USB pins. */
static bk_err_t dog_voice_gpio_output(gpio_id_t gpio_id, uint32_t level)
{
	bk_err_t err;

	(void)gpio_dev_unmap(gpio_id);

	err = bk_gpio_disable_pull(gpio_id);
	if (err != BK_OK) {
		return err;
	}

	err = bk_gpio_enable_output(gpio_id);
	if (err != BK_OK) {
		return err;
	}

	return (level ? bk_gpio_set_output_high(gpio_id)
		      : bk_gpio_set_output_low(gpio_id));
}

bk_err_t board_usb_switch_prepare_nand_access(void)
{
	static bool s_nand_prepared = false;
	bk_err_t err;

	if (s_nand_prepared) {
		return BK_OK;
	}

	err = dog_voice_gpio_output(DOG_VOICE_USB_SW_GPIO, DOG_VOICE_USB_SW_UART);
	if (err != BK_OK) {
		LOGE("usb mux gpio%d failed: %d\n", DOG_VOICE_USB_SW_GPIO, err);
	}

	err = dog_voice_gpio_output(DOG_VOICE_NAND_VDD_GPIO, 1);
	if (err != BK_OK) {
		LOGE("nand power gpio%d failed: %d\n", DOG_VOICE_NAND_VDD_GPIO, err);
		return err;
	}

	rtos_delay_milliseconds(10);
	s_nand_prepared = true;
	LOGI("sd-nand powered (gpio%d), usb mux -> uart\n",
	     DOG_VOICE_NAND_VDD_GPIO);
	return BK_OK;
}

static bool dog_voice_model_path_accessible(const char *path)
{
	int fd;

	if (path == NULL) {
		return false;
	}

	fd = bk_vfs_open(path, 0);
	if (fd < 0) {
		return false;
	}
	(void)bk_vfs_close(fd);
	return true;
}

/* Power the SD-NAND and mount FatFS on /sd0. Idempotent. */
static int dog_voice_mount_sd(void)
{
	static bool s_mounted;
	struct bk_fatfs_partition partition;
	int ret = BK_FAIL;
	uint32_t i;

	if (dog_voice_model_path_accessible(DOG_VOICE_CMD_MODEL_PATH)) {
		return 0;
	}

	if (!s_mounted) {
		(void)board_usb_switch_prepare_nand_access();
		rtos_delay_milliseconds(50);
	}

	partition.part_type = FATFS_DEVICE;
	partition.part_dev.device_name = FATFS_DEV_SDCARD;
	partition.mount_path = VFS_SD_0_PATITION_0;

	for (i = 0; i < 3; i++) {
		ret = mount("SOURCE_NONE", partition.mount_path, "fatfs", 0,
			    &partition);
		if (ret == BK_OK ||
		    dog_voice_model_path_accessible(DOG_VOICE_CMD_MODEL_PATH)) {
			s_mounted = true;
			LOGI("vfs mount %s ok\n", VFS_SD_0_PATITION_0);
			return 0;
		}
		LOGW("vfs mount %s retry %u ret=%d\n",
		     VFS_SD_0_PATITION_0, (unsigned int)(i + 1), ret);
		rtos_delay_milliseconds(100);
	}

	LOGE("vfs mount %s failed ret=%d\n", VFS_SD_0_PATITION_0, ret);
	return ret;
}

static int dog_voice_kws_file_open(const char *path, void **handle)
{
	int fd;

	if (path == NULL || handle == NULL) {
		return -1;
	}

	fd = bk_vfs_open(path, 0);
	if (fd < 0) {
		return fd;
	}

	*handle = (void *)(intptr_t)fd;
	return 0;
}

static int dog_voice_kws_file_read(void *handle, uint8_t *buf, uint32_t size,
				   uint32_t *read_size)
{
	int fd = (int)(intptr_t)handle;
	ssize_t br;

	if (fd < 0 || buf == NULL || read_size == NULL) {
		return -1;
	}

	br = bk_vfs_read(fd, buf, size);
	if (br < 0) {
		return (int)br;
	}

	*read_size = (uint32_t)br;
	return 0;
}

static int dog_voice_kws_file_size(void *handle, uint32_t *file_size)
{
	int fd = (int)(intptr_t)handle;
	off_t end_pos;

	if (fd < 0 || file_size == NULL) {
		return -1;
	}

	/* bk_vfs_fstat() is not implemented; use lseek like FatFS f_size(). */
	end_pos = bk_vfs_lseek(fd, 0, SEEK_END);
	if (end_pos < 0) {
		return -1;
	}
	if (bk_vfs_lseek(fd, 0, SEEK_SET) < 0) {
		return -1;
	}

	*file_size = (uint32_t)end_pos;
	return (*file_size > 0) ? 0 : -1;
}

static int dog_voice_kws_file_close(void *handle)
{
	int fd = (int)(intptr_t)handle;

	if (fd < 0) {
		return 0;
	}

	return bk_vfs_close(fd);
}

/* Load the command model into the KWS layer. Must run before the ASR task
 * initialises the interpreter, and before /sd0 is unmounted. */
static int dog_voice_load_model(void)
{
	static const bk_tflite_asr_model_file_ops_t s_kws_vfs_ops = {
		.open = dog_voice_kws_file_open,
		.read = dog_voice_kws_file_read,
		.size = dog_voice_kws_file_size,
		.close = dog_voice_kws_file_close,
	};
	int ret;

	ret = dog_voice_mount_sd();
	if (ret != 0) {
		return ret;
	}

	ret = bk_tflite_asr_register_model_file_ops(&s_kws_vfs_ops);
	if (ret != 0) {
		LOGE("register kws file ops failed ret=%d\n", ret);
		return ret;
	}

	ret = bk_tflite_asr_set_model_from_file(BK_TFLITE_ASR_MODEL_CMDS,
						DOG_VOICE_CMD_MODEL_PATH);
	if (ret != 0) {
		LOGE("load kws model %s failed ret=%d\n",
		     DOG_VOICE_CMD_MODEL_PATH, ret);
		return ret;
	}

	LOGI("kws command model loaded from %s\n", DOG_VOICE_CMD_MODEL_PATH);
	return 0;
}
#endif /* CONFIG_BEKEN_KWS_MODEL_FROM_UDISK */

/* Semantic labels returned by the internal KWS library -> legacy word ids. */
typedef struct {
	const char *label;
	uint8_t     word_id;
} dog_voice_word_t;

static const dog_voice_word_t s_word_map[] = {
	{ "NiHaoAqi",   1 },
	{ "HelloChase", 2 },
	{ "QianJin",    3 },
	{ "HouTui",     4 },
	{ "ZhanLi",     5 },
	{ "ZuoXia",     6 },
	{ "PaXia",      7 },
	{ "WoShou",     8 },
	{ "DouJian",    9 },
	{ "DianTou",    10 },
	{ "QuanJi",     11 },
	{ "SaNiao",     12 },
	{ "ZuoYi",      13 },
	{ "ZuoJiaoTi",  14 },
	{ "YouJiaoTi",  15 },
	{ "ShenLanYao", 16 },
};

static int dog_voice_word_lookup(const char *text)
{
	uint32_t i;

	if (text == NULL) {
		return -1;
	}

	for (i = 0; i < ARRAY_SIZE(s_word_map); i++) {
		if (strcmp(text, s_word_map[i].label) == 0) {
			return s_word_map[i].word_id;
		}
	}

	return -1;
}

static void dog_voice_result_handle(void *p1, void *p2)
{
	const char *text = NULL;
	int score = 0;
	int word_id;

	if (p1 != NULL) {
		text = *(const char **)p1;
	}
	if (p2 != NULL) {
		score = (int)((*(float *)p2) * 100.0f);
	}

	if (!s_voice_running || text == NULL) {
		return;
	}

	word_id = dog_voice_word_lookup(text);
	if (word_id >= 0) {
		LOGI("voice: heard \"%s\" (score=%d) -> word id=%d\n", text, score, word_id);
		robot_dog_asr_request(word_id);
	} else if (strcmp(text, "unknown") != 0) {
		LOGW("voice: heard \"%s\" (score=%d), unknown label\n", text, score);
	}
}

static int dog_voice_tone_event(int event, void *params, void *args)
{
	(void)args;

	if (event == PLAYER_EVENT_MUSIC_INFO) {
		audio_element_info_t *music_info = (audio_element_info_t *)params;
		audio_element_handle_t spk = bk_voice_get_spk_element(s_voice_handle);
		audio_port_info_t port_info = DEFAULT_AUDIO_PORT_INFO();

		if ((spk == NULL) || (s_tone_output == NULL)) {
			return BK_FAIL;
		}

		port_info.chl_num = music_info->channels;
		port_info.sample_rate = music_info->sample_rates;
		port_info.bits = music_info->bits;
		port_info.port_id = 1;
		port_info.priority = 1;
		port_info.port = s_tone_output;
		return onboard_speaker_stream_set_input_port_info(spk, &port_info);
	}

	return BK_OK;
}

static void dog_voice_tone_release(void)
{
	if (s_tone_player != NULL) {
		(void)bk_player_stop(s_tone_player);
	}

	if ((s_tone_output != NULL) && (s_voice_handle != NULL)) {
		audio_element_handle_t spk = bk_voice_get_spk_element(s_voice_handle);
		audio_port_info_t port_info = DEFAULT_AUDIO_PORT_INFO();

		if (spk != NULL) {
			port_info.chl_num = 1;
			port_info.sample_rate = DOG_VOICE_SAMPLE_RATE;
			port_info.bits = 16;
			port_info.port_id = 1;
			port_info.priority = 1;
			port_info.port = NULL;
			(void)onboard_speaker_stream_set_input_port_info(spk, &port_info);
		}
	}

	if (s_tone_player != NULL) {
		(void)bk_player_set_output_port(s_tone_player, NULL);
		(void)bk_player_destroy(s_tone_player);
		s_tone_player = NULL;
	}

	if (s_tone_output != NULL) {
		(void)audio_port_deinit(s_tone_output);
		s_tone_output = NULL;
	}
}

static bk_err_t dog_voice_tone_init(void)
{
	bk_player_cfg_t player_cfg = DEFAULT_PLAYER_NOT_PLAYBACK_CONFIG();
	player_uri_info_t uri = {0};
	ringbuf_port_cfg_t port_cfg = RINGBUF_PORT_CFG_DEFAULT();

	player_cfg.event_handle = dog_voice_tone_event;
	s_tone_player = bk_player_create(&player_cfg);
	if (s_tone_player == NULL) {
		LOGE("wake tone player create failed\n");
		return BK_FAIL;
	}

	uri.uri_type = PLAYER_URI_TYPE_ARRAY;
	if ((bk_player_set_decode_type(s_tone_player, AUDIO_DEC_TYPE_MP3) != BK_OK) ||
	    (bk_player_set_uri(s_tone_player, &uri) != BK_OK)) {
		LOGE("wake tone player setup failed\n");
		goto fail;
	}

	port_cfg.ringbuf_size = DOG_VOICE_TONE_RB_SIZE;
	s_tone_output = ringbuf_port_init(&port_cfg);
	if ((s_tone_output == NULL) ||
	    (bk_player_set_output_port(s_tone_player, s_tone_output) != BK_OK)) {
		LOGE("wake tone output setup failed\n");
		goto fail;
	}

	return BK_OK;

fail:
	dog_voice_tone_release();
	return BK_FAIL;
}

int dog_voice_play_wake_tone(void)
{
	player_uri_info_t uri = {0};

	if (!s_voice_running || (s_tone_player == NULL) || (s_tone_output == NULL)) {
		return BK_FAIL;
	}

	(void)bk_player_stop(s_tone_player);
	uri.uri_type = PLAYER_URI_TYPE_ARRAY;
	uri.uri = (char *)dog_wake_tone_mp3;
	uri.total_len = dog_wake_tone_mp3_len;
	if (bk_player_set_uri(s_tone_player, &uri) != BK_OK) {
		return BK_FAIL;
	}

	return bk_player_start(s_tone_player);
}

static void dog_voice_release(void)
{
	dog_voice_tone_release();

	if (s_aud_asr_handle != NULL) {
		(void)bk_aud_asr_stop(s_aud_asr_handle);
		(void)bk_aud_asr_deinit(s_aud_asr_handle);
		s_aud_asr_handle = NULL;
	}

	if (s_asr_handle != NULL) {
		(void)bk_asr_stop(s_asr_handle);
		(void)bk_asr_deinit(s_asr_handle);
		s_asr_handle = NULL;
	}

	if (s_voice_read_handle != NULL) {
		(void)bk_voice_read_stop(s_voice_read_handle);
		(void)bk_voice_read_deinit(s_voice_read_handle);
		s_voice_read_handle = NULL;
	}

	if (s_voice_handle != NULL) {
		(void)bk_voice_stop(s_voice_handle);
		(void)bk_voice_deinit(s_voice_handle);
		s_voice_handle = NULL;
	}
}

/* License credentials assigned by BEKEN. They give the auth module a valid
 * identity even when the OTP credential area is blank. */
#define KWS_DEFAULT_LICENSE_ID  "F9DD065ED8EA9968"
#define KWS_DEFAULT_LICENSE_KEY "7D0B3BED51485FBCFF04D3E7F9056675"

/* The auth state is per-core static data inside the KWS library, so the
 * fallback credentials must be set in the same thread that later calls
 * bk_tflite_asr_init(). */
static int dog_asr_init(void)
{
	if (bkkws_auth_set_default_cred(KWS_DEFAULT_LICENSE_ID,
	                                KWS_DEFAULT_LICENSE_KEY) != 0) {
		LOGE("bkkws auth cred invalid\n");
	}

	return bk_tflite_asr_init();
}

static int dog_voice_start_inner(void)
{
	asr_cfg_t asr_cfg = ASR_BY_ONBOARD_MIC_CFG_DEFAULT();
	aud_asr_cfg_t aud_asr_cfg = AUDIO_ASR_CFG_DEFAULT();
	onboard_mic_stream_cfg_t onboard_mic_cfg = ONBOARD_MIC_ADC_STREAM_CFG_DEFAULT();
	onboard_speaker_stream_cfg_t onboard_spk_cfg = ONBOARD_SPEAKER_STREAM_CFG_DEFAULT();
	aec_v3_algorithm_cfg_t aec_cfg = (aec_v3_algorithm_cfg_t)DEFAULT_AEC_V3_ALGORITHM_CONFIG();
	voice_cfg_t mic_src_cfg = {0};
	voice_cfg_t *voice_cfg;
	uint32_t i;
	int mic_str;
	int ret;

#if CONFIG_BEKEN_KWS_MODEL_FROM_UDISK
	ret = dog_voice_load_model();
	if (ret != 0) {
		return ret;
	}
#else
	/* The model lives in flash only; recognition runs on the PSRAM copy. */
	ret = bk_tflite_asr_set_model_array_to_psram(BK_TFLITE_ASR_MODEL_CMDS);
	if (ret != 0) {
		LOGE("kws psram model ret=%d, run from flash\n", ret);
	}
#endif

	voice_cfg = (voice_cfg_t *)os_malloc(sizeof(voice_cfg_t));
	if (voice_cfg == NULL) {
		LOGE("alloc voice cfg failed\n");
		return BK_FAIL;
	}
	os_memset(voice_cfg, 0, sizeof(voice_cfg_t));

	/* Same board as beken_robot: the microphone is a DMIC on GPIO49/50 with
	 * two lanes, not the analog ADC path. */
	onboard_mic_cfg.adc_cfg.sample_rate        = DOG_VOICE_SAMPLE_RATE;
	onboard_mic_cfg.adc_cfg.aec_en             = 1;
	onboard_mic_cfg.adc_cfg.chl_num            = 2;
	onboard_mic_cfg.frame_size                 = DOG_VOICE_FRAME_SIZE;
	onboard_mic_cfg.ch_bitmap                  = (1 << 1) | (1 << 2);
	onboard_mic_cfg.dmic_en                    = 1;
	onboard_mic_cfg.dmic_cfg.dmic_mode         = AUD_DMIC_MODE_1;
	onboard_mic_cfg.dmic_cfg.dmic_clk_gpio     = GPIO_50;
	onboard_mic_cfg.dmic_cfg.dmic_data_gpio    = GPIO_49;

	voice_cfg->mic_type = MIC_TYPE_ONBOARD;
	voice_cfg->mic_cfg.onboard_mic_cfg = onboard_mic_cfg;

	/* AEC v3 in hardware mode, as in the robot command-word pipeline. */
	aec_cfg.aec_cfg.mode                    = AEC_MODE_HARDWARE;
	aec_cfg.aec_cfg.ns_type                 = NS_TRADITION;
	aec_cfg.aec_cfg.ec_only_output          = 1;
	aec_cfg.aec_cfg.multi_output_use_ec_out = 1;
	aec_cfg.aec_cfg.adc_ch_num              = 2;
	aec_cfg.dual_ch                         = 1;
	aec_cfg.multi_in_port_num               = 0;
	aec_cfg.vad_cfg.vad_enable              = 1;
	aec_cfg.vad_cfg.vad_eng_threshold       = 500;
	/* One extra multi-output port feeds the ASR ring buffer. */
	aec_cfg.multi_out_port_num++;

	voice_cfg->aec_en = true;
	voice_cfg->aec_cfg.aec_alg_cfg = aec_cfg;

	/* PCM in both directions; only the uplink is consumed by KWS. */
	voice_cfg->enc_en         = true;
	voice_cfg->enc_type       = AUDIO_ENC_TYPE_PCM;
	voice_cfg->read_pool_size = DOG_VOICE_FRAME_SIZE;

	voice_cfg->dec_en          = true;
	voice_cfg->dec_type        = AUDIO_DEC_TYPE_PCM;
	voice_cfg->write_pool_size = DOG_VOICE_FRAME_SIZE;

	for (i = 0; i < AUD_DAC_SOURCE_MAX; i++) {
		onboard_spk_cfg.sample_rate[i] = DOG_VOICE_SAMPLE_RATE;
		onboard_spk_cfg.frame_size[i]  = DOG_VOICE_FRAME_SIZE;
	}
	onboard_spk_cfg.pa_ctrl_en = true;
	onboard_spk_cfg.pa_ctrl_gpio = 20;
	onboard_spk_cfg.pa_on_level = 1;
	onboard_spk_cfg.pa_on_delay = 10;
	onboard_spk_cfg.pa_off_delay = 30;
	/* Port 1 mixes the decoded wake-up acknowledgement into the speaker. */
	onboard_spk_cfg.multi_in_port_num++;
	voice_cfg->spk_type = SPK_TYPE_ONBOARD;
	voice_cfg->spk_cfg.onboard_spk_cfg = onboard_spk_cfg;

#if CONFIG_VOICE_SERVICE_EQ
	voice_cfg->eq_en        = false;
#endif
	voice_cfg->event_handle = NULL;
	voice_cfg->args         = NULL;

	s_voice_handle = bk_voice_init(voice_cfg);
	os_free(voice_cfg);
	if (s_voice_handle == NULL) {
		LOGE("voice init failed\n");
		return BK_FAIL;
	}

	if (BK_OK != bk_voice_start(s_voice_handle)) {
		LOGE("voice start failed\n");
		dog_voice_release();
		return BK_FAIL;
	}

	if (dog_voice_tone_init() != BK_OK) {
		dog_voice_release();
		return BK_FAIL;
	}

	/* The record pipeline must be drained even though its PCM is not used
	 * here, otherwise a full downlink ring blocks the AEC element and the
	 * ASR branch stops receiving frames. */
	{
		voice_read_cfg_t read_cfg = VOICE_READ_CFG_DEFAULT();

		read_cfg.voice_handle = s_voice_handle;
		read_cfg.max_read_size = DOG_VOICE_FRAME_SIZE;
		read_cfg.voice_read_callback = NULL;   /* discard */
		read_cfg.mem_type = AUDIO_MEM_TYPE_SRAM;

		s_voice_read_handle = bk_voice_read_init(&read_cfg);
		if (s_voice_read_handle == NULL) {
			LOGE("voice read init failed\n");
			dog_voice_release();
			return BK_FAIL;
		}

		if (BK_OK != bk_voice_read_start(s_voice_read_handle)) {
			LOGE("voice read start failed\n");
			dog_voice_release();
			return BK_FAIL;
		}
	}

	/* ASR service was built without its own mic (ASR_SERVICE_NO_MIC): it
	 * borrows the mic/AEC stream owned by the voice service. */
	asr_cfg.asr_en         = true;
	asr_cfg.asr_rsp_en     = false;   /* mic rate == asr rate */
	asr_cfg.read_pool_size = DOG_VOICE_FRAME_SIZE;
	asr_cfg.event_handle   = NULL;
	asr_cfg.args           = NULL;

	s_asr_handle = bk_asr_create(&asr_cfg);
	if (s_asr_handle == NULL) {
		LOGE("asr create failed\n");
		dog_voice_release();
		return BK_FAIL;
	}

	mic_src_cfg.aec_en = true;
	mic_str = bk_voice_get_mic_str(s_voice_handle, &mic_src_cfg);
	if (mic_str <= 0) {
		LOGE("get voice mic/aec stream failed: %d\n", mic_str);
		dog_voice_release();
		return BK_FAIL;
	}
	s_asr_handle->mic_str = (audio_element_handle_t)(intptr_t)mic_str;

	if (BK_OK != bk_asr_init(&asr_cfg, s_asr_handle)) {
		/* bk_asr_init() releases the handle on its failure path. */
		LOGE("asr init failed\n");
		s_asr_handle = NULL;
		dog_voice_release();
		return BK_FAIL;
	}

	aud_asr_cfg.asr_handle            = s_asr_handle;
	aud_asr_cfg.aud_asr_result_handle = dog_voice_result_handle;
	aud_asr_cfg.aud_asr_init          = dog_asr_init;
	aud_asr_cfg.aud_asr_deinit        = bk_tflite_asr_deinit;
	aud_asr_cfg.aud_asr_recog         = bk_tflite_asr_recog;
	aud_asr_cfg.max_read_size         = DOG_VOICE_MAX_READ_SIZE;
	aud_asr_cfg.task_stack            = DOG_VOICE_ASR_STACK;
	aud_asr_cfg.mem_type              = AUDIO_MEM_TYPE_SRAM;
	aud_asr_cfg.p1                    = (void *)&s_asr_text;
	aud_asr_cfg.p2                    = (void *)&s_asr_score;

	s_aud_asr_handle = bk_aud_asr_init(&aud_asr_cfg);
	if (s_aud_asr_handle == NULL) {
		LOGE("aud asr init failed\n");
		dog_voice_release();
		return BK_FAIL;
	}

	/* bk_aud_asr_init() waits for bk_tflite_asr_init(), so the interpreter
	 * already exists and the command model can be selected now. */
	ret = bk_tflite_asr_switch_model(BK_TFLITE_ASR_MODEL_CMDS);
	if (ret != 0) {
		LOGE("switch kws to command model failed ret=%d\n", ret);
		dog_voice_release();
		return BK_FAIL;
	}

	if (BK_OK != bk_asr_start(s_asr_handle)) {
		LOGE("asr start failed\n");
		dog_voice_release();
		return BK_FAIL;
	}

	if (BK_OK != bk_aud_asr_start(s_aud_asr_handle)) {
		LOGE("aud asr start failed\n");
		dog_voice_release();
		return BK_FAIL;
	}

	return BK_OK;
}

static void dog_voice_thread(beken_thread_arg_t arg)
{
	int ret;

	(void)arg;

	ret = dog_voice_start_inner();
	if (ret != 0) {
		LOGE("voice start failed: %d\n", ret);
		s_voice_running = false;
	} else {
		s_voice_running = true;
#if CONFIG_BEKEN_KWS_MODEL_FROM_UDISK
		LOGI("voice on, say a command word (model from %s)\n",
		     DOG_VOICE_CMD_MODEL_PATH);
#else
		LOGI("voice on, say a command word (built-in model)\n");
#endif
	}

	s_voice_starting = false;
	rtos_delete_thread(NULL);
}

void dog_voice_init(void)
{
	/* Results arrive through the bk_aud_asr callback.
	 * Register the "beken_kws" CLI here: this runs in main() on AP0 (the core
	 * that owns the console CLI), while bk_tflite_asr_init() may run on AP1
	 * where the command would be invisible. */
	bk_tflite_asr_cli_register();

	/* The auth state is also per-core, so seed the fallback credentials here
	 * as well, otherwise "beken_kws get_id" on AP0 still sees no identity. */
	if (bkkws_auth_set_default_cred(KWS_DEFAULT_LICENSE_ID,
	                                KWS_DEFAULT_LICENSE_KEY) != 0) {
		LOGE("bkkws auth cred invalid\n");
	}
}

int dog_voice_start(void)
{
	bk_err_t ret;

	if (s_voice_running || s_voice_starting) {
		return BK_OK;
	}

	s_voice_starting = true;
	ret = rtos_create_thread(&s_voice_thread, BEKEN_DEFAULT_WORKER_PRIORITY,
				 "dog_voice",
				 (beken_thread_function_t)dog_voice_thread,
				 DOG_VOICE_THREAD_STACK, NULL);
	if (ret != kNoErr) {
		s_voice_starting = false;
		LOGE("create voice thread failed: %d\n", ret);
		return BK_FAIL;
	}

	return BK_OK;
}

int dog_voice_stop(void)
{
	if (!s_voice_running) {
		return BK_OK;
	}

	s_voice_running = false;
	dog_voice_release();
	LOGI("voice off\n");
	return BK_OK;
}

bool dog_voice_is_running(void)
{
	return s_voice_running;
}
