set(incs . common)
set(srcs "")

if (CONFIG_BK_NETWORK_ENGINE)

list(APPEND srcs
    network_engine.c
    common/bk_image_upload.c
)

if (CONFIG_AGORA_IOT_SDK)
list(APPEND incs
            agora_rtc
            agora_rtc/agent_utils
)

list(APPEND srcs
	agora_rtc/bk_agora_api.c
	agora_rtc/agora_rtc_engine.c
	agora_rtc/agora_agent_engine.c
	agora_rtc/bk_agora_rtm.c
    agora_rtc/agent_utils/AgoraWebClientUtils.c
)
endif()

if (CONFIG_BK_TRANS_EN)
list(APPEND incs
            bk_trans
)

list(APPEND srcs
    bk_trans/bk_trans_api.c
)
endif()

if (CONFIG_VOLC_RTC_EN)
list(APPEND incs
            volc_rtc
            volc_rtc/agent_utils
)

list(APPEND srcs
    volc_rtc/bk_volc_api.c
    volc_rtc/volc_rtc_engine.c
    volc_rtc/volc_agent_engine.c
    volc_rtc/agent_utils/RtcWebClientUtils.c
)
endif()

endif()

armino_component_register(
    SRCS "${srcs}"
    INCLUDE_DIRS "${incs}"
    PRIV_REQUIRES bk_common bk_init lwip_intf_v2_1 psa_mbedtls json base64 VolcEngineRTCLite agora-iot-sdk video_engine audio_engine bk_smart_config bk_app_event bk_factory_config bk_vfs bk_network_transfer
)
