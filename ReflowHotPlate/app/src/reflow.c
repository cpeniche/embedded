/*
 * Reflow hot plate controller.
 *
 * Every WINDOW_MS the control thread reads the plate temperature (MAX31865),
 * looks up the target temperature on the selected profile, runs a PID step and
 * drives the zero-cross SSR with time-proportional output: the heater is on for
 * duty% of the window.
 *
 * Safety: the heater is switched off and the run aborted on a sensor fault, an
 * implausible reading, over-temperature, or when the plate does not heat up at
 * full power (thermal runaway check: heater or sensor detached from the plate).
 *
 * Watchdog: the control loop feeds the hardware watchdog (TIMG0) every window.
 * If it stops for WDT_TIMEOUT_MS, the watchdog interrupt switches the heater off;
 * after another WDT_TIMEOUT_MS the chip resets. A watchdog reset is logged at boot.
 *
 * Front ends (reflow_shell.c, later the web server) use only the API in reflow.h.
 *
 * Feed-forward (profile mode): duty = PID + k_ramp * slope + k_hold * (target - ambient),
 * slope being the current profile segment's C/s. Gains default to 0 (plain PID).
 *
 * Telemetry lines for Teleplot: ">plate:<C>", ">target:<C>", ">duty:<%>",
 * and ">ff:<%>" while a profile runs with non-zero feed-forward gains.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/logging/log.h>

#include "reflow.h"

LOG_MODULE_REGISTER(reflow, LOG_LEVEL_INF);

#define WINDOW_MS         1000     /* SSR time-proportioning window */
#define SSR_STEP_MS       10       /* one mains half-cycle at 50 Hz */
#define TEMP_VALID_MIN_C  (-20.0f) /* readings outside this range are a sensor fault */
#define TEMP_VALID_MAX_C  300.0f
#define OVERSHOOT_MAX_C   15.0f    /* abort above profile peak + this */
#define RUNAWAY_TIME_MS   60000    /* at full power the plate must rise ... */
#define RUNAWAY_MIN_RISE  5.0f     /* ... at least this much in RUNAWAY_TIME_MS */

#define WDT_TIMEOUT_MS     3000     /* heater off after this without a feed, reset after 2x */

#define CONTROL_STACK_SIZE 2048
#define CONTROL_PRIORITY   5

/* ---- Profiles: target temperature vs time, linear between points ---- */

struct profile_point {
	uint16_t t_s;    /* time since start, s */
	uint16_t temp_c; /* target, C (point 0 is replaced by the start temperature) */
};

struct profile {
	const char *name;
	const char *desc;
	const struct profile_point *pts;
	size_t n;
};

/* Lead-free SAC305: liquidus 217 C, peak 245 C */
static const struct profile_point sac305_pts[] = {
	{0, 25}, {90, 150}, {180, 200}, {240, 245}, {255, 245}, {315, 150},
};

/* Leaded Sn63/Pb37: liquidus 183 C, peak 220 C */
static const struct profile_point snpb_pts[] = {
	{0, 25}, {75, 100}, {165, 150}, {215, 220}, {230, 220}, {290, 100},
};

/* Low-temperature Sn42/Bi58: liquidus 138 C, peak 165 C */
static const struct profile_point snbi_pts[] = {
	{0, 25}, {60, 90}, {150, 130}, {190, 165}, {200, 165}, {260, 90},
};

static const struct profile profiles[] = {
	{"sac305", "lead-free SAC305, peak 245 C", sac305_pts, ARRAY_SIZE(sac305_pts)},
	{"snpb", "leaded Sn63/Pb37, peak 220 C", snpb_pts, ARRAY_SIZE(snpb_pts)},
	{"snbi", "low-temp Sn42/Bi58, peak 165 C", snbi_pts, ARRAY_SIZE(snbi_pts)},
};

static float profile_peak(const struct profile *p)
{
	float peak = 0.0f;

	for (size_t i = 0; i < p->n; i++) {
		peak = MAX(peak, (float)p->pts[i].temp_c);
	}
	return peak;
}

static uint32_t profile_length_s(const struct profile *p)
{
	return p->pts[p->n - 1].t_s;
}

