/*
 * The shims lmi-touch.c expects.
 *
 * tools/lmi-touch.c (from Fsasdddd/lmi-uefi-touch-gpu, the published lmi port)
 * is written against a small kernel-side API that the hackios-lmi build calls
 * io_map / io_map_memory / delay / log_line / log_hex / boot_arg /
 * current_thread / terminate / touch_post / user_regs / thread_info.
 *
 * This port's kernel has the same capabilities under XNU's own names, so this
 * file maps one onto the other and lmi-touch.c compiles here unchanged.
 *
 * Two of those names collide with XNU itself -- `delay` is the platform delay
 * routine and `current_thread` is a macro over current_thread(). Rather than
 * shadow them (which the compiler rejects, and rightly), the shims are renamed
 * and lmi-touch.c's externs are pointed at the new names by defining them
 * before its declarations are seen. That keeps every line of the driver as
 * published.
 */

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/proc.h>
#include <sys/systm.h>

typedef unsigned int  u32;
typedef unsigned long long u64;

extern vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags);
extern kern_return_t thread_terminate(thread_t thread);
extern void *get_user_regs(thread_t thread);
extern kern_return_t thread_info(thread_t thread, thread_flavor_t flavor,
    thread_info_t info, mach_msg_type_number_t *count);

/*
 * Registers: cached, not write-combined, because the driver does read-modify-
 * write on the GPIO configuration words.
 */
u64
lmi_shim_io_map(u64 phys, u64 size)
{
	return (u64)ml_io_map((vm_offset_t)phys, (vm_size_t)size);
}

/*
 * Memory the boot loader left, not a device register block: the RPMh command
 * database at 0x80860000.
 *
 * This used ml_io_map_wcomb, which allocates out of the io submap -- the same
 * 64 MB the device drivers share. The database is a 128 KB window of plain
 * memory, and taking it from that submap both competes with the drivers and is
 * the wrong kind of mapping for it. ml_io_map_unmappable allocates from
 * kernel_map instead (the `unmappable` flag), which is what a 128 KB memory
 * window wants.
 *
 * This matters for touch: supply() reads ldoc1's RPMh address out of this
 * database to vote the 1.8 V rail on. If the mapping fails, supply() answers 0,
 * lmi_touch=6 silently degrades to mode 5, and no touch event is ever posted.
 */
u64
lmi_shim_io_map_memory(u64 phys, u64 size)
{
	return (u64)ml_io_map_unmappable((vm_offset_t)phys, (vm_size_t)size, 0);
}

/*
 * lmi_shim_delay(us, max_us). The driver's pause_us(n) calls delay(n, 1000), so
 * the second argument is a ceiling in microseconds, not a scale.
 *
 * delay_for_interval(interval, scale_factor) takes a count and a unit: the port
 * uses delay_for_interval(1000, NSEC_PER_MSEC) for one second, and
 * delay_for_interval(1, NSEC_PER_MSEC) for a millisecond. Passing the ceiling
 * divided by 1000000 as the unit -- which is what this did -- handed it 0 for
 * every pause_us() call the driver makes, and a zero scale factor is not a
 * short wait: it leaves the interval unitless, and the touch bring-up's timing
 * (5 ms for reset, 200 ms for the chip to come up, 20 ms between polls) is gone.
 *
 * NSEC_PER_USEC is the unit that matches the argument.
 */
void
lmi_shim_delay(u32 us, u32 max_us)
{
	(void)max_us;

	if (us == 0) {
		return;
	}
	delay_for_interval(us, NSEC_PER_USEC);
}

/* Straight into the loader's log, so the lines survive a kernel that stops. */
void
lmi_shim_log_line(const char *s)
{
	extern void hakios_tl(const char *, ...) __printflike(1, 2);

	hakios_tl("%s", s);
}

void
lmi_shim_log_hex(u64 n)
{
	extern void hakios_tl(const char *, ...) __printflike(1, 2);

	hakios_tl("%llx\n", n);
}

int
lmi_shim_boot_arg(const char *name, void *value, int size)
{
	return PE_parse_boot_argn(name, value, size);
}

void *
lmi_shim_current_thread(void)
{
	return (void *)current_thread();
}

int
lmi_shim_terminate(void *thread)
{
	return (int)thread_terminate((thread_t)thread);
}

/* This is the whole point: a sample becomes an event the injector can read. */
void
lmi_shim_touch_post(u32 type, u32 finger, u32 x, u32 y)
{
	hakios_touch_post(type, finger, x, y);
}

/*
 * The saved EL0 state of a thread, for the diagnostic dump lmi-touch.c can make
 * (LMI_USTATE_*). Only used when the driver is asked to sample user stacks.
 */
void *
lmi_shim_user_regs(void *thread)
{
	return get_user_regs((thread_t)thread);
}

/*
 * thread_info(thread, flavor, info, &count) with flavour 3 = THREAD_BASIC_INFO:
 * ten 32-bit words of run state and CPU time. lmi-touch.c reads words 0..3 as
 * user/system seconds and microseconds, word 6 as the run state.
 */
int
lmi_shim_thread_info(void *thread, int flavor, int *info, u32 *count)
{
	thread_basic_info_data_t basic;
	mach_msg_type_number_t got = THREAD_BASIC_INFO_COUNT;

	if (flavor != 3 || info == NULL || count == NULL || *count < 10) {
		return 22;                      /* EINVAL */
	}
	if (thread_info((thread_t)thread, THREAD_BASIC_INFO,
	    (thread_info_t)&basic, &got) != KERN_SUCCESS) {
		return 5;                       /* EIO */
	}

	info[0] = (int)basic.user_time.seconds;
	info[1] = (int)basic.user_time.microseconds;
	info[2] = (int)basic.system_time.seconds;
	info[3] = (int)basic.system_time.microseconds;
	info[4] = (int)basic.cpu_usage;
	info[5] = (int)basic.policy;
	info[6] = (int)basic.run_state;
	info[7] = (int)basic.flags;
	info[8] = (int)basic.suspend_count;
	info[9] = (int)basic.sleep_time;
	*count = 10;
	return 0;
}
