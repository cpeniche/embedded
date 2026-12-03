/*
 * Reflow hot plate: PID control of the plate temperature (MAX31865, PT1000)
 * with a zero-cross SSR. Control runs in reflow.c; the shell (reflow_shell.c)
 * and the web page (web.c, over Wi-Fi from wifi.c) are front ends to it.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "reflow.h"
#include "web.h"
#include "wifi.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

int main(void)
{
	int ret = reflow_init();

	if (ret < 0) {
		/* The heater stays off; the shell and web page still show status. */
		LOG_ERR("Reflow controller not started: %d", ret);
	}

	wifi_init();
	web_init();
	return 0;
}