/* Target at time t_s; the first segment starts from the measured start temperature. */
static float profile_target(const struct profile *p, float start_c, float t_s)
{
	for (size_t i = 1; i < p->n; i++) {
		if (t_s <= p->pts[i].t_s) {
			float t0 = p->pts[i - 1].t_s;
			float c0 = (i == 1) ? start_c : p->pts[i - 1].temp_c;
			float t1 = p->pts[i].t_s;
			float c1 = p->pts[i].temp_c;

			return c0 + (c1 - c0) * (t_s - t0) / (t1 - t0);
		}
	}
	return p->pts[p->n - 1].temp_c;
}

/* Setpoint slope in C/s at time t_s (0 after the last point). */
static float profile_slope(const struct profile *p, float start_c, float t_s)
{
	for (size_t i = 1; i < p->n; i++) {
		if (t_s <= p->pts[i].t_s) {
			float c0 = (i == 1) ? start_c : p->pts[i - 1].temp_c;

			return ((float)p->pts[i].temp_c - c0) /
			       (float)(p->pts[i].t_s - p->pts[i - 1].t_s);
		}
	}
	return 0.0f;
}

static const struct profile *profile_find(const char *name)
{
	for (size_t i = 0; i < ARRAY_SIZE(profiles); i++) {
		if (strcmp(profiles[i].name, name) == 0) {
			return &profiles[i];
		}
	}
	return NULL;
}

/* ---- Hardware ---- */

static const struct device *const rtd = DEVICE_DT_GET(DT_ALIAS(rtd0));
static const struct gpio_dt_spec heater = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), heater_gpios);
static const struct device *const wdt = DEVICE_DT_GET(DT_ALIAS(watchdog0));

static void heater_set(bool on)
{
	gpio_pin_set_dt(&heater, on ? 1 : 0);
}

/* Plate temperature in C; fails on a driver fault or an implausible value. */
static int read_temp(float *temp_c)
{
	struct sensor_value val;
	int ret;

	/* The driver logs the MAX31865 fault register and returns -EIO on a fault. */
	ret = sensor_sample_fetch_chan(rtd, SENSOR_CHAN_AMBIENT_TEMP);
	if (ret < 0) {
		return ret;
	}

	ret = sensor_channel_get(rtd, SENSOR_CHAN_AMBIENT_TEMP, &val);
	if (ret < 0) {
		return ret;
	}

	*temp_c = sensor_value_to_float(&val);
	if (*temp_c < TEMP_VALID_MIN_C || *temp_c > TEMP_VALID_MAX_C) {
		return -ERANGE;
	}
	return 0;
}

/* ---- Shared state (control thread <-> API) ---- */

static const char *const mode_names[] = {"idle", "profile", "manual"};

static K_MUTEX_DEFINE(st_lock);

static struct {
	enum reflow_mode mode;
	bool restart;           /* set by the API: reset PID/timers on next step */
	const struct profile *prof;
	int64_t start_ms;
	float start_c;
	float manual_duty;
	float kp, ki, kd;
	float k_ramp, k_hold, ambient_c;
	bool telemetry;

	/* last control step, for status */
	bool temp_valid;
	float temp_c;
	float target_c;
	float duty;
	char fault[64];
} st = {
	.mode = REFLOW_IDLE,
	/* Starting gains, duty % per C: tune them on your plate (manual duty, then PID). */
	.kp = 5.0f,
	.ki = 0.05f,
	.kd = 10.0f,
	/* Feed-forward off until measured (step test). */
	.k_ramp = 0.0f,
	.k_hold = 0.0f,
	.ambient_c = 25.0f,
	.telemetry = true,
};

/* Abort: heater off, back to idle. Caller holds st_lock. */
static void fault_locked(const char *reason)
{
	heater_set(false);
	if (st.mode != REFLOW_IDLE) {
		LOG_ERR("Heater off, %s aborted: %s", mode_names[st.mode], reason);
	}
	st.mode = REFLOW_IDLE;
	st.duty = 0.0f;
	strncpy(st.fault, reason, sizeof(st.fault) - 1);
}

/* ---- PID (derivative on measurement, conditional-integration anti-windup) ---- */

struct pid {
	float integ;
	float prev_c;
	bool primed;
};

/*
 * ff is the feed-forward duty added to the PID terms. Anti-windup looks at the total
 * output, and the integral is kept so that integ + ff stays within 0..100 % (with
 * ff = 0 that is the plain 0..100 % clamp).
 */
