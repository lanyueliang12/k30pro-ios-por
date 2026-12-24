/*
 * /dev/hakios-touch: a queue of touch samples (see sys/hakios.input.h).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <pexpert/pexpert.h>

/*
 * How many times userland touched the device.
 *
 * A bar drawn once at the moment of open is gone before anybody looks: the
 * window server repaints the panel every frame. The touch polling loop redraws
 * these numbers instead, which is why they are counters.
 */
volatile uint32_t hakios_touch_opens;
volatile uint64_t hakios_input_at;
volatile bool hakios_gpu_gov_napping;
volatile uint32_t hakios_touch_reads;
/*
 * What the injected library says about itself.
 *
 * The library cannot draw, and its own log goes to a console that is off. It can
 * however write a record to this device, and touch_write() below turns that into
 * a number the polling loop puts on the panel -- which is the only way to see how
 * far the HID side got.
 */
volatile uint32_t hakios_inject_progress;

#define TOUCH_QUEUE     512             /* records; a power of two */

/*
 * Boot-arg touch_lat=1: for measuring how long a touch takes to reach the panel, a line for every
 * sample posted ("tl: p TYPE FINGER X Y at US", the time in microseconds of mach_absolute_time),
 * to be matched with the window server's lines about reading it (userland/src/inject.c), drawing
 * (eagl.c) and the display driver's about the frame (MiniIOMobileFramebuffer.cpp): see
 * tools/latency.py.
 */
static uint32_t touch_lat = 2;          /* 2: not yet looked up */

extern void loader_log_line(const char *line);

/*
 * A "tl:" line, for the kernel's drivers: into the loader's log as it is written -- the kernel's own
 * log keeps only the last of a run, and a live look at the loader's (XL_FOLLOW) then misses nothing.
 */
void hakios_tl(const char *format, ...) __printflike(1, 2);

void
hakios_tl(const char *format, ...)
{
	char line[192];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
}

static bool
latency_lines(void)
{
	if (touch_lat == 2) {
		uint32_t on = 0;

		touch_lat = PE_parse_boot_argn("touch_lat", &on, sizeof(on)) && on != 0;
	}
	return touch_lat != 0;
}

static LCK_GRP_DECLARE(touch_lck_grp, "hakios-touch");
static LCK_MTX_DECLARE(touch_lock, &touch_lck_grp);
static struct hakios_touch touch_queue[TOUCH_QUEUE];
static uint32_t touch_head, touch_tail;        /* read from head, add at tail */

/*
 * The way out when nothing else is at hand: five fingers held on the screen for a second and a
 * half end the run -- control goes back to the loader, as when loader_return_after expires.
 * Only a driver's fingers count, not samples a program writes to the device.
 */
#define EXIT_FINGERS    5
#define EXIT_HOLD_MS    1500

extern void loader_return(void);
extern void loader_return_now(void);

static thread_call_t exit_call;
static uint32_t fingers_down;           /* one bit for each finger a driver says is down */

static void
exit_hold_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	printf("\n--- %d fingers held on the screen for %d ms: back to the loader ---\n", EXIT_FINGERS, EXIT_HOLD_MS);
	/* (loader_return() itself hangs on this port: see loader_return_now) */
	loader_return_now();
}

/* With touch_lock held. */
static void
count_fingers(uint32_t type, uint32_t finger)
{
	int before = __builtin_popcount(fingers_down), now;
	uint64_t deadline;

	if (finger >= 32 || exit_call == NULL || (type != HAKIOS_TOUCH_DOWN && type != HAKIOS_TOUCH_UP)) {
		return;
	}
	if (type == HAKIOS_TOUCH_DOWN) {
		fingers_down |= 1u << finger;
	} else {
		fingers_down &= ~(1u << finger);
	}
	now = __builtin_popcount(fingers_down);
	if (now >= EXIT_FINGERS && before < EXIT_FINGERS) {
		clock_interval_to_deadline(EXIT_HOLD_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(exit_call, deadline);
	} else if (now < EXIT_FINGERS && before >= EXIT_FINGERS) {
		thread_call_cancel(exit_call);
	}
}

static void
touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, bool from_driver)
{
	struct hakios_touch *t;

	lck_mtx_lock(&touch_lock);
	if (touch_tail - touch_head == TOUCH_QUEUE) {
		touch_head++;                   /* nobody reads: drop the oldest */
	}
	t = &touch_queue[touch_tail++ % TOUCH_QUEUE];
	t->time = mach_absolute_time();
	hakios_input_at = t->time;
	if (__atomic_exchange_n(&hakios_gpu_gov_napping, false, __ATOMIC_ACQ_REL)) {
		thread_wakeup((event_t)&hakios_gpu_gov_napping);
	}
	if (latency_lines()) {
		uint64_t ns;

		absolutetime_to_nanoseconds(t->time, &ns);
		hakios_tl("tl: p %u %u %u %u at %llu\n", type, finger, x, y, ns / 1000);
	}
	t->type = type;
	t->finger = finger;
	t->x = x > 65535 ? 65535 : x;
	t->y = y > 65535 ? 65535 : y;
	if (from_driver) {
		count_fingers(type, finger);
	}
	lck_mtx_unlock(&touch_lock);
	wakeup(&touch_queue);
	if (from_driver) {
		hakios_cpufreq_note_input(type);
	}
}

