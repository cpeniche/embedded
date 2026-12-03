/*
 * Shell front end for the reflow controller (serial console):
 *   reflow list | start <profile> | stop | status | duty <0-100> | pid [kp ki kd]
 *          | ff [k_ramp k_hold [ambient]] | tele <on|off>
 *
 * Only parses arguments and prints results: all control goes through reflow.h.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/shell/shell.h>

#include "reflow.h"

static void print_float(const struct shell *sh, const char *label, float v, const char *unit)
{
	int32_t c = (int32_t)(v * 100.0f + (v >= 0.0f ? 0.5f : -0.5f));
	int32_t a = c < 0 ? -c : c;

	shell_print(sh, "%-10s %s%d.%02d %s", label, c < 0 ? "-" : "", a / 100, a % 100, unit);
}

static int parse_float(const char *s, float *out)
{
	char *end;

	*out = strtof(s, &end);
	return (end == s || *end != '\0') ? -EINVAL : 0;
}

static int cmd_list(const struct shell *sh, size_t argc, char **argv)
{
	struct reflow_profile_info info;

	for (size_t i = 0; i < reflow_profile_count(); i++) {
		reflow_profile_get(i, &info);
		shell_print(sh, "%-8s %s, %u s", info.name, info.desc, info.length_s);
	}
	return 0;
}

static int cmd_start(const struct shell *sh, size_t argc, char **argv)
{
	int ret = reflow_start(argv[1]);

	switch (ret) {
	case 0:
		shell_print(sh, "Started %s", argv[1]);
		break;
	case -EINVAL:
		shell_error(sh, "Unknown profile '%s' (see 'reflow list')", argv[1]);
		break;
	case -EBUSY:
		shell_error(sh, "Already running: 'reflow stop' first");
		break;
	case -EIO:
		shell_error(sh, "No valid temperature reading: check the RTD");
		break;
	case -EAGAIN:
		shell_error(sh, "Plate too hot to start a profile (must be below %d C)",
			    (int)REFLOW_START_MAX_C);
		break;
	default:
		shell_error(sh, "Start failed: %d", ret);
		break;
	}
	return ret;
}

static int cmd_stop(const struct shell *sh, size_t argc, char **argv)
{
	reflow_stop();
	shell_print(sh, "Stopped, heater off");
	return 0;
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	struct reflow_status s;
	struct reflow_pid_gains g;
	struct reflow_ff_gains ff;

	reflow_get_status(&s);
	reflow_get_pid(&g);
	reflow_get_ff(&ff);

	shell_print(sh, "%-10s %s", "mode", reflow_mode_name(s.mode));
	if (s.mode == REFLOW_PROFILE) {
		shell_print(sh, "%-10s %s, %u / %u s", "profile", s.profile, s.elapsed_s,
			    s.length_s);
		print_float(sh, "target", s.target_c, "C");
	}
	if (s.temp_valid) {
		print_float(sh, "plate", s.temp_c, "C");
	} else {
		shell_print(sh, "%-10s invalid", "plate");
	}
	print_float(sh, "duty", s.duty, "%");
	print_float(sh, "kp", g.kp, "");
	print_float(sh, "ki", g.ki, "");
	print_float(sh, "kd", g.kd, "");
	print_float(sh, "k_ramp", ff.k_ramp, "");
	print_float(sh, "k_hold", ff.k_hold, "");
	print_float(sh, "ambient", ff.ambient_c, "C");
	if (s.fault[0] != '\0') {
		shell_print(sh, "%-10s %s", "last fault", s.fault);
	}
	return 0;
}

static int cmd_duty(const struct shell *sh, size_t argc, char **argv)
{
	float duty;
	int ret;

	if (parse_float(argv[1], &duty) < 0) {
		shell_error(sh, "Duty must be 0-100");
		return -EINVAL;
	}

	ret = reflow_set_manual_duty(duty);
	switch (ret) {
	case 0:
		if (duty == 0.0f) {
			shell_print(sh, "Heater off");
		} else {
			shell_print(sh, "Manual duty set, cut-off at %d C; 'reflow stop' to end",
				    (int)REFLOW_MANUAL_MAX_C);
		}
		break;
	case -EINVAL:
		shell_error(sh, "Duty must be 0-100");
		break;
	case -EBUSY:
		shell_error(sh, "Profile running: 'reflow stop' first");
		break;
	default:
		shell_error(sh, "Failed: %d", ret);
		break;
	}
	return ret;
}

static int cmd_pid(const struct shell *sh, size_t argc, char **argv)
{
	struct reflow_pid_gains g;

	if (argc == 4) {
		if (parse_float(argv[1], &g.kp) < 0 || parse_float(argv[2], &g.ki) < 0 ||
		    parse_float(argv[3], &g.kd) < 0 || reflow_set_pid(&g) < 0) {
			shell_error(sh, "Usage: reflow pid <kp> <ki> <kd> (non-negative numbers)");
			return -EINVAL;
		}
	} else if (argc != 1) {
		shell_error(sh, "Usage: reflow pid [<kp> <ki> <kd>]");
		return -EINVAL;
	}

	reflow_get_pid(&g);
	print_float(sh, "kp", g.kp, "% per C");
	print_float(sh, "ki", g.ki, "% per C*s");
	print_float(sh, "kd", g.kd, "% per C/s");
	return 0;
}

static int cmd_ff(const struct shell *sh, size_t argc, char **argv)
{
	struct reflow_ff_gains ff;

	reflow_get_ff(&ff);
	if (argc == 3 || argc == 4) {
		if (parse_float(argv[1], &ff.k_ramp) < 0 || parse_float(argv[2], &ff.k_hold) < 0 ||
		    (argc == 4 && parse_float(argv[3], &ff.ambient_c) < 0) ||
		    reflow_set_ff(&ff) < 0) {
			shell_error(sh, "Usage: reflow ff <k_ramp> <k_hold> [<ambient C>] "
					"(gains >= 0, ambient -20..60)");
			return -EINVAL;
		}
	} else if (argc != 1) {
		shell_error(sh, "Usage: reflow ff [<k_ramp> <k_hold> [<ambient C>]]");
		return -EINVAL;
	}

	reflow_get_ff(&ff);
	print_float(sh, "k_ramp", ff.k_ramp, "% per C/s");
	print_float(sh, "k_hold", ff.k_hold, "% per C above ambient");
	print_float(sh, "ambient", ff.ambient_c, "C");
	return 0;
}

static int cmd_tele(const struct shell *sh, size_t argc, char **argv)
{
	if (strcmp(argv[1], "on") == 0) {
		reflow_set_telemetry(true);
	} else if (strcmp(argv[1], "off") == 0) {
		reflow_set_telemetry(false);
	} else {
		shell_error(sh, "Usage: reflow tele <on|off>");
		return -EINVAL;
	}
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(reflow_cmds,
	SHELL_CMD_ARG(list, NULL, "List reflow profiles", cmd_list, 1, 0),
	SHELL_CMD_ARG(start, NULL, "Run a profile: start <profile>", cmd_start, 2, 0),
	SHELL_CMD_ARG(stop, NULL, "Stop and switch the heater off", cmd_stop, 1, 0),
	SHELL_CMD_ARG(status, NULL, "Show mode, temperatures, duty and gains", cmd_status, 1, 0),
	SHELL_CMD_ARG(duty, NULL, "Manual open-loop power for tuning: duty <0-100>", cmd_duty, 2, 0),
	SHELL_CMD_ARG(pid, NULL, "Show or set gains: pid [<kp> <ki> <kd>]", cmd_pid, 1, 3),
	SHELL_CMD_ARG(ff, NULL, "Show or set feed-forward: ff [<k_ramp> <k_hold> [<ambient C>]]",
		      cmd_ff, 1, 3),
	SHELL_CMD_ARG(tele, NULL, "Teleplot output: tele <on|off>", cmd_tele, 2, 0),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(reflow, &reflow_cmds, "Reflow hot plate controller", NULL);
