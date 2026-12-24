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
struct chg_rpmh_rail { const char *resource; unsigned mv; };
extern int umi_rpmh_vote_table(const struct chg_rpmh_rail *rails, unsigned count);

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

/* hakios_battery_power_mw() is defined below after BQ25970 telemetry globals. */

SYSCTL_DECL(_kern_hakios);              /* the node is drivers/core/hakios.platform.c's: every driver hangs its sysctls there */
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    &battery_current_ma, 0, "battery current reported by Qualcomm firmware, in milliamps");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    &battery_temperature_c, 0, "battery temperature reported by Qualcomm firmware, in Celsius");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    &battery_present, 0, "1 if Qualcomm firmware reports a battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    &battery_charger_present, 0, "1 if Qualcomm firmware reports an attached charger");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    &battery_charging, 0, "1 while an attached charger is charging a non-full battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    &battery_soc_estimated, 0, "1 only when SOC had to be estimated from voltage");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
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

SYSCTL_INT(_kern_hakios, OID_AUTO, battery_full_uah, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    &battery_full_uah, 0, "the battery's full charge as the fuel gauge has learnt it, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_design_uah, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    &battery_design_uah, 0, "the battery's charge as designed, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_cycles, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
    &battery_cycles, 0, "the battery's charge cycles (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_from_dsp, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN,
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


/* ---- lmi 33W charging controller (chg3-pps: verified lmi-live.dts + 64KB RAM blackbox) --------
 *
 * Verified live on Redmi K30 Pro (lmi, SM8250, j11sun_4700mah, PM8150B + TI BQ25970 @ 0x66):
 *   - All 8 PM8150B SPMI peripherals (0x210..0x217, ch 30..37) owned by APPS (owner=0).
 *   - Official lmi-live.dts protocols & hard limits:
 *       SDP:      500 mA
 *       CDP:     1500 mA
 *       DCP:     1800 mA (qcom,thermal-mitigation-dcp = 0x1b7740)
 *       QC2:     1500 mA (qcom,thermal-mitigation-qc2 = 0x16e360)
 *       QC3:     2100 mA (xiaomi,cp-qc30 bus-curr-max = 0x834)
 *       PD Fix:  5V/3A, 9V/3A, 12V/2.25A (qcom,default-sink-caps)
 *       PD PPS:  [7200..11000 mV], <= 3000 mA (pd-power-max=33W, pd-bus-curr-max=3000mA)
 *       non-FFC: qcom,non-fcc-fv-max-uv = 4450 mV -> soft-exit CP at 4400 mV (NEVER 4480 mV!)
 *   - Official j11sun_4700mah JEITA curve (lmi-live.dts):
 *       T <= 0 C or T >= 58 C : 0 mA (stop charging)
 *       1..5 C                : 900 mA
 *       6..10 C               : 2300 mA
 *       11..15 C              : 3200 mA (SMB5 ICL capped <= 3000 mA)
 *       16..44 C              : up to chg_max_ma (default 2000 mA, user 1500..3000 mA)
 *       T >= 45 C             : abort CP immediately, cap SMB5 <= 1200 mA
 *   - BQ25970 hardware protections (matching lmi-live.dts):
 *       BAT_OVP=4525mV (0x2a), BUS_OVP=12000mV (0x79), BUS_OCP=3750mA (0x0b),
 *       WDT=5s ENABLED (0x0b=0x42) whenever CHG_EN=1, TDIE HW protection ON (0x0c bit0=0).
 *   - 64 KB RAM blackbox ring buffer dumped via `usb> chglog` after replugging into PC.
 */
#define LMI_CHG_ARB_CHNLS_PHYS  0x0c600000UL
#define LMI_CHG_CMD_WRITE       (0u << 27)
#define LMI_CHG_SOUTH_PHYS      0x0f500000UL
#define LMI_CHG_WEST_PHYS       0x0f100000UL
#define LMI_CHG_PIN_SDA         44u
#define LMI_CHG_PIN_SCL         45u
#define LMI_CHG_PIN_VBUS_DIS    152u
#define LMI_CHG_PIN_BQ_INT      157u
#define LMI_CHG_BQ_ADDR         0x66u
#define LMI_CHG_I2C_HALF_US     5u

#define SMB_CHGR_ST1            0x06
#define SMB_CHGR_EN_CMD         0x42
#define SMB_CHGR_PAUSE_CMD      0x43
#define SMB_CHGR_FCC_CFG        0x61
#define SMB_CHGR_FV_CFG         0x70
#define SMB_DCDC_ICL_ST         0x07
#define SMB_DCDC_PP_ST          0x0b
#define SMB_USB_APSD_RES        0x08
#define SMB_USB_CMD_ICL_OVR     0x42
#define SMB_USB_ICL_CFG         0x70
#define SMB_TYPEC_SNK_ST        0x06
#define SMB_TYPEC_SM_ST         0x09

#define SMB_APSD_SDP            (1u << 0)
#define SMB_APSD_OCP            (1u << 1)
#define SMB_APSD_CDP            (1u << 2)
#define SMB_APSD_DCP            (1u << 3)
#define SMB_APSD_FLOAT          (1u << 4)
#define SMB_APSD_QC2            (1u << 5)
#define SMB_APSD_QC3            (1u << 6)

#define PD_MSG_CONFIG           0x40
#define PD_TX_SIZE              0x42
#define PD_TX_CONTROL           0x44
#define PD_EN_CONTROL           0x46
#define PD_RX_SIZE              0x48
#define PD_RX_STATUS            0x4a
#define PD_RX_ACK               0x4b
#define PD_FRAME_FILTER         0x4c
#define PD_TX_BUF_HDR           0x60
#define PD_TX_BUF_DATA          0x62
#define PD_RX_BUF               0x80
#define PD_INT_RT_STS           0x10
#define PD_INT_SET_TYPE         0x11
#define PD_INT_POL_HIGH         0x12
#define PD_INT_POL_LOW          0x13
#define PD_INT_LATCHED_CLR      0x14
#define PD_INT_EN_SET           0x15
#define PD_INT_LATCHED_STS      0x18

/* PD 3.0 message types */
#define PD_CTRL_GOODCRC         1u
#define PD_CTRL_ACCEPT          3u
#define PD_CTRL_REJECT          4u
#define PD_CTRL_PS_RDY          6u
#define PD_CTRL_GET_SRC_CAP     7u
#define PD_CTRL_GET_SINK_CAP    8u
#define PD_CTRL_SOFT_RESET      13u
#define PD_DATA_SRC_CAP         1u
#define PD_DATA_REQUEST         2u

/* Verified K30 Pro (non-FFC) safe bounds */
#define LMI_PPS_MIN_MV          7200
#define LMI_PPS_MAX_MV          11000
#define LMI_PPS_MAX_MA          3000
#define LMI_NON_FFC_EXIT_MV     4400
#define LMI_MAX_TDIE_C10        950     /* 95.0 C */

/* ---- 64 KB RAM blackbox ring buffer ---- */
#define CHG_LOG_SIZE            65536u
static char chg_log_buf[CHG_LOG_SIZE];
static uint32_t chg_log_head;
static uint32_t chg_log_len;
static int chg_log_lines;

static void
chg_log_append(const char *line)
{
	while (*line) {
		chg_log_buf[chg_log_head] = *line++;
		chg_log_head = (chg_log_head + 1u) & (CHG_LOG_SIZE - 1u);
		if (chg_log_len < CHG_LOG_SIZE) chg_log_len++;
	}
	chg_log_lines++;
}

static void
chg_logf(const char *fmt, ...) __printflike(1, 2);

static void
chg_logf(const char *fmt, ...)
{
	char tmp[220];
	uint64_t ns = 0;
	int n;
	va_list ap;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	n = snprintf(tmp, sizeof(tmp), "[%llu.%03llu] ",
	    (unsigned long long)(ns / NSEC_PER_SEC),
	    (unsigned long long)((ns / NSEC_PER_MSEC) % 1000));
	if (n < 0) n = 0;
	if ((size_t)n < sizeof(tmp) - 2) {
		va_start(ap, fmt);
		int m = vsnprintf(tmp + n, sizeof(tmp) - (size_t)n - 1, fmt, ap);
		va_end(ap);
		if (m > 0) n += m;
	}
	if ((size_t)n >= sizeof(tmp) - 1) n = (int)sizeof(tmp) - 2;
	tmp[n++] = '\n';
	tmp[n] = '\0';
	chg_log_append(tmp);
}

void
hakios_lmi_chg_dump_log(void (*emit)(const char *))
{
	char chunk[257];
	uint32_t total = chg_log_len;
	uint32_t start = (chg_log_head + CHG_LOG_SIZE - total) & (CHG_LOG_SIZE - 1u);
	uint32_t off = 0;

	if (!emit) return;
	while (off < total) {
		uint32_t n = total - off;
		if (n > 256u) n = 256u;
		for (uint32_t i = 0; i < n; i++) {
			chunk[i] = chg_log_buf[(start + off + i) & (CHG_LOG_SIZE - 1u)];
		}
		chunk[n] = '\0';
		emit(chunk);
		off += n;
	}
}

static vm_offset_t chg_sda_pg, chg_scl_pg, chg_vbus_pg, chg_int_pg;
static uint16_t chg_ch[8] = { 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff };
static vm_offset_t chg_wr[8];
static uint32_t chg_wr_ok;

/* Read-write controls (safe defaults!) */
static int chg_mode = 2;            /* 0=ro, 1=SMB5 auto, 2=PD3.0 PPS auto (default; SMB5 fallback on non-PD) */
static int chg_max_ma = 3000;       /* lmi-live.dts max PD bus current cap (clamped 500..3000 mA) */
static int chg_icl_req_ma = 0;      /* 0=auto, >0 manual SMB5 ICL */
static int chg_fcc_req_ma = 0;      /* 0=auto, >0 manual SMB5 FCC */
static int chg_pps_arm = 1;         /* BQ25970 2:1 PPS arm (default ON; protected by OVP/OCP/WDT/4.40V/45C) */
static int chg_bq_adc_en = 1;       /* safe measurement-only continuous ADC */
static int chg_bq_adc_done = 0;

/* Telemetry */
static int chg_probe_done;
static int chg_owner_mask;
static int chg_state;               /* 0=ro 1=smb5 2=pd_neg 3=pps_ready 4=pps_ramp 5=pps_cc 6=fault */
static int chg_last_err;            /* 0=ok, 1=batt_v, 2=t_batt, 3=t_die, 4=flt, 5=int_low, 6=vbus, 7=ibus, 8=no_pps, 9=tx, 10=rej, 11=soc */
static int chg_last_wr_ok;
static int chg_wr_count;
static int chg_bq_present;
static int chg_bq_id = -1;
static int chg_bq_chg_en = -1;
static int chg_bq_flt_st = -1;
static int chg_bq_adc_ctl = -1;
static int chg_bq_vbus_mv = -1;
static int chg_bq_ibus_ma = -1;
static int chg_bq_vac_mv = -1;
static int chg_bq_vout_mv = -1;
static int chg_bq_vbat_mv = -1;
static int chg_bq_ibat_ma = -1;
static int chg_bq_tdie_c10 = -1;
static int chg_smb_icl_ma = -1;
static int chg_smb_icl_cfg_ma = -1;
static int chg_smb_fcc_ma = -1;
static int chg_smb_fv = -1;
static int chg_smb_apsd = -1;
static int chg_smb_chgr_st1 = -1;
static int chg_smb_pp_st = -1;
static int chg_typec_snk = -1;
static int chg_typec_sm = -1;
static int chg_west_gpio152 = -1;
static int chg_west_gpio157 = -1;
static int chg_target_icl_ma;
static int chg_target_fcc_ma;

/*
 * Instantaneous power in milliwatts for the HUD.
 * When the BQ25970 2:1 charge pump is actively charging, prefer its measured
 * USB input power (VBUS * IBUS) over the battery-side net fuel-gauge reading,
 * which reads low under high-voltage fast charging.
 */
int
hakios_battery_power_mw(int *out_mv, int *out_ma, int *out_charging)
{
	int mv = battery_voltage_mv;
	int ma = battery_current_ma;
	int chg = battery_charging;

	if (chg_bq_chg_en > 0 && chg_bq_vbus_mv >= 3000 && chg_bq_ibus_ma > 0) {
		mv = chg_bq_vbus_mv;
		ma = chg_bq_ibus_ma;
		chg = 1;
	}

	if (out_mv) *out_mv = mv;
	if (out_ma) *out_ma = ma;
	if (out_charging) *out_charging = chg;
	if (mv <= 0) return 0;
	return (int)(((int64_t)mv * (int64_t)ma) / 1000);
}

/* PD 3.0 state */
static int chg_pd_open;
static uint8_t chg_pd_msg_id;
static uint8_t chg_pd_spec_rev = 1u; /* matched to Source_Capabilities rev (1=PD2.0, 2=PD3.0) */
static int chg_pd_contract_logged;
static int chg_pd_req_9v;
static int chg_pd_in_9v;
static int chg_bq_por_logged;
static int chg_pd_pps_arm_ms;
static int chg_cp_fails;
static int chg_cp_session_disarm;
static int chg_ucp_bumps;
static int chg_pd_caps_cnt;
static int chg_pd_fixed_obj;
static int chg_pd_fixed_max_mv;
static int chg_pd_fixed_max_ma;
static int chg_pd_pps_obj;
static int chg_pd_pps_min_mv;
static int chg_pd_pps_max_mv;
static int chg_pd_pps_max_ma;
static int chg_pd_req_mv;
static int chg_pd_req_ma;
static int chg_pd_rx_cnt;
static int chg_pd_tx_cnt;
static int chg_pd_last_hdr;
static int chg_pd_accepted;
static int chg_pd_ps_rdy;
static int chg_pd_in_pps;
static uint64_t chg_pd_last_req_ms;
static uint64_t chg_last_log_ms;
static int chg_pd_en_rb;
static int chg_pd_rt;
static int chg_pd_retries;
static int chg_usb_qc_st;
static int chg_was_attached;
static int chg_pd_tx_st_mask;
static int chg_pd_latched;
static int chg_pd_hard_resets;
static int chg_pd_last_mode;
static int chg_ldoa2_voted;


#define CHG_SYSCTL_RW(name, var, desc) \
	SYSCTL_INT(_kern_hakios, OID_AUTO, name, CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN, &(var), 0, desc)
#define CHG_SYSCTL_RO(name, var, desc) \
	SYSCTL_INT(_kern_hakios, OID_AUTO, name, CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_KERN, &(var), 0, desc)

CHG_SYSCTL_RW(chg_mode, chg_mode, "0=ro, 1=SMB5 auto, 2=PD3.0 PPS (+BQ if armed)");
CHG_SYSCTL_RW(chg_max_ma, chg_max_ma, "max auto current cap in mA (500..3000)");
CHG_SYSCTL_RW(chg_icl_req_ma, chg_icl_req_ma, "manual SMB5 ICL in mA (0=auto)");
CHG_SYSCTL_RW(chg_fcc_req_ma, chg_fcc_req_ma, "manual SMB5 FCC in mA (0=auto)");
CHG_SYSCTL_RW(chg_pps_arm, chg_pps_arm, "safety arm for BQ25970 2:1 pump (0=off, 1=on)");
CHG_SYSCTL_RW(chg_bq_adc_en, chg_bq_adc_en, "1=enable BQ25970 continuous ADC");

CHG_SYSCTL_RO(chg_probe_done, chg_probe_done, "probe done");
CHG_SYSCTL_RO(chg_owner_mask, chg_owner_mask, "PM8150B owner mask");
CHG_SYSCTL_RO(chg_state, chg_state, "0=ro 1=smb5 2=pd_neg 3=pps_ready 4=pps_ramp 5=pps_cc 6=fault");
CHG_SYSCTL_RO(chg_last_err, chg_last_err, "last abort/fault code");
CHG_SYSCTL_RO(chg_log_lines, chg_log_lines, "RAM blackbox line count");
CHG_SYSCTL_RO(chg_last_wr_ok, chg_last_wr_ok, "last SPMI write ok");
CHG_SYSCTL_RO(chg_wr_count, chg_wr_count, "verified SPMI writes");
CHG_SYSCTL_RO(chg_target_icl_ma, chg_target_icl_ma, "target ICL mA");
CHG_SYSCTL_RO(chg_target_fcc_ma, chg_target_fcc_ma, "target FCC mA");
CHG_SYSCTL_RO(chg_bq_present, chg_bq_present, "BQ25970 present");
CHG_SYSCTL_RO(chg_bq_id, chg_bq_id, "BQ25970 id");
CHG_SYSCTL_RO(chg_bq_chg_en, chg_bq_chg_en, "BQ25970 CHG_EN");
CHG_SYSCTL_RO(chg_bq_flt_st, chg_bq_flt_st, "BQ25970 reg 0x10 fault");
CHG_SYSCTL_RO(chg_bq_adc_ctl, chg_bq_adc_ctl, "BQ25970 reg 14:15");
CHG_SYSCTL_RO(chg_bq_adc_done, chg_bq_adc_done, "BQ25970 ADC init result");
CHG_SYSCTL_RO(chg_bq_vbus_mv, chg_bq_vbus_mv, "BQ25970 VBUS mV");
CHG_SYSCTL_RO(chg_bq_ibus_ma, chg_bq_ibus_ma, "BQ25970 IBUS mA");
CHG_SYSCTL_RO(chg_bq_vac_mv, chg_bq_vac_mv, "BQ25970 VAC mV");
CHG_SYSCTL_RO(chg_bq_vout_mv, chg_bq_vout_mv, "BQ25970 VOUT mV");
CHG_SYSCTL_RO(chg_bq_vbat_mv, chg_bq_vbat_mv, "BQ25970 VBAT mV");
CHG_SYSCTL_RO(chg_bq_ibat_ma, chg_bq_ibat_ma, "BQ25970 IBAT mA");
CHG_SYSCTL_RO(chg_bq_tdie_c10, chg_bq_tdie_c10, "BQ25970 die temp 0.1C");
CHG_SYSCTL_RO(chg_smb_icl_ma, chg_smb_icl_ma, "SMB5 ICL_STATUS mA");
CHG_SYSCTL_RO(chg_smb_icl_cfg_ma, chg_smb_icl_cfg_ma, "SMB5 ICL_CFG mA");
CHG_SYSCTL_RO(chg_smb_fcc_ma, chg_smb_fcc_ma, "SMB5 FCC_CFG mA");
CHG_SYSCTL_RO(chg_smb_fv, chg_smb_fv, "SMB5 FV_CFG");
CHG_SYSCTL_RO(chg_smb_apsd, chg_smb_apsd, "SMB5 APSD result");
CHG_SYSCTL_RO(chg_smb_chgr_st1, chg_smb_chgr_st1, "SMB5 CHGR_ST1");
CHG_SYSCTL_RO(chg_smb_pp_st, chg_smb_pp_st, "SMB5 POWER_PATH_STATUS");
CHG_SYSCTL_RO(chg_typec_snk, chg_typec_snk, "TYPEC SNK status");
CHG_SYSCTL_RO(chg_typec_sm, chg_typec_sm, "TYPEC SM status");
CHG_SYSCTL_RO(chg_west_gpio152, chg_west_gpio152, "gpio152 vbus_dis");
CHG_SYSCTL_RO(chg_west_gpio157, chg_west_gpio157, "gpio157 bq_int");
CHG_SYSCTL_RO(chg_pd_caps_cnt, chg_pd_caps_cnt, "PD PDO count");
CHG_SYSCTL_RO(chg_pd_fixed_max_mv, chg_pd_fixed_max_mv, "PD fixed max mV");
CHG_SYSCTL_RO(chg_pd_fixed_max_ma, chg_pd_fixed_max_ma, "PD fixed max mA");
CHG_SYSCTL_RO(chg_pd_pps_min_mv, chg_pd_pps_min_mv, "PD PPS min mV");
CHG_SYSCTL_RO(chg_pd_pps_max_mv, chg_pd_pps_max_mv, "PD PPS max mV");
CHG_SYSCTL_RO(chg_pd_pps_max_ma, chg_pd_pps_max_ma, "PD PPS max mA");
CHG_SYSCTL_RO(chg_pd_req_mv, chg_pd_req_mv, "PD req mV");
CHG_SYSCTL_RO(chg_pd_req_ma, chg_pd_req_ma, "PD req mA");
CHG_SYSCTL_RO(chg_pd_rx_cnt, chg_pd_rx_cnt, "PD RX count");
CHG_SYSCTL_RO(chg_pd_tx_cnt, chg_pd_tx_cnt, "PD TX count");
CHG_SYSCTL_RO(chg_pd_last_hdr, chg_pd_last_hdr, "PD last hdr");
CHG_SYSCTL_RO(chg_pd_accepted, chg_pd_accepted, "PD accepted");
CHG_SYSCTL_RO(chg_pd_ps_rdy, chg_pd_ps_rdy, "PD PS_RDY");
CHG_SYSCTL_RO(chg_pd_en_rb, chg_pd_en_rb, "PDPHY EN_CONTROL readback");
CHG_SYSCTL_RO(chg_pd_rt, chg_pd_rt, "PDPHY INT_RT_STS");
CHG_SYSCTL_RO(chg_pd_retries, chg_pd_retries, "PDPHY GET_SRC_CAP retries");
CHG_SYSCTL_RO(chg_usb_qc_st, chg_usb_qc_st, "SMB5 QC_CHANGE_STATUS");
CHG_SYSCTL_RO(chg_pd_latched, chg_pd_latched, "PDPHY INT_LATCHED_STS mask");
CHG_SYSCTL_RO(chg_pd_hard_resets, chg_pd_hard_resets, "PDPHY VBUS drops");
CHG_SYSCTL_RW(chg_pd_req_9v, chg_pd_req_9v, "Request Fixed 9V/2A PDO (0=5V, 1=9V)");

static inline uint64_t chg_now_ms(void) {
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}
static inline uint32_t chg_pg_rd(vm_offset_t pg, uint32_t off) {
	return *(volatile uint32_t *)(pg + off);
}
static inline void chg_pg_wr(vm_offset_t pg, uint32_t off, uint32_t v) {
	*(volatile uint32_t *)(pg + off) = v;
}
static inline void chg_od(vm_offset_t pg, bool release) {
	if (release) {
		chg_pg_wr(pg, 0x00, 3u);
		(void)chg_pg_rd(pg, 0x00);
	} else {
		chg_pg_wr(pg, 0x04, 0u);
		chg_pg_wr(pg, 0x00, (1u << 9));
		(void)chg_pg_rd(pg, 0x00);
	}
}
static inline bool chg_in(vm_offset_t pg) { return (chg_pg_rd(pg, 0x04) & 1u) != 0; }
static inline void chg_dly(void) { delay(LMI_CHG_I2C_HALF_US); }

static bool chg_i2c_start(void) {
	chg_od(chg_sda_pg, true); chg_od(chg_scl_pg, true); chg_dly();
	if (!chg_in(chg_sda_pg) || !chg_in(chg_scl_pg)) return false;
	chg_od(chg_sda_pg, false); chg_dly(); chg_od(chg_scl_pg, false); chg_dly();
	return true;
}
static void chg_i2c_stop(void) {
	chg_od(chg_sda_pg, false); chg_dly(); chg_od(chg_scl_pg, true); chg_dly();
	chg_od(chg_sda_pg, true); chg_dly();
}
static bool chg_i2c_tx(uint8_t b) {
	bool ack;
	for (int i = 7; i >= 0; i--) {
		chg_od(chg_sda_pg, ((b >> i) & 1u) != 0); chg_dly();
		chg_od(chg_scl_pg, true); chg_dly(); chg_od(chg_scl_pg, false); chg_dly();
	}
	chg_od(chg_sda_pg, true); chg_dly(); chg_od(chg_scl_pg, true); chg_dly();
	ack = !chg_in(chg_sda_pg);
	chg_od(chg_scl_pg, false); chg_dly();
	return ack;
}
static uint8_t chg_i2c_rx(bool more) {
	uint8_t v = 0;
	chg_od(chg_sda_pg, true);
	for (int i = 7; i >= 0; i--) {
		chg_dly(); chg_od(chg_scl_pg, true); chg_dly();
		if (chg_in(chg_sda_pg)) v |= (uint8_t)(1u << i);
		chg_od(chg_scl_pg, false);
	}
	chg_od(chg_sda_pg, !more); chg_dly();
	chg_od(chg_scl_pg, true); chg_dly(); chg_od(chg_scl_pg, false); chg_dly();
	chg_od(chg_sda_pg, true);
	return v;
}

static bool chg_bq_read_regs(uint8_t start_reg, uint8_t *out, uint32_t len) {
	bool ok = false;
	uint32_t sda_cfg, sda_io, scl_cfg, scl_io;
	if (!chg_sda_pg || !chg_scl_pg) return false;
	sda_cfg = chg_pg_rd(chg_sda_pg, 0x00); sda_io = chg_pg_rd(chg_sda_pg, 0x04);
	scl_cfg = chg_pg_rd(chg_scl_pg, 0x00); scl_io = chg_pg_rd(chg_scl_pg, 0x04);
	if (!chg_i2c_start()) goto done;
	if (!chg_i2c_tx((uint8_t)(LMI_CHG_BQ_ADDR << 1)) || !chg_i2c_tx(start_reg)) goto done;
	if (!chg_i2c_start()) goto done;
	if (!chg_i2c_tx((uint8_t)((LMI_CHG_BQ_ADDR << 1) | 1u))) goto done;
	for (uint32_t i = 0; i < len; i++) out[i] = chg_i2c_rx(i + 1u < len);
	ok = true;
done:
	chg_i2c_stop();
	chg_pg_wr(chg_sda_pg, 0x04, sda_io); chg_pg_wr(chg_sda_pg, 0x00, sda_cfg);
	chg_pg_wr(chg_scl_pg, 0x04, scl_io); chg_pg_wr(chg_scl_pg, 0x00, scl_cfg);
	return ok;
}

static bool chg_bq_write_reg(uint8_t reg, uint8_t val) {
	bool ok = false;
	uint32_t sda_cfg, sda_io, scl_cfg, scl_io;
	if (!chg_sda_pg || !chg_scl_pg) return false;
	sda_cfg = chg_pg_rd(chg_sda_pg, 0x00); sda_io = chg_pg_rd(chg_sda_pg, 0x04);
	scl_cfg = chg_pg_rd(chg_scl_pg, 0x00); scl_io = chg_pg_rd(chg_scl_pg, 0x04);
	if (!chg_i2c_start()) goto done;
	if (!chg_i2c_tx((uint8_t)(LMI_CHG_BQ_ADDR << 1)) || !chg_i2c_tx(reg) || !chg_i2c_tx(val)) goto done;
	ok = true;
done:
	chg_i2c_stop();
	chg_pg_wr(chg_sda_pg, 0x04, sda_io); chg_pg_wr(chg_sda_pg, 0x00, sda_cfg);
	chg_pg_wr(chg_scl_pg, 0x04, scl_io); chg_pg_wr(chg_scl_pg, 0x00, scl_cfg);
	return ok;
}

static uint16_t chg_find_ppid_owner(uint32_t channels, uint16_t ppid, uint32_t *out_owner) {
	uint16_t best = 0xffff;
	uint32_t best_owner = 0xff;
	for (uint32_t n = 0; n < channels && n < 512; n++) {
		uint32_t map = *(volatile uint32_t *)(batt_core + BATT_ARB_CHANNEL(n));
		if (map == 0 || ((map >> 8) & 0xfff) != ppid) continue;
		uint32_t owner = *(volatile uint32_t *)(batt_cnfg + BATT_ARB_OWNER(n)) & 7u;
		if (best == 0xffff || owner == BATT_ARB_SYSTEM) { best = (uint16_t)n; best_owner = owner; }
	}
	if (out_owner) *out_owner = best_owner;
	return best;
}

static bool chg_spmi_read_bulk(int idx, uint8_t reg, uint8_t *out, uint32_t len) {
	uint32_t off = 0;
	if (idx < 0 || idx >= 8 || chg_ch[idx] == 0xffff) return false;
	while (off < len) {
		uint32_t n = len - off;
		if (n > 8u) n = 8u; /* SPMI arbiter DATA0+DATA1 holds at most 8 bytes! */
		if (batt_spmi_read_ch(chg_ch[idx], (uint8_t)(reg + off), out + off, n) != NULL) {
			return false;
		}
		off += n;
	}
	return true;
}

static int chg_rd1(int idx, uint8_t reg) {
	uint8_t v = 0;
	if (idx < 0 || idx >= 8 || chg_ch[idx] == 0xffff) return -1;
	if (batt_spmi_read_ch(chg_ch[idx], reg, &v, 1) != NULL) return -1;
	return (int)v;
}

static bool chg_wr1(int idx, uint8_t reg, uint8_t val) {
	vm_offset_t wch;
	uint64_t start, now, interval;
	uint32_t status = 0;
	if (idx < 0 || idx >= 8 || !(chg_wr_ok & (1u << idx)) || chg_wr[idx] == 0) {
		chg_last_wr_ok = 0; return false;
	}
	wch = chg_wr[idx];
	nanoseconds_to_absolutetime(2000ULL * NSEC_PER_USEC, &interval);
	hakios_spmi_lock();
	*(volatile uint32_t *)(wch + 0x10) = val;
	*(volatile uint32_t *)(wch + 0x00) = LMI_CHG_CMD_WRITE | ((uint32_t)reg << 4);
	start = mach_absolute_time();
	do { status = *(volatile uint32_t *)(wch + 0x08); now = mach_absolute_time(); }
	while (!(status & BATT_STATUS_DONE) && now - start < interval);
	hakios_spmi_unlock();
	bool ok = (status & BATT_STATUS_DONE) && ((status & 0xeu) == 0);
	chg_last_wr_ok = ok ? 1 : 0;
	if (ok) chg_wr_count++;
	return ok;
}

static bool chg_rmw1(int idx, uint8_t reg, uint8_t mask, uint8_t val) {
	int cur = chg_rd1(idx, reg);
	if (cur < 0) return false;
	uint8_t next = (uint8_t)(((uint8_t)cur & ~mask) | (val & mask));
	if (next == (uint8_t)cur) return true;
	return chg_wr1(idx, reg, next);
}

static int chg_bq_s15(uint8_t hi, uint8_t lo) {
	return (int)(int16_t)(((uint16_t)hi << 8) | (uint16_t)lo);
}

static void chg_bq_poll(void) {
	uint8_t regs[0x28];
	bzero(regs, sizeof(regs));
	if (!chg_bq_read_regs(0x0b, &regs[0x0b], 0x1d)) return;
	chg_bq_present = 1;
	chg_bq_id = (int)regs[0x13];
	chg_bq_chg_en = (int)((regs[0x0c] >> 7) & 1u);
	chg_bq_flt_st = (int)(regs[0x0e] | regs[0x10] | regs[0x11]);
	chg_bq_adc_ctl = ((int)regs[0x14] << 8) | (int)regs[0x15];
	chg_bq_ibus_ma = chg_bq_s15(regs[0x16], regs[0x17]);
	chg_bq_vbus_mv = chg_bq_s15(regs[0x18], regs[0x19]);
	chg_bq_vac_mv  = chg_bq_s15(regs[0x1a], regs[0x1b]);
	chg_bq_vout_mv = chg_bq_s15(regs[0x1c], regs[0x1d]);
	chg_bq_vbat_mv = chg_bq_s15(regs[0x1e], regs[0x1f]);
	chg_bq_ibat_ma = chg_bq_s15(regs[0x20], regs[0x21]);
	chg_bq_tdie_c10 = chg_bq_s15(regs[0x26], regs[0x27]) * 5;
	if (chg_int_pg) chg_west_gpio157 = (int)chg_pg_rd(chg_int_pg, 0x04);
	if (chg_vbus_pg) chg_west_gpio152 = (int)chg_pg_rd(chg_vbus_pg, 0x04);
}

/* Official j11sun_4700mah JEITA cap (clamped strictly <= 3000 mA bus / <= 3500 mA SMB5 FCC) */
static void chg_bq_dump_stat(const char *tag) {
	uint8_t r[0x0c];
	bzero(r, sizeof(r));
	if (chg_bq_read_regs(0x08, r, sizeof(r))) {
		chg_logf("BQSTAT %s 08=%02x 09=%02x 0a=%02x 0b=%02x 0c=%02x 0d=%02x 0e=%02x 0f=%02x 10=%02x 11=%02x 12=%02x 13=%02x g157=%d vb=%d vac=%d vo=%d ba=%d ib=%d ia=%d",
		    tag ? tag : "",
		    r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11],
		    chg_west_gpio157, chg_bq_vbus_mv, chg_bq_vac_mv, chg_bq_vout_mv,
		    chg_bq_vbat_mv, chg_bq_ibus_ma, chg_bq_ibat_ma);
	}
}

