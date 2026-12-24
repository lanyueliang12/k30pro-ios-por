/*
 * thermal_probe: which encoding of the thermal pressure level does this iOS
 * understand?
 *
 * The kernel has kern.hakios.thermal_pressure, and the value it carries is the
 * port's own: 0 nominal, 1 moderate, 2 heavy, 3 trapping, 4 sleeping
 * (bsd/dev/hakios.thermal.c). Jesvi's Exynos port posted 0, 20, 30, 40 on
 * com.apple.system.thermalpressurelevel, while standard iOS/macOS uses 0, 10,
 * 20, 30, 40.
 *
 * This tool sets each candidate notify state in turn, posts the notification,
 * reads back both notify_get_state() and [NSProcessInfo processInfo].thermalState,
 * and prints the mapping to stdout.
 *
 * usage: thermal_probe          sweep all candidate notify states
 *        thermal_probe read     print the current state and level, change nothing
 *        thermal_probe watch N  read-only poll every 1s for N seconds, change nothing
 */
#import <Foundation/Foundation.h>
#include <notify.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define PRESSURE_SYSCTL "kern.hakios.thermal_pressure"
#define PRESSURE_NAME   "com.apple.system.thermalpressurelevel"

static const char *
state_name(NSProcessInfoThermalState s)
{
	switch (s) {
	case NSProcessInfoThermalStateNominal: return "nominal";
	case NSProcessInfoThermalStateFair: return "fair";
	case NSProcessInfoThermalStateSerious: return "serious";
	case NSProcessInfoThermalStateCritical: return "critical";
	}
	return "unknown";
}

static int
kernel_level(void)
{
	int level = -1;
	size_t len = sizeof(level);

	if (sysctlbyname(PRESSURE_SYSCTL, &level, &len, NULL, 0) != 0)
		return -1;
	return level;
}

static void
report(const char *what, uint64_t got_state)
{
	NSProcessInfo *pi = [NSProcessInfo processInfo];
	NSProcessInfoThermalState ts = [pi thermalState];

	printf("thermal_probe: %-22s notify=%-3llu kernel=%-3d thermalState=%ld (%s)\n",
	       what, (unsigned long long)got_state, kernel_level(),
	       (long)ts, state_name(ts));
	fflush(stdout);
}

int
main(int argc, char **argv)
{
	int token = NOTIFY_TOKEN_INVALID;
	uint64_t state = 0;
	BOOL read_only = NO;
	unsigned delay_s = 0;
	unsigned watch_s = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "read") == 0)
			read_only = YES;
		else if (strcmp(argv[i], "watch") == 0 && i + 1 < argc)
			watch_s = (unsigned)atoi(argv[++i]);
		else if (strcmp(argv[i], "--delay") == 0 && i + 1 < argc)
			delay_s = (unsigned)atoi(argv[++i]);
	}
	if (delay_s > 0)
		sleep(delay_s);

	if (notify_register_check(PRESSURE_NAME, &token) != NOTIFY_STATUS_OK) {
		printf("thermal_probe: notify_register_check(%s) failed: the name does not exist\n",
		       PRESSURE_NAME);
		return 1;
	}

	if (notify_get_state(token, &state) != NOTIFY_STATUS_OK)
		state = 999999;
	report(read_only || watch_s > 0 ? "current" : "before anything", state);
	if (watch_s > 0) {
		for (unsigned t = 0; t < watch_s; t++) {
			sleep(1);
			if (notify_get_state(token, &state) != NOTIFY_STATUS_OK)
				state = 999999;
			report("watch", state);
		}
		notify_cancel(token);
		return 0;
	}
	if (read_only) {
		notify_cancel(token);
		return 0;
	}

	static const uint64_t candidates[] = {
		0, 1, 2, 3, 4, 5, 10, 15, 19, 20, 25, 30, 35, 40, 50, 0
	};
	char what[32];

	printf("thermal_probe: === sweep start ===\n");
	fflush(stdout);
	for (unsigned i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		uint64_t c = candidates[i];

		if (notify_set_state(token, c) != NOTIFY_STATUS_OK ||
		    notify_post(PRESSURE_NAME) != NOTIFY_STATUS_OK) {
			printf("thermal_probe: cand %llu: set_state or post failed\n",
			       (unsigned long long)c);
			fflush(stdout);
			continue;
		}
		usleep(200000);
		if (notify_get_state(token, &state) != NOTIFY_STATUS_OK)
			state = 999999;
		snprintf(what, sizeof(what), "cand=%llu ->", (unsigned long long)c);
		report(what, state);
	}
	printf("thermal_probe: === sweep end ===\n");
	fflush(stdout);
	notify_cancel(token);
	return 0;
}