static float pid_step(struct pid *p, float sp, float meas, float dt, float ff)
{
	float err = sp - meas;
	float deriv = p->primed ? -(meas - p->prev_c) / dt : 0.0f;
	float integ = p->integ + st.ki * err * dt;
	float out = st.kp * err + integ + st.kd * deriv + ff;

	p->prev_c = meas;
	p->primed = true;

	/* Only integrate when it does not push further into saturation. */
	if (!((out > 100.0f && err > 0.0f) || (out < 0.0f && err < 0.0f))) {
		p->integ = CLAMP(integ, -ff, 100.0f - ff);
	}

	out = st.kp * err + p->integ + st.kd * deriv + ff;
	return CLAMP(out, 0.0f, 100.0f);
}

/* ---- Telemetry ---- */

static void tele(const char *name, float v)
{
	int32_t c = (int32_t)(v * 100.0f + (v >= 0.0f ? 0.5f : -0.5f));
	int32_t a = c < 0 ? -c : c;

	printk(">%s:%s%d.%02d\n", name, c < 0 ? "-" : "", a / 100, a % 100);
}

/* ---- Control thread ---- */

static void control_thread(void *a, void *b, void *c)
{
	struct pid pid = {0};
	int64_t runaway_ms = 0;
	float runaway_c = 0.0f;
	bool runaway_armed = false;
	int64_t next_ms = k_uptime_get();
	int64_t prev_ms = next_ms;

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (1) {
		float temp_c = 0.0f;
		int ret = read_temp(&temp_c);
		int64_t now = k_uptime_get();
		float dt = MAX((now - prev_ms) / 1000.0f, 0.1f);
		uint32_t on_ms;
		bool tele_on;
		float target = 0.0f;
		float ff = 0.0f;
		bool ff_on = false;
		float duty;

		prev_ms = now;
		next_ms += WINDOW_MS;

		wdt_feed(wdt, 0);

		k_mutex_lock(&st_lock, K_FOREVER);

		if (st.restart) {
			st.restart = false;
			pid = (struct pid){0};
			runaway_armed = false;
		}

		st.temp_valid = (ret == 0);
		st.temp_c = temp_c;

		if (ret < 0) {
			fault_locked(ret == -ERANGE ? "temperature out of range (sensor fault?)"
						    : "RTD read failed (sensor fault?)");
		} else if (st.mode == REFLOW_PROFILE) {
			float t_s = (now - st.start_ms) / 1000.0f;

			if (t_s > profile_length_s(st.prof)) {
				heater_set(false);
				st.mode = REFLOW_IDLE;
				st.duty = 0.0f;
				LOG_INF("Profile %s done: heater off, let the board cool", st.prof->name);
			} else if (temp_c > profile_peak(st.prof) + OVERSHOOT_MAX_C) {
				fault_locked("over-temperature");
			} else {
				target = profile_target(st.prof, st.start_c, t_s);
				ff = st.k_ramp * profile_slope(st.prof, st.start_c, t_s) +
				     st.k_hold * (target - st.ambient_c);
				ff = CLAMP(ff, 0.0f, 100.0f);
				ff_on = (st.k_ramp > 0.0f || st.k_hold > 0.0f);
				st.duty = pid_step(&pid, target, temp_c, dt, ff);
			}
		} else if (st.mode == REFLOW_MANUAL) {
			if (temp_c > REFLOW_MANUAL_MAX_C) {
				fault_locked("manual duty over-temperature");
			} else {
				st.duty = st.manual_duty;
			}
		} else {
			st.duty = 0.0f;
		}

		/* Thermal runaway: at full power the plate must keep heating. */
		if (st.mode != REFLOW_IDLE && st.duty >= 99.5f) {
			if (!runaway_armed) {
				runaway_armed = true;
				runaway_ms = now;
				runaway_c = temp_c;
			} else if (now - runaway_ms > RUNAWAY_TIME_MS) {
				if (temp_c - runaway_c < RUNAWAY_MIN_RISE) {
					fault_locked("no temperature rise at full power (runaway)");
				}
				runaway_ms = now;
				runaway_c = temp_c;
			}
		} else {
			runaway_armed = false;
		}

		st.target_c = target;
		duty = (st.mode == REFLOW_IDLE) ? 0.0f : st.duty;
		tele_on = st.telemetry;
		k_mutex_unlock(&st_lock);

		/* Time-proportional output, in whole mains half-cycles. */
		on_ms = (uint32_t)(duty * WINDOW_MS / 100.0f);
		on_ms = (on_ms / SSR_STEP_MS) * SSR_STEP_MS;

		if (on_ms == 0) {
			heater_set(false);
		} else {
			heater_set(true);
			if (now + on_ms < next_ms) {
				k_sleep(K_TIMEOUT_ABS_MS(now + on_ms));
				heater_set(false);
			}
			/* else: stay on into the next window, which decides again */
		}

		if (tele_on) {
			tele("plate", temp_c);
			if (target > 0.0f) {
				tele("target", target);
			}
			tele("duty", duty);
			if (ff_on) {
				tele("ff", ff);
			}
		}

		k_sleep(K_TIMEOUT_ABS_MS(next_ms));
	}
}