static int chg_jeita_cap_ma(int temp_c) {
	if (temp_c <= 0 || temp_c >= 58) return 0;
	if (temp_c <= 5)  return 900;
	if (temp_c <= 10) return 2300;
	if (temp_c <= 15) return 3000;
	if (temp_c >= 45) return 1200;
	return 3000;
}

static void chg_pd_clear_tx_ctl(void) {
	/* Per mainline qcom_pmic_typec_pdphy.c:163-170: write 0 then read back to latch */
	(void)chg_wr1(7, PD_TX_CONTROL, 0x00u);
	(void)chg_rd1(7, PD_TX_CONTROL);
}

static uint8_t chg_pd_drain_rx(void);

static bool chg_pd_tx_msg(uint8_t msg_type, const uint32_t *objs, uint8_t ndo) {
	uint8_t rev = (chg_pd_spec_rev == 2u) ? 2u : 1u;
	uint8_t retry = (rev == 2u) ? 2u : 3u; /* PD3.0=2, PD2.0=3 per qcom_pmic_typec_pdphy.c */
	uint16_t hdr = (uint16_t)((msg_type & 0x1fu) |
	                          (((uint16_t)rev) << 6) |
	                          (((uint16_t)(chg_pd_msg_id & 7u)) << 9) |
	                          (((uint16_t)(ndo & 7u)) << 12));
	uint8_t total_len = (uint8_t)(2u + ndo * 4u);
	uint8_t txbuf[32];
	uint8_t rbbuf[32];
	if (!(chg_wr_ok & (1u << 7))) return false;

	int rack_pre = chg_rd1(7, PD_RX_ACK);
	if (rack_pre != 0) {
		chg_logf("PD TX skip/warn: rack_pre=%#x", rack_pre);
		if (rack_pre > 0) return false;
	}

	txbuf[0] = (uint8_t)(hdr & 0xffu);
	txbuf[1] = (uint8_t)(hdr >> 8);
	for (uint8_t i = 0; i < ndo; i++) {
		uint32_t o = objs[i];
		txbuf[2u + i * 4u + 0u] = (uint8_t)(o & 0xffu);
		txbuf[2u + i * 4u + 1u] = (uint8_t)((o >> 8) & 0xffu);
		txbuf[2u + i * 4u + 2u] = (uint8_t)((o >> 16) & 0xffu);
		txbuf[2u + i * 4u + 3u] = (uint8_t)((o >> 24) & 0xffu);
	}

	chg_pd_clear_tx_ctl();
	for (uint8_t k = 0; k < 2u; k++) {
		if (!chg_wr1(7, (uint8_t)(PD_TX_BUF_HDR + k), txbuf[k])) return false;
	}
	for (uint8_t k = 0; k < (uint8_t)(ndo * 4u); k++) {
		if (!chg_wr1(7, (uint8_t)(PD_TX_BUF_DATA + k), txbuf[2u + k])) return false;
	}
	if (!chg_wr1(7, PD_TX_SIZE, (uint8_t)(total_len - 1u))) return false;

	/* Verify TX buffer bytes actually landed in PDPHY SRAM */
	bzero(rbbuf, sizeof(rbbuf));
	if (chg_spmi_read_bulk(7, PD_TX_BUF_HDR, rbbuf, total_len)) {
		bool match = true;
		for (uint8_t k = 0; k < total_len; k++) {
			if (rbbuf[k] != txbuf[k]) { match = false; break; }
		}
		if (!match || chg_pd_tx_cnt < 4) {
			char hx[64]; int hp = 0;
			for (uint8_t k = 0; k < total_len && k < 12 && hp < 58; k++)
				hp += snprintf(hx + hp, sizeof(hx) - (size_t)hp, "%02x ", rbbuf[k]);
			hx[hp] = '\0';
			chg_logf("PD TX RB(%u) ok=%d sz=%d cfg=%#x hdr=%#06x: %s",
			    total_len, (int)match, chg_rd1(7, PD_TX_SIZE),
			    chg_rd1(7, PD_MSG_CONFIG), hdr, hx);
		}
	}

	chg_pd_clear_tx_ctl();
	uint8_t tx_val = (uint8_t)((retry << 5) | 1u); /* FRAME_TYPE=0 (SOP), SEND_MSG=1 */
	if (!chg_wr1(7, PD_TX_CONTROL, tx_val)) return false;

	chg_pd_msg_id = (uint8_t)((chg_pd_msg_id + 1u) & 7u);
	chg_pd_tx_cnt++;
	chg_pd_last_req_ms = chg_now_ms();

	/* Brief readback to see TX_CONTROL / INT_STS / RX_ACK right after firing */
	int t_done = -1, ctl = 0, lat = 0, rt = 0, rack = 0;
	for (int t = 0; t < 20; t++) {
		delay_for_interval(1, NSEC_PER_MSEC);
		ctl = chg_rd1(7, PD_TX_CONTROL);
		lat = chg_rd1(7, PD_INT_LATCHED_STS);
		rt = chg_rd1(7, PD_INT_RT_STS);
		rack = chg_rd1(7, PD_RX_ACK);
		if (lat > 0) chg_pd_tx_st_mask |= lat;
		if (rt > 0) chg_pd_tx_st_mask |= rt;
		if ((ctl >= 0 && (ctl & 1) == 0) || (lat > 0 && (lat & 0x34)) || (rack > 0 && (rack & 1))) {
			t_done = t + 1;
			break;
		}
	}
	chg_logf("PD TX END t=%d ctl=%#x lat=%#x rt=%#x rack=%#x vb=%d",
	    t_done, ctl, lat, rt, rack, chg_bq_vbus_mv);
	return true;
}

