/*
 * Battery monitor for Xiaomi redwood (POCO X5 Pro).
 *
 * The phone selects PM7325B and qcom,battery-charger over PMIC GLINK/ADSP, not
 * the local PM7250B/QG layout.  The resident UEFI contains the matching
 * Qualcomm charger drivers.  xnuloader owns that firmware context on core 0,
 * polls it, and publishes a read-only cache; XNU only consumes that cache.
 * Charger limits and JEITA protection therefore remain firmware-owned.
 */
#include <kern/clock.h>

extern void hakios_tl(const char *, ...) __printflike(1, 2);
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define LOADER_BATTERY_MAGIC            0x2154544142574452ULL
#define LOADER_BATTERY_VERSION          1
#define LOADER_BATTERY_VALID            (1u << 0)
#define LOADER_BATTERY_PRESENT          (1u << 1)
#define LOADER_BATTERY_CHARGER_PRESENT  (1u << 2)
#define LOADER_BATTERY_VOLTAGE_VALID    (1u << 3)
#define LOADER_BATTERY_CHARGING         (1u << 4)
#define LOADER_BATTERY_SOC_ESTIMATED    (1u << 5)
#define LOADER_PAGE_SIZE                0x4000UL

struct loader_battery {
	uint64_t magic;
	uint32_t version, size;
	volatile uint32_t sequence;
	uint32_t flags;
	int32_t soc_percent, voltage_mv, current_ma, temperature_c;
	uint32_t charger_action, polls, failures, reserved;
};

static volatile struct loader_battery *shared_battery;
static int battery_soc_percent = -1, battery_voltage_mv = -1, battery_current_ma;
static int battery_temperature_c = -273, battery_present, battery_charger_present;
static int battery_charging, battery_soc_estimated, battery_charger_action = -1;
static uint64_t battery_updates, battery_failures;

/* for others in the kernel (the flashlight's thermal guard): -273 while it is not known */
int
hakios_battery_temperature(void)
{
	return battery_temperature_c;
}

/* Instantaneous battery power in milliwatts (negative or positive per firmware current sign). */
int
hakios_battery_power_mw(int *out_mv, int *out_ma, int *out_charging)
{
	int mv = battery_voltage_mv;
	int ma = battery_current_ma;
	int chg = battery_charging;

	if (out_mv) *out_mv = mv;
	if (out_ma) *out_ma = ma;
	if (out_charging) *out_charging = chg;
	if (mv <= 0) return 0;
	return (int)(((int64_t)mv * (int64_t)ma) / 1000);
}

SYSCTL_DECL(_kern_hakios);              /* the node is drivers/core/hakios.platform.c's: every driver hangs its sysctls there */
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_current_ma, 0, "battery current reported by Qualcomm firmware, in milliamps");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_temperature_c, 0, "battery temperature reported by Qualcomm firmware, in Celsius");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "1 if Qualcomm firmware reports a battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_present, 0, "1 if Qualcomm firmware reports an attached charger");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charging, 0, "1 while an attached charger is charging a non-full battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_estimated, 0, "1 only when SOC had to be estimated from voltage");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_action, 0, "last Qualcomm charger action, for diagnostics");

static bool
battery_snapshot(struct loader_battery *out)
{
	uint32_t before, after;

	for (unsigned retry = 0; retry < 4; retry++) {
		before = shared_battery->sequence;
		if (before & 1) continue;
		__asm__ volatile ("dmb ishld" ::: "memory");
		memcpy(out, (const void *)(uintptr_t)shared_battery, sizeof(*out));
		__asm__ volatile ("dmb ishld" ::: "memory");
		after = shared_battery->sequence;
		if (before == after && !(after & 1)) return true;
	}
	return false;
}