K_THREAD_STACK_DEFINE(control_stack, CONTROL_STACK_SIZE);
static struct k_thread control_data;

/* Watchdog stage 0 (interrupt context): the control loop has stalled. */
static void wdt_expired(const struct device *dev, int channel_id)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel_id);

	heater_set(false);
}

static int watchdog_start(void)
{
	struct wdt_timeout_cfg cfg = {
		.window.max = WDT_TIMEOUT_MS,
		.callback = wdt_expired,
		.flags = WDT_FLAG_RESET_SOC,
	};
	int ret;

	if (!device_is_ready(wdt)) {
		LOG_ERR("Watchdog not ready");
		return -ENODEV;
	}

	ret = wdt_install_timeout(wdt, &cfg);
	if (ret < 0) {
		LOG_ERR("Watchdog timeout install failed: %d", ret);
		return ret;
	}

	ret = wdt_setup(wdt, WDT_OPT_PAUSE_HALTED_BY_DBG);
	if (ret < 0) {
		LOG_ERR("Watchdog setup failed: %d", ret);
		return ret;
	}
	return 0;
}

static void log_reset_cause(void)
{
	uint32_t cause;

	if (hwinfo_get_reset_cause(&cause) == 0) {
		if (cause & RESET_WATCHDOG) {
			LOG_WRN("Last reset was by the watchdog: the control loop stalled");
		}
		hwinfo_clear_reset_cause();
	}
}

int reflow_init(void)
{
	int ret;

	if (!gpio_is_ready_dt(&heater)) {
		LOG_ERR("Heater GPIO not ready");
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&heater, GPIO_OUTPUT_INACTIVE);
	if (ret < 0) {
		LOG_ERR("Heater GPIO configure failed: %d", ret);
		return ret;
	}

	if (!device_is_ready(rtd)) {
		LOG_ERR("MAX31865 %s not ready (check SPI wiring and devicetree)", rtd->name);
		return -ENODEV;
	}

	log_reset_cause();

	/* No watchdog, no heating: the control thread is not started. */
	ret = watchdog_start();
	if (ret < 0) {
		return ret;
	}

	k_thread_create(&control_data, control_stack, K_THREAD_STACK_SIZEOF(control_stack),
			control_thread, NULL, NULL, NULL, CONTROL_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&control_data, "reflow");

	LOG_INF("Reflow controller ready: heater off, type 'reflow list'");
	return 0;
}

/* ---- API (reflow.h) ---- */

const char *reflow_mode_name(enum reflow_mode mode)
{
	return (mode < ARRAY_SIZE(mode_names)) ? mode_names[mode] : "?";
}

size_t reflow_profile_count(void)
{
	return ARRAY_SIZE(profiles);
}

int reflow_profile_get(size_t idx, struct reflow_profile_info *info)
{
	if (idx >= ARRAY_SIZE(profiles)) {
		return -EINVAL;
	}

	info->name = profiles[idx].name;
	info->desc = profiles[idx].desc;
	info->length_s = profile_length_s(&profiles[idx]);
	info->peak_c = profile_peak(&profiles[idx]);
	return 0;
}