static void chg_pd_wait_reply(int max_ms) {
	int iters = max_ms / 2;
	if (iters < 1) iters = 1;
	for (int wi = 0; wi < iters; wi++) {
		delay_for_interval(2, NSEC_PER_MSEC);
		(void)chg_pd_drain_rx();
		if (chg_pd_ps_rdy || chg_pd_accepted < 0) break;
	}
}

static bool chg_pd_req_pps(int mv, int ma) {
	if (chg_pd_pps_obj < 1 || chg_pd_pps_obj > 7) return false;
	int lo = chg_pd_pps_min_mv > LMI_PPS_MIN_MV ? chg_pd_pps_min_mv : LMI_PPS_MIN_MV;
	int hi = chg_pd_pps_max_mv < LMI_PPS_MAX_MV ? chg_pd_pps_max_mv : LMI_PPS_MAX_MV;
	if (hi < lo) return false;
	if (mv < lo) mv = lo;
	if (mv > hi) mv = hi;
	mv = (mv / 20) * 20;
	int max_i = chg_pd_pps_max_ma < LMI_PPS_MAX_MA ? chg_pd_pps_max_ma : LMI_PPS_MAX_MA;
	if (ma < 1000) ma = 1000;
	if (ma > max_i) ma = max_i;
	ma = (ma / 50) * 50;
	/* USB PD 3.0 PPS RDO: obj_pos[31:28], NoUSBSuspend[24], V(20mV)[19:9], I(50mA)[6:0] */
	uint32_t rdo = (((uint32_t)chg_pd_pps_obj & 0x7u) << 28) |
	               (1u << 24) |
	               (((uint32_t)(mv / 20) & 0x7ffu) << 9) |
	               ((uint32_t)(ma / 50) & 0x7fu);
	chg_pd_req_mv = mv;
	chg_pd_req_ma = ma;
	chg_logf("PD TX PPS req obj=%d %dmV %dmA rdo=%#x", chg_pd_pps_obj, mv, ma, rdo);
	return chg_pd_tx_msg(PD_DATA_REQUEST, &rdo, 1u);
}