static void
battery_poll(void)
{
	struct loader_battery sample;

	if (!battery_snapshot(&sample) || sample.magic != LOADER_BATTERY_MAGIC ||
	    sample.version != LOADER_BATTERY_VERSION || sample.size < sizeof(sample) ||
	    !(sample.flags & LOADER_BATTERY_VALID) || sample.soc_percent < 0 || sample.soc_percent > 100) {
		battery_failures++;
		return;
	}
	battery_soc_percent = sample.soc_percent;
	battery_voltage_mv = (sample.flags & LOADER_BATTERY_VOLTAGE_VALID) ? sample.voltage_mv : -1;
	battery_current_ma = sample.current_ma;
	battery_temperature_c = sample.temperature_c;
	battery_present = (sample.flags & LOADER_BATTERY_PRESENT) != 0;
	battery_charger_present = (sample.flags & LOADER_BATTERY_CHARGER_PRESENT) != 0;
	battery_charging = (sample.flags & LOADER_BATTERY_CHARGING) != 0;
	battery_soc_estimated = (sample.flags & LOADER_BATTERY_SOC_ESTIMATED) != 0;
	battery_charger_action = (int)sample.charger_action;
	battery_updates++;
}

/*
 * What the audio DSP's battery manager says (drivers/audio/hakios.adsp.c, with adsp=1 unless battmgr=0):
 * the values that Android shows, from where Android takes them. They are kept here for the sysctls
 * and passed on to the power source that iOS reads (drivers/power/hakios.battery.cpp).
 */
static int battery_full_uah, battery_design_uah, battery_cycles, battery_source_dsp;

