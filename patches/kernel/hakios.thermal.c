/*
 * Thermal service and frequency-cap governor for SM8250 (Xiaomi Redmi K30 Pro / lmi).
 *
 * Polls the 25 TSENS sensors across TSENS0 (0x0c263000) and TSENS1 (0x0c265000) every 250 ms,
 * enforces per-cluster EPSS frequency caps via hakios_cpufreq_cap(), tracks battery temperature,
 * triggers emergency shutdown above 115 C, and exports kern.hakios.thermal* sysctls.
 *
 * Enabled automatically whenever cpufreq raises at least one CPU group.
 *   thermal=0   disable thermal service
 *   thermal=2   monitor and report sysctls without setting CPU frequency caps
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.board.h>
#include <sys/hakios.input.h>
#include <sys/hakios.thermal.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);

#define TSENS0_TM               hakios_board_addr("tsens0", 0x0c263000UL)
#define TSENS1_TM               hakios_board_addr("tsens1", 0x0c265000UL)
#define TSENS_TM_SIZE           0x1000UL
#define TSENS_STATUS(sensor)    (0xa0 + 4 * (sensor))
#define TSENS_VALID             (1u << 21)
#define TSENS_TRIES             4

static vm_offset_t tsens[2];
static struct thermal_gov gov;
static int16_t readings[THERMAL_ZONES];
static bool thermal_caps_on;

static LCK_GRP_DECLARE(thermal_lck_grp, "hakios-thermal");
static LCK_MTX_DECLARE(thermal_mtx, &thermal_lck_grp);
static char thermal_text[3072];
static int thermal_pressure, thermal_hottest = THERMAL_INVALID, thermal_throttles, thermal_running;

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_pressure, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_pressure, 0,
    "iOS thermal pressure level: 0 nominal, 1 moderate, 2 heavy, 3 trapping, 4 sleeping");
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_hottest, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_hottest, 0,
    "the hottest sensor's reading, tenths of a degree Celsius");
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_throttles, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_throttles, 0,
    "how many times a group of cores was slowed down");
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_running, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_running, 0,
    "1 while the thermal service runs");

static int
thermal_sysctl_text(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	static char copy[sizeof(thermal_text)];

	lck_mtx_lock(&thermal_mtx);
	strlcpy(copy, thermal_running ? thermal_text : "thermal: not running (thermal=0, or no cpufreq)\n", sizeof(copy));
	lck_mtx_unlock(&thermal_mtx);
	return SYSCTL_OUT(req, copy, strlen(copy) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, thermal, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    thermal_sysctl_text, "A", "every temperature sensor and every group of cores, as a table");

static void
tell(const char *format, ...) __printflike(1, 2);

static void
tell(const char *format, ...)
{
	char line[256];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
}

static const char *
tenths_text(int t, char *buf, size_t size)
{
	if (t == THERMAL_INVALID) {
		strlcpy(buf, "-", size);
	} else {
		snprintf(buf, size, "%s%d.%d", t < 0 ? "-" : "", (t < 0 ? -t : t) / 10, (t < 0 ? -t : t) % 10);
	}
	return buf;
}

static int16_t
read_sensor(unsigned block, unsigned sensor)
{
	if (tsens[block] == 0) {
		return THERMAL_INVALID;
	}
	for (int i = 0; i < TSENS_TRIES; i++) {
		uint32_t status = *(volatile uint32_t *)(tsens[block] + TSENS_STATUS(sensor));

		if (status & TSENS_VALID) {
			return (int16_t)((int32_t)(status << 20) >> 20);
		}
	}
	return THERMAL_INVALID;
}

static void
write_text(int battery)
{
	static char text[sizeof(thermal_text)];
	size_t n = 0;
	char a[16], b[16], c[16];

	n += snprintf(text + n, sizeof(text) - n, "pressure %s (%d), hottest %s %s C, battery %s C, slowed %d times\n",
	    thermal_level_name(gov.level), gov.level, gov.hottest >= 0 ? hakios_thermal_zones[gov.hottest].name : "-",
	    tenths_text(gov.hottest_temp, a, sizeof(a)), tenths_text(battery < -2000 ? THERMAL_INVALID : battery, b, sizeof(b)),
	    (int)gov.throttles);
	for (int d = 0; d < THERMAL_DOMAINS && n < sizeof(text); d++) {
		static const char *const names[THERMAL_DOMAINS] = { "small cores", "big cores", "prime core" };

		if (gov.top[d] < 0) {
			n += snprintf(text + n, sizeof(text) - n, "%-12s not ours\n", names[d]);
		} else {
			n += snprintf(text + n, sizeof(text) - n, "%-12s row %d of %d, %u MHz of %u\n", names[d], gov.cap[d],
			    gov.top[d], hakios_cpufreq_khz(d, gov.cap[d]) / 1000, hakios_cpufreq_khz(d, gov.top[d]) / 1000);
		}
	}
	for (int z = 0; z < THERMAL_ZONES && n < sizeof(text); z++) {
		const struct thermal_zone *zone = &hakios_thermal_zones[z];

		n += snprintf(text + n, sizeof(text) - n, "%-9s tsens%u/%-2u %6s C   limit %s, stop %s\n", zone->name, zone->block,
		    zone->sensor, tenths_text(readings[z], a, sizeof(a)), tenths_text(zone->passive, b, sizeof(b)),
		    tenths_text(zone->critical, c, sizeof(c)));
	}
	lck_mtx_lock(&thermal_mtx);
	memcpy(thermal_text, text, sizeof(thermal_text));
	thermal_text[sizeof(thermal_text) - 1] = 0;
	thermal_pressure = gov.level;
	thermal_hottest = gov.hottest_temp;
	thermal_throttles = (int)gov.throttles;
	lck_mtx_unlock(&thermal_mtx);
}

static void
thermal_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint64_t ticks = 0;
	bool was_blind = false;

	for (;;) {
		int battery = hakios_battery_temperature();
		unsigned flags;
		char a[16];

		battery = battery <= -273 ? -2730 : battery * 10;
		for (int z = 0; z < THERMAL_ZONES; z++) {
			readings[z] = read_sensor(hakios_thermal_zones[z].block, hakios_thermal_zones[z].sensor);
		}
		flags = thermal_gov_step(&gov, readings, battery);

		if ((flags & THERMAL_CAPS_CHANGED) && thermal_caps_on) {
			for (int d = 0; d < THERMAL_DOMAINS; d++) {
				hakios_cpufreq_cap(d, gov.cap[d]);
			}
		}
		if (flags & (THERMAL_CAPS_CHANGED | THERMAL_LEVEL_CHANGED)) {
			tell("thermal: %s, hottest %s at %s C; cores at rows %d/%d %d/%d %d/%d\n", thermal_level_name(gov.level),
			    gov.hottest >= 0 ? hakios_thermal_zones[gov.hottest].name : "-", tenths_text(gov.hottest_temp, a, sizeof(a)),
			    gov.cap[0], gov.top[0], gov.cap[1], gov.top[1], gov.cap[2], gov.top[2]);
		}
		if ((flags & THERMAL_BLIND) && !was_blind) {
			tell("thermal: no CPU sensor has answered for %d ms: the cores are held at half speed\n",
			    THERMAL_BLIND_TICKS * THERMAL_TICK_MS);
		}
		was_blind = (flags & THERMAL_BLIND) != 0;
		write_text(battery);
		if (flags & THERMAL_EMERGENCY) {
			panic("thermal: %s at %s C for %d ms with every core at its lowest speed: the run ends here to protect the phone",
			    hakios_thermal_zones[gov.hottest].name, tenths_text(gov.hottest_temp, a, sizeof(a)),
			    THERMAL_EMERGENCY_TICKS * THERMAL_TICK_MS);
		}
		if (++ticks % (60000 / THERMAL_TICK_MS) == 0) {
			tell("thermal: a minute: %s, hottest %s at %s C, slowed %u times so far\n", thermal_level_name(gov.level),
			    gov.hottest >= 0 ? hakios_thermal_zones[gov.hottest].name : "-", tenths_text(gov.hottest_temp, a, sizeof(a)),
			    gov.throttles);
		}
		delay_for_interval(THERMAL_TICK_MS, NSEC_PER_MSEC);
	}
}

void
hakios_thermal_init(void)
{
	uint32_t mode = 1;
	int top[THERMAL_DOMAINS], raised = 0;
	thread_t thread;
	char a[16];

	PE_parse_boot_argn("thermal", &mode, sizeof(mode));
	for (int d = 0; d < THERMAL_DOMAINS; d++) {
		top[d] = hakios_cpufreq_top(d);
		raised |= top[d] >= 0;
	}
	if (mode == 0 || (mode == 1 && !raised)) {
		return;
	}
	thermal_caps_on = raised && mode != 2;
	tsens[0] = ml_io_map(TSENS0_TM, TSENS_TM_SIZE);
	tsens[1] = ml_io_map(TSENS1_TM, TSENS_TM_SIZE);
	if (tsens[0] == 0 || tsens[1] == 0) {
		tell("thermal: failed to map TSENS blocks (%#lx, %#lx); off\n",
		    (unsigned long)TSENS0_TM, (unsigned long)TSENS1_TM);
		return;
	}
	thermal_gov_init(&gov, top);
	for (int z = 0; z < THERMAL_ZONES; z++) {
		readings[z] = read_sensor(hakios_thermal_zones[z].block, hakios_thermal_zones[z].sensor);
	}
	write_text(-2730);
	tell("thermal: %d sensors (lmi SM8250); prime core reads %s C; caps %s; every %d ms\n", THERMAL_ZONES,
	    tenths_text(readings[13], a, sizeof(a)), thermal_caps_on ? "on" : "off (thermal=2: watching only)", THERMAL_TICK_MS);
	if (kernel_thread_start(thermal_thread, NULL, &thread) != KERN_SUCCESS) {
		tell("thermal: no thread: the cores are NOT watched\n");
		return;
	}
	thread_deallocate(thread);
	thermal_running = 1;
}

/* for the performance HUD (hakios-band.c): the hottest sensor's reading, tenths of a degree Celsius */
int
hakios_thermal_hottest_tenths(void)
{
	return thermal_hottest;
}