static bool chg_pd_req_fixed(int obj_pos, int mv, int ma) {
	if (obj_pos < 1 || obj_pos > 7) return false;
	if (ma > 3000) ma = 3000;
	if (mv > 12000) return false;
	/* Fixed RDO: obj_pos[31:28], NoUSBSuspend[24], opI(10mA)[19:10], maxI(10mA)[9:0] */
	uint32_t iu = (uint32_t)(ma / 10) & 0x3ffu;
	uint32_t rdo = (((uint32_t)obj_pos & 0x7u) << 28) | (1u << 24) | (iu << 10) | iu;
	chg_pd_req_mv = mv;
	chg_pd_req_ma = ma;
	chg_logf("PD TX FIX req obj=%d %dmV %dmA rdo=%#x", obj_pos, mv, ma, rdo);
	return chg_pd_tx_msg(PD_DATA_REQUEST, &rdo, 1u);
}

static void chg_cp_stop(int err_code, const char *reason) {
	if (err_code != 0 && chg_bq_present) {
		chg_bq_dump_stat(reason ? reason : "stop");
	}
	if (chg_bq_present && (chg_bq_chg_en > 0 || chg_pd_in_pps)) {
		(void)chg_bq_write_reg(0x0c, 0x06u); /* CHG_EN=0, standalone, TDIE HW prot ON */
		(void)chg_bq_write_reg(0x0b, 0x44u); /* WDT off when standby */
		chg_bq_chg_en = 0;
	}
	(void)chg_wr1(0, SMB_CHGR_PAUSE_CMD, 0x00u);
	(void)chg_wr1(0, SMB_CHGR_EN_CMD, 0x01u); /* re-enable SMB5 */
	if (chg_pd_in_pps && chg_pd_caps_cnt >= 1) {
		chg_pd_accepted = 0; chg_pd_ps_rdy = 0; chg_pd_contract_logged = 0;
		if (chg_pd_req_fixed(1, 5000, 1500)) chg_pd_wait_reply(200);
	}
	chg_pd_in_pps = 0;
	chg_pd_in_9v = 0;
	if (err_code != 0) {
		chg_last_err = err_code;
		chg_state = 6;
		chg_cp_fails++;
		chg_logf("CP STOP err=%d fail#%d (%s)", err_code, chg_cp_fails, reason ? reason : "");
		if (chg_cp_fails >= 3) {
			chg_cp_session_disarm = 1;
			chg_logf("CP SESSION-DISARM after %d fails (re-plug to retry)", chg_cp_fails);
		}
	}
}

