set(incs . include)

set(srcs
        ap_main.c
        src/robot_dog_servo.c
        src/robot_dog_kinematics.c
        src/robot_dog_gait.c
        src/robot_dog_action.c
        src/robot_dog_robotic_arm.c
        src/robot_dog_demo.c
        src/robot_dog_sonar.c
        src/robot_dog_camera.c
        src/dog_voice.c
        src/robot_dog_asr.c
        src/wake_tone_mp3.c
)

# media_service: osi wrappers + ISP soft-I2C adapter (no display service)
# bk_frame_buffer: ISP channel / arm-probe frame allocation
# bk_camera: bus + sensor + isp ctlr
# avdk_utils: software I2C shared by the camera SCCB and the sonar
# driver: gpio driver used by the camera board power pins
armino_component_register(SRCS "${srcs}" INCLUDE_DIRS "${incs}"
        PRIV_REQUIRES bk_cli bk_pm media_service bk_frame_buffer bk_camera avdk_utils driver
        bk_asr_service bk_voice_service bk_player_service bk_vfs fatfs)
