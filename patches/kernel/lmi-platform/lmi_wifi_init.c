/* lmi (Redmi K30 Pro Zoom Edition) — QCA6390 Wi-Fi boot entry.
 *
 * This file defines lmi_wifi_init(), called from hakios.input.c right after the
 * common hakios_wifi_init() (which returns early on this SoC: it is the WCN6750
 * path).
 *
 * Default is 1, not 0, for a specific reason: the xnuloader this port runs
 * under overwrites the payload's cmdline with "debug=0x8 cpus=1 rd=md0 -v", so
 * a boot argument cannot reach the kernel and "not asked for" would mean
 * "never runs". Checkpoint 1 only maps and reads, so running it unconditionally
 * is safe.
 *
 * LMI_WIFI_PANIC_AFTER_SURVEY is a bring-up switch. With it, checkpoint 1 ends
 * in a panic instead of returning normally: XNU's panic path calls
 * loader_return(), which hands the console log back to the loader, and
 * "fastboot get_staged" can then read what this driver found. Without it the
 * kernel goes on and the log is lost with the run.
 */
#include <sys/lmi_wifi.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>

extern void hakios_tl(const char *, ...) __printflike(1, 2);

#define LMI_WIFI_ARG "lmi_wifi"

/* What runs when the boot argument is absent or unreadable. */
#define LMI_WIFI_DEFAULT_STEP 0   /* off: the verified umi_wifi path takes the radio */

/*
 * 1: panic once the survey is done, so that the log comes back to the loader
 *    through loader_return(). Set to 0 for a normal build.
 */
#define LMI_WIFI_PANIC_AFTER_SURVEY 0

void
lmi_wifi_init(void)
{
	int step = LMI_WIFI_DEFAULT_STEP;
	int have_arg;
	int error;

	have_arg = PE_parse_boot_argn(LMI_WIFI_ARG, &step, sizeof(step));
	if (have_arg && step <= 0) {
		hakios_tl("lmi wifi: lmi_wifi=%d, staying off\n", step);
		return;
	}
	if (!have_arg) {
		step = LMI_WIFI_DEFAULT_STEP;
		hakios_tl("lmi wifi: no boot argument; defaulting to checkpoint %d "
		    "(reads only, writes nothing)\n", step);
	} else {
		hakios_tl("lmi wifi: lmi_wifi=%d, running %d checkpoint(s)\n", step, step);
	}

	if (step >= LMI_WIFI_STEP_SURVEY) {
		error = lmi_wifi_survey();
		if (error) {
			hakios_tl("lmi wifi: checkpoint 1 (survey) failed errno %d; stopped\n",
			    error);
			return;
		}
	}
#if LMI_WIFI_PANIC_AFTER_SURVEY
	if (step == LMI_WIFI_STEP_SURVEY) {
		hakios_tl("lmi wifi: survey done, panicking on purpose so the log "
		    "reaches the loader\n");
		panic("lmi_wifi: checkpoint 1 complete (bring-up, see the log)");
	}
#endif
	if (step >= LMI_WIFI_STEP_ENUMERATE) {
		error = lmi_wifi_enumerate();
		if (error) {
			hakios_tl("lmi wifi: checkpoint 2 (enumerate) failed errno %d; stopped\n",
			    error);
			return;
		}
	}
	if (step >= LMI_WIFI_STEP_MHI_PROBE) {
		error = lmi_wifi_mhi_probe();
		if (error) {
			hakios_tl("lmi wifi: checkpoint 3 (mhi probe) failed errno %d; stopped\n",
			    error);
			return;
		}
	}

	hakios_tl("lmi wifi: checkpoint %d finished with no error\n", step);
}