static uint8_t chg_pd_parse_rx(const uint8_t *buf, uint8_t len) {
	if (len < 2) return 0xffu;
	uint16_t hdr = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
	uint8_t msg_type = (uint8_t)(hdr & 0x1fu);
	uint8_t dr = (uint8_t)((hdr >> 5) & 1u);
	uint8_t rev = (uint8_t)((hdr >> 6) & 3u);
	uint8_t pr = (uint8_t)((hdr >> 8) & 1u);
	uint8_t mid = (uint8_t)((hdr >> 9) & 7u);
	uint8_t ndo = (uint8_t)((hdr >> 12) & 0x7u);
	chg_pd_last_hdr = (int)hdr;
	chg_logf("PD RX hdr=%#06x type=%u ndo=%u rev=%u id=%u pr=%u dr=%u len=%u",
	    hdr, msg_type, ndo, rev, mid, pr, dr, len);

	if (ndo == 0) {
		if (msg_type == PD_CTRL_ACCEPT) {
			chg_pd_accepted = 1;
			chg_logf("PD <-- ACCEPT!");
		} else if (msg_type == PD_CTRL_PS_RDY) {
			chg_pd_ps_rdy = 1;
			chg_logf("PD <-- PS_RDY!");
		} else if (msg_type == PD_CTRL_REJECT) {
			chg_pd_accepted = -1;
			chg_last_err = 10;
			chg_logf("PD <-- REJECT!");
		} else if (msg_type == PD_CTRL_SOFT_RESET) {
			chg_pd_msg_id = 0;
	chg_pd_spec_rev = 1u;
	chg_pd_contract_logged = 0;
			chg_logf("PD <-- SOFT_RESET");
		} else if (msg_type == PD_CTRL_GET_SINK_CAP) {
			chg_logf("PD <-- GET_SINK_CAP");
		}
		return msg_type;
	}
	if (msg_type != PD_DATA_SRC_CAP || (uint32_t)(2 + ndo * 4) > len) return msg_type;

	/* Match hardware GoodCRC & TX header spec rev to Source's advertised rev */
	if (rev == 1u || rev == 2u) {
		if (chg_pd_spec_rev != rev) {
			chg_pd_spec_rev = rev;
			(void)chg_wr1(7, PD_MSG_CONFIG, rev); /* DR=UFP(0), PR=Sink(0), SPEC_REV=rev */
			chg_logf("PD MSG_CONFIG -> %#x (rev=%u)", chg_rd1(7, PD_MSG_CONFIG), rev);
		}
	}

	int fobj = 0, fmax_mv = 0, fmax_ma = 0;
	int pobj = 0, pmin_mv = 0, pmax_mv = 0, pmax_ma = 0;
	for (uint8_t i = 0; i < ndo; i++) {
		const uint8_t *p = &buf[2 + i * 4];
		uint32_t pdo = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
		uint32_t type = (pdo >> 30) & 3u;
		if (type == 0u) {
			int mv = (int)(((pdo >> 10) & 0x3ffu) * 50u);
			int ma = (int)((pdo & 0x3ffu) * 10u);
			chg_logf("  PDO[%u] FIX %dmV %dmA (%#x)", i + 1, mv, ma, pdo);
			if (mv <= 12000 && mv > fmax_mv) { fobj = i + 1; fmax_mv = mv; fmax_ma = ma; }
		} else if (type == 3u && ((pdo >> 28) & 3u) == 0u) {
			int min_mv = (int)(((pdo >> 8) & 0xffu) * 100u);
			int max_mv = (int)(((pdo >> 17) & 0xffu) * 100u);
			int ma = (int)((pdo & 0x7fu) * 50u);
			chg_logf("  PDO[%u] PPS %d..%dmV %dmA (%#x)", i + 1, min_mv, max_mv, ma, pdo);
			if (max_mv >= 9000 && max_mv <= 12000 && ma >= 2000) {
				if (max_mv > pmax_mv || (max_mv == pmax_mv && ma > pmax_ma)) {
					pobj = i + 1; pmin_mv = min_mv; pmax_mv = max_mv; pmax_ma = ma;
				}
			}
		} else {
			chg_logf("  PDO[%u] OTHER type=%u (%#x)", i + 1, type, pdo);
		}
	}
	chg_pd_caps_cnt = (int)ndo;
	chg_pd_fixed_obj = fobj; chg_pd_fixed_max_mv = fmax_mv; chg_pd_fixed_max_ma = fmax_ma;
	chg_pd_pps_obj = pobj; chg_pd_pps_min_mv = pmin_mv; chg_pd_pps_max_mv = pmax_mv; chg_pd_pps_max_ma = pmax_ma;
	chg_pd_accepted = 0; chg_pd_ps_rdy = 0; chg_pd_contract_logged = 0;
	return msg_type;
}

static uint8_t chg_pd_drain_rx(void) {
	uint8_t got_type = 0xffu;
	int rack = chg_rd1(7, PD_RX_ACK);
	int lat = chg_rd1(7, PD_INT_LATCHED_STS);
	int rt = chg_rd1(7, PD_INT_RT_STS);
	chg_pd_rt = rt;
	if (lat > 0) {
		chg_pd_latched |= lat;
		chg_pd_tx_st_mask |= lat;
	}
	if (rt > 0) chg_pd_tx_st_mask |= rt;

	bool has_rx = (rack > 0 && (rack & 1)) || (lat > 0 && (lat & (1 << 3))) || (rt > 0 && (rt & (1 << 3)));
	if (has_rx) {
		int sz = chg_rd1(7, PD_RX_SIZE);
		int rx_st = chg_rd1(7, PD_RX_STATUS);
		chg_logf("PDPHY RX rack=%#x lat=%#x rt=%#x sz=%d st=%#x%s", rack, lat, rt, sz, rx_st, (sz == 0) ? " (SIG/HR?)" : "");
		if (sz >= 1 && sz <= 31) {
			uint8_t buf[32];
			int len = sz + 1;
			if (len > 32) len = 32;
			bzero(buf, sizeof(buf));
			if (chg_spmi_read_bulk(7, PD_RX_BUF, buf, (uint32_t)len)) {
				chg_pd_rx_cnt++;
				{
					char hx[100]; int hp = 0;
					for (int hi = 0; hi < len && hi < 24 && hp < 94; hi++)
						hp += snprintf(hx + hp, sizeof(hx) - (size_t)hp, "%02x ", buf[hi]);
					hx[hp] = '\0';
					chg_logf("PD RAW(%d): %s", len, hx);
				}
				/* Release RX buffer ownership to HW ONCE, before any TX */
				(void)chg_wr1(7, PD_RX_ACK, 0x00u);
				delay_for_interval(1, NSEC_PER_MSEC);
				got_type = chg_pd_parse_rx(buf, (uint8_t)len);

				uint16_t hdr = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
				uint8_t ndo = (uint8_t)((hdr >> 12) & 0x7u);
				if (got_type == PD_DATA_SRC_CAP && ndo >= 1 && chg_pd_caps_cnt > 0 && !chg_pd_in_pps) {
					uint32_t pdo1 = (uint32_t)buf[2] | ((uint32_t)buf[3] << 8) |
					                ((uint32_t)buf[4] << 16) | ((uint32_t)buf[5] << 24);
					int p1_ma = (int)((pdo1 & 0x3ffu) * 10u);
					int f_ma = p1_ma < 1500 ? p1_ma : 1500; /* safe 5V/1.5A handshake first */
					if (f_ma < 500) f_ma = 500;
					(void)chg_pd_req_fixed(1, 5000, f_ma);
				} else if (got_type == PD_CTRL_SOFT_RESET && ndo == 0) {
					(void)chg_pd_tx_msg(PD_CTRL_ACCEPT, NULL, 0u);
				}
			} else {
				(void)chg_wr1(7, PD_RX_ACK, 0x00u);
			}
		} else {
			(void)chg_wr1(7, PD_RX_ACK, 0x00u);
		}
	}
	if (lat > 0 && (lat & 0x77)) {
		chg_logf("PDPHY EVT lat=%#x rt=%#x rack=%#x tx_ctl=%#x", lat, rt, rack, chg_rd1(7, PD_TX_CONTROL));
	}
	if (lat > 0) {
		(void)chg_wr1(7, PD_INT_LATCHED_CLR, (uint8_t)lat);
	}
	return got_type;
}

