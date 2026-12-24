/*
 * thermald: the bridge from the kernel's thermal pressure to the Darwin
 * notification iOS reads.
 *
 * The kernel measures. bsd/dev/hakios.thermal.c watches 25 sensors on this
 * SoC, decides a pressure level (0..4), throttles the cores itself, and
 * publishes the level at kern.hakios.thermal_pressure -- but nothing tells
 * iOS about it, so every program that asks NSProcessInfo.thermalState hears
 * "nominal" forever unless thermald bridges it to
 * com.apple.system.thermalpressurelevel.
 *
 * Measured on this iOS 16.5 system (test-alioth-thermprobe2, 2026-12-17):
 *   notify 0  -> NSProcessInfoThermalStateNominal  (0)
 *   notify 10 -> NSProcessInfoThermalStateFair     (1)
 *   notify 20 -> NSProcessInfoThermalStateSerious  (2)
 *   notify 30 -> NSProcessInfoThermalStateCritical (3)
 *   notify 40 -> NSProcessInfoThermalStateCritical (3)
 *   (values 1..5, 15, 19, 25, 35 all fall back to nominal)
 *
 * Mapping from kernel 0..4 (hakios.thermal.h):
 *   0 nominal  (<65 C)             -> 0  (nominal)
 *   1 moderate (65..74.9 C, pre)   -> 10 (fair)
 *   2 heavy    (>=75 C, throttling)-> 20 (serious)
 *   3 trapping (>=110 C)           -> 30 (critical)
 *   4 sleeping (>=115 C)           -> 40 (critical)
 *
 * usage: thermald                run until killed, posting changes (tuned 0/10/20/30/40)
 *        thermald --once         one pass: read, post if changed, exit
 *        thermald --scale=jesvi  legacy 0/20/30/40/0 scale
 *        thermald --scale=port   raw kernel 0/1/2/3/4 scale
 */
#import <Foundation/Foundation.h>
#include <notify.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define PRESSURE_SYSCTL "kern.hakios.thermal_pressure"
#define PRESSURE_NAME   "com.apple.system.thermalpressurelevel"
#define POLL_US         250000          /* the kernel updates every 250 ms too */

enum scale_mode {
	SCALE_TUNED = 0,
	SCALE_PORT  = 1,
	SCALE_JESVI = 2,
};

static volatile sig_atomic_t g_stop;

/* the value put on the notification for a kernel level */
static uint64_t
encode(int level, enum scale_mode mode)
{
	static const uint64_t tuned[] = { 0, 10, 20, 30, 40 };
	static const uint64_t port[]  = { 0, 1, 2, 3, 4 };
	static const uint64_t jesvi[] = { 0, 20, 30, 40, 0 };

	if (level < 0)
		return 0;
	if (level > 4)
		level = 4;
	switch (mode) {
	case SCALE_PORT:  return port[level];
	case SCALE_JESVI: return jesvi[level];
	case SCALE_TUNED:
	default:          return tuned[level];
	}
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
stop(int sig)
{
	(void)sig;
	g_stop = 1;
}

int
main(int argc, char **argv)
{
	int token = NOTIFY_TOKEN_INVALID;
	int once = 0, last = -1;
	enum scale_mode mode = SCALE_TUNED;
	unsigned posts = 0;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--once"))
			once = 1;
		else if (!strcmp(argv[i], "--scale=tuned") || !strcmp(argv[i], "--scale=ios"))
			mode = SCALE_TUNED;
		else if (!strcmp(argv[i], "--scale=jesvi"))
			mode = SCALE_JESVI;
		else if (!strcmp(argv[i], "--scale=port"))
			mode = SCALE_PORT;
	}

	if (notify_register_check(PRESSURE_NAME, &token) != NOTIFY_STATUS_OK) {
		printf("thermald: notify_register_check(%s) failed\n", PRESSURE_NAME);
		return 1;
	}

	signal(SIGTERM, stop);
	signal(SIGINT, stop);

	while (!g_stop) {
		int level = kernel_level();

		/*
		 * A level that has not changed is not posted again: notify_post
		 * wakes every listener, and the compositor and the apps that back
		 * off on heat are listeners. The kernel's own value is read every
		 * time, so a level that went up and came back inside one poll is
		 * seen on the way down rather than missed.
		 */
		if (level >= 0 && level != last) {
			uint64_t v = encode(level, mode);

			if (notify_set_state(token, v) == NOTIFY_STATUS_OK &&
			    notify_post(PRESSURE_NAME) == NOTIFY_STATUS_OK) {
				printf("thermald: level %d -> notify %llu (post %u)\n", level,
				       (unsigned long long)v, ++posts);
				fflush(stdout);
				last = level;
			}
		}
		if (once)
			break;
		usleep(POLL_US);
	}

	notify_cancel(token);
	return 0;
}
