#include "bk_private/bk_init.h"
#include <components/system.h>
#include <os/os.h>
#include <components/bk_frame_buffer.h>
#include "media_service.h"
#include "robot_dog_camera.h"
#include "robot_dog_demo.h"

int main(void)
{
	bk_init();

	media_service_init();

#ifdef CONFIG_FRAME_BUFFER
	bk_frame_buffer_init();
#endif

	robot_dog_camera_board_power_on();

	robot_dog_demo_start();

	return 0;
}