static void chg_pd_reset_state(const char *why) {
	if (chg_pd_open) {
		(void)chg_wr1(7, PD_TX_CONTROL, 0x00u);
		(void)chg_wr1(7, PD_FRAME_FILTER, 0x00u);
		(void)chg_wr1(7, PD_EN_CONTROL, 0x00u);
		chg_logf("PDPHY reset (%s) lat_mask=%#x hr=%d", why ? why : "", chg_pd_latched, chg_pd_hard_resets);
	}
	chg_pd_open = 0;
	chg_pd_en_rb = 0;
	chg_pd_msg_id = 0;
	chg_pd_caps_cnt = 0;
	chg_pd_fixed_obj = 0;
	chg_pd_fixed_max_mv = 0;
	chg_pd_fixed_max_ma = 0;
	chg_pd_pps_obj = 0;
	chg_pd_pps_min_mv = 0;
	chg_pd_pps_max_mv = 0;
	chg_pd_pps_max_ma = 0;
	chg_pd_accepted = 0;
	chg_pd_ps_rdy = 0;
	chg_pd_in_pps = 0;
	chg_pd_in_9v = 0;
	chg_cp_fails = 0;
	chg_cp_session_disarm = 0;
	chg_ucp_bumps = 0;
	chg_pd_retries = 0;
	chg_pd_tx_st_mask = 0;
	chg_pd_latched = 0;
	chg_pd_last_req_ms = 0;
}

