/*
 * Reflow hot plate controller: the commands every front end (shell, web) uses.
 *
 * All functions are thread-safe. The control loop and its safety checks run
 * independently of the callers: a front end only requests a mode and reads status.
 */

#ifndef REFLOW_H_
#define REFLOW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A profile only starts on a plate below this temperature. */
#define REFLOW_START_MAX_C  60.0f
/* Manual duty is cut off above this temperature. */
#define REFLOW_MANUAL_MAX_C 200.0f

enum reflow_mode {
	REFLOW_IDLE,
	REFLOW_PROFILE,
	REFLOW_MANUAL,
};

struct reflow_profile_info {
	const char *name;  /* id used by reflow_start(), e.g. "sac305" */
	const char *desc;
	uint32_t length_s;
	float peak_c;
};

struct reflow_status {
	enum reflow_mode mode;
	const char *profile;  /* running profile name, NULL unless REFLOW_PROFILE */
	uint32_t elapsed_s;   /* REFLOW_PROFILE only */
	uint32_t length_s;    /* REFLOW_PROFILE only */
	bool temp_valid;      /* false: no sensor or sensor fault */
	float temp_c;
	float target_c;       /* REFLOW_PROFILE only */
	float duty;           /* heater output, % */
	char fault[64];       /* last fault, empty if none since the last start */
};

struct reflow_pid_gains {
	float kp; /* duty % per C */
	float ki; /* duty % per C*s */
	float kd; /* duty % per C/s */
};

/* Configure the heater output (off), the watchdog, and start the control thread. */
int reflow_init(void);

/* Profiles, indexed 0..reflow_profile_count()-1. */
size_t reflow_profile_count(void);
int reflow_profile_get(size_t idx, struct reflow_profile_info *info);

/*
 * Start a profile by name.
 * -EINVAL unknown profile, -EBUSY already running, -EIO no valid temperature,
 * -EAGAIN plate above REFLOW_START_MAX_C.
 */
int reflow_start(const char *profile);

/* Stop any run and switch the heater off. Always succeeds. */
void reflow_stop(void);

/*
 * Manual open-loop duty (0-100 %) for tuning; 0 switches the heater off.
 * -EINVAL out of range, -EBUSY a profile is running.
 */
int reflow_set_manual_duty(float duty);

void reflow_get_status(struct reflow_status *out);

/* -EINVAL if any gain is negative. */
int reflow_set_pid(const struct reflow_pid_gains *gains);
void reflow_get_pid(struct reflow_pid_gains *gains);

/*
 * Feed-forward added to the PID output while a profile runs:
 *   ff = k_ramp * setpoint_slope + k_hold * (target - ambient)
 * k_ramp: duty % per C/s of profile slope (heat capacity of the plate).
 * k_hold: duty % per C above ambient (steady-state losses).
 * Both 0 (default) = plain PID.
 */
struct reflow_ff_gains {
	float k_ramp;
	float k_hold;
	float ambient_c;
};

/* -EINVAL if a gain is negative or ambient is outside -20..60 C. */
int reflow_set_ff(const struct reflow_ff_gains *ff);
void reflow_get_ff(struct reflow_ff_gains *ff);

/* Teleplot lines (">plate:", ">target:", ">duty:") on the console. */
void reflow_set_telemetry(bool on);

const char *reflow_mode_name(enum reflow_mode mode);

#endif /* REFLOW_H_ */