/* (hakios.screen_idle.c: the last input event's time, for the kernel's own screen idle) */
volatile uint64_t hakios_input_last_ticks;

void
hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	hakios_input_last_ticks = mach_absolute_time();
	touch_post(type, finger, x, y, true);
}

static int
touch_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	/* something in userland opened the touch device */
	hakios_touch_opens++;
	return 0;
}

static int
touch_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
touch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_touch t;
	int error = 0, moved = 0;

	/* a buffer smaller than one record can never be served: say so, instead of blocking for data and then returning 0 (end of file) */
	if (uio_resid(uio) == 0) {
		return 0;
	}
	if (uio_resid(uio) < (user_ssize_t)sizeof(t)) {
		return EINVAL;
	}
	lck_mtx_lock(&touch_lock);
	while (touch_head == touch_tail) {
		error = msleep(&touch_queue, &touch_lock, PZERO | PCATCH, "hakios-touch", NULL);
		if (error) {
			lck_mtx_unlock(&touch_lock);
			return error;
		}
	}
	while (touch_head != touch_tail && uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		t = touch_queue[touch_head++ % TOUCH_QUEUE];
		lck_mtx_unlock(&touch_lock);
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		lck_mtx_lock(&touch_lock);
		if (error) {
			/* the copy-out failed: put the record back at the head so a lost DOWN or UP does not leave a finger stuck (only if the ring still has room for it) */
			if (touch_tail - touch_head < TOUCH_QUEUE) {
				touch_queue[--touch_head % TOUCH_QUEUE] = t;
			}
			break;
		}
		moved++;
	}
	lck_mtx_unlock(&touch_lock);
	if (moved) {
		/* a sample left the kernel for userland */
		hakios_touch_reads++;
	}
	return moved ? 0 : error;
}

static int
touch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_touch t;
	int error = 0;

	while (uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		if (error) {
			break;
		}
		/*
		 * A record whose finger is 0xFFFF is not a finger: it is the injected
		 * library reporting a stage, so that its progress can be drawn even
		 * though it cannot reach the panel itself. Its type is DOWN so it passes
		 * the check above, and it must not be posted as a real touch -- a finger
		 * 0xFFFF would be dropped by the queue's own bounds check, but saying so
		 * here keeps the intent clear.
		 */
		if (t.finger == 0xFFFF) {
			hakios_inject_progress = t.x;
		} else {
			touch_post(t.type, t.finger, t.x, t.y, false);
		}
	}
	return error;
}