int reflow_start(const char *profile)
{
	const struct profile *p = profile_find(profile);
	int ret = 0;

	if (p == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&st_lock, K_FOREVER);
	if (st.mode != REFLOW_IDLE) {
		ret = -EBUSY;
	} else if (!st.temp_valid) {
		ret = -EIO;
	} else if (st.temp_c > REFLOW_START_MAX_C) {
		ret = -EAGAIN;
	} else {
		st.prof = p;
		st.start_ms = k_uptime_get();
		st.start_c = st.temp_c;
		st.restart = true;
		st.fault[0] = '\0';
		st.mode = REFLOW_PROFILE;
		LOG_INF("Profile %s started", p->name);
	}
	k_mutex_unlock(&st_lock);
	return ret;
}

void reflow_stop(void)
{
	k_mutex_lock(&st_lock, K_FOREVER);
	heater_set(false);
	if (st.mode != REFLOW_IDLE) {
		LOG_INF("Stopped, heater off");
	}
	st.mode = REFLOW_IDLE;
	st.duty = 0.0f;
	k_mutex_unlock(&st_lock);
}

int reflow_set_manual_duty(float duty)
{
	int ret = 0;

	/* Written so that NaN is rejected too. */
	if (!(duty >= 0.0f && duty <= 100.0f)) {
		return -EINVAL;
	}

	k_mutex_lock(&st_lock, K_FOREVER);
	if (st.mode == REFLOW_PROFILE) {
		ret = -EBUSY;
	} else if (duty == 0.0f) {
		heater_set(false);
		st.mode = REFLOW_IDLE;
		st.duty = 0.0f;
	} else {
		st.manual_duty = duty;
		st.restart = (st.mode != REFLOW_MANUAL);
		st.fault[0] = '\0';
		st.mode = REFLOW_MANUAL;
	}
	k_mutex_unlock(&st_lock);
	return ret;
}

void reflow_get_status(struct reflow_status *out)
{
	k_mutex_lock(&st_lock, K_FOREVER);
	*out = (struct reflow_status){
		.mode = st.mode,
		.temp_valid = st.temp_valid,
		.temp_c = st.temp_c,
		.duty = (st.mode == REFLOW_IDLE) ? 0.0f : st.duty,
	};
	if (st.mode == REFLOW_PROFILE) {
		out->profile = st.prof->name;
		out->elapsed_s = (uint32_t)((k_uptime_get() - st.start_ms) / 1000);
		out->length_s = profile_length_s(st.prof);
		out->target_c = st.target_c;
	}
	strncpy(out->fault, st.fault, sizeof(out->fault) - 1);
	k_mutex_unlock(&st_lock);
}

int reflow_set_pid(const struct reflow_pid_gains *gains)
{
	/* Written so that NaN is rejected too. */
	if (!(gains->kp >= 0.0f && gains->ki >= 0.0f && gains->kd >= 0.0f)) {
		return -EINVAL;
	}

	k_mutex_lock(&st_lock, K_FOREVER);
	st.kp = gains->kp;
	st.ki = gains->ki;
	st.kd = gains->kd;
	k_mutex_unlock(&st_lock);
	return 0;
}

void reflow_get_pid(struct reflow_pid_gains *gains)
{
	k_mutex_lock(&st_lock, K_FOREVER);
	gains->kp = st.kp;
	gains->ki = st.ki;
	gains->kd = st.kd;
	k_mutex_unlock(&st_lock);
}

int reflow_set_ff(const struct reflow_ff_gains *ff)
{
	/* Written so that NaN is rejected too. */
	if (!(ff->k_ramp >= 0.0f && ff->k_hold >= 0.0f && ff->ambient_c >= -20.0f &&
	      ff->ambient_c <= 60.0f)) {
		return -EINVAL;
	}

	k_mutex_lock(&st_lock, K_FOREVER);
	st.k_ramp = ff->k_ramp;
	st.k_hold = ff->k_hold;
	st.ambient_c = ff->ambient_c;
	k_mutex_unlock(&st_lock);
	return 0;
}

void reflow_get_ff(struct reflow_ff_gains *ff)
{
	k_mutex_lock(&st_lock, K_FOREVER);
	ff->k_ramp = st.k_ramp;
	ff->k_hold = st.k_hold;
	ff->ambient_c = st.ambient_c;
	k_mutex_unlock(&st_lock);
}

void reflow_set_telemetry(bool on)
{
	k_mutex_lock(&st_lock, K_FOREVER);
	st.telemetry = on;
	k_mutex_unlock(&st_lock);
}
