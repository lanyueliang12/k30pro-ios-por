/*
 * Screen idle, the kernel's own: `screen_off_s=N` puts the panel out after N seconds without a touch, and
 * the next touch brings it back. 0 (the default) leaves the screen alone.
 *
 * Why the kernel does this at all: on this port SpringBoard's own auto-lock never asks -- the display's
 * power is only ever asked for "on" (bsd/dev/hakios.display.c's log; 140 s idle in the 2026-12-07 test),
 * so the screen stays lit. The display path itself is wired (kFBMethodRequestPowerChange ->
 * HakiosBacklightDisplayPower -> the panel's DCS 0x28), it is the request that never comes. Until the
 * system's idle timer is understood, this gives the phone the behaviour a person expects, behind a boot
 * argument, without touching what iOS does by itself.
 *
 * The touch timestamp is updated in hakios_touch_post() (hakios.input.c), which every input path ends in
 * (the touch driver's shim, the buttons, the virtio tablet): one write of mach_absolute_time, no lock.
 *
 * What it does not do: lock the device, or tell iOS that the screen is off. The panel is dark; the system
 * still draws. hakios_display_panel_power(1) restores the level the panel had (hakios.display.c).
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>

extern void hakios_tl(const char * format, ...) __printflike(1, 2);

/* hakios.input.c: when an input event last went to iOS, in mach_absolute_time() */
extern volatile uint64_t hakios_input_last_ticks;

int hakios_display_panel_power(int on);

static uint32_t screen_off_s;
static thread_t screen_idle_thread_handle;

static void
screen_idle_thread(void *arg, wait_result_t result)
{
	uint64_t interval_ns;
	bool blanked = false;

	(void)arg;
	(void)result;
	nanoseconds_to_absolutetime((uint64_t)screen_off_s * 1000000000ull, &interval_ns);
	hakios_tl("screen-idle: the panel goes out after %u s without a touch\n", screen_off_s);
	for (;;) {
		/* one second's sleep, then a comparison: the panel is touched, not polled */
		assert_wait_timeout((event_t)&screen_idle_thread_handle, THREAD_INTERRUPTIBLE, 1000, NSEC_PER_MSEC);
		(void)thread_block(THREAD_CONTINUE_NULL);
		{
			uint64_t now = mach_absolute_time(), last = hakios_input_last_ticks;

			if (now - last >= interval_ns) {
				if (!blanked) {
					(void)hakios_display_panel_power(0);
					blanked = true;
					hakios_tl("screen-idle: %u s without a touch, the panel is out\n", screen_off_s);
				}
			} else if (blanked) {
				(void)hakios_display_panel_power(1);
				blanked = false;
				hakios_tl("screen-idle: a touch came, the panel is back\n");
			}
		}
	}
}

void
hakios_screen_idle_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("screen_off_s", &screen_off_s, sizeof(screen_off_s)) || screen_off_s == 0 ||
	    screen_off_s > 3600) {
		return;         /* (nobody asked: iOS's own behaviour, whatever it is, is left alone) */
	}
	if (hakios_input_last_ticks == 0) {
		hakios_input_last_ticks = mach_absolute_time();
	}
	if (kernel_thread_start(screen_idle_thread, NULL, &thread) != KERN_SUCCESS) {
		hakios_tl("screen-idle: no thread; the panel stays as iOS leaves it\n");
		return;
	}
	screen_idle_thread_handle = thread;
	thread_deallocate(thread);
}