SYSCTL_INT(_kern_hakios, OID_AUTO, battery_full_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_full_uah, 0, "the battery's full charge as the fuel gauge has learnt it, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_design_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_design_uah, 0, "the battery's charge as designed, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_cycles, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_cycles, 0, "the battery's charge cycles (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_from_dsp, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_source_dsp, 0, "1 when the values come from the audio DSP's battery manager");

extern void HakiosBatteryReport(const void *state, unsigned size);     /* drivers/power/hakios.battery.cpp */

void
hakios_battery_report(const struct hakios_battery_state *b)
{
	/* (rounded in 64 bits: the DSP's value near INT32_MAX plus 50 would overflow an int, and a full battery would read 0%) */
	int percent = (int)(((int64_t)b->percent_hundredths + 50) / 100);

	battery_soc_percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	battery_voltage_mv = b->voltage_uv / 1000;
	battery_current_ma = b->current_ua / 1000;
	/* (in 64 bits for the same reason: an overflow here would make a hot battery read as cold) */
	battery_temperature_c = (int)(((int64_t)b->temperature_hundredths + 50) / 100);
	battery_present = b->present != 0;
	battery_charger_present = b->external != 0;
	battery_charging = b->status == 1;      /* POWER_SUPPLY_STATUS_CHARGING */
	battery_soc_estimated = 0;
	battery_charger_action = b->status;
	if (b->full_uah > 0) {
		battery_full_uah = b->full_uah;
	}
	if (b->design_uah > 0) {
		battery_design_uah = b->design_uah;
	}
	if (b->cycles > 0) {
		battery_cycles = b->cycles;
	}
	battery_source_dsp = 1;
	battery_updates++;
	HakiosBatteryReport(b, sizeof(*b));
}

/* ---- the battery over SPMI: PM8150B FG-Gen4 + SMB5 ------------------------------------------------
 *
 * lmi uses PM8150B (SPMI slave 2):
 *   0x240 (fg-batt-soc@4000):  reg 0x09 = MONOTONIC_SOC (0..255 -> 0..100.00%)
 *   0x241 (fg-batt-info@4100): reg 0xa0..0xa1 = VBATT (u16 LE, 8 V / 65536 = 15625 / 128 uV per LSB)
 *                              reg 0xa2..0xa3 = IBATT (s16 LE, 10 A / 32768 = 78125 / 256 uA per LSB; <0 = charging)
 *   0x210 (chgr@1000):         reg 0x06 & 0x07 = BATTERY_CHARGER_STATUS_1 (0..4 charging, 5 terminate/full)
 *                              reg 0x9b = die/charger/battery temp (deg C)
 *   0x213 (usb@1300):          reg 0x10 bit 4 (0x10) = USBIN_PLUGIN
 */

#define BATT_ARB_CORE_PHYS      0x0c440000UL
#define BATT_ARB_CORE_SIZE      0x1100UL
#define BATT_ARB_CNFG_PHYS      0x0c40a000UL
#define BATT_ARB_CNFG_SIZE      0x1000UL
#define BATT_ARB_OBSERVER_PHYS  0x0e600000UL
#define BATT_ARB_OBSERVER_SIZE  0x10000UL

#define BATT_ARB_SYSTEM         0
#define BATT_ARB_VERSION        0x000
#define BATT_ARB_FEATURES       0x004
#define BATT_ARB_CHANNEL(n)     (0x900 + 4 * (n))
#define BATT_ARB_OWNER(n)       (0x700 + 4 * (n))

#define BATT_OBS_COMMAND        0x00
#define BATT_OBS_STATUS         0x08
#define BATT_OBS_DATA0          0x18
#define BATT_OBS_DATA1          0x1c
#define BATT_STATUS_DONE        0x1
#define BATT_CMD_READ           (1u << 27)

#define BATT_PPID_CHGR          0x210
#define BATT_PPID_USB           0x213
#define BATT_PPID_FG_SOC        0x240
#define BATT_PPID_FG_INFO       0x241

#define BATT_CHGR_STATUS1       0x06
#define BATT_CHGR_TEMP          0x9b
#define BATT_USB_RT_STS         0x10
#define BATT_USB_PLUGIN_BIT     0x10
#define BATT_FG_MONOTONIC_SOC   0x09
#define BATT_FG_VBATT_LSB       0xa0

static vm_offset_t batt_core, batt_cnfg, batt_observer;
static uint16_t batt_ch_chgr = 0xffff, batt_ch_usb = 0xffff;
static uint16_t batt_ch_fg_soc = 0xffff, batt_ch_fg_info = 0xffff;
static bool batt_mapped;

static const char *
batt_spmi_read_ch(uint16_t ch, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t channel = batt_observer + 0x10000UL * BATT_ARB_SYSTEM + 0x80UL * ch;
	uint64_t start = mach_absolute_time(), now, interval;
	uint32_t status, data[2];

	if (ch == 0xffff) {
		return "no channel";
	}
	nanoseconds_to_absolutetime(2000ULL * NSEC_PER_USEC, &interval);
	hakios_spmi_lock();
	*(volatile uint32_t *)(channel + BATT_OBS_COMMAND) = BATT_CMD_READ | (uint32_t)reg << 4 | (count - 1);
	do {
		status = *(volatile uint32_t *)(channel + BATT_OBS_STATUS);
		now = mach_absolute_time();
	} while (!(status & BATT_STATUS_DONE) && now - start < interval);
	data[0] = *(volatile uint32_t *)(channel + BATT_OBS_DATA0);
	data[1] = count > 4 ? *(volatile uint32_t *)(channel + BATT_OBS_DATA1) : 0;
	hakios_spmi_unlock();

	if (!(status & BATT_STATUS_DONE)) {
		return "no answer from the arbiter";
	}
	if (status & (0x2 | 0x4 | 0x8)) {
		return "the transfer was refused";
	}
	for (uint32_t i = 0; i < count; i++) {
		((uint8_t *)bytes)[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
	}
	return NULL;
}

static uint16_t
batt_find_ppid(uint32_t channels, uint16_t ppid)
{
	uint16_t best = 0xffff;

	for (uint32_t n = 0; n < channels && n < 512; n++) {
		uint32_t map = *(volatile uint32_t *)(batt_core + BATT_ARB_CHANNEL(n));
		uint32_t owner;

		if (map == 0 || ((map >> 8) & 0xfff) != ppid) {
			continue;
		}
		owner = *(volatile uint32_t *)(batt_cnfg + BATT_ARB_OWNER(n)) & 7;
		if (best == 0xffff || owner == BATT_ARB_SYSTEM) {
			best = (uint16_t)n;
		}
	}
	return best;
}

static bool
batt_spmi_start(void)
{
	uint32_t version, channels;

	batt_core = ml_io_map(BATT_ARB_CORE_PHYS, BATT_ARB_CORE_SIZE);
	batt_cnfg = ml_io_map(BATT_ARB_CNFG_PHYS, BATT_ARB_CNFG_SIZE);
	batt_observer = ml_io_map(BATT_ARB_OBSERVER_PHYS, BATT_ARB_OBSERVER_SIZE);
	if (batt_core == 0 || batt_cnfg == 0 || batt_observer == 0) {
		return false;
	}
	version = *(volatile uint32_t *)(batt_core + BATT_ARB_VERSION);
	channels = *(volatile uint32_t *)(batt_core + BATT_ARB_FEATURES) & 0x7ff;
	if (version < 0x50000000u || channels == 0) {
		return false;
	}
	batt_ch_chgr = batt_find_ppid(channels, BATT_PPID_CHGR);
	batt_ch_usb = batt_find_ppid(channels, BATT_PPID_USB);
	batt_ch_fg_soc = batt_find_ppid(channels, BATT_PPID_FG_SOC);
	batt_ch_fg_info = batt_find_ppid(channels, BATT_PPID_FG_INFO);
	if (batt_ch_fg_soc == 0xffff) {
		return false;
	}
	batt_mapped = true;
	hakios_tl("battery: SPMI FG-Gen4 soc=%u info=%u chgr=%u usb=%u (of %u, arbiter %#x)\n",
	    (int64_t)batt_ch_fg_soc, (int64_t)batt_ch_fg_info,
	    (int64_t)batt_ch_chgr, (int64_t)batt_ch_usb, (int64_t)channels, (int64_t)version);
	return true;
}

static void
batt_spmi_poll(void)
{
	struct hakios_battery_state state;
	uint8_t msoc_raw = 0, info[4] = { 0 }, usb_rt = 0, chgr_st = 0xff, temp = 25;
	static int last_logged_soc = -1;

	if (!batt_mapped) {
		return;
	}
	if (batt_spmi_read_ch(batt_ch_fg_soc, BATT_FG_MONOTONIC_SOC, &msoc_raw, 1) != NULL) {
		battery_failures++;
		return;
	}

	bzero(&state, sizeof(state));
	state.size = sizeof(state);
	/* MONOTONIC_SOC (0x4009): 0..255 maps linearly to 0..100.00% */
	state.percent_hundredths = (int32_t)(((uint32_t)msoc_raw * 10000u + 127u) / 255u);

	if (batt_ch_fg_info != 0xffff &&
	    batt_spmi_read_ch(batt_ch_fg_info, BATT_FG_VBATT_LSB, info, 4) == NULL) {
		uint16_t v_raw = (uint16_t)info[0] | ((uint16_t)info[1] << 8);
		int16_t i_raw = (int16_t)((uint16_t)info[2] | ((uint16_t)info[3] << 8));
		int64_t qcom_ua = ((int64_t)i_raw * 78125LL) / 256LL;

		state.voltage_uv = (int32_t)(((uint64_t)v_raw * 15625ULL) >> 7);
		/* Qualcomm FG IBATT is negative while charging; Apple IOPMPowerSource uses positive while charging. */
		state.current_ua = (int32_t)(-qcom_ua);
	}
	if (batt_ch_chgr != 0xffff) {
		(void)batt_spmi_read_ch(batt_ch_chgr, BATT_CHGR_TEMP, &temp, 1);
		(void)batt_spmi_read_ch(batt_ch_chgr, BATT_CHGR_STATUS1, &chgr_st, 1);
	}
	state.temperature_hundredths = (int32_t)temp * 100;
	state.present = 1;

	if (batt_ch_usb != 0xffff &&
	    batt_spmi_read_ch(batt_ch_usb, BATT_USB_RT_STS, &usb_rt, 1) == NULL) {
		state.external = (usb_rt & BATT_USB_PLUGIN_BIT) ? 1 : 0;
	}
	if (state.external) {
		uint8_t mode = chgr_st & 0x07;
		if (mode == 5 || msoc_raw == 255) {
			state.status = 4;       /* POWER_SUPPLY_STATUS_FULL */
		} else if (mode <= 4 || state.current_ua > 0) {
			state.status = 1;       /* POWER_SUPPLY_STATUS_CHARGING */
		} else {
			state.status = 3;       /* POWER_SUPPLY_STATUS_NOT_CHARGING */
		}
	} else {
		state.status = 2;               /* POWER_SUPPLY_STATUS_DISCHARGING */
	}
	if (last_logged_soc != (int)msoc_raw) {
		last_logged_soc = (int)msoc_raw;
		hakios_tl("battery: FG msoc=%u (%d.%02d%%) V=%d mV I=%d mA T=%d C usb=%d status=%d\n",
		    (int64_t)msoc_raw, state.percent_hundredths / 100, state.percent_hundredths % 100,
		    state.voltage_uv / 1000, state.current_ua / 1000, temp,
		    state.external, state.status);
	}
	hakios_battery_report(&state);
}

static void
battery_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned tick = 0;; tick++) {
		if (batt_mapped) {
			batt_spmi_poll();
		} else {
			battery_poll();
		}
		if (tick % 12 == 0) {
			hakios_tl("battery: SOC=%d%%%s, V=%d mV, I=%d mA, T=%d C, battery=%d charger=%d charging=%d "
			    "action=%d (updates %llu, failures %llu)\n", (int64_t)battery_soc_percent,
			    battery_soc_estimated ? " (voltage estimate)" : "", battery_voltage_mv,
			    battery_current_ma, battery_temperature_c, battery_present, battery_charger_present,
			    battery_charging, battery_charger_action, battery_updates, battery_failures);
		}
		delay_for_interval(2000, NSEC_PER_MSEC);
	}
}