static const struct cdevsw touch_cdevsw = {
	.d_open = touch_open, .d_close = touch_close, .d_read = touch_read, .d_write = touch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

extern void umi_touch_init(void);
/* the published lmi FT3518 driver (bsd/dev/lmi-touch.c) */
void lmi_touch_thread(void *unused, int result);

extern void umi_keys_init(void);

/* Where the boot's seconds go: each platform device is marked with the millisecond it
 * was reached, so one run shows which bring-up holds the others up. */
static uint64_t boot_mark_last;

/*
 * The counter values osfmk/arm/arm_init.c reads at the first line of kernel C code.
 * They are what separates "the kernel took this long" from "this long had already
 * passed when the kernel was entered": CNTVCT counts from the phone's reset, so the
 * counter at arm_init() minus the counter the loader prints before the jump is the
 * loader's share, and the rest of the 25 seconds is the firmware's and the USB work's.
 */
uint64_t hakios_boot_entry_ticks;
uint64_t hakios_boot_cntfrq_hz;

static void
boot_mark(const char *what)
{
	uint64_t now = 0;
	/*
	 * hakios_tl, not printf: the console drawing is off by the time this runs, and
	 * printf then records only to the kernel message buffer, which a log run never
	 * sees. hakios_tl writes straight through to the loader's log.
	 */
	extern void hakios_tl(const char *, ...) __printflike(1, 2);
	uint64_t c = 0;

	__asm__ volatile ("mrs %0, cntvct_el0" : "=r" (c));
	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	hakios_tl("hakios-boot: %s at %llu ms (+%llu ms); counter %llu ms\n", what,
	    now / 1000000ULL, (now - boot_mark_last) / 1000000ULL,
	    hakios_boot_cntfrq_hz ? c / (hakios_boot_cntfrq_hz / 1000) : 0ULL);
	boot_mark_last = now;
}

void
hakios_input_init(void)
{
	int major = cdevsw_add(-1, &touch_cdevsw);

	boot_mark("platform init begins");
	if (hakios_boot_entry_ticks != 0 && hakios_boot_cntfrq_hz != 0) {
		extern void hakios_tl(const char *, ...) __printflike(1, 2);

		hakios_tl("hakios-boot: the kernel entered at %llu ms on the phone's counter "
		    "(counter %llu, %llu Hz)\n",
		    hakios_boot_entry_ticks / (hakios_boot_cntfrq_hz / 1000),
		    hakios_boot_entry_ticks, hakios_boot_cntfrq_hz);
	}

	if (major < 0) {
		printf("hakios-touch: cannot create the device\n");
	} else {
		void *node = devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT,
		    GID_WHEEL, 0666, "hakios-touch");

		if (node == NULL) {
			printf("hakios-touch: cannot create the device\n");
		} else if (devfs_make_link(node, "redwood-touch") != 0) {
			/*
			 * The published lmi library opens /dev/redwood-touch
			 * (redwood_input.h), while this kernel names the device
			 * /dev/hakios-touch. Without this link the open fails and no sample
			 * is ever read out of the queue. A link, not a second node: two
			 * devfs_make_node() calls for the same dev_t put one device on the
			 * namespace list twice and the walk that follows takes the machine
			 * down.
			 */
			printf("redwood-touch: cannot link the device\n");
		}
	}
	exit_call = thread_call_allocate(exit_hold_elapsed, NULL);
	hakios_cpufreq_init();
	hakios_virtio_input_init();
	/*
	 * The FT3518, by the published lmi driver.
	 *
	 * bsd/dev/lmi-touch.c is tools/lmi-touch.c from Fsasdddd/lmi-uefi-touch-gpu
	 * with lmi-touch-shims.c supplying the kernel API it was written against. It
	 * bit-bangs I2C on GPIO 36/37, drives reset on 38 and the board enable on 72,
	 * and only posts samples once the chip has answered 0x5452. lmi_touch=6 is
	 * the full sequence with event delivery.
	 */
	{
		uint32_t lmi_touch_on = 0;

		if (PE_parse_boot_argn("lmi_touch", &lmi_touch_on, sizeof(lmi_touch_on)) && lmi_touch_on) {
			thread_t t;

			if (kernel_thread_start((thread_continue_t)lmi_touch_thread, NULL, &t) == KERN_SUCCESS) {
				extern void thread_set_thread_name(thread_t thread, const char *name);
				thread_set_thread_name(t, "lmi-touch");
				thread_deallocate(t);
			}
		}
	}
	umi_touch_init();
	umi_keys_init();
	/*
	 * goodix is off on lmi.
	 *
	 * That driver is written for the POCO X5 Pro: TLMM at 0x0f100000, the touch
	 * controller behind GENI SE at 0x00a94000. lmi puts its pin controller
	 * elsewhere and its serial engines at 0x98xxxx, so the bring-up walks into
	 * memory that is not the chip and the run stops there -- the log's last line
	 * is "goodix: map". The panel on this phone is a FT3518 and lmi_touch (above)
	 * is its driver, so this one is simply not started.
	 */
	/* hakios_goodix_init(); */
	boot_mark("touch device ready");
	hakios_buttons_init();
	boot_mark("buttons done");
	hakios_battery_init();
	boot_mark("battery done");
	hakios_thermal_init();
	boot_mark("thermal done");
	hakios_ufs_init();
	boot_mark("UFS done");
	hakios_net_init();
	boot_mark("net done");
	hakios_adreno_init();
	boot_mark("GPU done");
	hakios_wifi_init();
	boot_mark("wifi init returns");
	hakios_adsp_init();
	boot_mark("audio DSP init returns");
	extern void hakios_slpi_init(void);
	hakios_slpi_init();
	/*
	 * The backlight service iOS looks for (iokit/Kernel/hakios.backlight.cpp): it is made here,
	 * with the rest of the platform's devices, so that it is in the registry before the window
	 * server and UserEventAgent begin to look for it.
	 */
	{
		extern void HakiosBacklightStart(void);

		HakiosBacklightStart();
	}
	boot_mark("backlight service up");
	{
		extern void hakios_screen_idle_init(void);

		hakios_screen_idle_init();       /* (screen_off_s=N: the panel out after N s without a touch) */
	}
	/*
	 * The SDX55 on PCIe2 (hakios.lmi_mdm.c): the first steps only, and only when mdm_step=N is given
	 * (A quiet boot runs none of it; the driver is built in only when CONFIG_HAKIOS_LMI_MDM=y, hence
	 * the weak reference: a kernel without it keeps linking.)
	 */
	{
		extern void lmi_mdm_init(void) __attribute__((weak));

		if (lmi_mdm_init != NULL) {
			lmi_mdm_init();
		}
	}
	hakios_mpss_init();
	boot_mark("modem init returns");
}