static void chg_pd_and_cp_step(void) {
	static int last_arm = 0;
	if (chg_pps_arm && !last_arm) { chg_cp_fails = 0; chg_cp_session_disarm = 0; chg_ucp_bumps = 0; }
	last_arm = chg_pps_arm;
	if (chg_mode >= 2 && chg_pd_last_mode < 2) {
		chg_pd_hard_resets = 0;
		chg_cp_fails = 0;
		chg_last_err = 0;
	}
	chg_pd_last_mode = chg_mode;

	bool attached = (battery_charger_present != 0 && chg_bq_vbus_mv >= 3800);
	if (!attached || chg_mode < 2) {
		bool was_open = (chg_pd_open != 0);
		if (chg_pd_in_pps || chg_bq_chg_en > 0) chg_cp_stop(0, !attached ? "unplug" : "mode<2");
		if (was_open || chg_was_attached) {
			chg_pd_reset_state(!attached ? "unplug" : "mode<2");
		}
		if (!attached && was_open && chg_mode >= 2) {
			chg_pd_hard_resets++;
			if (chg_pd_hard_resets >= 4) {
				chg_mode = 1;
				chg_pd_last_mode = 1;
				chg_last_err = 12;
				chg_state = 1;
				chg_logf("PDPHY auto-fallback -> SMB5 (%d drops)", chg_pd_hard_resets);
			}
		}
		chg_was_attached = attached ? 1 : 0;
		return;
	}
	if (!(chg_wr_ok & (1u << 7))) return;
	chg_was_attached = 1;

	/* Step 1: power vdd_pdphy (pm8150_l2 = ldoa2, 3072mV) once via RPMh (matches qpnp-pdphy.c!) */
	if (!chg_ldoa2_voted) {
		static const struct chg_rpmh_rail pd_rail[] = { { "ldoa2", 3072u } };
		int rrc = umi_rpmh_vote_table(pd_rail, 1u);
		chg_ldoa2_voted = 1;
		chg_logf("PDPHY ldoa2 3072mV vote rc=%d", rrc);
		delay_for_interval(5, NSEC_PER_MSEC);
	}

	/* Step 2: exact qpnp-pdphy.c open sequence (ZERO INT_EN_SET=0xff writes!) */
	if (!chg_pd_open) {
		(void)chg_wr1(7, PD_MSG_CONFIG, 0x01u);   /* PD 2.0 initially per qpnp-pdphy.c:383, Sink/UFP */
		(void)chg_wr1(7, PD_EN_CONTROL, 0x00u);
		delay_for_interval(2, NSEC_PER_MSEC);
		(void)chg_wr1(7, PD_EN_CONTROL, 0x01u);
		(void)chg_wr1(7, PD_FRAME_FILTER, 0x21u); /* HARD_RESET | SOP */
		(void)chg_wr1(7, PD_RX_ACK, 0x00u);
		chg_pd_en_rb = chg_rd1(7, PD_EN_CONTROL);
		chg_pd_rt = chg_rd1(7, PD_INT_RT_STS);
		chg_pd_open = 1;
		chg_state = 2;
		chg_pd_last_req_ms = chg_now_ms();
		chg_logf("PDPHY open(safe) en=%d cfg=%#x ff=%#x rack=%#x lat=%#x rt=%#x en_set=%#x st=%#x/%#x/%#x tc=%#x ap=%#x",
		    chg_pd_en_rb, chg_rd1(7, PD_MSG_CONFIG), chg_rd1(7, PD_FRAME_FILTER),
		    chg_rd1(7, PD_RX_ACK), chg_rd1(7, PD_INT_LATCHED_STS), chg_pd_rt,
		    chg_rd1(7, PD_INT_EN_SET), chg_rd1(7, PD_INT_SET_TYPE),
		    chg_rd1(7, PD_INT_POL_HIGH), chg_rd1(7, PD_INT_POL_LOW),
		    chg_typec_snk, chg_smb_apsd);

		for (int i = 0; i < 200; i++) {
			delay_for_interval(2, NSEC_PER_MSEC);
			if (chg_pd_drain_rx() == PD_DATA_SRC_CAP) break;
		}
		if (chg_pd_caps_cnt > 0) {
			for (int i = 0; i < 150; i++) {
				delay_for_interval(2, NSEC_PER_MSEC);
				(void)chg_pd_drain_rx();
				if (chg_pd_ps_rdy || chg_pd_accepted < 0) break;
			}
		}
	}

	chg_pd_drain_rx();

	uint64_t now = chg_now_ms();
	if (chg_pd_caps_cnt == 0 && chg_pd_retries < 2 &&
	    (now - chg_pd_last_req_ms >= 1500)) {
		if (chg_rd1(7, PD_RX_ACK) == 0) {
			chg_pd_retries++;
			bool tok = chg_pd_tx_msg(PD_CTRL_GET_SRC_CAP, NULL, 0u);
			chg_logf("PD TX GET_SRC_CAP #%d tok=%d tx_ctl=%#x lat=%#x rt=%#x rack=%#x",
			    chg_pd_retries, (int)tok, chg_rd1(7, PD_TX_CONTROL),
			    chg_rd1(7, PD_INT_LATCHED_STS), chg_rd1(7, PD_INT_RT_STS),
			    chg_rd1(7, PD_RX_ACK));
			for (int i = 0; i < 150; i++) {
				delay_for_interval(2, NSEC_PER_MSEC);
				if (chg_pd_drain_rx() == PD_DATA_SRC_CAP) break;
			}
			if (chg_pd_caps_cnt > 0) {
				for (int i = 0; i < 150; i++) {
					delay_for_interval(2, NSEC_PER_MSEC);
					(void)chg_pd_drain_rx();
					if (chg_pd_ps_rdy || chg_pd_accepted < 0) break;
				}
			}
		}
	}

	bool has_pps = (chg_pd_pps_obj >= 1 && chg_pd_pps_max_mv >= 9000 && chg_pd_pps_max_ma >= 2000);
	if (!has_pps) {
		chg_state = 2;
		return;
	}
	chg_pd_hard_resets = 0;
	if (chg_pd_accepted == 1 && chg_pd_ps_rdy == 1 && !chg_pd_contract_logged) {
		chg_pd_contract_logged = 1;
		chg_logf("PD CONTRACT OK! %dmV/%dmA rev=%u vb=%dmV", chg_pd_req_mv, chg_pd_req_ma, chg_pd_spec_rev, chg_bq_vbus_mv);
	}

	/* Optional Fixed 9V/2A test on built-in PM8150B SMB5 (when PPS charge pump disarmed) */
	if (!chg_pps_arm || chg_cp_session_disarm) {
		if (chg_pd_in_pps || chg_bq_chg_en > 0) chg_cp_stop(0, "disarmed");
		int want_9v = (chg_pd_req_9v != 0 && chg_pd_fixed_max_mv >= 9000 && chg_pd_caps_cnt >= 2) ? 1 : 0;
		if (want_9v && !chg_pd_in_9v && chg_pd_accepted == 1 && chg_pd_ps_rdy == 1) {
			int f9_ma = chg_pd_fixed_max_ma < 2000 ? chg_pd_fixed_max_ma : 2000;
			if (f9_ma < 500) f9_ma = 500;
			chg_pd_accepted = 0; chg_pd_ps_rdy = 0; chg_pd_contract_logged = 0;
			if (chg_pd_req_fixed(2, 9000, f9_ma)) {
				chg_pd_in_9v = 1;
				for (int wi = 0; wi < 150; wi++) {
					delay_for_interval(2, NSEC_PER_MSEC);
					(void)chg_pd_drain_rx();
					if (chg_pd_ps_rdy || chg_pd_accepted < 0) break;
				}
				if (chg_bq_present) chg_bq_poll();
				chg_logf("PD 9V switch done acc=%d rdy=%d vb=%dmV", chg_pd_accepted, chg_pd_ps_rdy, chg_bq_vbus_mv);
			}
		} else if (!want_9v && chg_pd_in_9v && chg_pd_caps_cnt > 0) {
			chg_pd_accepted = 0; chg_pd_ps_rdy = 0; chg_pd_contract_logged = 0;
			if (chg_pd_req_fixed(1, 5000, 1500)) {
				chg_pd_in_9v = 0;
				for (int wi = 0; wi < 150; wi++) {
					delay_for_interval(2, NSEC_PER_MSEC);
					(void)chg_pd_drain_rx();
					if (chg_pd_ps_rdy || chg_pd_accepted < 0) break;
				}
				if (chg_bq_present) chg_bq_poll();
				chg_logf("PD 5V restore done acc=%d rdy=%d vb=%dmV", chg_pd_accepted, chg_pd_ps_rdy, chg_bq_vbus_mv);
			}
		}
		chg_state = 3;
		return;
	}

	/* Require an established initial PD contract before arming PPS + BQ25970 */
	if (!chg_pd_in_pps && !(chg_pd_accepted == 1 && chg_pd_ps_rdy == 1)) {
		chg_state = 2;
		return;
	}

	int t_batt = battery_temperature_c;
	int soc = battery_soc_percent;
	int vbat = chg_bq_vbat_mv > 0 ? chg_bq_vbat_mv : battery_voltage_mv;
	int cap_i = chg_max_ma;
	if (cap_i < 1000) cap_i = 1000;
	if (cap_i > LMI_PPS_MAX_MA) cap_i = LMI_PPS_MAX_MA;
	int jcap = chg_jeita_cap_ma(t_batt);
	if (jcap < cap_i) cap_i = jcap;

	if (!chg_bq_present)               { chg_cp_stop(4, "no bq"); return; }
	if (chg_bq_flt_st != 0)            { chg_cp_stop(4, "bq flt"); return; }
	if (chg_west_gpio157 == 0 && chg_bq_flt_st != 0) { chg_cp_stop(5, "bq int fault"); return; }
	static int int_low_logged = 0;
	if (chg_west_gpio157 == 0) {
		if (!int_low_logged) { chg_bq_dump_stat("int_low_info"); int_low_logged = 1; }
	} else {
		int_low_logged = 0;
	}
	if (vbat < 3300 || vbat >= LMI_NON_FFC_EXIT_MV) { chg_cp_stop(1, "vbat range"); return; }
	if (soc >= 95)                     { chg_cp_stop(11, "soc>=95"); return; }
	if (t_batt <= 5 || t_batt >= 45)   { chg_cp_stop(2, "t_batt guard"); return; }
	if (chg_bq_tdie_c10 >= LMI_MAX_TDIE_C10) { chg_cp_stop(3, "t_die guard"); return; }

	if (!chg_pd_in_pps) {
		/* Configure strict BQ25970 HW limits matching lmi-live.dts BEFORE requesting >5V */
		(void)chg_bq_write_reg(0x00, 0x29u); /* BAT_OVP = 4525mV (enabled) */
		(void)chg_bq_write_reg(0x06, 0x78u); /* BUS_OVP = 12000mV (enabled) */
		(void)chg_bq_write_reg(0x08, 0x0bu); /* BUS_OCP = 3750mA (enabled) */
		(void)chg_bq_write_reg(0x0b, 0x42u); /* 500kHz, WDT=5s ON */
		(void)chg_bq_write_reg(0x0c, 0x06u); /* CHG_EN=0, standalone, TDIE HW prot ON */
		{
			uint8_t rb[0x0d]; bzero(rb, sizeof(rb));
			if (chg_bq_read_regs(0x00, rb, 0x0d)) {
				chg_logf("BQ ARM RB 00=%#x 06=%#x 08=%#x 0b=%#x 0c=%#x",
				    rb[0x00], rb[0x06], rb[0x08], rb[0x0b], rb[0x0c]);
			}
		}
		/* Keep SMB5 paused/disabled cleanly during PPS ramp so cable IR drop is ~0 */
		(void)chg_wr1(0, SMB_CHGR_EN_CMD, 0x00u);
		(void)chg_wr1(0, SMB_CHGR_PAUSE_CMD, 0x01u);
		int v_start = vbat * 2 + 600;
		if (v_start > LMI_PPS_MAX_MV) v_start = LMI_PPS_MAX_MV;
		chg_pd_accepted = 0; chg_pd_ps_rdy = 0; chg_pd_contract_logged = 0;
		if (!chg_pd_req_pps(v_start, 1000)) { chg_cp_stop(9, "pps tx fail"); return; }
		chg_pd_in_pps = 1;
		chg_pd_in_9v = 0;
		chg_pd_pps_arm_ms = (int)now;
		chg_state = 4;
		for (int wi = 0; wi < 150; wi++) {
			delay_for_interval(2, NSEC_PER_MSEC);
			(void)chg_pd_drain_rx();
			if (chg_pd_ps_rdy || chg_pd_accepted < 0) break;
		}
		if (chg_bq_present) chg_bq_poll();
		chg_logf("CP RAMP start vbat=%dmV v_start=%dmV cap_i=%dmA acc=%d rdy=%d vb=%dmV",
		    vbat, v_start, cap_i, chg_pd_accepted, chg_pd_ps_rdy, chg_bq_vbus_mv);
		if (chg_pd_accepted < 0) { chg_cp_stop(10, "pps rejected"); return; }
		return;
	}

	/* Kick 5s HW watchdog on every pass */
	(void)chg_bq_write_reg(0x0b, 0x42u);

	if (chg_bq_chg_en == 0) {
		if (chg_pd_accepted < 0) { chg_ucp_bumps = 0; chg_cp_stop(10, "pps rejected"); return; }
		int v_need = vbat * 2 + 250;
		int v_cap  = vbat * 2 + 1200;
		if (v_cap > LMI_PPS_MAX_MV) v_cap = LMI_PPS_MAX_MV;
		if (chg_pd_accepted == 1 && chg_pd_ps_rdy == 1 &&
		    chg_bq_vbus_mv >= 7000 && chg_bq_vbus_mv <= 11200 &&
		    chg_bq_vbus_mv >= v_need) {
			/* If we already tried CHG_EN=1 and IBUS_UCP tripped (0x08 & 0x50, zero faults), bump VBUS up! */
			if (chg_state == 5 && chg_bq_ibus_ma < 200 && chg_bq_flt_st == 0 && chg_ucp_bumps < 8) {
				int bump_mv = chg_pd_req_mv + 100;
				if (bump_mv > v_cap) bump_mv = v_cap;
				if (bump_mv > chg_pd_req_mv) {
					chg_ucp_bumps++;
					chg_logf("CP UCP bump #%d -> %dmV/%dmA (vb=%d ba=%d ib=%d)",
					    chg_ucp_bumps, bump_mv, cap_i, chg_bq_vbus_mv, vbat, chg_bq_ibus_ma);
					chg_pd_accepted = 0; chg_pd_ps_rdy = 0; chg_pd_contract_logged = 0;
					if (chg_pd_req_pps(bump_mv, cap_i)) {
						chg_pd_wait_reply(200);
						delay_for_interval(150, NSEC_PER_MSEC);
						chg_bq_poll();
					}
				}
			}
			(void)chg_wr1(0, SMB_CHGR_EN_CMD, 0x00u);
			if (chg_bq_write_reg(0x0c, 0x86u)) {
				delay_for_interval(25, NSEC_PER_MSEC);
				chg_bq_poll();
				uint8_t c2 = 0;
				(void)chg_bq_read_regs(0x0c, &c2, 1);
				chg_bq_chg_en = (c2 >> 7) & 1;
				chg_pd_last_req_ms = chg_now_ms();
				chg_state = 5;
				chg_bq_dump_stat("EN");
				if (!chg_bq_chg_en && chg_ucp_bumps >= 8) {
					chg_ucp_bumps = 0;
					chg_cp_stop(4, "hw cleared CHG_EN after bumps");
					return;
				}
			}
		} else if (chg_pd_accepted == 1 && chg_pd_ps_rdy == 1 &&
		           chg_bq_vbus_mv < v_need && now - chg_pd_last_req_ms >= 350 &&
		           chg_pd_req_mv < v_cap) {
			int bump_mv = chg_pd_req_mv + 100;
			if (bump_mv > v_cap) bump_mv = v_cap;
			chg_logf("CP pre-ramp bump -> %dmV (vb=%d < need=%d)", bump_mv, chg_bq_vbus_mv, v_need);
			chg_pd_accepted = 0; chg_pd_ps_rdy = 0; chg_pd_contract_logged = 0;
			if (chg_pd_req_pps(bump_mv, 1000)) chg_pd_wait_reply(200);
		} else if ((int)now - chg_pd_pps_arm_ms > 8000) {
			chg_ucp_bumps = 0;
			chg_cp_stop(8, "pps ramp timeout");
			chg_cp_session_disarm = 1;
			chg_logf("CP SESSION-DISARM (timeout; re-plug to retry)");
		} else if (now - chg_pd_last_req_ms > 2000) {
			chg_pd_accepted = 0; chg_pd_ps_rdy = 0; chg_pd_contract_logged = 0;
			if (chg_pd_req_pps(chg_pd_req_mv, 1000)) chg_pd_wait_reply(200);
		}
		return;
	}
	if (chg_bq_ibus_ma >= 400) { chg_ucp_bumps = 0; chg_cp_fails = 0; }

	if (chg_bq_vbus_mv < 6500 || chg_bq_vbus_mv > 11200) { chg_cp_stop(6, "vbus oob"); return; }
	if (chg_bq_ibus_ma > 3300) { chg_cp_stop(7, "ibus>3300"); return; }

	if (now - chg_pd_last_req_ms < 400) return; /* let BQ25970 settle before stepping */
	int next_mv = chg_pd_req_mv;
	if (chg_bq_ibus_ma < cap_i - 150) next_mv += 40;
	else if (chg_bq_ibus_ma > cap_i + 100) next_mv -= 40;
	int v_max = vbat * 2 + 1200;
	if (v_max > LMI_PPS_MAX_MV) v_max = LMI_PPS_MAX_MV;
	if (next_mv > v_max) next_mv = v_max;
	if (next_mv != chg_pd_req_mv || now - chg_pd_last_req_ms >= 2500) {
		if (next_mv != chg_pd_req_mv)
			chg_logf("PPS STEP %d->%dmV %dmA (vb=%d ib=%d ba=%d ia=%d td=%d)",
			    chg_pd_req_mv, next_mv, cap_i, chg_bq_vbus_mv, chg_bq_ibus_ma, vbat, chg_bq_ibat_ma, chg_bq_tdie_c10);
		chg_pd_accepted = 0; chg_pd_ps_rdy = 0; chg_pd_contract_logged = 0;
		if (chg_pd_req_pps(next_mv, cap_i)) {
			chg_pd_wait_reply(200);
			if (chg_pd_accepted < 0) { chg_cp_stop(10, "pps rejected"); return; }
		}
	}
}