void
hakios_battery_init(void)
{
	uint32_t enabled = 0;
	uint64_t shared_pa = 0;
	vm_offset_t page;
	thread_t thread;

	/*
	 * On unless asked off, and the charger's own registers when the loader's cache is not there.
	 *
	 * This needed battery=1 on a command line the loader overwrites (so it never arrived), and
	 * then battery_shared_pa, which this loader does not pass at all -- two gates and no way
	 * through either. The SPMI path below needs neither: it reads the charger, which the
	 * arbiter answers for (channel 30, this system the owner).
	 */
	if (PE_parse_boot_argn("battery", &enabled, sizeof(enabled)) && !enabled) return;
	if (!PE_parse_boot_argn("battery_shared_pa", &shared_pa, sizeof(shared_pa)) || shared_pa == 0) {
		if (batt_spmi_start()) {
			hakios_tl("battery: polling the charger over SPMI every 5 seconds\n");
			if (kernel_thread_start(battery_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
		}
		return;
	}
	/* The cache must lie inside the one page that is mapped: an address near its end would be read past the mapping. */
	if ((shared_pa & (LOADER_PAGE_SIZE - 1)) + sizeof(struct loader_battery) > LOADER_PAGE_SIZE) {
		printf("battery: battery_shared_pa %#llx: the cache would cross the end of its page\n", shared_pa);
		return;
	}
	page = ml_io_map((vm_offset_t)(shared_pa & ~(LOADER_PAGE_SIZE - 1)), LOADER_PAGE_SIZE);
	shared_battery = (volatile struct loader_battery *)(page + (shared_pa & (LOADER_PAGE_SIZE - 1)));
	if (shared_battery->magic != LOADER_BATTERY_MAGIC || shared_battery->version != LOADER_BATTERY_VERSION ||
	    shared_battery->size < sizeof(struct loader_battery)) {
		printf("battery: bad xnuloader cache at %#llx (magic %#llx version %u size %u)\n", shared_pa,
		    shared_battery->magic, shared_battery->version, shared_battery->size);
		return;
	}
	printf("battery: Qualcomm UEFI cache at pa %#llx; polling every 5 seconds\n", shared_pa);
	if (kernel_thread_start(battery_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
