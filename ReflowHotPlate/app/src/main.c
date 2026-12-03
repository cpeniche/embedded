/*
 * Reflow hot plate: read the plate temperature from a MAX31865 (PT1000).
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(reflow, LOG_LEVEL_INF);

#define READ_PERIOD K_MSEC(500)

static const struct device *const rtd = DEVICE_DT_GET(DT_ALIAS(rtd0));

/* Read the RTD temperature in milli-degrees Celsius. */
static int rtd_read_mdegc(int32_t *mdegc)
{
	struct sensor_value val;
	int ret;

	/* The driver logs the MAX31865 fault register and returns -EIO on a fault
	 * (open/shorted RTD, missing reference resistor, ...).
	 */
	ret = sensor_sample_fetch_chan(rtd, SENSOR_CHAN_AMBIENT_TEMP);
	if (ret < 0) {
		return ret;
	}

	ret = sensor_channel_get(rtd, SENSOR_CHAN_AMBIENT_TEMP, &val);
	if (ret < 0) {
		return ret;
	}

	*mdegc = (int32_t)sensor_value_to_milli(&val);
	return 0;
}

int main(void)
{
	int32_t mdegc;
	int ret;

	if (!device_is_ready(rtd)) {
		LOG_ERR("MAX31865 %s not ready (check SPI wiring and devicetree)", rtd->name);
		return 0;
	}

	LOG_INF("MAX31865 ready: %s", rtd->name);

	while (1) {
		ret = rtd_read_mdegc(&mdegc);
		if (ret < 0) {
			LOG_ERR("RTD read failed: %d", ret);
		} else {
			int32_t abs_m = mdegc < 0 ? -mdegc : mdegc;

			LOG_INF("Plate temperature: %s%d.%02d C", mdegc < 0 ? "-" : "",
				abs_m / 1000, (abs_m % 1000) / 10);
		}

		k_sleep(READ_PERIOD);
	}

	return 0;
}