static void chg_smb5_poll_and_apply(void) {
	int s1 = chg_rd1(0, SMB_CHGR_ST1);
	int fcc = chg_rd1(0, SMB_CHGR_FCC_CFG);
	int fv = chg_rd1(0, SMB_CHGR_FV_CFG);
	int icl_st = chg_rd1(1, SMB_DCDC_ICL_ST);
	int pp_st = chg_rd1(1, SMB_DCDC_PP_ST);
	int apsd = chg_rd1(3, SMB_USB_APSD_RES);
	int icl_cfg = chg_rd1(3, SMB_USB_ICL_CFG);
	int tc_snk = chg_rd1(5, SMB_TYPEC_SNK_ST);
	int tc_sm = chg_rd1(5, SMB_TYPEC_SM_ST);
	chg_usb_qc_st = chg_rd1(3, 0x09);

	chg_smb_chgr_st1 = s1; chg_smb_fv = fv;
	if (fcc >= 0) chg_smb_fcc_ma = fcc * 50;
	if (icl_st >= 0) chg_smb_icl_ma = icl_st * 50;
	if (icl_cfg >= 0) chg_smb_icl_cfg_ma = icl_cfg * 50;
	chg_smb_pp_st = pp_st; chg_smb_apsd = apsd;
	chg_typec_snk = tc_snk; chg_typec_sm = tc_sm;

	if (chg_mode == 0 || !battery_charger_present) {
		if (!chg_pd_in_pps) chg_state = 0;
		return;
	}
	if (!chg_pd_in_pps && chg_mode == 1) chg_state = 1;

	/* Skip SMB5 tweaking while BQ25970 pump actively owns charging */
	if (chg_bq_chg_en > 0 || chg_pd_in_pps || (chg_mode >= 2 && chg_pd_open && chg_pd_caps_cnt > 0 && !chg_pd_ps_rdy)) return;

	int cap_ma = chg_max_ma;
	if (cap_ma < 500) cap_ma = 500;
	if (cap_ma > 3000) cap_ma = 3000;

	/* Verified lmi-live.dts APSD / Type-C limits */
	int want_icl = 500;
	if (chg_icl_req_ma > 0) {
		want_icl = chg_icl_req_ma;
		if (want_icl < 100) want_icl = 100;
		if (want_icl > 3000) want_icl = 3000;
	} else if (apsd >= 0) {
		if (apsd & SMB_APSD_QC3)       want_icl = cap_ma < 2100 ? cap_ma : 2100;
		else if (apsd & SMB_APSD_QC2)  want_icl = cap_ma < 1500 ? cap_ma : 1500;
		else if (apsd & SMB_APSD_DCP)  want_icl = cap_ma < 1800 ? cap_ma : 1800;
		else if (apsd & SMB_APSD_CDP)  want_icl = cap_ma < 1500 ? cap_ma : 1500;
		else if (tc_snk >= 0 && (tc_snk & 0x02u)) want_icl = cap_ma;
		else if (tc_snk >= 0 && (tc_snk & 0x04u)) want_icl = cap_ma < 1500 ? cap_ma : 1500;
		else want_icl = 500;
	}

	int want_fcc = 1500;
	if (chg_fcc_req_ma > 0) {
		want_fcc = chg_fcc_req_ma;
		if (want_fcc < 100) want_fcc = 100;
		if (want_fcc > 3500) want_fcc = 3500;
	} else {
		want_fcc = (want_icl <= 500) ? 1500 : (want_icl * 3 / 2);
		if (want_fcc > 3500) want_fcc = 3500;
	}

	/* Official j11sun_4700mah JEITA + non-FFC derating */
	int jcap = chg_jeita_cap_ma(battery_temperature_c);
	if (jcap == 0) { want_icl = 500; want_fcc = 0; }
	else {
		if (want_icl > jcap) want_icl = jcap;
		if (want_fcc > jcap) want_fcc = jcap;
	}
	if (battery_voltage_mv >= 4380 && want_fcc > 1000) want_fcc = 1000;

	chg_target_icl_ma = want_icl;
	chg_target_fcc_ma = want_fcc;

	uint8_t fcc_reg = (uint8_t)(want_fcc / 50);
	if (fcc >= 0 && (uint8_t)fcc != fcc_reg) {
		if (chg_wr1(0, SMB_CHGR_FCC_CFG, fcc_reg)) {
			int rb = chg_rd1(0, SMB_CHGR_FCC_CFG);
			if (rb >= 0) chg_smb_fcc_ma = rb * 50;
		}
	}
	uint8_t icl_reg = (uint8_t)(want_icl / 50);
	if (icl_cfg >= 0 && (uint8_t)icl_cfg != icl_reg) {
		if (chg_wr1(3, SMB_USB_ICL_CFG, icl_reg)) {
			(void)chg_rmw1(3, SMB_USB_CMD_ICL_OVR, 0x11u, (want_icl > 500 || chg_icl_req_ma > 0) ? 0x11u : 0x00u);
			int rb = chg_rd1(3, SMB_USB_ICL_CFG);
			if (rb >= 0) chg_smb_icl_cfg_ma = rb * 50;
		}
	}
}

static void lmi_chg_thread(__unused void *parameter, __unused wait_result_t result) {
	delay_for_interval(1500, NSEC_PER_MSEC);
	for (;;) {
		if (chg_bq_present && chg_bq_adc_en && !chg_bq_adc_done) {
			bool a = chg_bq_write_reg(0x15, 0x00u);
			bool b = a ? chg_bq_write_reg(0x14, 0xa4u) : false;
			chg_bq_adc_done = (a && b) ? 1 : -1;
			chg_logf("BQ25970 ADC init -> %d", chg_bq_adc_done);
		}
		chg_smb5_poll_and_apply();
		if (chg_bq_present) chg_bq_poll();
		chg_pd_and_cp_step();

		uint64_t now = chg_now_ms();
		if (now - chg_last_log_ms >= 500) {
			chg_last_log_ms = now;
			chg_logf("st=%d m=%d a=%d ap=%#x qc=%#x tc=%#x/%#x pd=%d/%#x/%#x tx=%d rx=%d icl=%d fcc=%d vb=%d ib=%d ba=%d ia=%d td=%d fl=%#x e=%d pps=%d/%d",
			    chg_state, chg_mode, chg_pps_arm, chg_smb_apsd, chg_usb_qc_st, chg_typec_snk, chg_typec_sm,
			    chg_pd_en_rb, chg_pd_rt, chg_pd_tx_st_mask, chg_pd_tx_cnt, chg_pd_rx_cnt,
			    chg_smb_icl_ma, chg_smb_fcc_ma, chg_bq_vbus_mv, chg_bq_ibus_ma, chg_bq_vbat_mv, chg_bq_ibat_ma,
			    chg_bq_tdie_c10, chg_bq_flt_st, chg_last_err, chg_pd_pps_max_mv, chg_pd_pps_max_ma);
		}
		delay_for_interval(chg_mode >= 2 ? 100 : 1500, NSEC_PER_MSEC);
	}
}

static void lmi_chg_probe_once(void) {
	static const uint16_t ppids[8] = { 0x210, 0x211, 0x212, 0x213, 0x214, 0x215, 0x216, 0x217 };
	uint32_t owner_mask = 0;
	if (!batt_mapped) return;
	uint32_t channels = *(volatile uint32_t *)(batt_core + BATT_ARB_FEATURES) & 0x7ffu;
	for (int i = 0; i < 8; i++) {
		uint32_t owner = 0xff;
		chg_ch[i] = chg_find_ppid_owner(channels, ppids[i], &owner);
		if (chg_ch[i] != 0xffff && owner == BATT_ARB_SYSTEM) {
			owner_mask |= (1u << i);
			if (i == 0 || i == 3 || i == 7) {
				chg_wr[i] = ml_io_map(LMI_CHG_ARB_CHNLS_PHYS + 0x10000UL * chg_ch[i], 0x1000UL);
				if (chg_wr[i]) chg_wr_ok |= (1u << i);
			}
		}
	}
	chg_owner_mask = (int)owner_mask;
	chg_vbus_pg = ml_io_map(LMI_CHG_WEST_PHYS + 0x1000UL * LMI_CHG_PIN_VBUS_DIS, 0x1000UL);
	chg_int_pg  = ml_io_map(LMI_CHG_WEST_PHYS + 0x1000UL * LMI_CHG_PIN_BQ_INT, 0x1000UL);
	chg_sda_pg  = ml_io_map(LMI_CHG_SOUTH_PHYS + 0x1000UL * LMI_CHG_PIN_SDA, 0x1000UL);
	chg_scl_pg  = ml_io_map(LMI_CHG_SOUTH_PHYS + 0x1000UL * LMI_CHG_PIN_SCL, 0x1000UL);
	chg_smb5_poll_and_apply();
	chg_bq_poll();
	if (chg_bq_present && !chg_bq_por_logged) {
		uint8_t por[0x16]; bzero(por, sizeof(por));
		if (chg_bq_read_regs(0x00, por, 0x16)) {
			char hx[80]; int hp = 0;
			for (int bi = 0; bi < 0x16 && hp < 74; bi++)
				hp += snprintf(hx + hp, sizeof(hx) - (size_t)hp, "%02x ", por[bi]);
			hx[hp] = '\0';
			chg_logf("BQ POR 00..15: %s", hx);
			chg_bq_por_logged = 1;
		}
	}
	chg_probe_done = 1;
	chg_logf("INIT owner=%#x wr=%#x bq=%d id=%#x vbus=%d vbat=%d apsd=%#x icl=%d fcc=%d",
	    chg_owner_mask, chg_wr_ok, chg_bq_present, chg_bq_id, chg_bq_vbus_mv,
	    chg_bq_vbat_mv, chg_smb_apsd, chg_smb_icl_ma, chg_smb_fcc_ma);
}

static void lmi_chg_probe_start(void) {
	uint32_t mode_arg = 2;
	thread_t th;
	if (PE_parse_boot_argn("lmi_chg", &mode_arg, sizeof(mode_arg))) {
		chg_mode = (mode_arg <= 2) ? (int)mode_arg : 2;
	}
	lmi_chg_probe_once();
	if (kernel_thread_start(lmi_chg_thread, NULL, &th) == KERN_SUCCESS) thread_deallocate(th);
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
			lmi_chg_probe_start();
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
