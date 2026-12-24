/*
 * The Redmi K40's modem: an SDX55 outside the SoC, on PCIe2, whose GNSS receiver is the phone's GPS
 * (work/research/gps-sdx55.md, from Xiaomi's device tree and kernel for alioth). The first steps towards it,
 * a diagnostic: only with boot-arg mdm_step=N, N = 1 .. 6; nothing here runs otherwise.
 *
 *   1  reads   the SPMI arbiter's table: the channel of the modem's own PMIC's power-on block (PMX55,
 *              "pmxprairie", slave 8, peripheral 0x08 -- kona-pmic-overlay.dtsi's qcom,modem-reset), who may write
 *              through it, and the block's type and subtype
 *   2  writes  that block's warm reset, as Xiaomi's qpnp_pon_modem_pwr_off() makes it (SW_RST_S2_CTL2 0, 500 us,
 *              SW_RST_S2_CTL warm reset, SW_RST_S2_CTL2 enable, 500 us, SW_RST_GO 0xa5), 150 ms, then
 *              AP2MDM_STATUS (GPIO 56) high and AP2MDM_ERRFATAL (57) low, as esoc-mdm-pon.c's first power-on
 *              does; then watches MDM2AP_STATUS (GPIO 3) and MDM2AP_ERRFATAL (GPIO 1) for 2 s
 *   3  writes  PCIe2 up the way umi_pcie.c brings PCIe0 up for the Wi-Fi, with PCIe2's numbers (Linux
 *              gcc-sm8250.c, Xiaomi's kona-pcie.dtsi; its PHY's sequence in lmi_pcie2_phy.h); looks for the
 *              SDX55 (17cb:0306), sizes its BAR and reads its MHI registers -- the version, BHI, the execution
 *              environment. Bus mastering stays off: nothing of the modem's reaches memory.
 *   4  writes  the SMMU: a free match register sends the modem's stream (0x1d01: kona-pcie.dtsi's iommu-map for
 *              requester 0x100) through a free context with page tables of ours for 64 MB at 0x20000000
 *              (kona-mhi.dtsi's qcom,iommu-dma-addr-pool), PCIe2's BDF-to-SID route as umi_pcie.c makes PCIe0's,
 *              then bus mastering on; MHI (lmi_mhi.c): the SBL through BHI, READY, contexts, M0
 *   5  talks   Sahara: the SBL's images, up to mission mode. The images: fw/sdx55m/ of the system image, which
 *              fw/sdx55m/sahara.txt names ("bhi FILE" for the SBL, then "ID FILE" a line, from mdm_helper's
 *              arguments to Android's ks; work/research/gps-sdx55.md); never in a shared image (the modem's EFS
 *              copies hold the phone's IMEI and calibration)
 *   6  talks   QRTR (sys/lmi_qrtr.h) on the IPCR channels 20/21: our HELLO, then for 10 s what the modem tells of
 *              its services -- QMI LOC (0x10) is the GPS's; lookups of the modem's are answered "none"
 * After step 3 alone, or when a step fails, PERST (GPIO 85) is held asserted and the SMMU put back as it was; a
 * modem in mission mode is left running (boot-arg mdm_keep=0: stopped too). On the way back to the loader
 * (loader_return.c) lmi_mdm_quiesce() stops it either way.
 *
 * The SDX55's pins are all in the TLMM's SOUTH tile (Linux pinctrl-sm8250.c), the Wi-Fi's in the NORTH one.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>             /* (mdm_irq's wait: assert_wait_timeout, clear_wait) */
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/hakios.idle.h>
#include <sys/lmi_mhi.h>
#include <sys/lmi_qrtr.h>
#include <sys/hakios.ipa.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <stdarg.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include "umi_baseband.h"
#include "hakios.uim_status.h"
#include "hakios.lmi_pcie2_phy.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern uint64_t kvtophys(vm_offset_t va);
extern void hakios_tl(const char *, ...) __printflike(1, 2);
extern void hakios_spmi_lock(void);
extern void hakios_spmi_unlock(void);
extern int umi_rpmh_wifi_power(void);
extern int umi_rpmh_bcm_vote(const char *res, unsigned vote_x, unsigned vote_y);
extern kern_return_t thread_terminate(thread_t thread);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern lck_mtx_t hakios_smmu_lock;      /* (bsd/dev/hakios.wifi.c: the SMMU's global registers are shared) */
/*
 * Every line said to the console AND kept here, all of them said again on the way back to the loader
 * (lmi_mdm_quiesce(), as hakios.mic.c does): the loader's log keeps the boot's first 256 KB and the last 1 MB,
 * and iOS's own boot fills the first ~6 s after the modem's reset -- 2026-11-13, step 6's lines after that fell into
 * the middle that is not kept, and the modem only looked silent.
 */
extern void loader_log_putc(char c);
extern void thread_set_thread_name(thread_t thread, const char *name);
#define MDM_KEPT                (128 * 1024)    /* (48 KB filled up with step 6's repeated service lists, 11-14) */
static char mdm_kept[MDM_KEPT];
static uint32_t mdm_kept_len;
static bool mdm_kept_full;

static void mdm_say(const char *format, ...) __printflike(1, 2);

static void
mdm_say(const char *format, ...)
{
	char line[192];
	va_list list;
	size_t n;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	hakios_tl("%s", line);
	n = strlen(line);
	if (mdm_kept_len + n < MDM_KEPT) {
		memcpy(mdm_kept + mdm_kept_len, line, n);
		mdm_kept_len += (uint32_t)n;
	} else {
		mdm_kept_full = true;
	}
}
#define say mdm_say

/* ---- registers --------------------------------------------------------------------------------------- */

#define GCC_PHYS        0x00100000UL
#define GCC_SIZE        0xa0000UL
#define TLMM_SOUTH_PHYS 0x0f500000UL
#define TLMM_SIZE       0x300000UL
#define PARF_PHYS       0x01c10000UL
#define PHY_PHYS        0x01c16000UL
#define DBI_PHYS        0x64000000UL
#define ATU_PHYS        0x64001000UL
#define CONF_PHYS       0x64100000UL
#define BAR_PHYS        0x64300000UL

/* the SPMI arbiter (as bsd/dev/hakios.torch.c has it) */
#define ARB_CORE_PHYS   0x0c440000UL
#define ARB_CNFG_PHYS   0x0c40a000UL
#define ARB_OBS_PHYS    0x0e600000UL
#define ARB_CHNLS_PHYS  0x0c600000UL
#define ARB_SYSTEM      0
#define ARB_CHANNEL(n)  (0x900 + 4 * (n))
#define ARB_OWNER(n)    (0x700 + 4 * (n))
#define ARB_MAX         512
#define CH_COMMAND      0x00
#define CH_STATUS       0x08
#define CH_WDATA0       0x10
#define OBS_DATA0       0x18
#define CMD_WRITE       (0u << 27)
#define CMD_READ        (1u << 27)

#define PMX55_PON       0x0808          /* slave 8, peripheral 0x08 (0x800) */
#define PON_TYPE        0x04
#define PON_SUBTYPE     0x05
#define PON_SW_RST_S2_CTL  0x62
#define PON_SW_RST_S2_CTL2 0x63
#define PON_SW_RST_GO      0x64
#define PON_WARM_RESET     0x01         /* PON_POWER_OFF_TYPE_WARM_RESET */
#define PON_HARD_RESET     0x07         /* PON_POWER_OFF_TYPE_HARD_RESET */
#define PON_RESET_EN       0x80         /* QPNP_PON_RESET_EN */
#define PON_GO             0xa5         /* QPNP_PON_SW_RST_GO_VAL */

#define GPIO_MDM2AP_ERRFATAL 1
#define GPIO_MDM2AP_STATUS   3
#define GPIO_AP2MDM_STATUS   56
#define GPIO_AP2MDM_ERRFATAL 57
#define GPIO_PERST           85
#define GPIO_CLKREQ          86
#define GPIO_WAKE            87

#define SDX55_ID        0x030617cbu     /* device 0306, vendor 17cb */
#define BIT(n)          (1u << (n))

static vm_offset_t gcc, tlmm, parf, phy, dbi, atu, conf, bar, arb_core, arb_cnfg, arb_obs;
static uint32_t mdm_step, mdm_keep = 1, bar_size;
static bool mdm_cc;
static volatile int mdm_link_state;
static volatile uint32_t mdm_wake_seq, mdm_restart_req, mdm_restart_count;
static void cc_wds_send_start(unsigned idx, uint64_t now);
static volatile int cc_wds_user_off;  /* user turned cellular data off: the state machine must not reconnect */
int umi_data_session_set(int on);
static uint32_t mdm_modem_node = 2;
static bool mdm_hello_heard, mcfg_dig_done;
static volatile bool mdm_quiescing;
static bool pcie2_powered;                              /* (the PCIe2 GDSC has been on: PARF is reachable) */
static uint64_t reset_at;                       /* mach_absolute_time() of the modem's warm reset */

static uint64_t
since_reset_ms(void)
{
	uint64_t ns = 0;

	if (reset_at == 0) {
		return 0;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - reset_at, &ns);
	return ns / 1000000;
}

static uint32_t
rd(vm_offset_t a)
{
	uint32_t v = *(volatile uint32_t *)a;

	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
wr(vm_offset_t a, uint32_t v)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)a = v;
	__asm__ volatile ("dsb osh" ::: "memory");
}

static void
update(vm_offset_t a, uint32_t clear, uint32_t set)
{
	wr(a, (rd(a) & ~clear) | set);
}

static bool
wait_bits(vm_offset_t a, uint32_t mask, uint32_t wanted, unsigned timeout_us, const char *what)
{
	uint32_t v = 0;

	for (unsigned us = 0; us < timeout_us; us += 10) {
		v = rd(a);
		if ((v & mask) == wanted) {
			return true;
		}
		delay(10);
	}
	say("mdm: %s: timed out (%#x)\n", what, v);
	return false;
}

/* ---- the SPMI arbiter: the modem PMIC's power-on block ----------------------------------------------- */

static int pon_channel = -1;
static bool pon_writable;
static vm_offset_t pon_write;

static bool
spmi_wait(vm_offset_t ch)
{
	uint32_t status = 0;

	for (unsigned us = 0; us < 2000; us++) {
		status = rd(ch + CH_STATUS);
		if (status & 1) {
			return (status & 0xe) == 0;     /* done, and neither failed, denied nor dropped */
		}
		delay(1);
	}
	return false;
}

static bool
pon_read(uint8_t reg, uint8_t *value)
{
	vm_offset_t ch = arb_obs + 0x10000UL * ARB_SYSTEM + 0x80UL * (uint32_t)pon_channel;
	bool ok;

	hakios_spmi_lock();
	wr(ch + CH_COMMAND, CMD_READ | (uint32_t)reg << 4);
	ok = spmi_wait(ch);
	*value = (uint8_t)rd(ch + OBS_DATA0);
	hakios_spmi_unlock();
	return ok;
}

static bool
pon_put(uint8_t reg, uint8_t value)
{
	bool ok;

	if (!pon_writable || pon_write == 0) {
		return false;
	}
	hakios_spmi_lock();
	wr(pon_write + CH_WDATA0, value);
	wr(pon_write + CH_COMMAND, CMD_WRITE | (uint32_t)reg << 4);
	ok = spmi_wait(pon_write);
	hakios_spmi_unlock();
	if (!ok) {
		say("mdm: PMX55 PON %#04x <- %#04x: the arbiter did not take it\n", reg, value);
	}
	return ok;
}

static bool
step_pon_find(void)
{
	uint8_t type = 0, subtype = 0;

	for (uint32_t n = 0; n < ARB_MAX; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n));

		if (map != 0 && ((map >> 8) & 0xfff) == PMX55_PON) {
			uint32_t owner = rd(arb_cnfg + ARB_OWNER(n)) & 7;

			say("mdm: 1: arbiter channel %u is the PMX55's power-on block (%#x), written by system %u%s\n", n, map, owner,
			    owner == ARB_SYSTEM ? ", which is us" : "");
			if (pon_channel < 0 || owner == ARB_SYSTEM) {
				pon_channel = (int)n;
				pon_writable = owner == ARB_SYSTEM;
			}
		}
	}
	if (pon_channel < 0) {
		say("mdm: 1: NO CHANNEL of the arbiter is the PMX55's power-on block (slave 8, 0x800): no warm reset\n");
		return false;
	}
	pon_write = ml_io_map(ARB_CHNLS_PHYS + 0x10000UL * (uint32_t)pon_channel, 0x1000);
	if (!pon_read(PON_TYPE, &type) || !pon_read(PON_SUBTYPE, &subtype)) {
		say("mdm: 1: the PMX55's power-on block does not answer\n");
		return false;
	}
	say("mdm: 1: the PMX55's power-on block: type %#04x subtype %#04x (%s)\n", type, subtype,
	    type == 0x01 ? "a power-on block" : "NOT a power-on block");
	return type == 0x01;
}

/* ---- the modem's GPIOs (SOUTH tile: a register block of 0x1000 a pin, [9] output enable, [1] the output) ---- */

static void
gpio_out(unsigned pin, bool high, uint32_t config)
{
	vm_offset_t g = tlmm + (vm_offset_t)pin * 0x1000;

	update(g + 4, BIT(1), high ? BIT(1) : 0);       /* (the latch before the output is enabled: no glitch) */
	update(g, 0x3ff, config | BIT(9));
}

static bool
gpio_in(unsigned pin)
{
	return (rd(tlmm + (vm_offset_t)pin * 0x1000 + 4) & 1) != 0;
}

static bool
step_power(void)
{
	/*
	 * boot-arg mdm_pon_type=7 (or 8): the PMX55's HARD reset (PON_POWER_OFF_TYPE_HARD_RESET; 8 = DVDD_HARD_RESET)
	 * instead of the warm one -- its rails off and on again, the modem's PBL from cold as at the phone's power-on.
	 * (2026-10-31: after a warm reset the PBL takes the SBL's signature and every segment's hash and still refuses
	 * the image ~8 ms later, 0xef0e0003; Android's PBL, which takes it, starts from cold.)
	 */
	uint32_t type = PON_HARD_RESET;

	if (PE_parse_boot_argn("mdm_pon_type", &type, sizeof(type)) && type != 1 && type != 7 && type != 8) {
		type = PON_HARD_RESET;
	}
	gpio_out(GPIO_AP2MDM_ERRFATAL, false, 0);
	gpio_out(GPIO_AP2MDM_STATUS, false, 0);
	delay(1000);
	say("mdm: 2: the PMX55's %s reset (type %u), then AP2MDM_STATUS high (Xiaomi's sdx55m %s)\n",
	    type == PON_WARM_RESET ? "warm" : "HARD", type,
	    mdm_restart_count > 0 ? "restart" : "first power-on");
	if (!pon_put(PON_SW_RST_S2_CTL2, 0)) {
		return false;
	}
	delay(500);
	if (!pon_put(PON_SW_RST_S2_CTL, (uint8_t)type) || !pon_put(PON_SW_RST_S2_CTL2, PON_RESET_EN)) {
		return false;
	}
	delay(500);
	if (!pon_put(PON_SW_RST_GO, PON_GO)) {
		return false;
	}
	reset_at = mach_absolute_time();
	/* (a hard reset takes the PMIC through its whole power-on sequence again: the pins wait longer for it) */
	delay((type == PON_WARM_RESET ? 150 : 600) * 1000);
	/* (inputs: function 0, no pull -- the modem drives them) */
	update(tlmm + GPIO_MDM2AP_STATUS * 0x1000, 0x3ff, 0);
	update(tlmm + GPIO_MDM2AP_ERRFATAL * 0x1000, 0x3ff, 0);
	gpio_out(GPIO_AP2MDM_ERRFATAL, false, 0);
	gpio_out(GPIO_AP2MDM_STATUS, true, 0);
	if (mdm_step == 2) {
		/* (step 2 alone: the modem's two pins watched for 2 s) */
		for (unsigned ms = 0; ms <= 2000; ms += 250) {
			say("mdm: 2: %u ms: MDM2AP_STATUS %d, MDM2AP_ERRFATAL %d\n", ms, gpio_in(GPIO_MDM2AP_STATUS),
			    gpio_in(GPIO_MDM2AP_ERRFATAL));
			delay(250 * 1000);
		}
	} else {
		/*
		 * Then straight on, as esoc-mdm-pon.c does without a PBLRDY pin (msleep(200)): Android's BHI comes some
		 * 0.3 s after the reset (its dmesg, 16.45 -> 16.75 s); ours came 3.5 s after it, and the PBL refused the
		 * image it read (2026-10-31).
		 */
		delay(200 * 1000);
	}
	say("mdm: 2: %llu ms after the reset: MDM2AP_STATUS %d, MDM2AP_ERRFATAL %d\n", since_reset_ms(),
	    gpio_in(GPIO_MDM2AP_STATUS), gpio_in(GPIO_MDM2AP_ERRFATAL));
	return true;
}

/* ---- PCIe2 (umi_pcie.c's PCIe0 bring-up, PCIe2's numbers: work/research/gps-sdx55.md) --------------------- */

static bool
xo(uint32_t cmd)
{
	update(gcc + cmd + 4, 0x371f, 1);       /* 19.2 MHz XO, divide by 1 */
	update(gcc + cmd, 0, 1);
	return wait_bits(gcc + cmd, 1, 0, 10000, "RCG update");
}

static bool
branch(uint32_t offset)
{
	update(gcc + offset, 0, 1);
	return wait_bits(gcc + offset, BIT(31), 0, 10000, "a clock branch");
}

static bool
pcie2_clocks(void)
{
	static const uint32_t gates[] = { 0x6010, 0x6014, 0x601c, 0x6024, 0x6028 };
	static const uint32_t resets[] = { 0x6000, 0x1f01c };     /* GCC_PCIE_2_BCR, GCC_PCIE_2_PHY_BCR */

	update(gcc + 0x6004, 7, 0);                             /* PCIE_2_GDSC on */
	delay(1);
	if (!wait_bits(gcc + 0x6004, BIT(31), BIT(31), 10000, "PCIE_2_GDSC") || !xo(0x6038) || !xo(0x6f014)) {
		return false;
	}
	if (!branch(0x8c00c) || !branch(0x6f02c) || !branch(0x9000c) || !branch(0x8d058)) {  /* MDM_CLKREF, PHY aux, TBUs */
		return false;
	}
	update(gcc + 0x601c, 0x6000, 0);                        /* (AXI and PIPE keep no memory/peripheral state) */
	update(gcc + 0x6014, 0x6002, 0);
	update(gcc + 0x6024, BIT(1), 0);
	update(gcc + 0x602c, 0x6000, 0);
	update(gcc + 0x52010, 0, 0x7c00);                       /* PCIe2's votes: slv_q2a, slv, mstr, cfg, aux; not PIPE */
	for (unsigned i = 0; i < sizeof(gates) / sizeof(gates[0]); i++) {
		if (!wait_bits(gcc + gates[i], BIT(31), 0, 10000, "a PCIe2 clock")) {
			return false;
		}
	}
	for (unsigned i = 0; i < sizeof(resets) / sizeof(resets[0]); i++) {
		update(gcc + resets[i], 0, 1);
		delay(1000);
		update(gcc + resets[i], 1, 0);
	}
	pcie2_powered = true;                                   /* (the PARF block can be touched from here on) */
	return true;
}

static bool
outbound(unsigned index, uint32_t type, uint32_t start, uint32_t end, uint32_t target)
{
	vm_offset_t a = atu + index * 0x200;

	wr(a + 4, 0);
	wr(a, type);
	wr(a + 8, start);
	wr(a + 12, 0);
	wr(a + 16, end);
	wr(a + 20, target);
	wr(a + 24, 0);
	wr(a + 4, BIT(31));
	return wait_bits(a + 4, BIT(31), BIT(31), 1000, "an outbound window");
}

static void
pcie_clear_l1ss(const char *who, vm_offset_t cfg)
{
	uint32_t at = 0x100;

	for (unsigned n = 0; at >= 0x100 && at < 0xffc && n < 32; n++) {
		uint32_t hdr = rd(cfg + at);

		if (hdr == 0 || hdr == UINT32_MAX) {
			break;
		}
		if ((hdr & 0xffffu) == 0x001eu) {
			uint32_t ctl1 = rd(cfg + at + 0x08);

			if ((ctl1 & 0xfu) != 0) {
				wr(cfg + at + 0x08, ctl1 & ~0xfu);
			}
			say("mdm: 3: %s L1SS cap %#x ctl1 %#x -> %#x\n",
			    who, rd(cfg + at + 0x04), ctl1, rd(cfg + at + 0x08));
			break;
		}
		at = (hdr >> 20) & 0xffcu;
	}
}

static bool
step_pcie2(void)
{
	uint32_t id = 0, command, bar0, version, bhi;
	int error;

	say("mdm: 3: PCIe2 up, as PCIe0 is for the Wi-Fi\n");
	gpio_out(GPIO_PERST, false, 1);                         /* PERST asserted, pull-down */
	delay(1000);
	if ((error = umi_rpmh_wifi_power()) != 0) {             /* (PM8150 L5/L9 and CX, the PCIe rails) */
		say("mdm: 3: the PCIe rails: %d\n", error);
		return false;
	}
	update(tlmm + GPIO_CLKREQ * 0x1000, 0x3ff, 7);          /* CLKREQ: function 1 (pci_e2), pull-up */
	update(tlmm + GPIO_WAKE * 0x1000, 0x3ff, 3);            /* WAKE: input, pull-up */
	if (!pcie2_clocks()) {
		return false;
	}
	/*
	 * (a restart: the attempt before may have left LTSSM and the PIPE clock live. Both are turned off here,
	 * once pcie2_clocks() has the GDSC and the clocks on -- the PARF block is inside the PCIe2 power domain,
	 * and touching it while the GDSC is off faults the bus. The PHY and the controller are then set up from
	 * scratch, as at the first power-on.)
	 */
	update(parf + 0x1b0, BIT(8), 0);
	update(gcc + 0x52010, BIT(15), 0);
	wr(parf + 0x1000, 4);                                   /* a root complex */
	update(parf + 0x40, 1, 0);
	wr(parf + 0x350, 0);
	wr(parf, 0x365e);
	update(parf + 0x174, 0, BIT(4));
	wr(parf + 0x22c, 0);
	wr(parf + 0x358, 0x04000000);
	update(parf + 0x1a8, 0, BIT(31));
	for (unsigned i = 0; i < sizeof(lmi_pcie2_phy) / sizeof(lmi_pcie2_phy[0]); i++) {
		wr(phy + lmi_pcie2_phy[i].offset, lmi_pcie2_phy[i].value);
		if (lmi_pcie2_phy[i].delay_us) {
			delay(lmi_pcie2_phy[i].delay_us);
		}
	}
	delay(1000);
	update(gcc + 0x52010, 0, BIT(15));                      /* PIPE */
	if (!wait_bits(phy + 0xa14, BIT(6), 0, 100000, "the PHY")) {
		return false;
	}
	say("mdm: 3: the PHY is ready (%#x)\n", rd(phy + 0xa14));
	delay(10000);                                           /* (DT ep-latency 10 ms) */
	gpio_out(GPIO_PERST, true, 1);
	delay(1000);
	update(dbi + 0x80c, 0x1f00, 0x100);
	wr(dbi + 0x8a8, 0x20);
	update(dbi + 0x890, BIT(0), 0);
	update(dbi + 0x8bc, 0, BIT(0));
	wr(dbi + 0x154, 0x55555555);
	update(dbi + 0x7c, BIT(10), 0);                         /* lmi.dts: qcom,no-l0s-supported */
	update(dbi + 0x8bc, BIT(0), 0);
	{
		/* Gen2 to begin with (the SDX55 can do Gen3 x2; Android trains it at 8 GT/s): boot-arg mdm_gen=1..3 */
		uint32_t gen = 2;

		PE_parse_boot_argn("mdm_gen", &gen, sizeof(gen));
		gen = gen < 1 ? 1 : gen > 3 ? 3 : gen;
		update(dbi + 0xa0, 0xf, gen);
		say("mdm: 3: the link's target speed: Gen%u\n", gen);
	}
	wr(dbi + 0x78, (rd(dbi + 0x78) & 0xffff) & ~0x7000u);   /* (the control half only; the upper half is W1C) */
	wr(dbi + 0x80, (rd(dbi + 0x80) & 0xffffu) & ~(3u | BIT(8))); /* ASPM L0s/L1 & CLKPM off on root */
	update(parf + 0x1b0, 0, BIT(8));                        /* LTSSM on */
	if (!wait_bits(dbi + 0xf28, BIT(10), BIT(10), 100000, "the link") ||
	    !wait_bits(dbi + 0x80, BIT(29), BIT(29), 100000, "the data link layer")) {
		say("mdm: 3: link status %#x, LTSSM %#x\n", rd(dbi + 0x80), rd(parf + 0x24));
		return false;
	}
	say("mdm: 3: THE LINK IS UP %llu ms after the reset: status %#x (Gen%u x%u)\n", since_reset_ms(), rd(dbi + 0x80),
	    (rd(dbi + 0x80) >> 16) & 0xf, (rd(dbi + 0x80) >> 20) & 0x3f);
	wr(dbi + 0x18, 0x00010100);                             /* buses 0, 1, 1 */
	wr(dbi + 0x20, 0x64306430);                             /* a 1 MiB bridge window at 0x64300000 */
	wr(dbi + 0xb40, 0x14);
	if (!outbound(0, 4, CONF_PHYS, CONF_PHYS + 0xfff, 0x01000000)) {
		return false;
	}
	for (unsigned i = 0; i < 1000 && (id = rd(conf)) != SDX55_ID; i++) {
		delay(1000);
	}
	say("mdm: 3: the endpoint is %#x%s\n", id, id == SDX55_ID ? ": THE SDX55" : ", NOT the SDX55");
	if (id != SDX55_ID) {
		return false;
	}
	command = rd(conf + 4);
	bar0 = rd(conf + 0x10);
	say("mdm: 3: command %#x, BAR0 %#x, root link cap %#x ctrl %#x\n", command, bar0,
	    rd(dbi + 0x7c), rd(dbi + 0x80) & 0xffffu);
	{
		uint32_t at = rd(conf + 0x34) & 0xfc;

		for (unsigned n = 0; at >= 0x40 && at < 0x100 && n < 32; n++) {
			uint32_t head = rd(conf + at);

			if ((head & 0xff) == 0x10) {
				uint32_t lcap = rd(conf + at + 0x0c);
				uint32_t lctl = rd(conf + at + 0x10) & 0xffffu;

				wr(conf + at + 0x10, lctl & ~(3u | BIT(8)));
				say("mdm: 3: endpoint link cap %#x ctrl %#x -> %#x\n",
				    lcap, lctl, rd(conf + at + 0x10) & 0xffffu);
				break;
			}
			at = (head >> 8) & 0xfc;
		}
	}
	pcie_clear_l1ss("root", dbi);
	pcie_clear_l1ss("endpoint", conf);
	wr(conf + 4, ((command & 0xffff) & ~7u) | BIT(10));    /* no decode, no bus mastering, no INTx */
	/* the BAR's size, the usual way (all ones, read back), with decoding off */
	wr(conf + 0x10, 0xffffffffu);
	{
		uint32_t mask = rd(conf + 0x10) & ~15u;

		bar_size = mask == 0 ? 0 : ~mask + 1;
	}
	say("mdm: 3: BAR0 is %u KB%s\n", bar_size >> 10, bar_size > 0x100000 ? " (only its first megabyte is mapped)" : "");
	if (bar_size == 0 || bar_size > 0x100000) {
		bar_size = bar_size == 0 ? 0 : 0x100000;
	}
	if (bar_size < 0x1000) {
		say("mdm: 3: a BAR of less than 4 KB is not the SDX55's\n");
		return false;
	}
	/* the BDF-to-SID table may hold anything after a reset: zero, with bus mastering off (as umi_pcie.c for PCIe0) */
	for (unsigned i = 0; i < 256; i++) {
		wr(parf + 0x2000 + 4 * i, 0);
	}
	wr(conf + 0x10, (uint32_t)BAR_PHYS | (bar0 & 15));
	if ((bar0 & 6) == 4) {
		wr(conf + 0x14, 0);
	}
	/* the SDX55's second BAR (BAR2, config 0x18, 64-bit, 4 KB) where Android puts it, right after BAR0 */
	if ((bar0 & 6) == 4) {
		uint32_t bar2 = rd(conf + 0x18), mask;

		wr(conf + 0x18, 0xffffffffu);
		mask = rd(conf + 0x18) & ~15u;
		say("mdm: 3: BAR2 %#x, %u KB\n", bar2, mask == 0 ? 0 : (~mask + 1) >> 10);
		if (mask != 0 && ~mask + 1 <= 0x1000) {
			wr(conf + 0x18, ((uint32_t)BAR_PHYS + 0x1000) | (bar2 & 15));
			if ((bar2 & 6) == 4) {
				wr(conf + 0x1c, 0);
			}
		} else {
			wr(conf + 0x18, bar2);
		}
	}
	if (!outbound(1, 0, BAR_PHYS, BAR_PHYS + 0xfffff, BAR_PHYS)) {
		return false;
	}
	wr(dbi + 4, 2);                                         /* the root bridge: memory decode only */
	wr(conf + 4, ((command & 0xffff) & ~7u) | 2 | BIT(10)); /* the endpoint: memory decode, never bus mastering */
	version = rd(bar + 8);
	bhi = rd(bar + 0x28);
	say("mdm: 3: MHI: length %#x, version %#x, config %#x, BHI at %#x, BHIe at %#x\n", rd(bar), version, rd(bar + 0x10), bhi,
	    rd(bar + 0x2c));
	if (bhi != 0 && bhi < 0x1000) {
		say("mdm: 3: BHI: version %#x, execution environment %#x (0 PBL, 1 SBL, 2 AMSS), status %#x\n", rd(bar + bhi + 4),
		    rd(bar + bhi + 0x28), rd(bar + bhi + 0x2c));
	}
	return true;
}

/* ---- the modem's view of memory: a context of the SMMU (hakios.camera.c's way; hakios.wifi.c's PTEs for PCIe) ---- */

#define SMMU_PHYS               0x15000000UL
#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR1           0x054
#define SMMU_SMR(n)             (0x800 + 4 * (n))
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
#define MDM_PTE                 (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)       /* hakios.wifi.c's RADIO_PTE */
/* boot-arg mdm_dma_cached=1: write-back cacheable (MAIR entry 1), inner shareable -- what Linux's io-pgtable makes
 * for a dma-coherent device (pcie2 is, and kona-mhi.dtsi asks for coherent page tables) */
#define MDM_PTE_CACHED          (3ull | 1ull << 2 | 1ull << 6 | 3ull << 8 | 1ull << 10 | 1ull << 11)
/*
 * boot-arg mdm_msi=1 (2026-11-13): the modem's MSI capability switched on before BHI, its writes going to the GIC's
 * register that raises an SPI, shown to the modem as a device's page at the last page of the window. The OnePlus 8 Pro's
 * port (github.com/dekefake/hackios-op8pro, docs/research/modem-sdx55.md step 4, the same SM8250 + SDX55 on PCIe 2) had
 * this PBL's 0xef0e0003 for the whole sbl1.mbn and then success with this and the cacheable mapping (our
 * mdm_dma_cached=1) changed at once; mdm_dma_cached=1 alone did not do it here (10-31). SPIs 960..991: nothing enables
 * them, so a write only makes one pending (the Wi-Fi's are 800..831, hakios.wifi.c RADIO_FIRST_SPI + 32).
 */
#define MDM_MSI_REGISTER        0x17a10040ull
#define MDM_MSI_SPI             960u
/*
 * (2026-11-26, WEEK-1121 N30) boot-arg mdm_irq=1 (with mdm_msi=1, and mdm_idle -- idle_set's): the modem's MHI
 * interrupts -- its event rings are told vectors 1-3 (lmi_mhi.c event_vectors), MHI's own is 0 -- each wake the
 * listen's thread. MDM_MSI_SPI (960) is past this GIC's last line (GICD_TYPER 0x7b041d: INTIDs to 959, run
 * 081521), so the MSI's writes went nowhere; with mdm_irq the MSI's data is MDM_IRQ_SPI instead -- the DT's
 * qcom,pcie2_msi block (GIC SPIs 832-863 = INTIDs 864-895; Wi-Fi's PCIe0 has 800-831) -- and SPI MDM_IRQ_SPI + v
 * is taken. From MDM_IDLE_AFTER_MS into the listen that thread then waits for one after every poll
 * (at most MDM_IRQ_WAIT_MS, or until the next HELLO / beat line) instead of mdm_idle's looks; a poll that took its
 * whole event budget polls again at once. If no interrupt has come by the first idle minute's end: mdm_idle's
 * looks as before. Masked in mdm_stop(). 0 / absent, the default: polled, as before.
 */
#define MDM_IRQ_SPI             864u
#define MDM_IRQ_VECTORS         7u
#define MDM_IRQ_WAIT_MS         1000u
static bool msi_on, mdm_irq_on;
static uint32_t mdm_irqs;
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid),
    void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);

/* the MSI's data: MDM_IRQ_SPI with mdm_irq=1, else MDM_MSI_SPI as before */
static uint32_t
mdm_msi_data(void)
{
	uint32_t want = 0;

	return PE_parse_boot_argn("mdm_irq", &want, sizeof(want)) && want != 0 ? MDM_IRQ_SPI : MDM_MSI_SPI;
}
#define MDM_PTE_DEVICE          (MDM_PTE | 2ull << 2 | 1ull << 53 | 1ull << 54)   /* MAIR entry 2 (Device-nGnRE), never executed */
#define MDM_STREAM              0x1d01u         /* kona-pcie.dtsi pcie2: iommu-map <0x100 &apps_smmu 0x1d01 1> */
#define MDM_WINDOW              0x20000000ull   /* kona-mhi.dtsi: qcom,iommu-dma-addr-pool <0x20000000 ...> */
#define MDM_WINDOW_SIZE         (64ull << 20)
#define MDM_THIRDS              ((uint32_t)(MDM_WINDOW_SIZE >> 21))
#define MDM_MSI_IOVA            (MDM_WINDOW + MDM_WINDOW_SIZE - 4096)   /* (mdm_msi=1: never handed out by mdm_allocate) */

static vm_offset_t smmu, smmu_second, smmu_context, smmu_contexts[128], tables;
static uint32_t smmu_match = ~0u, smmu_context_n, smmu_old_smr, smmu_old_s2cr;
static bool smmu_on, dma_on, dma_cached, msi_page;
static uint64_t window_next;
/* what mdm_allocate() handed out: where the modem sees it and where it is (for smmu_translation_check()) */
struct mdm_allocation { uint64_t iova, physical, size; };
static struct mdm_allocation allocations[128];
static unsigned allocation_count;

/* A free match register (none may already cover the stream) and a context no match register sends anything to,
 * switched off and without a fault. With hakios_smmu_lock held. */
static bool
smmu_find(void)
{
	bool used[256] = { false };
	uint32_t idr0, idr1, contexts, page, pages;

	if (smmu == 0 && (smmu = ml_io_map(SMMU_PHYS, 0x1000)) == 0) {
		return false;
	}
	idr0 = rd(smmu + SMMU_IDR0);
	idr1 = rd(smmu + SMMU_IDR1);
	contexts = idr1 & 0xff;
	page = idr1 >> 31 ? 0x10000 : 0x1000;
	pages = 2u << (idr1 >> 28 & 7);
	if (2 * pages * page != 0x100000 || contexts > 128 || (rd(smmu + SMMU_SCR0) & BIT(3))) {
		say("mdm: 4: the SMMU's layout is not the one known here (idr1 %#x, scr0 %#x)\n", idr1, rd(smmu + SMMU_SCR0));
		return false;
	}
	smmu_match = ~0u;
	say("mdm: 4: SMMU scr0 %#x (a stream nobody matches %s)\n", rd(smmu + SMMU_SCR0),
	    rd(smmu + SMMU_SCR0) & BIT(10) ? "faults" : "PASSES UNTRANSLATED");
	for (uint32_t n = 0; n < (idr0 & 0xff) && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n)), s2cr = rd(smmu + SMMU_S2CR(n));

		if (smr >> 31) {
			/* (any match of PCIe2's streams 0x1d00-0x1d01 said: one that passes them untranslated would let the
			 * modem read physical memory at its "address" -- 2026-10-31, the PBL refused what it read) */
			if ((((smr & 0x7fff) ^ 0x1d00) & ~((smr >> 16 & 0x7fff) | 1)) == 0) {
				say("mdm: 4: SMMU match register %u covers PCIe2's streams: smr %#x, s2cr %#x (%s, context %u)\n", n, smr,
				    s2cr, (s2cr >> 16 & 3) == 0 ? "translated" : (s2cr >> 16 & 3) == 1 ? "BYPASS" : "fault", s2cr & 0xff);
			}
			used[s2cr & 0xff] = true;
			if ((((smr & 0x7fff) ^ MDM_STREAM) & ~(smr >> 16 & 0x7fff)) == 0) {
				say("mdm: 4: SMMU match register %u (%#x) is somebody's for the modem's stream: left alone\n", n, smr);
				return false;
			}
		} else if (smmu_match == ~0u) {
			smmu_match = n;
			smmu_old_smr = smr;
			smmu_old_s2cr = s2cr;
		}
	}
	if (smmu_match == ~0u) {
		say("mdm: 4: the SMMU has no match register left\n");
		return false;
	}
	if (smmu_second == 0 && (smmu_second = ml_io_map(SMMU_PHYS + page, 0x1000)) == 0) {
		return false;
	}
	for (smmu_context_n = 0; smmu_context_n < contexts; smmu_context_n++) {
		if (used[smmu_context_n]) {
			continue;
		}
		if (smmu_contexts[smmu_context_n] == 0) {
			smmu_contexts[smmu_context_n] = ml_io_map(SMMU_PHYS + (uint64_t)(pages + smmu_context_n) * page, 0x1000);
		}
		smmu_context = smmu_contexts[smmu_context_n];
		if (smmu_context != 0 && !(rd(smmu_context + SMMU_CB_SCTLR) & 1) && !(rd(smmu_context + SMMU_CB_FSR) & SMMU_FSR_ALL)) {
			return true;
		}
	}
	smmu_match = ~0u;
	say("mdm: 4: the SMMU has no context left\n");
	return false;
}

static bool
smmu_put(vm_offset_t base, uint32_t offset, uint32_t value, uint32_t check)
{
	wr(base + offset, value);
	if ((rd(base + offset) & check) != (value & check)) {
		say("mdm: 4: SMMU %#x <- %#x, but it reads %#x\n", offset, value, rd(base + offset));
		return false;
	}
	return true;
}

static void
smmu_forget(void)
{
	wr(smmu_context + SMMU_CB_TLBIASID, smmu_context_n);
	wr(smmu_context + SMMU_CB_TLBSYNC, 1);
	for (unsigned i = 0; i < 100000 && (rd(smmu_context + SMMU_CB_TLBSTATUS) & 1); i++) {
	}
}

/* Tables of ours for the window (its pages filled in by mdm_allocate()), the context on, the stream through it. */
static bool
smmu_up(void)
{
	uint64_t *root, *second, table_root;
	bool ok;

	lck_mtx_lock(&hakios_smmu_lock);
	ok = smmu_find();
	if (ok && tables == 0) {
		ok = kmem_alloc(kernel_map, &tables, (2 + MDM_THIRDS) * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) ==
		    KERN_SUCCESS;
	}
	if (ok) {
		root = (uint64_t *)tables;
		second = (uint64_t *)(tables + 4096);
		root[MDM_WINDOW >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
		for (uint32_t t = 0; t < MDM_THIRDS; t++) {
			second[(MDM_WINDOW >> 21 & 0x1ff) + t] = kvtophys(tables + (2 + t) * 4096) | 3;
		}
		for (vm_offset_t line = tables; line < tables + (2 + MDM_THIRDS) * 4096; line += 64) {
			__asm__ volatile ("dc civac, %0" : : "r" (line));
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		table_root = kvtophys(tables) | (uint64_t)smmu_context_n << 48;
		say("mdm: 4: SMMU: context %u gets our tables for %llu MB at %#llx; match register %u sends stream %#x through it\n",
		    smmu_context_n, MDM_WINDOW_SIZE >> 20, MDM_WINDOW, smmu_match, MDM_STREAM);
		ok = smmu_put(smmu_context, SMMU_CB_SCTLR, 0, ~0u) && smmu_put(smmu_second, SMMU_CBA2R(smmu_context_n), 1, 1) &&
		    smmu_put(smmu_second, SMMU_CBAR(smmu_context_n), SMMU_CBAR_STAGE_1, 0x30000) &&
		    smmu_put(smmu_context, SMMU_CB_TCR2, SMMU_TCR2, 0) && smmu_put(smmu_context, SMMU_CB_TCR, SMMU_TCR_39_BITS, ~0u) &&
		    smmu_put(smmu_context, SMMU_CB_TTBR0, (uint32_t)table_root, ~0u) &&
		    smmu_put(smmu_context, SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32), ~0u) &&
		    smmu_put(smmu_context, SMMU_CB_TTBR1, 0, ~0u) && smmu_put(smmu_context, SMMU_CB_TTBR1 + 4, 0, ~0u) &&
		    smmu_put(smmu_context, SMMU_CB_MAIR0, SMMU_MAIR0, ~0u) && smmu_put(smmu_context, SMMU_CB_MAIR1, 0, ~0u);
	}
	if (ok) {
		wr(smmu_context + SMMU_CB_FSR, SMMU_FSR_ALL);
		smmu_forget();
		ok = smmu_put(smmu_context, SMMU_CB_SCTLR, SMMU_SCTLR_ON, 1);
		smmu_on = ok;
	}
	if (ok) {
		ok = smmu_put(smmu, SMMU_S2CR(smmu_match), smmu_context_n, 0x300ff) &&
		    smmu_put(smmu, SMMU_SMR(smmu_match), 1u << 31 | MDM_STREAM, ~0u);
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	return ok;
}

static void
smmu_faults(void)
{
	uint32_t status, global;

	if (!smmu_on) {
		return;
	}
	status = rd(smmu_context + SMMU_CB_FSR);
	global = rd(smmu + SMMU_SGFSR);
	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		say("mdm: the SMMU has refused the modem nothing (context %u)\n", smmu_context_n);
		return;
	}
	say("mdm: THE SMMU HAS REFUSED A REQUEST OF THE MODEM'S: context %u status %#x, address %#llx, syndrome %#x; global "
	    "status %#x, stream %#x\n", smmu_context_n, status,
	    (uint64_t)rd(smmu_context + SMMU_CB_FAR + 4) << 32 | rd(smmu_context + SMMU_CB_FAR), rd(smmu_context + SMMU_CB_FSYNR0),
	    global, rd(smmu + SMMU_SGFSYNR1));
}

/* As found: the match register, then the context. `leaving`: on the way back to the loader, no lock, no saying. */
static void
smmu_down(bool leaving)
{
	if (smmu_match == ~0u) {
		return;
	}
	if (!leaving) {
		smmu_faults();
		lck_mtx_lock(&hakios_smmu_lock);
	}
	wr(smmu + SMMU_SMR(smmu_match), smmu_old_smr);
	wr(smmu + SMMU_S2CR(smmu_match), smmu_old_s2cr);
	if (smmu_on) {
		uint32_t fsr = rd(smmu_context + SMMU_CB_FSR) & SMMU_FSR_ALL;

		wr(smmu_context + SMMU_CB_SCTLR, 0);
		smmu_forget();
		if (fsr != 0) {
			wr(smmu_context + SMMU_CB_FSR, fsr);
		}
	}
	smmu_on = false;
	smmu_match = ~0u;
	if (!leaving) {
		lck_mtx_unlock(&hakios_smmu_lock);
		say("mdm: the SMMU's match register and context put back as they were found\n");
	}
}

/*
 * MHI's memory (lmi_mhi.h): in one physical piece, seen by the modem at the next addresses of the window and by
 * us through an uncached mapping (lx_os_radio_memory()'s way), so that neither side's caches stand between.
 * Handed out upwards, never taken back: the modem may still use what it was given.
 */
static int
mdm_allocate(__unused void *context, size_t size, struct lmi_mhi_dma *dma)
{
	vm_offset_t cached = 0, uncached;
	uint64_t physical;

	size = round_page(size);
	if (!smmu_on || window_next + size > MDM_WINDOW_SIZE - (msi_page ? 4096 : 0)) {
		return ENOMEM;
	}
	if (kmem_alloc_contig(kernel_map, &cached, size, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		say("mdm: no %lu KB of memory in one piece\n", (unsigned long)(size >> 10));
		return ENOMEM;
	}
	physical = kvtophys(cached);
	for (vm_offset_t line = cached; line < cached + size; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	if (dma_cached) {
		uncached = cached;                      /* (the cached view is the one used: mdm_sync() cleans it) */
	} else if ((uncached = ml_io_map_unmappable(physical, size, VM_WIMG_WCOMB)) == 0) {
		return ENOMEM;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	if (!smmu_on || window_next + size > MDM_WINDOW_SIZE - (msi_page ? 4096 : 0)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return ENOMEM;
	}
	for (uint64_t offset = 0; offset < size; offset += 4096) {
		uint64_t at = window_next + offset;
		uint64_t *third = (uint64_t *)(tables + (2 + (at >> 21)) * 4096);

		third[at >> 12 & 0x1ff] = (physical + offset) | (dma_cached ? MDM_PTE_CACHED : MDM_PTE);
		__asm__ volatile ("dc civac, %0" : : "r" (&third[at >> 12 & 0x1ff]));
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	smmu_forget();
	dma->bytes = (void *)uncached;
	dma->address = MDM_WINDOW + window_next;
	dma->size = size;
	if (allocation_count < sizeof(allocations) / sizeof(allocations[0])) {
		allocations[allocation_count++] = (struct mdm_allocation){ dma->address, physical, size };
	}
	window_next += size;
	lck_mtx_unlock(&hakios_smmu_lock);
	return 0;
}

static vm_offset_t sat_ctx_va;
static vm_offset_t sat_buf_va;
static uint64_t sat_buf_iova;

static bool
mdm_map_smmu_contig_mode(uint64_t phys, uint32_t size, uint64_t *iova_out, const char *who, bool cached)
{
	uint64_t rounded = round_page(size);
	uint64_t iova;

	if (phys == 0 || (phys & 0xfff) != 0 || size == 0 || iova_out == NULL) {
		return false;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	if (!smmu_on || tables == 0 || window_next + rounded > MDM_WINDOW_SIZE - (msi_page ? 4096 : 0)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	bool is_device = (phys < 0x80000000ull);
	uint64_t pte = is_device ? MDM_PTE_DEVICE : (cached ? MDM_PTE_CACHED : MDM_PTE);

	iova = MDM_WINDOW + window_next;
	for (uint64_t offset = 0; offset < rounded; offset += 4096) {
		uint64_t at = window_next + offset;
		uint64_t *third = (uint64_t *)(tables + (2 + (at >> 21)) * 4096);

		third[at >> 12 & 0x1ff] = (phys + offset) | pte;
		__asm__ volatile ("dc civac, %0" : : "r" (&third[at >> 12 & 0x1ff]));
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	smmu_forget();
	if (allocation_count < sizeof(allocations) / sizeof(allocations[0])) {
		allocations[allocation_count++] = (struct mdm_allocation){ iova, phys, rounded };
	}
	window_next += rounded;
	lck_mtx_unlock(&hakios_smmu_lock);
	*iova_out = iova;
	if (who != NULL) {
		say("mdm: mapped %s phys=%#llx bytes=%#x at mdm_iova=%#llx (%s)\n",
		    who, (unsigned long long)phys, size, (unsigned long long)iova,
		    is_device ? "device" : (cached ? "cached" : "uncached"));
	}
	return true;
}

static bool
mdm_map_smmu_contig(uint64_t phys, uint32_t size, uint64_t *iova_out, const char *who)
{
	return mdm_map_smmu_contig_mode(phys, size, iova_out, who, dma_cached);
}

static bool
mdm_map_voice_mailbox(uint64_t phys, uint32_t size, uint64_t *iova_out)
{
	/* Match ADSP AUDIO_PTE (Non-Cacheable MAIR 0) so shared mailbox accesses stay coherent in DRAM. */
	return mdm_map_smmu_contig_mode(phys, size, iova_out, "voice mailbox", false);
}

static bool
sat_map_contig(uint64_t phys, uint32_t size, uint64_t *iova_out)
{
	uint64_t start = phys & ~0xfffull;
	uint64_t off = phys - start;
	uint64_t iova = 0;

	if (size == 0 || off + size < size) {
		return false;
	}
	if (!mdm_map_smmu_contig_mode(start, (uint32_t)(off + size), &iova, "mhi_sat", false)) {
		return false;
	}
	if (start == 0x80b40000ull && sat_ctx_va == 0) {
		sat_ctx_va = ml_io_map_unmappable(start, 0x1000, VM_WIMG_WCOMB);
	}
	if (start == 0x80b00000ull) {
		sat_buf_iova = iova;
		if (sat_buf_va == 0) {
			sat_buf_va = ml_io_map_unmappable(start, 0x40000, VM_WIMG_WCOMB);
		}
	}
	*iova_out = iova + off;
	return true;
}

/*
 * boot-arg mdm_ats=1 (diagnosis): the SMMU's own address translation (MMU-500's ATS1PR in the context bank, the
 * answer in its PAR) of every page of the first piece of the window -- the BHI image -- set beside the physical
 * pages behind it. Our hash of the image reads it through the CPU; a table entry that sent some page of it
 * elsewhere would hand the modem other bytes without a fault.
 */
#define SMMU_IDR0_ATOSNS        (1u << 26)
#define SMMU_CB_PAR             0x50
#define SMMU_CB_ATS1PR          0x800
#define SMMU_CB_ATSR            0x8f0

static void
smmu_translation_check(void)
{
	const struct mdm_allocation *a = &allocations[0];
	unsigned right = 0, elsewhere = 0, faults = 0, busy = 0;
	uint64_t first_par = 0;

	if (allocation_count == 0 || !smmu_on) {
		return;
	}
	if (rd(smmu + SMMU_IDR0) & SMMU_IDR0_ATOSNS) {
		say("mdm: 4: the SMMU has no address translation operations (idr0 %#x)\n", rd(smmu + SMMU_IDR0));
		return;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	for (uint64_t offset = 0; offset < a->size; offset += 4096) {
		uint64_t va = a->iova + offset, par;
		unsigned spin = 0;

		/* (one 64-bit write: the write is what starts the operation) */
		*(volatile uint64_t *)(smmu_context + SMMU_CB_ATS1PR) = va;
		__asm__ volatile ("dsb sy" ::: "memory");
		while ((rd(smmu_context + SMMU_CB_ATSR) & 1) && spin < 100000) {
			spin++;
		}
		if (spin == 100000) {
			busy++;
			break;
		}
		par = rd(smmu_context + SMMU_CB_PAR) | (uint64_t)rd(smmu_context + SMMU_CB_PAR + 4) << 32;
		if (offset == 0) {
			first_par = par;
		}
		if (par & 1) {
			if (faults++ < 3) {
				say("mdm: 4: translation of %#llx FAULTS: PAR %#llx\n", va, par);
			}
		} else if ((par & 0xfffffffff000ull) != a->physical + offset) {
			if (elsewhere++ < 4) {
				say("mdm: 4: %#llx TRANSLATES TO %#llx, its page is at %#llx\n", va, par & 0xfffffffff000ull, a->physical + offset);
			}
		} else {
			right++;
		}
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	say("mdm: 4: the SMMU's own translation of the image's %llu pages (%#llx -> %#llx): %u right, %u elsewhere, "
	    "%u faults%s; PAR of the first %#llx\n", a->size >> 12, a->iova, a->physical, right, elsewhere, faults,
	    busy ? ", THE OPERATION NEVER FINISHED" : "", first_par);
}

/* PCIe2's requests from the endpoint (bus 1, devfn 0) through the SMMU as stream 0x1d01: umi_pcie_enable_dma()'s
 * route (CRC-8 of the BDF picks the table's entry; BDF, SID offset 1), translation instead of the bypass, then bus
 * mastering on. */
static bool
dma_route(void)
{
	static const uint8_t bdf[] = { 1, 0 };
	uint8_t hash = 0;
	uint32_t route, old, command;

	for (unsigned i = 0; i < sizeof(bdf); i++) {
		hash ^= bdf[i];
		for (unsigned b = 0; b < 8; b++) {
			hash = (uint8_t)((hash << 1) ^ ((hash & 0x80) ? 7 : 0));
		}
	}
	route = 0x2000 + 4u * hash;
	old = rd(parf + route);
	if (old != 0 && old != 0x01000100) {
		say("mdm: 4: PCIe2's BDF-to-SID entry %#x holds %#x already\n", route, old);
		return false;
	}
	wr(parf + route, 0x01000100);
	update(parf + 0x2c00, 1, 0);
	command = rd(conf + 4);
	if (rd(parf + route) != 0x01000100 || (rd(parf + 0x2c00) & 1) || command == UINT32_MAX || (command & 7) != 2) {
		say("mdm: 4: PCIe2's route did not take (entry %#x, configuration %#x, command %#x)\n", rd(parf + route),
		    rd(parf + 0x2c00), command);
		return false;
	}
	/*
	 * PCIe2's way to the memory (Linux's sm8250 interconnect: xm_pcie3_modem -> qns_pcie_modem_mem_noc, BCM SN12, which
	 * nothing keeps alive) voted for, as Android's MHI does before its BHI (msm-bus 108 -> 512, by link speed)
	 */
	{
		int vote = umi_rpmh_bcm_vote("SN12", 0x3fff, 0x3fff);

		say("mdm: 4: the bus vote for PCIe2's way to the memory (BCM SN12): %s (%d)\n", vote == 0 ? "taken" : "NOT TAKEN", vote);
	}
	wr(dbi + 4, 6);                                         /* the root bridge: memory, bus mastering */
	wr(conf + 4, (command & 0xffff) | 4);                   /* the endpoint: bus mastering */
	dma_on = true;
	say("mdm: 4: bus mastering on: the modem reaches our memory as stream %#x (command %#x)\n", MDM_STREAM, rd(conf + 4));
	return (rd(conf + 4) & 7) == 6;
}

/* In interrupt context (mdm_irq=1, N30): one of the modem's MHI vectors -- the listen's thread is told. */
static void
mdm_irq_arrived(__unused void *context, __unused uint32_t intid)
{
	os_atomic_inc(&mdm_irqs, relaxed);
	thread_wakeup((event_t)&mdm_irqs);
}

/* (mdm_irq=1) the vectors taken; false (and nothing taken) where they cannot be */
static bool
mdm_irq_attach(void)
{
	uint32_t want = 0;

	if (!PE_parse_boot_argn("mdm_irq", &want, sizeof(want)) || want == 0) {
		return false;
	}
	if (!msi_on) {
		say("mdm: 6: irq: mdm_irq=1 wants the MSI on (mdm_msi=1): looked at as before\n");
		return false;
	}
	for (unsigned v = 0; v < MDM_IRQ_VECTORS; v++) {
		kern_return_t kr = gic_v3_spi_attach(MDM_IRQ_SPI + v, true, mdm_irq_arrived, NULL);

		if (kr == KERN_NAME_EXISTS) {
			gic_v3_spi_unmask(MDM_IRQ_SPI + v);       /* (taken in an earlier start) */
		} else if (kr != KERN_SUCCESS) {
			say("mdm: 6: irq: vector %u (SPI %u) cannot be taken (%d): looked at as before\n", v, MDM_IRQ_SPI + v, kr);
			for (unsigned w = 0; w < v; w++) {
				gic_v3_spi_mask(MDM_IRQ_SPI + w);
			}
			return false;
		}
	}
	say("mdm: 6: irq: the modem's MHI vectors 0-%u (SPIs %u-%u) wake the listen; it waits for one after each poll, "
	    "at most %u ms (mdm_irq)\n", MDM_IRQ_VECTORS - 1, MDM_IRQ_SPI, MDM_IRQ_SPI + MDM_IRQ_VECTORS - 1, MDM_IRQ_WAIT_MS);
	return true;
}

static void
mdm_irq_mask(void)
{
	for (unsigned v = 0; mdm_irq_on && v < MDM_IRQ_VECTORS; v++) {
		gic_v3_spi_mask(MDM_IRQ_SPI + v);
	}
	mdm_irq_on = false;
}

/* The modem stopped (PERST), what it was given put back. `leaving`: lmi_mdm_quiesce(), the other cores stopped. */
static void
mdm_stop(bool leaving)
{
	mdm_irq_mask();                                 /* (mdm_irq: masked only -- a detach waits for handlers) */
	if (dma_on) {
		wr(dbi + 4, 2);                                 /* nothing upstream through the root bridge */
	}
	if (pcie2_powered) {
		update(parf + 0x1b0, BIT(8), 0);        /* LTSSM off before PERST */
	}
	gpio_out(GPIO_AP2MDM_STATUS, false, 0);
	gpio_out(GPIO_PERST, false, 1);
	for (unsigned i = 0; i < 4000; i++) {           /* (a millisecond or so, no timer needed) */
		(void)rd(tlmm + GPIO_PERST * 0x1000);
	}
	if (!leaving && pcie2_powered) {
		update(gcc + 0x52010, BIT(15), 0);      /* PIPE clock off so restart cleanly resets PHY/BCR */
	}
	dma_on = false;
	smmu_down(leaving);
}

/* ---- MHI and Sahara over it (bsd/dev/lmi_mhi.c) --------------------------------------------------------- */

#define MDM_IMAGES      32
static struct { uint32_t id; char name[40]; } images[MDM_IMAGES];
static unsigned image_count;
static char bhi_name[40];
static struct lmi_mhi mhi;
static struct lmi_mhi_io mhi_io;

static uint32_t
mhi_read(__unused void *context, uint32_t offset)
{
	return offset < bar_size && !(offset & 3) ? rd(bar + offset) : UINT32_MAX;
}

static void
mhi_write(__unused void *context, uint32_t offset, uint32_t value)
{
	if (offset < bar_size && !(offset & 3)) {
		wr(bar + offset, value);
	}
}

static void
mhi_delay(__unused void *context, unsigned us)
{
	delay(us);
}

/* (mdm_dma_cached=1: what we wrote cleaned to the point of coherency, for a device that does not snoop after all) */
static void
mdm_sync(__unused void *context, const struct lmi_mhi_dma *dma)
{
	if (!dma_cached) {
		return;
	}
	for (vm_offset_t line = (vm_offset_t)dma->bytes & ~(vm_offset_t)63; line < (vm_offset_t)dma->bytes + dma->size; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
mhi_say(__unused void *context, const char *what, uint64_t a, uint64_t b, uint64_t c)
{
	say("mdm: %s %#llx %#llx %#llx\n", what, a, b, c);
}

/* fw/sdx55m/sahara.txt (devices/redmi-k40/sdx55m-sahara.txt): "bhi FILE", "ID FILE", '#' to the end of a line. */
static bool
config_load(void)
{
	uint64_t size = 0;
	/*
 * sahara.txt is looked for in the phone's modem partition first, like the images it names: the
 * partition's image/sdx55m/ does not hold it (it is this port's own file), so the system image is where
 * it comes from -- but a development image can carry it, and the partition's presence is what says the
 * firmware itself will be found.
 */
const char *text = (const char *)hakios_image_file("fw", "sdx55m/sahara.txt", &size, NULL), *end;

	if (text == NULL) {
		say("mdm: 4: no fw/sdx55m/sahara.txt in the system image (MODEM=1 with ~/hk/fw-modem)\n");
		return false;
	}
	end = text + size;
	image_count = 0;
	bhi_name[0] = 0;
	for (const char *p = text; p < end;) {
		const char *line_end = p, *q, *name;
		char word[8];
		unsigned n = 0, length;

		while (line_end < end && *line_end != '\n') {
			line_end++;
		}
		for (q = p; q < line_end && (*q == ' ' || *q == '\t'); q++) {
		}
		while (q < line_end && *q != ' ' && *q != '\t' && *q != '#' && n < sizeof(word) - 1) {
			word[n++] = *q++;
		}
		word[n] = 0;
		while (q < line_end && (*q == ' ' || *q == '\t')) {
			q++;
		}
		for (name = q, length = 0; q < line_end && *q != ' ' && *q != '\t' && *q != '#' && *q != '\r'; q++) {
			length++;
		}
		if (n != 0 && word[0] != '#' && length > 0 && length < sizeof(bhi_name)) {
			if (strcmp(word, "bhi") == 0) {
				memcpy(bhi_name, name, length);
				bhi_name[length] = 0;
			} else if (word[0] >= '0' && word[0] <= '9' && image_count < MDM_IMAGES) {
				images[image_count].id = (uint32_t)strtoul(word, NULL, 10);
				memcpy(images[image_count].name, name, length);
				images[image_count].name[length] = 0;
				image_count++;
			}
		}
		p = line_end + 1;
	}
	say("mdm: 4: sahara.txt: the SBL is %s, %u images by id\n", bhi_name[0] ? bhi_name : "NOT NAMED", image_count);
	return bhi_name[0] != 0;
}

/* (hakios.lmi_mdm_fat.c) the phone's own `modem` partition: a FAT16 volume whose image/sdx55m/ has the
 * SDX55's firmware -- 88.6 MB of it, which no RAM image should carry. Read first; the system image's
 * fw/sdx55m/ is the fallback (a development image with a few files in it). */
struct mdm_fat_file { uint32_t first_cluster; uint32_t size; };
extern bool mdm_fat_mount(void);
extern bool mdm_fat_find(const char *want, struct mdm_fat_file *out);
extern bool mdm_fat_read(const struct mdm_fat_file *file, uint64_t offset, void *dst, uint64_t len);

static bool fat_tried;

/*
 * The modem's file systems are its own partitions, not files in the firmware's image/ directory: the
 * firmware partition carries 512-byte stubs for ids 16/17/20, and a modem that boots with those spends
 * minutes pulling every carrier configuration before DMS leaves "not ready" (QMI error 52). The real
 * ones are the partitions `mdm1m9kefs1/2/3` (8 MB each here; 2 MB on the OnePlus 8 Pro, whose port
 * found this first: docs/research/modem-sdx55.md, "EFS images"). Read only, always: they hold this
 * phone's IMEI and calibration.
 */
static const char *const efs_partition[] = { "mdm1m9kefs1", "mdm1m9kefs2", "mdm1m9kefs3" };

extern int hakios_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst, uint64_t len, uint64_t *bytes);

/* (the Sahara id of the EFS image named, or 0) */
static const char *
efs_partition_for(const char *name)
{
	if (strcmp(name, "efs1.bin") == 0) {
		return efs_partition[0];
	}
	if (strcmp(name, "efs2.bin") == 0) {
		return efs_partition[1];
	}
	if (strcmp(name, "efs3.bin") == 0) {
		return efs_partition[2];
	}
	return NULL;
}

/* the whole of a partition, in memory; NULL when it is not there or has nothing in it */
static const uint8_t *
partition_image(const char *partition, uint64_t *size)
{
	uint64_t bytes = 0;
	uint8_t *buffer = NULL;

	if (hakios_ufs_read_partition(partition, 0, NULL, 0, &bytes) != 0 || bytes == 0) {
		return NULL;
	}
	if (kmem_alloc(kernel_map, (vm_offset_t *)&buffer, round_page(bytes),
	    KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return NULL;
	}
	if (hakios_ufs_read_partition(partition, 0, buffer, bytes, NULL) != 0) {
		kmem_free(kernel_map, (vm_offset_t)buffer, round_page(bytes));
		return NULL;
	}
	say("mdm: %s: %llu bytes from its own partition (not the firmware's stub)\n", partition,
	    (unsigned long long)bytes);
	*size = bytes;
	return buffer;
}

static const uint8_t *
image_named(const char *name, uint64_t *size)
{
	char path[64];

	snprintf(path, sizeof(path), "sdx55m/%s", name);
	{
		const char *efs = efs_partition_for(name);

		if (efs != NULL) {
			const uint8_t *data = partition_image(efs, size);

			if (data != NULL) {
				return data;
			}
			say("mdm: %s: not there; the firmware's copy is served instead\n", efs);
		}
	}
	if (!fat_tried) {
		fat_tried = true;
		if (mdm_fat_mount()) {
			say("mdm: the firmware is read from the phone's own modem partition (FAT16, image/sdx55m/)\n");
		} else {
			say("mdm: no modem partition to read (the system image's fw/sdx55m/ is tried)\n");
		}
	}
	if (fat_tried) {
		char want[96];
		struct mdm_fat_file file;

		snprintf(want, sizeof(want), "image/sdx55m/%s", name);
		if (mdm_fat_find(want, &file) && file.size != 0) {
			uint8_t *buffer = NULL;

			if (kmem_alloc(kernel_map, (vm_offset_t *)&buffer, round_page(file.size),
			    KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
				if (mdm_fat_read(&file, 0, buffer, file.size)) {
					*size = file.size;
					say("mdm: %s: %u bytes from the modem partition\n", name, file.size);
					return buffer;
				}
				kmem_free(kernel_map, (vm_offset_t)buffer, round_page(file.size));
				say("mdm: %s: the modem partition gave a short read\n", name);
			}
		}
	}
	return hakios_image_file("fw", path, size, NULL);
}

static const uint8_t *
mdm_image(__unused void *context, uint64_t id, uint64_t *size)
{
	for (unsigned i = 0; i < image_count; i++) {
		if (images[i].id == id) {
			const uint8_t *data = image_named(images[i].name, size);

			say("mdm: 5: the SBL asks for image %llu: %s, %s%llu bytes\n", id, images[i].name, data ? "" : "NOT IN fw/sdx55m, ",
			    data ? *size : 0);
			return data;
		}
	}
	say("mdm: 5: the SBL asks for image %llu, which sahara.txt does not name\n", id);
	return NULL;
}

/*
 * Both ends' PCIe error state (did the modem's reads come back whole?): the endpoint's PCI Express capability (found
 * through its list: device control/status -- the correctable, non-fatal, fatal and unsupported-request flags, MPS,
 * MRRS -- and the link status) and its AER (extended capability 1: uncorrectable/correctable status, the header log
 * of the first error); the root port's the same (DWC: capability at 0x70, AER at 0x100).
 */
static void
pcie_errors(const char *when)
{
	uint32_t ep_id = rd(conf);

	if (ep_id != UINT32_MAX) {
		uint32_t at = rd(conf + 0x34) & 0xfc, pcie = 0, aer = 0, msi = 0;

		for (unsigned n = 0; at >= 0x40 && at < 0x100 && n < 32; n++) {
			uint32_t head = rd(conf + at);

			if (head == UINT32_MAX) {
				break;
			}
			if ((head & 0xff) == 0x10) {
				pcie = at;
			} else if ((head & 0xff) == 0x05) {
				msi = at;
			}
			at = (head >> 8) & 0xfc;
		}
		for (unsigned n = 0, x = 0x100; x >= 0x100 && x < 0x1000 && n < 32; n++) {
			uint32_t head = rd(conf + x);

			if (head == 0 || head == UINT32_MAX) {
				break;
			}
			if ((head & 0xffff) == 1) {
				aer = x;
				break;
			}
			x = head >> 20;
		}
		if (pcie != 0) {
			uint32_t dev = rd(conf + pcie + 8), link = rd(conf + pcie + 0x10);

			say("mdm: %s: endpoint device control/status %#x (status: correctable %u, non-fatal %u, fatal %u, UR %u; MPS %u, "
			    "MRRS %u), link status Gen%u x%u\n", when, dev, dev >> 16 & 1, dev >> 17 & 1, dev >> 18 & 1, dev >> 19 & 1,
			    128u << (dev >> 5 & 7), 128u << (dev >> 12 & 7), link >> 16 & 0xf, link >> 20 & 0x3f);
		}
		if (msi != 0) {
			say("mdm: %s: endpoint MSI control %#x (%s)\n", when, rd(conf + msi) >> 16, rd(conf + msi) & (1u << 16) ? "on" : "off");
		}
		if (aer != 0) {
			say("mdm: %s: endpoint AER: uncorrectable %#x (mask %#x), correctable %#x, header log %#x %#x %#x %#x\n", when,
			    rd(conf + aer + 4), rd(conf + aer + 8), rd(conf + aer + 0x10), rd(conf + aer + 0x1c), rd(conf + aer + 0x20),
			    rd(conf + aer + 0x24), rd(conf + aer + 0x28));
		}
	} else {
		say("mdm: %s: endpoint config unreachable (%#x)\n", when, ep_id);
	}
	{
		uint32_t dev = rd(dbi + 0x78);

		say("mdm: %s: root device control/status %#x (status: correctable %u, non-fatal %u, fatal %u, UR %u; MPS %u, "
		    "MRRS %u); root AER (if at 0x100: %#x): uncorrectable %#x, correctable %#x, root status %#x\n", when, dev,
		    dev >> 16 & 1, dev >> 17 & 1, dev >> 18 & 1, dev >> 19 & 1, 128u << (dev >> 5 & 7), 128u << (dev >> 12 & 7),
		    rd(dbi + 0x100), rd(dbi + 0x104), rd(dbi + 0x110), rd(dbi + 0x130));
	}
}

static void
mdm_link_diag(const char *when)
{
	uint32_t dbi_link = rd(dbi + 0x80);
	uint32_t ltssm = pcie2_powered ? rd(parf + 0x24) : UINT32_MAX;
	uint32_t ep_id = rd(conf);

	say("mdm: %s: at %llu ms: MDM2AP_STATUS %d, MDM2AP_ERRFATAL %d, root link %#x (DLLLA=%u), LTSSM %#x, ep %#x\n",
	    when, since_reset_ms(), gpio_in(GPIO_MDM2AP_STATUS), gpio_in(GPIO_MDM2AP_ERRFATAL),
	    dbi_link, (dbi_link >> 29) & 1u, ltssm, ep_id);
	pcie_errors(when);
	smmu_faults();
}

/*
 * mdm_msi=1: the GIC's SETSPI page put at the window's last page (a device's page, MAIR entry 2), then the endpoint's
 * MSI capability given that address and the data MDM_MSI_SPI, with every vector it offers, and switched on -- the
 * OnePlus 8 Pro port's msi_enable() (see MDM_MSI_REGISTER). Before BHI: the PBL probably raises its completion
 * interrupt and fails the transfer when it cannot. Returns whether the capability was there and is on.
 */
static bool
msi_enable(void)
{
	uint32_t at = rd(conf + 0x34) & 0xfc;

	if (!msi_page) {
		uint64_t offset = MDM_MSI_IOVA - MDM_WINDOW;
		uint64_t *third = (uint64_t *)(tables + (2 + (offset >> 21)) * 4096);

		if (window_next > offset) {
			say("mdm: 4: msi: the window's last page is already handed out: no MSI\n");
			return false;
		}
		third[offset >> 12 & 0x1ff] = (MDM_MSI_REGISTER & ~0xfffull) | MDM_PTE_DEVICE;
		__asm__ volatile ("dc civac, %0" : : "r" (&third[offset >> 12 & 0x1ff]));
		__asm__ volatile ("dsb sy" ::: "memory");
		smmu_forget();
		msi_page = true;
		say("mdm: 4: msi: THE MODEM'S SMMU CONTEXT GETS AN ENTRY for the GIC's SETSPI register (%#llx) at %#llx, as a "
		    "device's page\n", MDM_MSI_REGISTER, MDM_MSI_IOVA);
	}
	for (unsigned n = 0; at >= 0x40 && at < 0x100 && n < 32; n++) {
		uint32_t head = rd(conf + at);

		if ((head & 0xff) == 0x05) {
			uint32_t control = head >> 16;
			bool wide = (control & 0x80) != 0;
			uint64_t address = MDM_MSI_IOVA + (MDM_MSI_REGISTER & 0xfff);
			uint32_t on = (control & ~0x70u) | (control >> 1 & 7u) << 4 | 1u;   /* MME = MMC: all it offers; enable */

			wr(conf + at + 4, (uint32_t)address);
			if (wide) {
				wr(conf + at + 8, (uint32_t)(address >> 32));
				wr(conf + at + 12, mdm_msi_data());
			} else {
				wr(conf + at + 8, mdm_msi_data());
			}
			wr(conf + at, (head & 0xffffu) | on << 16);
			say("mdm: 4: msi: capability at %#x (control %#x -> %#x, %s, %u vector%s): address %#llx, data %u\n", at,
			    control, rd(conf + at) >> 16, wide ? "64-bit" : "32-bit", 1u << (control >> 1 & 7),
			    (control >> 1 & 7) ? "s" : "", address, mdm_msi_data());
			return (rd(conf + at) >> 16 & 1) != 0;
		}
		at = (head >> 8) & 0xfc;
	}
	say("mdm: 4: msi: the endpoint has no MSI capability\n");
	return false;
}

static const uint8_t *sbl;
static uint64_t sbl_size;

/* sahara.txt and the SBL read before the modem is reset (step 2): from the reset to BHI only the hardware's work */
static bool
images_ready(void)
{
	if (!config_load()) {
		return false;
	}
	if ((sbl = image_named(bhi_name, &sbl_size)) == NULL) {
		say("mdm: 4: no fw/sdx55m/%s\n", bhi_name);
		return false;
	}
	{
		/* (the file as the kernel has it, FNV-1a: sbl1.mbn of ~/hk/fw-modem is 548056 bytes, 0xa4dfb904) */
		uint32_t hash = 2166136261u;

		for (uint64_t i = 0; i < sbl_size; i++) {
			hash = (hash ^ sbl[i]) * 16777619u;
		}
		say("mdm: 4: %s: %llu bytes, FNV-1a %#x, first bytes %02x %02x %02x %02x\n", bhi_name, sbl_size, hash, sbl[0],
		    sbl[1], sbl[2], sbl[3]);
	}
	return true;
}

static bool
step_mhi(void)
{
	static const struct lmi_mhi_known known[] = {
		{ 2, LMI_MHI_TO_DEVICE, 1 }, { 3, LMI_MHI_FROM_DEVICE, 1 }, { 25, LMI_MHI_FROM_DEVICE, 1 },
		{ 4, LMI_MHI_TO_DEVICE, 1 }, { 5, LMI_MHI_FROM_DEVICE, 1 },
		{ 10, LMI_MHI_TO_DEVICE, 1 }, { 11, LMI_MHI_FROM_DEVICE, 1 },
		{ 20, LMI_MHI_TO_DEVICE, 2 }, { 21, LMI_MHI_FROM_DEVICE, 2 },
		{ 100, LMI_MHI_TO_DEVICE, 4 }, { 101, LMI_MHI_FROM_DEVICE, 5 },
	};
	uint64_t size = sbl_size;
	uint32_t ee = ~0u;
	int error;

	say("mdm: 4: the SMMU, bus mastering, MHI: the SBL through BHI, READY, M0\n");
	if (sbl == NULL) {
		return false;
	}
	{
		uint32_t cached_dma = 0;

		dma_cached = PE_parse_boot_argn("mdm_dma_cached", &cached_dma, sizeof(cached_dma)) && cached_dma != 0;
		say("mdm: 4: the modem's memory: %s\n", dma_cached ? "CACHED, write-back cacheable and inner shareable to the SMMU "
		    "(mdm_dma_cached=1, Android's way for a dma-coherent device)" : "uncached, non-cacheable to the SMMU (the Wi-Fi's way)");
	}
	if (!smmu_up() || !dma_route()) {
		return false;
	}
	{
		uint32_t want_msi = 0;

		if (PE_parse_boot_argn("mdm_msi", &want_msi, sizeof(want_msi)) && want_msi != 0) {
			msi_on = msi_enable();
		} else {
			say("mdm: 4: msi: left off (mdm_msi=1 switches it on before BHI)\n");
		}
	}
	/* (in the structure's order: "say" is this file's macro for hakios_tl, so no designators) */
	mhi_io = (struct lmi_mhi_io){ NULL, bar_size, MDM_WINDOW, MDM_WINDOW + MDM_WINDOW_SIZE - 1, mhi_read, mhi_write,
		                         mdm_allocate, mhi_delay, mhi_say, mdm_sync };
	memset(&mhi, 0, sizeof(mhi));
	mhi.use_hw_events = mdm_cc;
	error = lmi_mhi_probe(&mhi, &mhi_io);
	{
		/* boot-arg mdm_bhi_probe=1 (diagnosis): BHI given an address of the window with nothing mapped behind it --
		 * if the modem's reads go through our context, it records a fault there */
		uint32_t probe = 0;

		if (PE_parse_boot_argn("mdm_bhi_probe", &probe, sizeof(probe)) && probe != 0) {
			mhi.bhi_probe = MDM_WINDOW + MDM_WINDOW_SIZE - 0x100000;
		}
	}
	if (error == 0) {
		error = lmi_mhi_execution_environment(&mhi, &ee);
	}
	if (error == 0 && ee != LMI_MHI_EE_PBL) {
		say("mdm: 4: the modem is in execution environment %u, not its boot ROM: no BHI\n", ee);
		error = EBUSY;
	}
	if (error == 0) {
		const uint8_t *image = sbl;
		uint32_t corrupt = 0, ats = 0;

		/*
		 * boot-arg mdm_bhi_corrupt=N (diagnosis: which of the PBL's checks gives 0xef0e0003?): the image given with
		 * 1 the ELF magic's first byte flipped, 2 one byte flipped inside the first loaded segment (file offset
		 * 0x10000), 3 one byte flipped in the signature at the end, 4 only its first 64 KB, 5 one byte flipped at
		 * the file offset mdm_bhi_corrupt_at= says. (2026-10-31: 2 answers 0xef0a0105 after 26 ms -- a segment's hash
		 * -- where the image as it is gets 0xef0e0003 after 38 ms: the signature passes, the segments' hashes are
		 * checked one by one, and something after segment 5 stops the true image; 5 finds where.)
		 */
		if (PE_parse_boot_argn("mdm_bhi_corrupt", &corrupt, sizeof(corrupt)) && corrupt >= 1 && corrupt <= 5) {
			vm_offset_t copy = 0;
			uint64_t corrupt_at = 0;

			(void)PE_parse_boot_argn("mdm_bhi_corrupt_at", &corrupt_at, sizeof(corrupt_at));
			if (kmem_alloc(kernel_map, &copy, round_page(size), KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
				uint8_t *c = (uint8_t *)copy;
				uint64_t at = corrupt == 1 ? 0 : corrupt == 2 ? 0x10000 : corrupt == 5 ? corrupt_at : size - 16;

				memcpy(c, sbl, (size_t)size);
				if (corrupt == 4) {
					size = 0x10000;
				} else if (at < size) {
					c[at] ^= 0xff;
				}
				image = c;
				say("mdm: 4: THE IMAGE GIVEN IS MADE WRONG ON PURPOSE (mdm_bhi_corrupt=%u: %s, file offset %#llx)\n", corrupt,
				    corrupt == 1 ? "the ELF magic" : corrupt == 2 ? "a byte of the first segment" :
				    corrupt == 3 ? "a byte of the signature" : corrupt == 5 ? "a byte where mdm_bhi_corrupt_at says" :
				    "only its first 64 KB", corrupt == 4 ? 0x10000ull : at);
			}
		}
		pcie_errors("4: before BHI");
		say("mdm: 4: BHI %llu ms after the reset (Android: some 300)\n", since_reset_ms());
		error = lmi_mhi_bhi(&mhi, image, (size_t)size, 2000);
		pcie_errors("4: after BHI");
		if (PE_parse_boot_argn("mdm_ats", &ats, sizeof(ats)) && ats != 0) {
			smmu_translation_check();
		}
	}
	if (error == 0) {
		error = lmi_mhi_ready(&mhi, known, sizeof(known) / sizeof(known[0]) - (mdm_cc ? 0 : 2), 5000);
	}
	say("mdm: 4: %s (%d): execution environment %u, MHI state %u; MDM2AP_STATUS %d, MDM2AP_ERRFATAL %d\n",
	    error ? "MHI STOPPED" : "THE SBL RUNS, MHI IN M0", error, mhi.ee, mhi.state, gpio_in(GPIO_MDM2AP_STATUS),
	    gpio_in(GPIO_MDM2AP_ERRFATAL));
	if (error != 0) {
		/* the link and both ends' PCI status (bits 28/29: a target/master abort received, 27 signalled, 30 SERR):
		 * did a request of the modem's, or of ours, fail on the way? */
		say("mdm: 4: link status %#x, LTSSM %#x; endpoint command/status %#x, root command/status %#x\n", rd(dbi + 0x80),
		    rd(parf + 0x24), rd(conf + 4), rd(dbi + 4));
	}
	smmu_faults();
	return error == 0;
}

SYSCTL_DECL(_kern_hakios);

/*
 * kern.hakios.cell_state: what iOS's telephony side asks about the modem, in one structure.
 *
 * The OnePlus 8 Pro port (github.com/dekefake/hackios-op8pro) put its CommCenter in user space: a daemon
 * answers CoreTelephony's XPC requests and takes the numbers from the kernel, instead of a kernel
 * AppleBaseband object that a real CommCenter drives (the road this port's K40 code was written for, whose
 * umi_bb_* bridge is not written). This is the kernel half of that: the daemon (hk_telephony) reads this,
 * and the fields are filled where the QMI work already is -- UIM's card state, DMS's operating mode, the
 * IP_HW0 link. NAS's registration and signal are not asked for yet, so those fields say "unknown" until
 * they are; a reader must treat 0xffffffff as "not known" in every numeric field.
 */
struct lmi_cell_state {
	uint32_t        version;        /* 1 */
	uint32_t        size;           /* sizeof(this), so a reader can tell what it has */
	uint32_t        modem_ready;    /* 1 once the modem is in mission mode (EE 2) */
	uint32_t        registered;     /* 0 not registered, 1 registered, 0xffffffff not known */
	uint32_t        radio_tech;     /* 0 none, 1 GSM, 2 WCDMA, 8 LTE, 9 5G, 0xffffffff not known */
	uint32_t        dbm;            /* the signal's strength as -dBm (0..127), 0xffffffff not known */
	uint32_t        bars;           /* 0..5 from dbm, 0xffffffff not known */
	uint32_t        sim_present;
	uint32_t        sim_ready;
	uint32_t        data_state;     /* 0 down, 1 up */
	uint32_t        data_address;   /* IPv4, 0: none */
	uint32_t        data_gateway;
	uint32_t        data_mtu;
	uint32_t        mcc, mnc;       /* 0xffffffff not known */
	uint32_t        operator_len;   /* the operator's name, UTF-8, in operator[] */
	char            operator[48];
	uint32_t        sms_pending;    /* messages the modem has told us of and nobody has taken */
	uint32_t        ims_data_state; /* 0 down, 1 secondary IMS PDN up (mux 2) */
	uint32_t        ims_data_address; /* IMS PDN IPv4 address, 0: none */
	uint32_t        reserved[5];
};
volatile uint32_t lmi_sahara_done;
static struct lmi_cell_state cell_state = {
	.version = 1, .size = sizeof(struct lmi_cell_state),
	.registered = 0xffffffffu, .radio_tech = 0xffffffffu, .dbm = 0xffffffffu, .bars = 0xffffffffu,
	.mcc = 0xffffffffu, .mnc = 0xffffffffu,
};
SYSCTL_OPAQUE(_kern_hakios, OID_AUTO, cell_state, CTLFLAG_RD | CTLFLAG_LOCKED,
    &cell_state, sizeof(cell_state), "S,lmi_cell_state",
    "the modem's state for iOS's telephony: registration, signal, the SIM, the data session");

/*
 * kern.hakios.voice_state / kern.hakios.voice_cmd: QMI VOICE (0x09) + IMSA (0x22) state & call control.
 */
struct lmi_voice_state {
	uint32_t        version;        /* 1 */
	uint32_t        size;           /* sizeof(this) */
	uint32_t        voice_ready;    /* 1 once QMI VOICE (0x09) found & registered */
	uint32_t        imsa_ready;     /* 1 once QMI IMSA (0x22) found */
	uint32_t        ims_registered; /* 0 no, 1 yes, 0xffffffff unknown */
	uint32_t        volte_available;/* 0 no, 1 yes, 0xffffffff unknown */
	uint32_t        call_id;        /* active/primary call id (0 none) */
	/* (QMI VOICE's numbering, as the OnePlus 8 port writes it out: 1 origination, 2 incoming,
	 *  3 conversation, 4 call control in progress, 5 alerting, 6 hold, 7 waiting, 8 disconnecting,
	 *  9 end, 10 setup -- 3 is both ends connected) */
	uint32_t        call_state;
	uint32_t        call_dir;       /* 0 none, 1 MO, 2 MT */
	uint32_t        call_type;      /* 0 voice, 9 VoLTE/IP */
	uint32_t        end_cause;      /* last QMI call end cause */
	uint32_t        seq;            /* incremented whenever call or IMS state changes */
	uint32_t        number_len;     /* length of number[] */
	char            number[32];     /* remote party number, NUL-terminated */
	uint32_t        reserved[4];
};
static struct lmi_voice_state voice_state = {
	.version = 1, .size = sizeof(struct lmi_voice_state),
	.ims_registered = 0xffffffffu, .volte_available = 0xffffffffu,
};
SYSCTL_OPAQUE(_kern_hakios, OID_AUTO, voice_state, CTLFLAG_RD | CTLFLAG_LOCKED,
    &voice_state, sizeof(voice_state), "S,lmi_voice_state",
    "the modem's voice call and IMS/VoLTE registration state");

static int
cc_cmd_sysctl(struct sysctl_req *req, char *cmd_buf, char *last_cmd, size_t cap, volatile uint32_t *pending_flag)
{
	char tmp[224];
	int err;

	if (cap > sizeof(tmp)) {
		cap = sizeof(tmp);
	}
	if (req->newptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, last_cmd, strlen(last_cmd) + 1);
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->newlen == 0 || req->newlen >= cap) {
		return EINVAL;
	}
	memset(tmp, 0, cap);
	err = SYSCTL_IN(req, tmp, req->newlen);
	if (err != 0) {
		return err;
	}
	tmp[cap - 1] = 0;
	for (size_t i = 0; i < cap; i++) {
		if (tmp[i] == '\n' || tmp[i] == '\r') {
			tmp[i] = 0;
			break;
		}
	}
	if (tmp[0] == 0) {
		return EINVAL;
	}
	/* Reject a second queued command only if the modem thread has not picked up the prior one yet. */
	if (__atomic_load_n(pending_flag, __ATOMIC_ACQUIRE) != 0) {
		return EBUSY;
	}
	memcpy(cmd_buf, tmp, cap);
	memcpy(last_cmd, tmp, cap);
	__atomic_store_n(pending_flag, 1, __ATOMIC_RELEASE);
	os_atomic_inc(&mdm_wake_seq, relaxed);
	thread_wakeup((event_t)&mdm_irqs);
	return 0;
}

static char voice_cmd_buf[64];
static volatile uint32_t voice_cmd_pending;
static char voice_last_cmd[64] = "none";

static int
voice_cmd_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	return cc_cmd_sysctl(req, voice_cmd_buf, voice_last_cmd, sizeof(voice_cmd_buf), &voice_cmd_pending);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, voice_cmd, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    voice_cmd_sysctl, "A", "voice call control (root writes dial:<num>, answer[:id], hangup[:id], hold[:id], resume[:id], swap, dtmf:<c>, refresh)");

/*
 * kern.hakios.sms_state / kern.hakios.sms_cmd: QMI WMS (0x05) MT/MO SMS ring & send control.
 */
#define LMI_SMS_MAX 4
struct lmi_sms_entry {
	uint32_t        id;
	uint32_t        storage;        /* 0 UIM, 1 NV, 2 MO-sent */
	uint32_t        status;         /* 0 unread, 1 read, 2 sent */
	uint32_t        text_len;
	char            sender[32];
	char            timestamp[24];
	char            text[160];
};
struct lmi_sms_state {
	uint32_t        version;        /* 1 */
	uint32_t        size;           /* sizeof(this) */
	uint32_t        wms_ready;      /* 1 once QMI WMS (0x05) registered */
	uint32_t        unread_count;
	uint32_t        total_received;
	uint32_t        last_send_res;  /* 0 ok, 0xffffffff none */
	uint32_t        last_send_ref;
	uint32_t        seq;
	uint32_t        count;
	struct lmi_sms_entry entries[LMI_SMS_MAX];
};
static struct lmi_sms_state sms_state = {
	.version = 1, .size = sizeof(struct lmi_sms_state), .last_send_res = 0xffffffffu,
};
SYSCTL_OPAQUE(_kern_hakios, OID_AUTO, sms_state, CTLFLAG_RD | CTLFLAG_LOCKED,
    &sms_state, sizeof(sms_state), "S,lmi_sms_state",
    "the modem's recent MT/MO SMS messages and WMS status");

static char sms_cmd_buf[224];
static volatile uint32_t sms_cmd_pending;
#include <sys/hakios.audio.h>
static char sms_last_cmd[224] = "none";

static int
sms_cmd_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	return cc_cmd_sysctl(req, sms_cmd_buf, sms_last_cmd, sizeof(sms_cmd_buf), &sms_cmd_pending);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, sms_cmd, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sms_cmd_sysctl, "A", "SMS control (root writes send:<num>:<text>, clear, refresh)");

/* (the driver's own places set these; a reader only ever reads the structure above) */
static void
cell_state_sim(uint32_t present, uint32_t ready)
{
	cell_state.sim_present = present;
	cell_state.sim_ready = ready;
}

static bool
step_sahara(void)
{
	int error;

	say("mdm: 5: Sahara: the SBL's images, up to mission mode\n");
	error = lmi_mhi_sahara(&mhi, mdm_image, NULL, 5000);
	say("mdm: 5: %s (%d): execution environment %u; MDM2AP_STATUS %d, MDM2AP_ERRFATAL %d; %u events, %u link requests\n",
	    error ? "SAHARA STOPPED" : "THE MODEM IS IN MISSION MODE", error, mhi.ee, gpio_in(GPIO_MDM2AP_STATUS),
	    gpio_in(GPIO_MDM2AP_ERRFATAL), mhi.events, mhi.bandwidth_requests);
	cell_state.modem_ready = error == 0 ? 1 : 0;
	__atomic_store_n(&lmi_sahara_done, cell_state.modem_ready, __ATOMIC_RELEASE);
	smmu_faults();
	return error == 0;
}



/* ---- step 6: QRTR on the IPCR channels (20 to the modem, 21 from it, event ring 2): the modem's services ---- */

#define IPCR_TO_DEVICE          20
#define IPCR_FROM_DEVICE        21
#define IPCR_EVENT_RING         2
#define IPCR_ELEMENTS           32
#define IPCR_SLOT               0x2000
#define IPCR_QUEUE              32
#define IPCR_PACKET_MAX         0x4000
#define QRTR_OUR_NODE           1               /* the application processor's, as Linux numbers it */
#define IPCR_LISTEN_MS          60000           /* (11-13: the first 15 services came at once, then 30 s of nothing) */
#define MDM_IDLE_AFTER_MS       60000           /* (mdm_idle: the services, tftp and the GNSS session's start first) */
#define MDM_IDLE_QUIET_MS       20              /* (a request's answer, a burst's rest: within a few ms) */
#define MDM_SERVERS             128
#define SERVREG_SERVICE         64u
#define SERVREG_INSTANCE        257u
#define SERVREG_PORT            0x3002u
#define CC_QMI_PORT             0x1001u
#define CC_WDA_PORT             0x1004u
#define CC_WDS_PORT             0x1005u
#define CC_VOICE_PORT           0x1006u
#define CC_DSD_ARM_PORT         0x1007u
#define CC_IMSA_PORT            0x1008u
#define CC_WMS_PORT             0x1009u
#define CC_IMS_WDS_PORT         0x100au
#define CC_IMSS_PORT            0x100bu
#define CC_PDC_PORT             0x100cu
#define CC_DCM_PORT             0x100du
#define CC_DSD_CFG_PORT         0x100eu
#define CC_DSD_STA_PORT         0x100fu
#define CC_SSCTL_PORT           0x1010u

static struct {
	unsigned head, tail;
	uint32_t partial, dropped;
	bool skipping;
	uint32_t length[IPCR_QUEUE];
	uint8_t packet[IPCR_QUEUE][IPCR_PACKET_MAX];
} ipcr;
static struct qrtr_server servers[MDM_SERVERS];
static unsigned server_count;

/* (from the poll: only queued, answered by step_qrtr()'s loop; lmi_sahara's way) */
static void
ipcr_received(__unused void *context, __unused unsigned channel, const uint8_t *bytes, uint32_t length, bool end)
{
	unsigned slot = ipcr.tail % IPCR_QUEUE;

	if (ipcr.partial == 0 && !ipcr.skipping && ipcr.tail - ipcr.head == IPCR_QUEUE) {
		ipcr.skipping = true;
	}
	if (!ipcr.skipping) {
		if (ipcr.partial + length <= IPCR_PACKET_MAX) {
			memcpy(ipcr.packet[slot] + ipcr.partial, bytes, length);
		}
		ipcr.partial += length;
	}
	if (!end) {
		return;
	}
	if (ipcr.skipping) {
		ipcr.dropped++;
		ipcr.skipping = false;
		return;
	}
	ipcr.length[slot] = ipcr.partial <= IPCR_PACKET_MAX ? ipcr.partial : 0;
	ipcr.partial = 0;
	ipcr.tail++;
}

static int
ipcr_send(const uint8_t *packet, size_t length)
{
	return length == 0 ? EMSGSIZE : lmi_mhi_send(&mhi, IPCR_TO_DEVICE, packet, (uint32_t)length, true, 2000);
}

#define BRIDGE_DSP_NODE         5u
#define BRIDGE_SLOTS            64u
#define BRIDGE_BYTES            1536u
extern void hakios_adsp_qrtr_from_modem(uint32_t type, uint32_t from_node, uint32_t from_port, uint32_t to_node,
    uint32_t to_port, bool confirm, const void *data, uint32_t length);
extern void hakios_adsp_qrtr_announce(void);
extern bool hakios_adsp_qrtr_ready(void);
extern void hakios_adsp_bridge_stats(uint32_t *svcs, uint32_t *hellos, uint32_t *rx_fwd, uint32_t *tx_fwd);

static struct {
	uint32_t type, from_node, from_port, to_node, to_port, length;
	bool confirm;
	uint8_t data[BRIDGE_BYTES];
} bridge_q[BRIDGE_SLOTS];
static volatile uint32_t bridge_in, bridge_out;
static bool bridge_on, bridge_told, bridge_gate_said;
static unsigned bridge_said;

void hakios_mdm_qrtr_from_dsp(uint32_t type, uint32_t from_node, uint32_t from_port, uint32_t to_node,
    uint32_t to_port, bool confirm, const void *data, uint32_t length);
void
hakios_mdm_qrtr_from_dsp(uint32_t type, uint32_t from_node, uint32_t from_port, uint32_t to_node,
    uint32_t to_port, bool confirm, const void *data, uint32_t length)
{
	uint32_t in = __atomic_load_n(&bridge_in, __ATOMIC_RELAXED);
	uint32_t out = __atomic_load_n(&bridge_out, __ATOMIC_ACQUIRE);

	if (!bridge_on || !mdm_cc || data == NULL || length == 0) {
		return;
	}

	if (in - out >= BRIDGE_SLOTS || length > BRIDGE_BYTES) {
		say("mdm: bridge: dropped %u B from DSP\n", length);
		return;
	}
	bridge_q[in % BRIDGE_SLOTS].type = type;
	bridge_q[in % BRIDGE_SLOTS].from_node = from_node;
	bridge_q[in % BRIDGE_SLOTS].from_port = from_port;
	bridge_q[in % BRIDGE_SLOTS].to_node = to_node;
	bridge_q[in % BRIDGE_SLOTS].to_port = to_port;
	bridge_q[in % BRIDGE_SLOTS].confirm = confirm;
	bridge_q[in % BRIDGE_SLOTS].length = length;
	if (length != 0 && data != NULL) {
		memcpy(bridge_q[in % BRIDGE_SLOTS].data, data, length);
	}
	__atomic_store_n(&bridge_in, in + 1u, __ATOMIC_RELEASE);
}

static void
qrtr_bridge_tell_up(void)
{
	uint32_t hello[5] = { QRTR_TYPE_HELLO, 0, 0, 0, 0 };
	uint32_t nodes[3] = { 2u, 3u, mdm_modem_node };
	unsigned ncnt = (mdm_modem_node != 0 && mdm_modem_node != 2u && mdm_modem_node != 3u) ? 3u : 2u;
	uint8_t frame[QRTR_V1_HEADER + sizeof(hello)];

	if (!bridge_on || bridge_told || !mdm_hello_heard || !hakios_adsp_qrtr_ready()) {
		if (bridge_on && !bridge_told && !bridge_gate_said) {
			bridge_gate_said = true;
			say("mdm: bridge: waiting hello=%u adsp_ready=%u mdm_cc=%u\n",
			    mdm_hello_heard ? 1u : 0u, hakios_adsp_qrtr_ready() ? 1u : 0u, mdm_cc ? 1u : 0u);
		}
		return;
	}
	bridge_told = true;
	say("mdm: bridge: tell_up start node=%u svcs=%u\n", mdm_modem_node, server_count);
	for (unsigned ni = 0; ni < ncnt; ni++) {
		hakios_adsp_qrtr_from_modem(QRTR_TYPE_HELLO, nodes[ni], QRTR_PORT_CTRL, BRIDGE_DSP_NODE,
		    QRTR_PORT_CTRL, false, hello, sizeof(hello));
		(void)ipcr_send(frame, qrtr_make(frame, sizeof(frame), QRTR_TYPE_HELLO, BRIDGE_DSP_NODE,
		    QRTR_PORT_CTRL, nodes[ni], QRTR_PORT_CTRL, hello, sizeof(hello), false));
	}
	for (unsigned i = 0; i < server_count; i++) {
		uint32_t srv[5] = {
			QRTR_TYPE_NEW_SERVER,
			servers[i].service,
			servers[i].version | (servers[i].instance << 8),
			servers[i].node,
			servers[i].port
		};
		hakios_adsp_qrtr_from_modem(QRTR_TYPE_NEW_SERVER, servers[i].node, QRTR_PORT_CTRL,
		    BRIDGE_DSP_NODE, QRTR_PORT_CTRL, false, srv, sizeof(srv));
	}
	hakios_adsp_qrtr_announce();
	say("mdm: bridge: QRTR bridged (modem nodes=2,3,%u <-> DSP node 5, %u modem svcs)\n",
	    mdm_modem_node, server_count);
}

static int servreg_packet(const struct qrtr_packet *p);

static bool
qrtr_bridge_drain(void)
{
	bool any = false;
	uint32_t out = __atomic_load_n(&bridge_out, __ATOMIC_RELAXED);
	uint8_t frame[QRTR_V1_HEADER + BRIDGE_BYTES];

	if (!bridge_on) {
		return false;
	}
	qrtr_bridge_tell_up();
	while (out != __atomic_load_n(&bridge_in, __ATOMIC_ACQUIRE)) {
		const typeof(&bridge_q[0]) b = &bridge_q[out % BRIDGE_SLOTS];
		int err = 0;

		if (b->type == QRTR_TYPE_DATA && (b->to_node == 0u || b->to_node == QRTR_OUR_NODE) &&
		    b->to_port == SERVREG_PORT) {
			struct qrtr_packet qp = {
				.version = 1,
				.type = b->type,
				.src_node = b->from_node,
				.src_port = b->from_port,
				.dst_node = b->to_node,
				.dst_port = b->to_port,
				.size = b->length,
				.payload = b->data,
				.confirm_rx = b->confirm,
			};
			err = servreg_packet(&qp);
		} else if (b->to_port == QRTR_PORT_CTRL) {
			uint32_t nodes[3] = { 2u, 3u, mdm_modem_node };
			unsigned ncnt = (mdm_modem_node != 0 && mdm_modem_node != 2u && mdm_modem_node != 3u) ? 3u : 2u;
			for (unsigned ni = 0; ni < ncnt; ni++) {
				err = ipcr_send(frame, qrtr_make(frame, sizeof(frame), b->type,
				    b->from_node ? b->from_node : BRIDGE_DSP_NODE, b->from_port, nodes[ni],
				    b->to_port, b->data, b->length, false));
			}
		} else {
			err = ipcr_send(frame, qrtr_make(frame, sizeof(frame), b->type,
			    b->from_node ? b->from_node : BRIDGE_DSP_NODE, b->from_port, b->to_node,
			    b->to_port, b->data, b->length, b->confirm));
		}
		if (bridge_said++ < 64u) {
			say("mdm: bridge: DSP->mdm type=%u %u:%#x -> %u:%#x (%u B, err=%d)\n",
			    b->type, b->from_node, b->from_port, b->to_node, b->to_port, b->length, err);
		}
		out++;
		__atomic_store_n(&bridge_out, out, __ATOMIC_RELEASE);
		any = true;
	}
	return any;
}

/*
 * ---- the AP's TFTP server over QRTR (service 4096, port 0x4002), as Android's tftp_server ----
 * (2026-11-14) In mission mode the SDX55 announced 15 services and then waited, silent, for 30 s: no DMS, NAS or LOC.
 * The OnePlus 8 Pro port (dekefake/hackios-op8pro docs/research/modem-sdx55.md, "TFTP service") found its MPSS and
 * application processor looking up [service 4096, instance 3] -- the AP's TFTP server, where they read their carrier
 * configs and keep their EFS -- "could not resolve remote host". So the server is announced to nodes 2 and 3 with
 * the instance words they tried (0..5 raw and 1|i<<8). FIRST STEP, nothing of the phone's storage is involved:
 * every read is logged and answered "File not found" (the modem partition's files are not in the system image yet
 * -- this says which ones it wants), every write is taken and thrown away (an EFS sync: never written anywhere).
 */
#define TFTP_SERVICE            4096u
#define TFTP_PORT               0x4002u
#define TFTP_BLOCK_MAX          7680u           /* (what the SDX55 asks: blksize=7680; one 8 KB IPCR element with QRTR's header) */

static unsigned tftp_reads, tftp_writes, tftp_blocks, tftp_said;
static uint64_t tftp_written;

static int
tftp_reply(uint32_t node, uint32_t port, const uint8_t *payload, uint32_t size)
{
	uint8_t out[QRTR_V1_HEADER + 160];

	return ipcr_send(out, qrtr_make(out, sizeof(out), QRTR_TYPE_DATA, QRTR_OUR_NODE, TFTP_PORT, node, port, payload, size,
	    false));
}

static int
tftp_error(uint32_t node, uint32_t port, uint16_t code, const char *text)
{
	uint8_t p[64];
	size_t n = strlen(text);

	if (n > sizeof(p) - 5) {
		n = sizeof(p) - 5;
	}
	p[0] = 0, p[1] = 5, p[2] = (uint8_t)(code >> 8), p[3] = (uint8_t)code;
	memcpy(p + 4, text, n);
	p[4 + n] = 0;
	return tftp_reply(node, port, p, (uint32_t)(5 + n));
}

#define BB_HOST_SVCS_MAX 4
static struct {
	bool used;
	uint32_t service, version_instance, port;
} bb_host_svcs[BB_HOST_SVCS_MAX];

static int
host_announce_one(uint32_t dst_node, uint32_t dst_port, uint32_t service, uint32_t version_instance, uint32_t port)
{
	uint8_t out[QRTR_V1_HEADER + QRTR_CONTROL_SIZE];
	const uint32_t msg[5] = { QRTR_TYPE_NEW_SERVER, service, version_instance, QRTR_OUR_NODE, port };

	return ipcr_send(out, qrtr_make(out, sizeof(out), QRTR_TYPE_NEW_SERVER, QRTR_OUR_NODE, QRTR_PORT_CTRL, dst_node,
	    dst_port, msg, sizeof(msg), false));
}

static int
host_announce_to(uint32_t dst_node, uint32_t dst_port, uint32_t filter_svc)
{
	int error = 0;

	if (filter_svc == ~0u || filter_svc == TFTP_SERVICE) {
		for (uint32_t i = 0; i <= 5 && error == 0; i++) {
			error = host_announce_one(dst_node, dst_port, TFTP_SERVICE, i, TFTP_PORT);
			if (error == 0 && i != 0) {
				error = host_announce_one(dst_node, dst_port, TFTP_SERVICE, 1u | (i << 8), TFTP_PORT);
			}
		}
	}
	if (error == 0 && mdm_cc && (filter_svc == ~0u || filter_svc == SERVREG_SERVICE)) {
		error = host_announce_one(dst_node, dst_port, SERVREG_SERVICE, SERVREG_INSTANCE, SERVREG_PORT);
	}
	if (error == 0 && mdm_cc) {
		for (unsigned k = 0; k < BB_HOST_SVCS_MAX && error == 0; k++) {
			if (bb_host_svcs[k].used && (filter_svc == ~0u || filter_svc == bb_host_svcs[k].service)) {
				error = host_announce_one(dst_node, dst_port, bb_host_svcs[k].service,
				    bb_host_svcs[k].version_instance, bb_host_svcs[k].port);
			}
		}
	}
	return error;
}

static int
tftp_announce(void)
{
	uint32_t nodes[3] = { 2, 3, mdm_modem_node };
	unsigned count = (mdm_modem_node != 2 && mdm_modem_node != 3) ? 3 : 2;
	int error = 0;

	for (unsigned n = 0; n < count && error == 0; n++) {
		error = host_announce_to(nodes[n], QRTR_PORT_CTRL, ~0u);
	}
	say("mdm: 6: host services announced to nodes 2/3 (tftp %u@%#x%s) (%d)\n", TFTP_SERVICE, TFTP_PORT,
	    mdm_cc ? ", servreg 64@0x3002" : "", error);
	return error;
}

/* QMI Service Registry (service 64): pd-mapper domain answers from /vendor/firmware_mnt/image *.jsn */
static const uint8_t *
cc_qmi_tlv(const uint8_t *msg, uint32_t len, uint32_t type, uint32_t *size_out)
{
	uint32_t at = 7;

	if (len < 7) {
		return NULL;
	}
	while (at + 3 <= len) {
		uint32_t t = msg[at], l = (uint32_t)msg[at + 1] | ((uint32_t)msg[at + 2] << 8);

		if (at + 3 + l > len) {
			break;
		}
		if (t == type) {
			*size_out = l;
			return msg + at + 3;
		}
		at += 3 + l;
	}
	return NULL;
}

static const uint8_t *
cc_qmi_req_tlv(const uint8_t *msg, uint32_t len, uint32_t type, uint32_t *size_out)
{
	if (len < 7 || msg[0] != 0) {
		return NULL;
	}
	return cc_qmi_tlv(msg, len, type, size_out);
}

static struct {
	uint32_t count;
	struct {
		uint16_t msg_id, found, len;
		char wanted[48];
	} entries[8];
} servreg_hist;

static int
servreg_packet(const struct qrtr_packet *p)
{
	/* Entries from the six lmi firmware service registry manifests. */
	static const struct {
		const char *service, *domain;
		uint32_t instance;
	} domains[] = {
		{ "tms/servreg", "mdm/modem/root_pd", 165 },
		{ "tms/pdr_enabled", "mdm/modem/root_pd", 165 },
		{ "gps/gps_service", "mdm/modem/root_pd", 165 },
		{ "tms/servreg", "msm/adsp/root_pd", 74 },
		{ "tms/servreg", "msm/adsp/audio_pd", 74 },
		{ "avs/audio", "msm/adsp/audio_pd", 74 },
		{ "tms/servreg", "msm/cdsp/root_pd", 76 },
		{ "tms/servreg", "msm/slpi/root_pd", 90 },
		{ "tms/servreg", "msm/slpi/sensor_pd", 90 },
	};
	const uint8_t *m = p->payload, *val;
	uint8_t answer[1200], out[QRTR_V1_HEADER + sizeof(answer)];
	uint32_t val_len = 0, found = 0, offset = 0, at = 14, msg_id;
	char wanted[64] = "";

	if (p->size < 7) {
		return 0;
	}
	msg_id = (uint32_t)m[3] | ((uint32_t)m[4] << 8);
	if (servreg_hist.count < 8u) {
		servreg_hist.entries[servreg_hist.count].msg_id = (uint16_t)msg_id;
		servreg_hist.entries[servreg_hist.count].found = 0xffffu;
		servreg_hist.entries[servreg_hist.count].len = (uint16_t)p->size;
		servreg_hist.entries[servreg_hist.count].wanted[0] = 0;
	}
	if (msg_id != 0x21) {
		if (servreg_hist.count < 8u) {
			servreg_hist.count++;
		}
		say("mdm: cc: servreg: message %#x (%u bytes); ignored\n", msg_id, p->size);
		return 0;
	}
	val = cc_qmi_req_tlv(m, p->size, 0x01, &val_len);
	if (val != NULL) {
		uint32_t cp = val_len < sizeof(wanted) - 1 ? val_len : (uint32_t)(sizeof(wanted) - 1);

		memcpy(wanted, val, cp);
		wanted[cp] = 0;
	}
	val = cc_qmi_req_tlv(m, p->size, 0x10, &val_len);
	if (val != NULL) {
		if (val_len != 4) return 0;
		offset = qrtr_le32(val);
	}
	memset(answer, 0, sizeof(answer));
	answer[0] = 2;
	answer[1] = m[1];
	answer[2] = m[2];
	answer[3] = m[3];
	answer[4] = m[4];
	answer[7] = 2;
	answer[8] = 4;
	for (unsigned i = 0; i < sizeof(domains) / sizeof(domains[0]); i++) {
		if (strcmp(domains[i].service, wanted) == 0) {
			found++;
		}
	}
	if (servreg_hist.count < 8u) {
		servreg_hist.entries[servreg_hist.count].found = (uint16_t)found;
		snprintf(servreg_hist.entries[servreg_hist.count].wanted, 48, "%s", wanted);
		servreg_hist.count++;
	}
	answer[at++] = 0x10;
	answer[at++] = 2;
	answer[at++] = 0;
	answer[at++] = (uint8_t)found;
	answer[at++] = (uint8_t)(found >> 8);
	/* TLV 0x11: two-byte little-endian length followed by revision 1. */
	answer[at++] = 0x11;
	answer[at++] = 2;
	answer[at++] = 0;
	answer[at++] = 1;
	answer[at++] = 0;
	if (found != 0) {
		uint32_t list = at, seen = 0;

		answer[at++] = 0x12;
		at += 2;
		answer[at++] = 0;
		for (unsigned i = 0; i < sizeof(domains) / sizeof(domains[0]); i++) {
			size_t nlen;

			if (strcmp(domains[i].service, wanted) != 0) {
				continue;
			}
			if (seen++ < offset) continue;
			nlen = strlen(domains[i].domain);
			if (sizeof(answer) - at < 10u + nlen) break;
			answer[list + 3]++;
			answer[at++] = (uint8_t)nlen;
			memcpy(answer + at, domains[i].domain, nlen);
			at += (uint32_t)nlen;
			for (unsigned b = 0; b < 4; b++) {
				answer[at++] = (uint8_t)(domains[i].instance >> (8 * b));
			}
			answer[at++] = 0;
			at += 4;
		}
		answer[list + 1] = (uint8_t)(at - list - 3);
		answer[list + 2] = (uint8_t)((at - list - 3) >> 8);
	}
	answer[5] = (uint8_t)(at - 7);
	answer[6] = (uint8_t)((at - 7) >> 8);
	say("mdm: cc: servreg: \"%s\" -> %u domains%s\n", wanted, found,
	    found == 0 ? " (this table has no entry for it; the name is said so it can be added)" : "");
	return ipcr_send(out, qrtr_make(out, sizeof(out), QRTR_TYPE_DATA, QRTR_OUR_NODE, SERVREG_PORT, p->src_node,
	    p->src_port, answer, at, false));
}

/*
 * (2026-11-14) /readwrite/ kept in memory: the modem WRITES /readwrite/mcfg.tmp and server_check.txt and READS them
 * back (the first rounds threw writes away, so its reads found nothing -- a candidate for its "not ready"). As
 * Android's tftp_server keeps them (/data/vendor/rfs), here in RAM only: TFTP_STORE in all, TFTP_FILE_MAX a file,
 * gone at the run's end, never written anywhere, their contents never said. Writes elsewhere are taken and thrown
 * away as before. A read is served as RFC 1350 with blksize/tsize/timeoutms/wsize (1)/seek/rsize.
 *
 * (2026-11-14, later) /readonly/firmware/image/... served from the system image: the modem then asked
 * modem_pr/mcfg/configs/mcfg_hw/mbn_hw.dig, mcfg_sw/mbn_sw.dig and (14 times) modem_pr/so/563_0_0.mbn and stayed "not
 * ready". The firmware partition's image/modem_pr -- the hardware and carrier configurations, public files of Xiaomi's
 * ROM (work/wsl/miui-pick.py takes NON-HLOS.bin out of it), nothing of this phone's -- is in /fw/mdm (userland/build.sh,
 * MODEM=1 with ../fw-modem/ro, staged by work/wsl/stage-modem-ro.py), stored plain: a file is used where it lies in the
 * RAM disk (hakios.image.c), no copy. A path after the prefix of at most TFTP_RO_DIRECT characters is fw/mdm/PATH; a
 * longer one (hakios.image.c's paths are 96) is fw/mdm/h/XXXXXXXX, the FNV-1a (32 bits) of PATH -- the staging script
 * uses the same rule and refuses two paths of one hash.
 */
#define TFTP_FILES              16
#define TFTP_STORE              (TFTP_FILES * TFTP_FILE_MAX)
#define TFTP_FILE_MAX           (128u * 1024)
#define TFTP_SESSIONS           8
#define TFTP_RO_DIRECT          80

static struct { bool used; char name[96]; uint32_t at, length; } tftp_files[TFTP_FILES];
static uint8_t tftp_store[TFTP_STORE];
static uint32_t tftp_store_used;
static struct {
	bool used, writing, done_last, is_dig;
	uint32_t node, port, blksize, size, base, block, at_ms;
	int file;                       /* a /readwrite/ file's (tftp_files), -1 for one of the image's */
	const uint8_t *data;            /* a read's file, whole: tftp_store's or the RAM disk's */
} tftp_sessions[TFTP_SESSIONS];
static unsigned tftp_served, tftp_kept, tftp_from_image, tftp_missing;
static uint64_t tftp_image_bytes;

/* the part of a /readonly/ path below the firmware partition's image/, or NULL */
static const char *
tftp_readonly(const char *path)
{
	static const char *const prefixes[] = { "/readonly/firmware/image/", "/readonly/vendor/firmware_mnt/image/" };

	for (unsigned i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
		size_t n = strlen(prefixes[i]);

		if (strncmp(path, prefixes[i], n) == 0 && path[n] != 0 && strnstr(path + n, "..", strlen(path + n)) == NULL) {
			return path + n;
		}
	}
	return NULL;
}

/*
 * that file of the system image's /fw/mdm (the rule above), where it lies; in lower case, as the staging script keeps
 * them -- Android's partition is vfat, where a name's case does not matter
 */
static const uint8_t *
tftp_image(const char *rel, uint32_t *size)
{
	char name[96], lower[192];
	uint64_t length = 0;
	const uint8_t *data;
	size_t n = strlcpy(lower, rel, sizeof(lower));

	if (n >= sizeof(lower)) {
		return NULL;
	}
	for (size_t i = 0; i < n; i++) {
		lower[i] = lower[i] >= 'A' && lower[i] <= 'Z' ? (char)(lower[i] + 32) : lower[i];
	}
	if (n <= TFTP_RO_DIRECT) {
		snprintf(name, sizeof(name), "mdm/%s", lower);
	} else {
		uint32_t h = 2166136261u;

		for (size_t i = 0; i < n; i++) {
			h = (h ^ (uint8_t)lower[i]) * 16777619u;
		}
		snprintf(name, sizeof(name), "mdm/h/%08x", h);
	}
	/*
	 * The carrier configurations (modem_pr/mcfg/...) are in the phone's modem partition, under image/:
	 * the modem asks for them over TFTP once it is in mission mode, and without them DMS stays
	 * "not ready". The system image's fw/mdm/ is the fallback (it is empty unless a development image
	 * was built with some file in it).
	 */
	{
		char want[192];
		struct mdm_fat_file file;

		snprintf(want, sizeof(want), "image/%s", lower);
		if (mdm_fat_find(want, &file) && file.size != 0 && file.size <= UINT32_MAX) {
			uint8_t *buffer = NULL;

			if (kmem_alloc(kernel_map, (vm_offset_t *)&buffer, round_page(file.size),
			    KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
				if (mdm_fat_read(&file, 0, buffer, file.size)) {
					*size = file.size;
					return buffer;
				}
				kmem_free(kernel_map, (vm_offset_t)buffer, round_page(file.size));
			}
		}
	}
	data = hakios_image_file("fw", name, &length, NULL);
	if (data == NULL || length > UINT32_MAX) {
		return NULL;
	}
	*size = (uint32_t)length;
	return data;
}

static int
tftp_file(const char *name, bool make)
{
	int free_slot = -1;

	for (int i = 0; i < TFTP_FILES; i++) {
		if (tftp_files[i].used && strcmp(tftp_files[i].name, name) == 0) {
			return i;
		}
		if (!tftp_files[i].used && free_slot < 0) {
			free_slot = i;
		}
	}
	if (!make || free_slot < 0 || tftp_store_used + TFTP_FILE_MAX > TFTP_STORE) {
		return -1;
	}
	tftp_files[free_slot].used = true;
	strlcpy(tftp_files[free_slot].name, name, sizeof(tftp_files[free_slot].name));
	tftp_files[free_slot].at = tftp_store_used;
	tftp_files[free_slot].length = 0;
	tftp_store_used += TFTP_FILE_MAX;
	return free_slot;
}

static int
tftp_session(uint32_t node, uint32_t port, bool make)
{
	int free_slot = -1;

	for (int i = 0; i < TFTP_SESSIONS; i++) {
		if (tftp_sessions[i].used && tftp_sessions[i].node == node && tftp_sessions[i].port == port) {
			return i;
		}
		if (!tftp_sessions[i].used && free_slot < 0) {
			free_slot = i;
		}
	}
	if (!make) {
		return -1;
	}
	free_slot = free_slot < 0 ? 0 : free_slot;     /* (the oldest overwritten) */
	memset(&tftp_sessions[free_slot], 0, sizeof(tftp_sessions[free_slot]));
	tftp_sessions[free_slot].used = true;
	tftp_sessions[free_slot].node = node;
	tftp_sessions[free_slot].port = port;
	tftp_sessions[free_slot].file = -1;
	return free_slot;
}

/* block `block` of a read session: DATA with the bytes from base + (block - 1) * blksize */
static int
tftp_data(int s)
{
	static uint8_t pkt[4 + TFTP_BLOCK_MAX], out[QRTR_V1_HEADER + 4 + TFTP_BLOCK_MAX + 8];
	uint32_t offset = (tftp_sessions[s].block - 1) * tftp_sessions[s].blksize, n = 0;
	const uint8_t *data = tftp_sessions[s].data + tftp_sessions[s].base;

	if (offset < tftp_sessions[s].size) {
		n = tftp_sessions[s].size - offset;
		n = n > tftp_sessions[s].blksize ? tftp_sessions[s].blksize : n;
		memcpy(pkt + 4, data + offset, n);
	}
	pkt[0] = 0, pkt[1] = 3, pkt[2] = (uint8_t)(tftp_sessions[s].block >> 8), pkt[3] = (uint8_t)tftp_sessions[s].block;
	tftp_sessions[s].done_last = n < tftp_sessions[s].blksize;
	return ipcr_send(out, qrtr_make(out, sizeof(out), QRTR_TYPE_DATA, QRTR_OUR_NODE, TFTP_PORT, tftp_sessions[s].node,
	    tftp_sessions[s].port, pkt, 4 + n, false));
}

static int
tftp_packet(const struct qrtr_packet *p)
{
	const uint8_t *d = p->payload;
	uint32_t opcode = p->size >= 2 ? (uint32_t)(d[0] << 8 | d[1]) : 0;

	if (opcode == 1 || opcode == 2) {
		/* a request: file name, mode, then option/value pairs, each ended by a zero */
		const char *name = (const char *)d + 2, *end = (const char *)d + p->size, *at;
		char opts[120] = "", path[192];
		uint32_t blksize = 512, timeoutms = 0, seek = 0, rsize = UINT32_MAX, tsize_value = 0;
		bool oack = false, wsize = false, tsize = false, timeout = false, has_rsize = false, has_seek = false;
		int s, f;

		at = name + strnlen(name, (size_t)(end - name)) + 1;
		at += at < end ? strnlen(at, (size_t)(end - at)) + 1 : 0;
		while (at < end) {
			const char *value = at + strnlen(at, (size_t)(end - at)) + 1;

			if (value >= end) {
				break;
			}
			if (strncmp(at, "blksize", 8) == 0) {
				blksize = (uint32_t)strtoul(value, NULL, 10);
				blksize = blksize < 8 ? 8 : blksize > TFTP_BLOCK_MAX ? TFTP_BLOCK_MAX : blksize;
				oack = true;
			} else if (strncmp(at, "wsize", 6) == 0) {
				wsize = oack = true;
			} else if (strncmp(at, "tsize", 6) == 0) {
				tsize = oack = true;
				tsize_value = (uint32_t)strtoul(value, NULL, 10);
			} else if (strncmp(at, "timeoutms", 10) == 0) {
				timeoutms = (uint32_t)strtoul(value, NULL, 10);
				timeout = oack = true;
			} else if (strncmp(at, "seek", 5) == 0) {
				seek = (uint32_t)strtoul(value, NULL, 10);
				has_seek = oack = true;
			} else if (strncmp(at, "rsize", 6) == 0) {
				rsize = (uint32_t)strtoul(value, NULL, 10);
				has_rsize = oack = true;
			}
			strlcat(opts, at, sizeof(opts));
			strlcat(opts, "=", sizeof(opts));
			strlcat(opts, value, sizeof(opts));
			strlcat(opts, " ", sizeof(opts));
			at = value + strnlen(value, (size_t)(end - value)) + 1;
		}
		strlcpy(path, name, sizeof(path) < (size_t)(end - name) + 1 ? sizeof(path) : (size_t)(end - name) + 1);
		if (tftp_said++ < 120) {
			say("mdm: 6: tftp: %s \"%s\" from %u:%u, options %s\n", opcode == 1 ? "READ" : "WRITE", path, p->src_node,
			    p->src_port, opts[0] ? opts : "none");
		}
		f = strncmp(path, "/readwrite/", 11) == 0 && strlen(path) < sizeof(tftp_files[0].name) ?
		    tftp_file(path, opcode == 2) : -1;
		if (opcode == 1) {
			/* (a name longer than path[] is not looked up cut short) */
			const char *rel = f < 0 && strnlen(name, (size_t)(end - name)) < sizeof(path) ? tftp_readonly(path) : NULL;
			const uint8_t *data = NULL;
			uint32_t length = 0;

			tftp_reads++;
			if (f >= 0) {
				data = tftp_store + tftp_files[f].at;
				length = tftp_files[f].length;
			} else if (rel != NULL) {
				data = tftp_image(rel, &length);
				if (data == NULL && tftp_missing++ < 40) {
					say("mdm: 6: tftp: \"%s\": NOT IN the system image's /fw/mdm\n", path);
				}
			}
			if (data == NULL) {
				return tftp_error(p->src_node, p->src_port, 1, "File not found");
			}
			s = tftp_session(p->src_node, p->src_port, true);
			tftp_sessions[s].writing = false;
			tftp_sessions[s].file = f;
			tftp_sessions[s].data = data;
			tftp_sessions[s].blksize = blksize;
			seek = seek < length ? seek : length;
			tftp_sessions[s].base = seek;
			tftp_sessions[s].size = length - seek < rsize ? length - seek : rsize;
			tftp_sessions[s].block = 1;
			{
				size_t plen = strlen(path);

				tftp_sessions[s].is_dig = plen >= 10 && strcmp(path + plen - 10, "mbn_sw.dig") == 0;
			}
			tftp_served++;
			if (f < 0) {
				tftp_from_image++;
				tftp_image_bytes += tftp_sessions[s].size;
			}
			say("mdm: 6: tftp: \"%s\": %u bytes (of %u) served from %s (blksize %u)\n", path, tftp_sessions[s].size, length,
			    f >= 0 ? "memory" : "the image", blksize);
			if (!oack) {
				return tftp_data(s);
			}
			tftp_sessions[s].block = 0;             /* (the client's ACK 0 to the OACK asks for block 1) */
		} else {
			tftp_writes++;
			s = tftp_session(p->src_node, p->src_port, true);
			tftp_sessions[s].writing = true;
			tftp_sessions[s].file = f;
			tftp_sessions[s].blksize = blksize;
			if (f >= 0) {
				tftp_files[f].length = 0;       /* (a write replaces the file) */
			}
		}
		{
			/* the options taken (blksize at most ours; wsize must be answered, 1, or the client waits for ten blocks) */
			uint8_t o[128];
			int n = 2;

			if (!oack) {
				const uint8_t ack[4] = { 0, 4, 0, 0 };

				return tftp_reply(p->src_node, p->src_port, ack, 4);
			}
			o[0] = 0, o[1] = 6;
			n += snprintf((char *)o + n, sizeof(o) - (size_t)n, "blksize%c%u%c", 0, blksize, 0);
			if (tsize) {
				/* (a read: the size served; a write: the client's own, echoed -- RFC 2349) */
				n += snprintf((char *)o + n, sizeof(o) - (size_t)n, "tsize%c%u%c", 0,
				    opcode == 1 ? tftp_sessions[s].size : tsize_value, 0);
			}
			if (timeout) {
				n += snprintf((char *)o + n, sizeof(o) - (size_t)n, "timeoutms%c%u%c", 0, timeoutms, 0);
			}
			if (wsize) {
				n += snprintf((char *)o + n, sizeof(o) - (size_t)n, "wsize%c1%c", 0, 0);
			}
			if (has_rsize && opcode == 1 && rsize != UINT32_MAX) {
				n += snprintf((char *)o + n, sizeof(o) - (size_t)n, "rsize%c%u%c", 0, rsize, 0);
			}
			if (has_seek && opcode == 1 && seek != 0) {
				n += snprintf((char *)o + n, sizeof(o) - (size_t)n, "seek%c%u%c", 0, seek, 0);
			}
			return tftp_reply(p->src_node, p->src_port, o, (uint32_t)n);
		}
	}
	if (opcode == 3 && p->size >= 4) {
		/* a block of a write: kept when the file is /readwrite/'s, thrown away otherwise; acknowledged either way */
		const uint8_t ack[4] = { 0, 4, d[2], d[3] };
		int s = tftp_session(p->src_node, p->src_port, false);
		uint32_t block = (uint32_t)(d[2] << 8 | d[3]), n = p->size - 4;

		tftp_blocks++;
		tftp_written += n;
		if (s >= 0 && tftp_sessions[s].writing && tftp_sessions[s].file >= 0 && block >= 1) {
			int f = tftp_sessions[s].file;
			uint32_t offset = (block - 1) * tftp_sessions[s].blksize;

			if (offset + n <= TFTP_FILE_MAX) {
				memcpy(tftp_store + tftp_files[f].at + offset, d + 4, n);
				tftp_files[f].length = offset + n > tftp_files[f].length ? offset + n : tftp_files[f].length;
				tftp_kept += n;
			}
		}
		if (s >= 0 && n < tftp_sessions[s].blksize) {
			if (tftp_sessions[s].file >= 0) {
				say("mdm: 6: tftp: \"%s\" written: %u bytes kept in memory\n", tftp_files[tftp_sessions[s].file].name,
				    tftp_files[tftp_sessions[s].file].length);
			}
			tftp_sessions[s].used = false;
		}
		return tftp_reply(p->src_node, p->src_port, ack, 4);
	}
	if (opcode == 4 && p->size >= 4) {
		/* an ACK of a read: the next block, or the end */
		int s = tftp_session(p->src_node, p->src_port, false);
		uint32_t block = (uint32_t)(d[2] << 8 | d[3]);

		if (s < 0 || tftp_sessions[s].writing || tftp_sessions[s].data == NULL) {
			return 0;
		}
		if (block >= 1 && block == tftp_sessions[s].block && tftp_sessions[s].done_last) {
			if (tftp_sessions[s].is_dig && !mcfg_dig_done) {
				mcfg_dig_done = true;
				say("mdm: cc: mbn_sw.dig TFTP done\n");
			}
			tftp_sessions[s].used = false;
			return 0;
		}
		tftp_sessions[s].block = block + 1;
		return tftp_data(s);
	}
	if (opcode == 5) {
		/* an ERROR from the client ends its session (ERROR 9 after a STAT read is normal) */
		int s = tftp_session(p->src_node, p->src_port, false);
		uint32_t errcode = p->size >= 4 ? (uint32_t)(d[2] << 8 | d[3]) : 0;

		if (s >= 0) {
			if (tftp_sessions[s].is_dig && errcode == 9 && !mcfg_dig_done) {
				mcfg_dig_done = true;
				say("mdm: cc: mbn_sw.dig TFTP finished (EOT)\n");
			}
			tftp_sessions[s].used = false;
		}
	}
	if (tftp_said++ < 120) {
		say("mdm: 6: tftp: opcode %u (%u bytes) from %u:%u%s\n", opcode, p->size, p->src_node, p->src_port,
		    opcode == 5 ? ": an ERROR from the client" : "");
	}
	return 0;
}

/*
 * ---- QMI LOC (service 0x10): a GNSS session of our own (boot-arg mdm_loc=1, with mdm_step=6) ----
 * (2026-11-14) With the TFTP server answering, the SDX55's MPSS came all the way up: 64 services, LOC (0x10) on node 3
 * among them. A client port of ours (node 1, LOC_PORT) asks, one after the other, waiting for each response (or 2 s):
 * INFORM_CLIENT_REVISION 2, REG_EVENTS (position, satellites, engine state, fix session state), SET_OPERATION_MODE
 * standalone (no SIM, no network: nothing to assist), SET_ENGINE_LOCK none (the OnePlus 8 Pro port saw every session
 * end at once with status 7, "engine locked", until it sent this), then START: session 1, periodic, high accuracy,
 * intermediate reports, 1 s. NO COORDINATE IS EVER SAID: the position report gives status, accuracy and the satellites'
 * count to the log; latitude/longitude are kept as their raw bits for iOS later (the owner's location is private).
 * Floating point is not used in the kernel: the accuracy is taken from its IEEE single's bits by integer arithmetic.
 */
#define LOC_PORT                0x4003u
#define QMI_REQUEST             0x00
#define QMI_RESPONSE            0x02
#define QMI_INDICATION          0x04
#define LOC_INFORM_REVISION     0x0020
#define LOC_REG_EVENTS          0x0021
#define LOC_START               0x0022
#define LOC_STOP                0x0023
#define LOC_POSITION_REPORT     0x0024
#define LOC_SV_INFO             0x0025
#define LOC_INJECT_UTC_TIME     0x0038
#define LOC_INJECT_POSITION     0x0039
#define LOC_SET_ENGINE_LOCK     0x003a
#define LOC_SET_OPERATION_MODE  0x004a
#define LOC_EVENTS              (0x1ull | 0x2ull | 0x80ull | 0x100ull)    /* position, SV info, engine state, fix session */
#define LOC_ENGINE_STATE        0x002b

/*
 * sysctl kern.hakios.gnss (read-only, binary, version 1; the owner's 2026-11-14 ask: a GPS tab in System Check like the
 * GPS Status app): the modem's GNSS as LOC last told it -- the session's state, the latest position report's fields as
 * they came (doubles and floats as their IEEE bits: no floating point in the kernel; the application turns them into
 * numbers) and up to 64 satellites. The position is the owner's and is shown on the phone only: nothing here says it.
 */
#define GNSS_SATS               64
struct lmi_gnss_sat {
	uint32_t system;                /* QMI LOC: 1 GPS, 2 Galileo, 3 SBAS, 4 BeiDou (COMPASS), 5 GLONASS, 6 BDS, 7 QZSS */
	uint16_t prn;
	uint8_t status;                 /* 1 idle, 2 searched for, 3 tracked */
	uint8_t used;                   /* in the last fix (the position report's used list) */
	uint32_t elevation_bits, azimuth_bits, snr_bits;        /* degrees, degrees, dB-Hz: IEEE singles */
};
struct lmi_gnss {
	uint32_t version, size;         /* 1, sizeof(struct lmi_gnss) */
	uint64_t updated_ms;            /* since the modem's reset, of the last report of either kind; 0 none yet */
	uint32_t state;                 /* 0 not asked (no mdm_loc=1), 1 LOC not seen yet, 2 starting, 3 running */
	uint32_t engine_state;          /* LOC's last ENGINE_STATE: 1 on, 2 off, 0 not said */
	uint32_t session_status;        /* the last position report's: 0 success, 1 in progress, 3 timeout, 7 locked */
	uint32_t opmode;                /* DMS operating mode: 0 online, 1 low power, 3 offline; ~0 not asked */
	uint32_t reports, fixes, sv_reports;
	uint32_t valid;                 /* which fields below the last position report had: GNSS_V_... */
	uint64_t latitude_bits, longitude_bits;                 /* degrees: IEEE doubles */
	uint32_t accuracy_bits, altitude_ellipsoid_bits, altitude_msl_bits, speed_bits, heading_bits, vertical_bits;
	uint64_t utc_ms;
	uint32_t sat_count;
	struct lmi_gnss_sat sat[GNSS_SATS];
};
#define GNSS_V_POSITION         (1u << 0)
#define GNSS_V_ACCURACY         (1u << 1)
#define GNSS_V_ALTITUDE_ELL     (1u << 2)
#define GNSS_V_ALTITUDE_MSL     (1u << 3)
#define GNSS_V_SPEED            (1u << 4)
#define GNSS_V_HEADING          (1u << 5)
#define GNSS_V_VERTICAL         (1u << 6)
#define GNSS_V_UTC              (1u << 7)
#define GNSS_V_USED_LIST        (1u << 8)

static struct lmi_gnss gnss = { .version = 1, .size = sizeof(struct lmi_gnss), .opmode = UINT32_MAX };
SYSCTL_OPAQUE(_kern_hakios, OID_AUTO, gnss, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss, sizeof(gnss), "S,lmi_gnss",
    "the modem's GNSS: LOC's session, its last position report (raw IEEE bits) and satellites");

void umi_modem_wake(void);
static int gnss_enable;
static int
gnss_enable_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int val = __atomic_load_n(&gnss_enable, __ATOMIC_ACQUIRE);
	int error = sysctl_handle_int(oidp, &val, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	__atomic_store_n(&gnss_enable, val ? 1 : 0, __ATOMIC_RELEASE);
	umi_modem_wake();
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_enable, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    gnss_enable_sysctl, "I", "enable QMI LOC GNSS session alongside mdm_cc (0 off, 1 on)");

/*
 * (2026-11-14, boot-arg mdm_xtra=1) XTRA, Qualcomm's predicted orbits: unassisted, the first fix took 370-771 s
 * indoors (rounds 35-37); the OnePlus 8 Pro port's came ~2 min after XTRA. The file is the one Android's xtra-daemon
 * fetches (xtrapath1..3.izatcloud.net/xtra3grcej.bin, ~48 KB, a few days' orbits); userland's gnss_feed fetches it over
 * Wi-Fi and writes it to kern.hakios.gnss_xtra (root only); the session then gives it to the engine with
 * INJECT_PREDICTED_ORBITS_DATA (0x35), a part at a time (mdm_xtra_part bytes, 1024 at most, QMI LOC's limit), the
 * next after the last one's response. Reading the sysctl gives the state: 0 not wanted, 1 waiting for the file,
 * 2 being given, 3 given, 4 refused by the modem.
 */
/*
 * (round 38, 11-14 08:15: every part of 0x35 refused, error 94 NOT_SUPPORTED and 3 INTERNAL -- the old message; newer
 * Qualcomm location stacks inject XTRA with INJECT_XTRA_DATA, 0xA7, the same fields.) So the session first asks LOC
 * which messages it has (GET_SUPPORTED_MSGS, 0x1E: a bit for each) and uses 0xA7 when it is there; boot-arg
 * mdm_xtra_msg=0x35|0xa7 to choose.
 */
#define LOC_INJECT_PREDICTED    0x0035
#define LOC_INJECT_XTRA_DATA    0x00a7
#define LOC_GET_SUPPORTED_MSGS  0x001e
#define XTRA_MAX                (256u * 1024)
#define XTRA_PART_MAX           1024u

static struct {
	uint32_t state;                 /* (the sysctl's value; written by both sides with __atomic) */
	uint8_t *data;
	uint32_t size, part_size, parts, sent, ok, refused, first_error;
	uint16_t msg;                   /* the message the parts go in: 0xA7, or 0x35 (the old one) */
	bool msg_forced;
	uint64_t began_ms;
} xtra;
#define LOC_INJECT_XTRA         (xtra.msg)

/* LOC's GET_SUPPORTED_MSGS answer: a bit for each message number (bit n of byte n / 8) */
static struct {
	bool asked, known;
	uint16_t bytes;
	uint8_t mask[64];
} loc_msgs;

static bool
loc_supports(uint16_t message)
{
	return loc_msgs.known && message / 8 < loc_msgs.bytes && (loc_msgs.mask[message / 8] >> (message % 8) & 1);
}

static int
gnss_xtra_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	uint32_t state = __atomic_load_n(&xtra.state, __ATOMIC_ACQUIRE);
	uint8_t *b;
	size_t n = req->newlen;
	int error = SYSCTL_OUT(req, &state, sizeof(state));

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (state != 1) {
		return state == 0 ? ENOTSUP : EBUSY;
	}
	if (n < 64 || n > XTRA_MAX) {
		return EINVAL;
	}
	b = kalloc_data(n, Z_WAITOK);
	if (b == NULL) {
		return ENOMEM;
	}
	error = SYSCTL_IN(req, b, n);
	if (error != 0) {
		kfree_data(b, n);
		return error;
	}
	xtra.data = b;
	xtra.size = (uint32_t)n;
	__atomic_store_n(&xtra.state, 2, __ATOMIC_RELEASE);  /* (last: the modem's thread sees the file whole or not at all) */
	return 0;
}
/*
 * (2026-11-14, every assistance) A SEED POSITION and a PRECISE TIME from userland (gnss_feed): root writes
 * kern.hakios.gnss_seed -- a coarse position (iOS's Wi-Fi location, never logged) given to the engine with QMI LOC
 * INJECT_POSITION (0x39) while it has no fix of its own -- and kern.hakios.gnss_time -- the time measured over the
 * network (SNTP) with its uncertainty, given with INJECT_UTC_TIME (0x38) again. Numbers as IEEE bits, as elsewhere.
 */
struct lmi_gnss_seed {
	uint64_t latitude_bits, longitude_bits;         /* degrees: doubles */
	uint32_t accuracy_bits, source;                 /* metres: a float; QMI LOC's position source (3 Wi-Fi) */
	uint64_t utc_ms;                                /* when it was measured */
};
struct lmi_gnss_time {
	uint64_t utc_ms;
	uint32_t uncertainty_ms, reserved;
};
static struct lmi_gnss_seed gnss_seed;
static struct lmi_gnss_time gnss_time;
static uint32_t gnss_seed_new, gnss_time_new;          /* (set by the sysctls, taken by the session; __atomic) */
static uint64_t gnss_time_at;                          /* (since_reset_ms() when the time was written)*/
static unsigned gnss_seeds_given, gnss_times_given;

static int
gnss_seed_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, int arg2, struct sysctl_req *req)
{
	int error;

	if (req->newptr == USER_ADDR_NULL) {
		uint32_t given = arg2 ? gnss_times_given : gnss_seeds_given;

		return SYSCTL_OUT(req, &given, sizeof(given));
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (arg2) {
		struct lmi_gnss_time t;

		if (req->newlen != sizeof(t) || (error = SYSCTL_IN(req, &t, sizeof(t))) != 0) {
			return req->newlen != sizeof(t) ? EINVAL : error;
		}
		gnss_time = t;
		gnss_time_at = since_reset_ms();
		__atomic_store_n(&gnss_time_new, 1, __ATOMIC_RELEASE);
	} else {
		struct lmi_gnss_seed s;

		if (req->newlen != sizeof(s) || (error = SYSCTL_IN(req, &s, sizeof(s))) != 0) {
			return req->newlen != sizeof(s) ? EINVAL : error;
		}
		gnss_seed = s;
		__atomic_store_n(&gnss_seed_new, 1, __ATOMIC_RELEASE);
	}
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_seed, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    gnss_seed_sysctl, "I", "a seed position for the modem's GNSS (root writes; read: how many were given)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_time, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 1,
    gnss_seed_sysctl, "I", "the network's time for the modem's GNSS (root writes; read: how many were given)");

SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_xtra, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, gnss_xtra_sysctl,
    "I", "XTRA predicted orbits for the modem's GNSS: read the state (0 off, 1 waiting, 2 giving, 3 given, 4 refused); "
    "root writes the file");

/*
 * (2026-11-14, the first session: every request accepted, the ENGINE STATE indication said 2 = off and no satellite
 * was ever reported.) The OnePlus 8 Pro port's modem had 20+ satellites in view at a window -- but its driver had put
 * the modem online with DMS first; the SDX55 comes up OFFLINE (3), RF dark. So the sequence now begins on DMS
 * (service 2): GET_OPERATING_MODE, and SET_OPERATING_MODE to boot-arg mdm_opmode (default 1 = LOW POWER: Android's
 * airplane mode, GNSS allowed and the cellular radio off; 0 = online) when it is not that already.
 */
#define DMS_SERVICE             2u
#define DMS_GET_SERIAL_NUMBERS  0x0025
#define DMS_GET_OPERATING_MODE  0x002d
#define DMS_SET_OPERATING_MODE  0x002e

static struct {
	bool wanted, found, dms_found;
	uint32_t node, port, dms_node, dms_port, opmode_wanted, opmode;
	uint16_t txn, waiting;          /* the request whose response is awaited (0: none) */
	unsigned step;                  /* 0 DMS mode?, 1 DMS set, 2 revision, 3 events, 4 mode, 5 lock, 6 start, 7 running */
	uint64_t sent_at;
	unsigned responses, reports, fixes, sv_infos, said;
	/* (11-14, the session running: DMS said "not ready" (52) to online; asked again every 20 s, and START sent again
	 * when a session ends in a timeout (status 3), as the OnePlus 8 Pro port does after ~255 s) */
	uint64_t again_at;
	bool restart_start;
	unsigned retries, restarts;
	/* (B4) DMS GET_DEVICE_SERIAL_NUMBERS once the session runs: the IMEI kept here, NEVER said -- only its length and
	 * whether its Luhn check digit is right (the proof it was read whole); for iOS's About page later */
	bool imei_asked, imei_luhn;
	char imei[20];
	unsigned imei_len;
	uint32_t best_m, last_status, most_sats;
	uint64_t lat_bits, lon_bits;    /* (the last fix's, never said) */
	/*
	 * (11-14 round 34: online with modem_pr, the engine on, 66 satellites "in view", 415 positions of status 1 -- IN
	 * PROGRESS, 1168 km down to 8.5 km: a seed, not a fix.) A fix is a report of status 0; the satellites' own
	 * reports say whether any is heard at all: how many with a signal (SNR >= 1 dB-Hz), tracked (status 3), the best
	 * SNR -- an antenna path that hears nothing shows "in view" (the almanac's) and no signal.
	 */
	unsigned done_fixes, most_heard, most_tracked;
	uint32_t best_done_m, best_snr, first_done_ms, said_m;
	bool time_wanted, time_sent;    /* (boot-arg mdm_time=1: INJECT_UTC_TIME once the session runs) */
} loc = { .best_m = UINT32_MAX, .best_done_m = UINT32_MAX, .said_m = UINT32_MAX, .opmode = UINT32_MAX };

/*
 * (B4) sysctl kern.hakios.mdm_imei: the IMEI DMS gave, ROOT ONLY (an iPhone gives its IMEI only to the clients
 * CommCenter allows), and only once it is whole (15 digits, Luhn right) -- for userland's hk_telephony, which answers
 * CoreTelephony in CommCenter's place and gives it to Settings' About alone. Never said, never logged.
 */
static int
mdm_imei_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (!loc.imei_luhn || loc.imei_len != 15) {
		return ENOENT;
	}
	return SYSCTL_OUT(req, loc.imei, loc.imei_len);
}
static int
data_session_sysctl(struct sysctl_oid *oidp, void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = cell_state.data_state != 0 ? 1 : 0, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		umi_data_session_set(value != 0);
	}
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, data_session, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, data_session_sysctl, "I", "write 1 to start the cellular data session, 0 to stop it in the modem");

SYSCTL_PROC(_kern_hakios, OID_AUTO, mdm_imei, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED, NULL, 0,
    mdm_imei_sysctl, "A", "the modem's IMEI (root only; for hk_telephony)");

static uint32_t
loc_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* an IEEE single's value, whole metres (truncated), from its bits */
static uint32_t
loc_f32_metres(uint32_t bits)
{
	int exponent = (int)((bits >> 23) & 0xff) - 127;
	uint64_t mantissa = (bits & 0x7fffff) | 0x800000;

	if ((bits >> 31) || exponent < 0) {
		return 0;
	}
	if (exponent > 31) {
		return UINT32_MAX;
	}
	return (uint32_t)(exponent >= 23 ? mantissa << (exponent - 23) : mantissa >> (23 - exponent));
}

static int loc_send_to(uint32_t node, uint32_t port, uint16_t message, const uint8_t *tlvs, uint16_t tlv_bytes);

static int
loc_send(uint16_t message, const uint8_t *tlvs, uint16_t tlv_bytes)
{
	return loc_send_to(loc.node, loc.port, message, tlvs, tlv_bytes);
}

static int
loc_send_to(uint32_t node, uint32_t port, uint16_t message, const uint8_t *tlvs, uint16_t tlv_bytes)
{
	uint8_t q[7 + 64 + XTRA_PART_MAX], out[QRTR_V1_HEADER + sizeof(q) + 4];      /* (an XTRA part the biggest) */

	if (tlv_bytes > sizeof(q) - 7) {
		return EMSGSIZE;
	}
	loc.txn++;
	q[0] = QMI_REQUEST;
	q[1] = (uint8_t)loc.txn, q[2] = (uint8_t)(loc.txn >> 8);
	q[3] = (uint8_t)message, q[4] = (uint8_t)(message >> 8);
	q[5] = (uint8_t)tlv_bytes, q[6] = (uint8_t)(tlv_bytes >> 8);
	memcpy(q + 7, tlvs, tlv_bytes);
	loc.waiting = message;
	loc.sent_at = since_reset_ms();
	return ipcr_send(out, qrtr_make(out, sizeof(out), QRTR_TYPE_DATA, QRTR_OUR_NODE, LOC_PORT, node, port, q,
	    (uint32_t)(7 + tlv_bytes), false));
}

/* a TLV of `n` bytes of `value` (little-endian) at t, its length */
static uint16_t
loc_tlv(uint8_t *t, uint8_t type, uint64_t value, uint16_t n)
{
	t[0] = type, t[1] = (uint8_t)n, t[2] = (uint8_t)(n >> 8);
	for (uint16_t i = 0; i < n; i++) {
		t[3 + i] = (uint8_t)(value >> (8 * i));
	}
	return (uint16_t)(3 + n);
}

static int
loc_start_send(void)
{
	uint8_t t[64];
	uint16_t n;

	n = loc_tlv(t, 0x01, 1, 1);                     /* session id */
	n += loc_tlv(t + n, 0x10, 1, 4);                /* fix recurrence: periodic */
	n += loc_tlv(t + n, 0x11, 3, 4);                /* horizontal accuracy: high */
	n += loc_tlv(t + n, 0x12, 1, 4);                /* intermediate reports: on */
	n += loc_tlv(t + n, 0x13, 1000, 4);             /* minimum interval, ms */
	return loc_send(LOC_START, t, n);
}

/* XTRA part `xtra.sent + 1`: total size, parts, its number, its bytes (a 16-bit count, then them), format 0 (XTRA) */
static int
xtra_send_part(void)
{
	uint8_t t[64 + XTRA_PART_MAX];          /* (the TLVs: 7 + 5 + 5 + 5 + part + 7 bytes) */
	uint32_t at = xtra.sent * xtra.part_size, n = xtra.size - at < xtra.part_size ? xtra.size - at : xtra.part_size;
	uint16_t k;

	k = loc_tlv(t, 0x01, xtra.size, 4);
	k += loc_tlv(t + k, 0x02, xtra.parts, 2);
	k += loc_tlv(t + k, 0x03, xtra.sent + 1, 2);
	t[k] = 0x04, t[k + 1] = (uint8_t)(n + 2), t[k + 2] = (uint8_t)((n + 2) >> 8);
	t[k + 3] = (uint8_t)n, t[k + 4] = (uint8_t)(n >> 8);
	memcpy(t + k + 5, xtra.data + at, n);
	k += (uint16_t)(5 + n);
	k += loc_tlv(t + k, 0x10, 0, 4);
	xtra.sent++;
	return loc_send(LOC_INJECT_XTRA, t, k);
}

/* the session running: a START again after a timeout, DMS asked again every 20 s while not in the wanted mode */
static int
loc_running(void)
{
	uint64_t now = since_reset_ms();

	if (loc.waiting != 0) {
		if (now - loc.sent_at < 2000) {
			return 0;
		}
		loc.waiting = 0;
	}
	if (loc.dms_found && !loc.imei_asked) {
		uint8_t none[1] = { 0 };

		loc.imei_asked = true;
		return loc_send_to(loc.dms_node, loc.dms_port, DMS_GET_SERIAL_NUMBERS, none, 0);
	}
	if (loc.time_wanted && !loc.time_sent) {
		/*
		 * (boot-arg mdm_time=1) INJECT_UTC_TIME (0x38): the time of day, which an engine with no network and no SIM
		 * must otherwise take from the satellites themselves: the calendar's (the loader's epoch= and the time
		 * since), ms since 1970, its uncertainty 3 s. Once, when the calendar is past 2025 (not before it is set).
		 */
		clock_sec_t secs = 0;
		clock_usec_t usecs = 0;

		clock_get_calendar_microtime(&secs, &usecs);
		if (secs > 1735689600) {
			uint8_t t[24];
			uint16_t n = loc_tlv(t, 0x01, (uint64_t)secs * 1000 + usecs / 1000, 8);

			n += loc_tlv(t + n, 0x02, 3000, 4);
			loc.time_sent = true;
			say("mdm: 7: loc: INJECT_UTC_TIME: the calendar's time, +-3 s (%llu ms after the reset)\n", now);
			return loc_send(LOC_INJECT_UTC_TIME, t, n);
		}
	}
	if (!loc_msgs.asked) {
		uint8_t none[1] = { 0 };

		loc_msgs.asked = true;
		return loc_send(LOC_GET_SUPPORTED_MSGS, none, 0);
	}
	if (__atomic_load_n(&xtra.state, __ATOMIC_ACQUIRE) == 2) {
		/* (the file written by gnss_feed: given a part at a time, each after the last one's response or 2 s) */
		if (xtra.sent == 0) {
			xtra.part_size = xtra.part_size >= 64 && xtra.part_size <= XTRA_PART_MAX ? xtra.part_size : XTRA_PART_MAX;
			xtra.parts = (xtra.size + xtra.part_size - 1) / xtra.part_size;
			xtra.began_ms = now;
			if (!xtra.msg_forced) {
				xtra.msg = !loc_msgs.known || loc_supports(LOC_INJECT_XTRA_DATA) ? LOC_INJECT_XTRA_DATA : LOC_INJECT_PREDICTED;
			}
			say("mdm: 7: loc: XTRA: %u bytes from userland, given in %u parts of %u with message %#x (%llu ms after the "
			    "reset)\n", xtra.size, xtra.parts, xtra.part_size, xtra.msg, now);
		}
		if (xtra.sent < xtra.parts) {
			return xtra_send_part();
		}
		__atomic_store_n(&xtra.state, xtra.refused ? 4 : 3, __ATOMIC_RELEASE);
		say("mdm: 7: loc: XTRA %s: %u parts in %llu ms, %u taken, %u refused (the first refusal: error %u)\n",
		    xtra.refused ? "PARTLY REFUSED" : "GIVEN", xtra.parts, now - xtra.began_ms, xtra.ok, xtra.refused,
		    xtra.first_error);
	}
	if (__atomic_exchange_n(&gnss_time_new, 0, __ATOMIC_ACQUIRE)) {
		/* the network's time (gnss_feed's SNTP), moved on by the time since it was written, with its uncertainty */
		uint8_t t[24];
		uint16_t n = loc_tlv(t, 0x01, gnss_time.utc_ms + (now - gnss_time_at), 8);

		n += loc_tlv(t + n, 0x02, gnss_time.uncertainty_ms ? gnss_time.uncertainty_ms : 1000, 4);
		gnss_times_given++;
		say("mdm: 7: loc: INJECT_UTC_TIME from the network: +-%u ms (%llu ms after the reset)\n", gnss_time.uncertainty_ms,
		    now);
		return loc_send(LOC_INJECT_UTC_TIME, t, n);
	}
	if (__atomic_exchange_n(&gnss_seed_new, 0, __ATOMIC_ACQUIRE) && loc.done_fixes == 0) {
		/*
		 * the seed position (iOS's Wi-Fi location), while the engine has no fix of its own: latitude, longitude, the
		 * circular uncertainty, 68% confidence, LOW reliability, its time, its source -- the position itself never said
		 */
		uint8_t t[64];
		uint16_t n = loc_tlv(t, 0x10, gnss_seed.latitude_bits, 8);

		n += loc_tlv(t + n, 0x11, gnss_seed.longitude_bits, 8);
		n += loc_tlv(t + n, 0x12, gnss_seed.accuracy_bits, 4);
		n += loc_tlv(t + n, 0x13, 68, 1);
		n += loc_tlv(t + n, 0x14, 2, 4);
		n += loc_tlv(t + n, 0x1b, gnss_seed.utc_ms, 8);
		n += loc_tlv(t + n, 0x1d, gnss_seed.source ? gnss_seed.source : 3, 4);
		gnss_seeds_given++;
		say("mdm: 7: loc: INJECT_POSITION: a seed of +-%u m from userland, source %u (%llu ms after the reset; the "
		    "position itself is not said)\n", loc_f32_metres(gnss_seed.accuracy_bits), gnss_seed.source ? gnss_seed.source : 3,
		    now);
		return loc_send(LOC_INJECT_POSITION, t, n);
	}
	if (loc.restart_start) {
		loc.restart_start = false;
		loc.restarts++;
		say("mdm: 7: loc: the session ended in a timeout: START again (%u)\n", loc.restarts);
		return loc_start_send();
	}
	if (loc.dms_found && loc.opmode != loc.opmode_wanted && now >= loc.again_at) {
		uint8_t none[1] = { 0 };

		loc.again_at = now + 20000;
		loc.retries++;
		return loc_send_to(loc.dms_node, loc.dms_port, DMS_GET_OPERATING_MODE, none, 0);
	}
	return 0;
}

/* the next request of the sequence, if the last one was answered or 2 s have gone by */
static int
loc_tick(void)
{
	uint8_t t[64];
	uint16_t n = 0;
	bool want = loc.wanted || __atomic_load_n(&gnss_enable, __ATOMIC_ACQUIRE) != 0;

	if (!want) {
		if (loc.step >= 7 && loc.found) {
			loc.step = 2;
			loc.waiting = 0;
			gnss.state = 0;
			gnss.opmode = loc.opmode;
			gnss.reports = loc.reports;
			gnss.fixes = loc.fixes;
			say("mdm: 7: loc: stopping GNSS session (gnss_enable=0)\n");
			n = loc_tlv(t, 0x01, 1, 1);
			return loc_send(LOC_STOP, t, n);
		}
		if (loc.step > 2) {
			loc.step = 2;
			loc.waiting = 0;
		}
	} else if (mdm_cc && !loc.wanted && loc.step < 2) {
		loc.step = 2;
		loc.opmode = 0;
		loc.opmode_wanted = 0;
		loc.dms_found = false;
		loc.imei_asked = true;
		loc.time_wanted = true;
	}
	/* (kern.hakios.gnss's counts and state, kept up with the session) */
	gnss.state = !want ? 0 : !loc.found ? 1 : loc.step < 7 ? 2 : 3;
	gnss.opmode = loc.opmode;
	gnss.reports = loc.reports;
	gnss.fixes = loc.fixes;
	if (want && loc.found && loc.step >= 7) {
		return loc_running();
	}
	if (!want || !loc.found || (loc.waiting != 0 && since_reset_ms() - loc.sent_at < 2000)) {
		return 0;
	}
	if (loc.step < 2 && !loc.dms_found) {
		return 0;                                       /* (DMS is announced in the same list: wait for it) */
	}
	if (loc.waiting != 0) {
		say("mdm: 7: loc: no response to %#x in 2 s: on to the next\n", loc.waiting);
		loc.waiting = 0;
		loc.step++;
	}
	switch (loc.step) {
	case 0:
		say("mdm: 7: loc: DMS at node %u port %u: the modem's operating mode?\n", loc.dms_node, loc.dms_port);
		return loc_send_to(loc.dms_node, loc.dms_port, DMS_GET_OPERATING_MODE, t, 0);
	case 1:
		n = loc_tlv(t, 0x01, loc.opmode_wanted, 1);
		say("mdm: 7: loc: DMS: operating mode %u -> %u (0 online, 1 low power, 3 offline)\n", loc.opmode, loc.opmode_wanted);
		return loc_send_to(loc.dms_node, loc.dms_port, DMS_SET_OPERATING_MODE, t, n);
	case 2:
		n = loc_tlv(t, 0x01, 2, 4);
		say("mdm: 7: loc: the session begins (LOC at node %u port %u): INFORM_CLIENT_REVISION 2\n", loc.node, loc.port);
		return loc_send(LOC_INFORM_REVISION, t, n);
	case 3:
		n = loc_tlv(t, 0x01, LOC_EVENTS, 8);
		return loc_send(LOC_REG_EVENTS, t, n);
	case 4:
		n = loc_tlv(t, 0x01, 4, 4);                     /* STANDALONE */
		return loc_send(LOC_SET_OPERATION_MODE, t, n);
	case 5:
		n = loc_tlv(t, 0x01, 1, 4);                     /* LOCK_NONE */
		return loc_send(LOC_SET_ENGINE_LOCK, t, n);
	case 6:
		loc.again_at = since_reset_ms() + 20000;
		return loc_start_send();
	}
	return 0;
}

/* kern.hakios.gnss from an indication of LOC's: its TLVs [tlv, end) as they came (see struct lmi_gnss) */
static void
gnss_update(uint16_t message, const uint8_t *tlv, const uint8_t *end, uint32_t status)
{
	if (message == LOC_ENGINE_STATE) {
		gnss.engine_state = status;
		return;
	}
	if (message == LOC_POSITION_REPORT) {
		uint32_t valid = 0;
		const uint8_t *used = NULL;
		unsigned used_n = 0;

		while (tlv + 3 <= end) {
			uint8_t type = tlv[0];
			uint16_t n = (uint16_t)(tlv[1] | tlv[2] << 8);
			const uint8_t *v = tlv + 3;

			if (v + n > end) {
				break;
			}
			switch (type) {
			case 0x10: if (n == 8) { memcpy(&gnss.latitude_bits, v, 8); valid |= GNSS_V_POSITION; } break;
			case 0x11: if (n == 8) { memcpy(&gnss.longitude_bits, v, 8); } break;
			case 0x12: if (n == 4) { gnss.accuracy_bits = loc_le32(v); valid |= GNSS_V_ACCURACY; } break;
			case 0x18: if (n == 4) { gnss.speed_bits = loc_le32(v); valid |= GNSS_V_SPEED; } break;
			case 0x1a: if (n == 4) { gnss.altitude_ellipsoid_bits = loc_le32(v); valid |= GNSS_V_ALTITUDE_ELL; } break;
			case 0x1b: if (n == 4) { gnss.altitude_msl_bits = loc_le32(v); valid |= GNSS_V_ALTITUDE_MSL; } break;
			case 0x1c: if (n == 4) { gnss.vertical_bits = loc_le32(v); valid |= GNSS_V_VERTICAL; } break;
			case 0x20: if (n == 4) { gnss.heading_bits = loc_le32(v); valid |= GNSS_V_HEADING; } break;
			case 0x25: if (n == 8) { memcpy(&gnss.utc_ms, v, 8); valid |= GNSS_V_UTC; } break;
			case 0x2c:                      /* the satellites used: a count, then 16-bit ids */
				if (n >= 1) {
					used = v + 1;
					used_n = v[0] <= (unsigned)(n - 1) / 2 ? v[0] : (unsigned)(n - 1) / 2;
					valid |= GNSS_V_USED_LIST;
				}
				break;
			default:
				break;
			}
			tlv = v + n;
		}
		gnss.valid = valid;
		gnss.session_status = status;
		for (unsigned i = 0; i < gnss.sat_count; i++) {
			bool in = false;

			for (unsigned k = 0; used != NULL && k < used_n && !in; k++) {
				in = (uint16_t)(used[2 * k] | used[2 * k + 1] << 8) == gnss.sat[i].prn;
			}
			gnss.sat[i].used = in;
		}
		gnss.updated_ms = since_reset_ms();
		return;
	}
	if (message == LOC_SV_INFO) {
		while (tlv + 3 <= end) {
			uint8_t type = tlv[0];
			uint16_t n = (uint16_t)(tlv[1] | tlv[2] << 8);
			const uint8_t *v = tlv + 3;

			if (v + n > end) {
				break;
			}
			if (type == 0x10 && n >= 1) {
				/* qmiLocSvInfoStructT_v02, packed: valid mask 4, system 4, id 2, health 1, status 4, info mask 1,
				 * elevation 4, azimuth 4, SNR 4 = 28 bytes */
				unsigned count = v[0];

				count = count <= (unsigned)(n - 1) / 28 ? count : (unsigned)(n - 1) / 28;
				count = count <= GNSS_SATS ? count : GNSS_SATS;
				for (unsigned i = 0; i < count; i++) {
					const uint8_t *e = v + 1 + 28 * i;

					gnss.sat[i].system = loc_le32(e + 4);
					gnss.sat[i].prn = (uint16_t)(e[8] | e[9] << 8);
					gnss.sat[i].status = (uint8_t)loc_le32(e + 11);
					gnss.sat[i].used = 0;
					gnss.sat[i].elevation_bits = loc_le32(e + 16);
					gnss.sat[i].azimuth_bits = loc_le32(e + 20);
					gnss.sat[i].snr_bits = loc_le32(e + 24);
				}
				gnss.sat_count = count;
			}
			tlv = v + n;
		}
		gnss.sv_reports++;
		gnss.updated_ms = since_reset_ms();
	}
}

static int
loc_packet(const struct qrtr_packet *p)
{
	const uint8_t *d = p->payload, *tlv, *end;
	uint16_t message, length;
	uint32_t status = UINT32_MAX, unc_bits = 0, sats = 0;
	bool have_unc = false, have_lat = false;

	if (p->size < 7) {
		return 0;
	}
	message = (uint16_t)(d[3] | d[4] << 8);
	length = (uint16_t)(d[5] | d[6] << 8);
	end = d + 7 + (length < p->size - 7 ? length : p->size - 7);
	for (tlv = d + 7; tlv + 3 <= end;) {
		uint8_t type = tlv[0];
		uint16_t n = (uint16_t)(tlv[1] | tlv[2] << 8);
		const uint8_t *v = tlv + 3;

		if (v + n > end) {
			break;
		}
		if (d[0] == QMI_RESPONSE && type == 0x02 && n >= 4) {
			status = (uint32_t)(v[0] | v[1] << 8) << 16 | (uint32_t)(v[2] | v[3] << 8);   /* result << 16 | error */
		} else if (d[0] == QMI_RESPONSE && message == LOC_GET_SUPPORTED_MSGS && type == 0x10 && n >= 2) {
			/* a 16-bit count of bytes, then the bit mask */
			uint16_t bytes = (uint16_t)(v[0] | v[1] << 8);

			bytes = bytes <= n - 2 ? bytes : (uint16_t)(n - 2);
			bytes = bytes <= sizeof(loc_msgs.mask) ? bytes : (uint16_t)sizeof(loc_msgs.mask);
			memcpy(loc_msgs.mask, v + 2, bytes);
			loc_msgs.bytes = bytes;
			loc_msgs.known = true;
		} else if (d[0] == QMI_RESPONSE && message == DMS_GET_OPERATING_MODE && type == 0x01 && n >= 1) {
			loc.opmode = v[0];
		} else if (d[0] == QMI_RESPONSE && message == DMS_GET_SERIAL_NUMBERS && type == 0x11 && n >= 1) {
			/* the IMEI, ASCII digits: kept, never said */
			unsigned len = n < sizeof(loc.imei) - 1 ? n : (unsigned)sizeof(loc.imei) - 1, sum = 0;
			bool digits = true;

			memcpy(loc.imei, v, len);
			loc.imei[len] = 0;
			loc.imei_len = len;
			for (unsigned i = 0; i < len; i++) {
				unsigned dgt = (unsigned)(loc.imei[len - 1 - i] - '0');

				digits = digits && loc.imei[len - 1 - i] >= '0' && loc.imei[len - 1 - i] <= '9';
				if (i % 2 == 1) {
					dgt *= 2;
					dgt = dgt > 9 ? dgt - 9 : dgt;
				}
				sum += dgt;
			}
			loc.imei_luhn = digits && len == 15 && sum % 10 == 0;
		} else if (d[0] == QMI_INDICATION && type == 0x01 && n >= 4) {
			status = loc_le32(v);
		} else if (message == LOC_POSITION_REPORT && type == 0x10 && n == 8) {
			memcpy(&loc.lat_bits, v, 8);
			have_lat = true;
		} else if (message == LOC_POSITION_REPORT && type == 0x11 && n == 8) {
			memcpy(&loc.lon_bits, v, 8);
		} else if (message == LOC_POSITION_REPORT && type == 0x12 && n == 4) {
			unc_bits = loc_le32(v);
			have_unc = true;
		} else if (message == LOC_SV_INFO && type == 0x10 && n >= 1) {
			sats = v[0];
		}
		tlv = v + n;
	}
	if (d[0] == QMI_RESPONSE) {
		loc.responses++;
		if (message == LOC_INJECT_XTRA) {
			if (status == 0) {
				xtra.ok++;
			} else if (xtra.refused++ == 0) {
				xtra.first_error = status & 0xffff;
			}
		}
		/* (XTRA's parts: the first, the last and the first three refusals said, not the 40 between) */
		if (message != LOC_INJECT_XTRA || xtra.sent <= 1 || xtra.sent == xtra.parts || (status != 0 && xtra.refused <= 3)) {
			say("mdm: 7: loc: response to %#x: result %u error %u\n", message, status >> 16, status & 0xffff);
		}
		if (message == loc.waiting && loc.step >= 7) {
			/* (the running session's own requests: no step to move on) */
			loc.waiting = 0;
			if (message == LOC_GET_SUPPORTED_MSGS) {
				unsigned count = 0;

				for (unsigned i = 0; i < (unsigned)loc_msgs.bytes * 8; i++) {
					count += loc_msgs.mask[i / 8] >> (i % 8) & 1;
				}
				say("mdm: 7: loc: LOC has %u messages (%u bytes of bits): INJECT_PREDICTED_ORBITS 0x35 %s, INJECT_XTRA_DATA "
				    "0xa7 %s, INJECT_UTC_TIME 0x38 %s, INJECT_POSITION 0x39 %s\n", count, loc_msgs.bytes,
				    loc_supports(LOC_INJECT_PREDICTED) ? "yes" : "NO", loc_supports(LOC_INJECT_XTRA_DATA) ? "yes" : "NO",
				    loc_supports(LOC_INJECT_UTC_TIME) ? "yes" : "NO", loc_supports(0x39) ? "yes" : "NO");
				return 0;
			}
			if (message == DMS_GET_SERIAL_NUMBERS) {
				say("mdm: 7: dms: serial numbers: result %u error %u; IMEI %s: %u characters, Luhn check digit %s "
				    "(the number itself is not said)\n", status >> 16, status & 0xffff, loc.imei_len ? "READ" : "not given",
				    loc.imei_len, loc.imei_luhn ? "RIGHT" : "wrong or absent");
				return 0;
			}
			if (message == DMS_GET_OPERATING_MODE) {
				if (loc.retries <= 3 || loc.retries % 5 == 0) {
					say("mdm: 7: loc: DMS (again, %u): operating mode %u\n", loc.retries, loc.opmode);
				}
				if (loc.opmode != loc.opmode_wanted) {
					uint8_t t[8];

					return loc_send_to(loc.dms_node, loc.dms_port, DMS_SET_OPERATING_MODE, t, loc_tlv(t, 0x01, loc.opmode_wanted, 1));
				}
				say("mdm: 7: loc: DMS: THE MODEM IS IN OPERATING MODE %u NOW (after %u tries)\n", loc.opmode, loc.retries);
			} else if (message == DMS_SET_OPERATING_MODE && (loc.retries <= 3 || loc.retries % 5 == 0 || status == 0)) {
				say("mdm: 7: loc: DMS set mode %u (again): result %u error %u\n", loc.opmode_wanted, status >> 16, status & 0xffff);
			}
			return 0;
		}
		if (message == loc.waiting && message == LOC_STOP) {
			loc.waiting = 0;
			return 0;
		}
		if (message == loc.waiting) {
			loc.waiting = 0;
			loc.step++;
			if (message == DMS_GET_OPERATING_MODE) {
				say("mdm: 7: loc: DMS: the modem is in operating mode %u\n", loc.opmode);
				if (loc.opmode == loc.opmode_wanted) {
					loc.step++;                     /* (already as wanted: no SET) */
				}
			}
			if (loc.step == 7) {
				say("mdm: 7: loc: STARTED (%s)\n", status == 0 ? "accepted" : "REFUSED");
			}
		}
		return 0;
	}
	gnss_update(message, d + 7, end, status);       /* (indications only: the responses returned above) */
	if (message == LOC_POSITION_REPORT) {
		loc.reports++;
		loc.last_status = status;
		if (status == 3 && loc.step >= 7) {
			loc.restart_start = true;               /* (a timeout ends the session: loc_running starts another) */
		}
		if (have_lat && have_unc && status == 0) {
			uint32_t m = loc_f32_metres(unc_bits);

			loc.fixes++;
			loc.done_fixes++;
			loc.best_m = m < loc.best_m ? m : loc.best_m;
			loc.best_done_m = m < loc.best_done_m ? m : loc.best_done_m;
			if (loc.done_fixes == 1) {
				loc.first_done_ms = (uint32_t)since_reset_ms();
			}
			if (loc.done_fixes <= 5 || loc.done_fixes % 30 == 0) {
				say("mdm: 7: loc: A FIX (%u so far, status 0): accuracy %u m, %llu ms after the reset (the position itself "
				    "is not said)\n", loc.done_fixes, m, since_reset_ms());
			}
		} else if (have_lat && have_unc && status == 1) {
			uint32_t m = loc_f32_metres(unc_bits);

			loc.fixes++;                            /* (positions of either kind, as kern.hakios.gnss counts them) */
			if (m < loc.best_m) {
				/* (said when a quarter better: an estimate closing in second by second would fill the log) */
				if (loc.said_m == UINT32_MAX || m < loc.said_m / 4 * 3) {
					loc.said_m = m;
					say("mdm: 7: loc: a position IN PROGRESS (status 1), accuracy %u m now, report %u, %llu ms after the "
					    "reset\n", m, loc.reports, since_reset_ms());
				}
				loc.best_m = m;
			} else if (loc.fixes <= 3 || loc.fixes % 60 == 0) {
				say("mdm: 7: loc: positions in progress: %u, this one %u m (best %u m)\n", loc.fixes, m, loc.best_m);
			}
		} else if (loc.reports <= 10 || loc.reports % 30 == 0) {
			say("mdm: 7: loc: position report %u: status %u (0 done, 1 in progress, 3 timeout, 7 engine locked), no fix\n",
			    loc.reports, status);
		}
		return 0;
	}
	if (message == LOC_SV_INFO) {
		unsigned heard = 0, tracked = 0, strong = 0;
		uint32_t best = 0;

		loc.sv_infos++;
		if (sats > loc.most_sats) {
			loc.most_sats = sats;
		}
		for (unsigned i = 0; i < gnss.sat_count; i++) {
			uint32_t snr = loc_f32_metres(gnss.sat[i].snr_bits);     /* (whole dB-Hz) */

			heard += snr >= 1;
			strong += snr >= 25;
			tracked += gnss.sat[i].status == 3;
			best = snr > best ? snr : best;
		}
		loc.most_heard = heard > loc.most_heard ? heard : loc.most_heard;
		loc.most_tracked = tracked > loc.most_tracked ? tracked : loc.most_tracked;
		loc.best_snr = best > loc.best_snr ? best : loc.best_snr;
		if (loc.sv_infos <= 3 || loc.sv_infos % 30 == 0) {
			say("mdm: 7: loc: satellites in view: %u (most so far %u); with a signal %u, of them >= 25 dB-Hz %u, tracked "
			    "%u; best SNR %u dB-Hz (best so far %u)\n", sats, loc.most_sats, heard, strong, tracked, best, loc.best_snr);
		}
		return 0;
	}
	if (message == LOC_INJECT_XTRA) {
		/* (a part's own indication: only a status other than 0 said, five at most) */
		static unsigned bad;

		if (status != 0 && bad++ < 5) {
			say("mdm: 7: loc: XTRA part's indication: status %u\n", status);
		}
		return 0;
	}
	if (loc.said++ < 40) {
		say("mdm: 7: loc: indication %#x, status %u, %u bytes\n", message, status, length);
	}
	return 0;
}

static struct {
	bool active;
	uint32_t dst_port;
	uint16_t txn, msg;
	uint8_t *rsp;
	uint32_t room, got;
} cc_wait;
static uint64_t cc_bb_active_ms;
static uint64_t cc_live_since_ms;

static bool cc_nas_packet(const struct qrtr_packet *p);
static bool cc_voice_packet(const struct qrtr_packet *p);
static bool cc_imsa_packet(const struct qrtr_packet *p);
static bool cc_imss_packet(const struct qrtr_packet *p);
static bool cc_pdc_packet(const struct qrtr_packet *p);
static bool cc_dcm_packet(const struct qrtr_packet *p);
static bool cc_wms_packet(const struct qrtr_packet *p);
static char cc_ims_ipv6_str[48];
static struct {
	bool            announced;
	bool            activate_pending;
	bool            has_seq;
	bool            has_inst;
	uint32_t        req_seq;
	uint32_t        inst_id;
	uint32_t        cli_node, cli_port;
	uint16_t        ind_txn;
} cc_dcm;
static void cc_dcm_send_activate_ind(void);
static void cc_dump_supported_msgs(const char *tag, const uint8_t *qmi, uint32_t len, unsigned res, unsigned qerr);

static bool
cc_handle_qmi_wait(const struct qrtr_packet *p)
{
	if (!cc_wait.active || p->dst_port != cc_wait.dst_port || p->size < 7) {
		return false;
	}
	if ((p->payload[0] & 0x06) == 0x04) {
		return false;                   /* indication: not our reply */
	}
	if (p->payload[0] != QMI_RESPONSE) {
		return false;
	}
	uint16_t rx_txn = (uint16_t)(p->payload[1] | ((uint16_t)p->payload[2] << 8));
	uint16_t rx_msg = (uint16_t)(p->payload[3] | ((uint16_t)p->payload[4] << 8));
	if (rx_txn != cc_wait.txn || rx_msg != cc_wait.msg) {
		return false;
	}
	uint32_t cp = p->size <= cc_wait.room ? p->size : cc_wait.room;
	memcpy(cc_wait.rsp, p->payload, cp);
	cc_wait.got = cp;
	return true;
}

static bool cc_wds_packet(const struct qrtr_packet *p);

static int
ipcr_handle(const uint8_t *bytes, uint32_t length)
{
	struct qrtr_packet p;
	struct qrtr_server s;
	uint8_t out[64];
	static unsigned unknown_data_logs;

	if (!qrtr_parse(bytes, length, &p)) {
		say("mdm: 6: %u bytes that are no QRTR packet (%02x %02x %02x %02x)\n", length, length > 0 ? bytes[0] : 0,
		    length > 1 ? bytes[1] : 0, length > 2 ? bytes[2] : 0, length > 3 ? bytes[3] : 0);
		return 0;
	}
	switch (p.type) {
	case QRTR_TYPE_HELLO:
		say("mdm: 6: HELLO from node %u (QRTR version %u)\n", p.src_node, p.version);
		mdm_modem_node = p.src_node;
		mdm_hello_heard = true;
		return tftp_announce();
	case QRTR_TYPE_NEW_SERVER:
	case QRTR_TYPE_DEL_SERVER:
		if (!qrtr_server_of(&p, &s)) {
			return 0;
		}
		if (s.service == 0 && s.node == 0 && s.port == 0) {
			say("mdm: 6: (the end of a list of servers)\n");
			return 0;
		}
		if (p.type == QRTR_TYPE_DEL_SERVER) {
			for (unsigned i = 0; i < server_count; ) {
				if (servers[i].service == s.service && servers[i].node == s.node && servers[i].port == s.port) {
					servers[i] = servers[--server_count];
				} else {
					i++;
				}
			}
			say("mdm: 6: GONE: service %u (%#x) version %u instance %u at node %u port %u\n",
			    s.service, s.service, s.version, s.instance, s.node, s.port);
			if (mdm_cc) {
				umi_bb_del_server(s.service, s.node, s.port);
			}
			if (bridge_told && s.node != BRIDGE_DSP_NODE) {
				uint32_t srv[5] = { QRTR_TYPE_DEL_SERVER, s.service, s.version | (s.instance << 8), s.node, s.port };
				hakios_adsp_qrtr_from_modem(QRTR_TYPE_DEL_SERVER, s.node, QRTR_PORT_CTRL, BRIDGE_DSP_NODE,
				    QRTR_PORT_CTRL, false, srv, sizeof(srv));
			}
			return 0;
		}
		/* (the router sends its whole list again and again: each service said and kept once) */
		for (unsigned i = 0; i < server_count; i++) {
			if (servers[i].service == s.service && servers[i].instance == s.instance && servers[i].node == s.node &&
			    servers[i].port == s.port) {
				return 0;
			}
		}
		say("mdm: 6: NEW service %u (%#x) version %u instance %u at node %u port %u%s\n",
		    s.service, s.service, s.version, s.instance, s.node, s.port,
		    s.service == QRTR_SERVICE_LOC ? ": LOCATION (QMI LOC)" : "");
		if (server_count < MDM_SERVERS) {
			servers[server_count++] = s;
		}
		if (bridge_told && hakios_adsp_qrtr_from_modem != NULL && s.node != BRIDGE_DSP_NODE) {
			uint32_t srv[5] = { QRTR_TYPE_NEW_SERVER, s.service, s.version | (s.instance << 8), s.node, s.port };
			hakios_adsp_qrtr_from_modem(QRTR_TYPE_NEW_SERVER, s.node, QRTR_PORT_CTRL, BRIDGE_DSP_NODE,
			    QRTR_PORT_CTRL, false, srv, sizeof(srv));
		}
		if (mdm_cc) {
			umi_bb_new_server(s.service, s.version | (s.instance << 8), s.node, s.port);
		}
		if (s.service == QRTR_SERVICE_LOC && !loc.found) {
			loc.found = true;
			loc.node = s.node;
			loc.port = s.port;
		}
		if (!mdm_cc && s.service == DMS_SERVICE && !loc.dms_found) {
			loc.dms_found = true;
			loc.dms_node = s.node;
			loc.dms_port = s.port;
		}
		return 0;
	case QRTR_TYPE_NEW_LOOKUP: {
		uint32_t wanted_svc = p.size >= QRTR_CONTROL_SIZE ? qrtr_le32(p.payload + 4) : 0;
		uint32_t wanted_inst = p.size >= QRTR_CONTROL_SIZE ? qrtr_le32(p.payload + 8) : 0;

		say("mdm: 6: node %u port %u looks for service %u instance %#x\n", p.src_node, p.src_port,
		    wanted_svc, wanted_inst);
		if (mdm_cc) {
			(void)host_announce_to(p.src_node, p.src_port, wanted_svc == 0 ? ~0u : wanted_svc);
		}
		if (bridge_told && p.src_node != BRIDGE_DSP_NODE && p.size >= QRTR_CONTROL_SIZE) {
			hakios_adsp_qrtr_from_modem(QRTR_TYPE_NEW_LOOKUP, p.src_node, p.src_port, BRIDGE_DSP_NODE,
			    QRTR_PORT_CTRL, false, p.payload, p.size);
		}
		return ipcr_send(out, qrtr_make(out, sizeof(out), QRTR_TYPE_NEW_SERVER, QRTR_OUR_NODE, QRTR_PORT_CTRL, p.src_node,
		    p.src_port, (const uint8_t[QRTR_CONTROL_SIZE]){ QRTR_TYPE_NEW_SERVER }, QRTR_CONTROL_SIZE, false));
	}
	case QRTR_TYPE_DATA: {
		int err = 0;

		if (bridge_on && p.dst_node == BRIDGE_DSP_NODE && hakios_adsp_qrtr_from_modem != NULL) {
			if (bridge_said++ < 64u) {
				say("mdm: bridge: mdm->DSP data %u:%#x -> %u:%#x (%u B)\n",
				    p.src_node, p.src_port, p.dst_node, p.dst_port, p.size);
			}
			hakios_adsp_qrtr_from_modem(p.type, p.src_node, p.src_port, BRIDGE_DSP_NODE,
			    p.dst_port, p.confirm_rx, p.payload, p.size);
			return 0;
		}
		if (p.dst_port == TFTP_PORT) {
			err = tftp_packet(&p);
		} else if (mdm_cc && p.dst_port == SERVREG_PORT) {
			err = servreg_packet(&p);
		} else if (p.dst_port == LOC_PORT) {
			err = loc_packet(&p);
		} else if (mdm_cc && cc_nas_packet(&p)) {
			err = 0;
		} else if (mdm_cc && cc_wds_packet(&p)) {
			err = 0;
		} else if (mdm_cc && cc_voice_packet(&p)) {
			err = 0;
		} else if (mdm_cc && cc_imsa_packet(&p)) {
			err = 0;
		} else if (mdm_cc && cc_imss_packet(&p)) {
			err = 0;
		} else if (mdm_cc && cc_pdc_packet(&p)) {
			err = 0;
		} else if (mdm_cc && cc_dcm_packet(&p)) {
			err = 0;
		} else if (mdm_cc && cc_wms_packet(&p)) {
			err = 0;
		} else if (mdm_cc && cc_handle_qmi_wait(&p)) {
			err = 0;
		} else if (mdm_cc && umi_bb_qrtr(p.dst_port, p.src_node, p.src_port, p.payload, p.size)) {
			cc_bb_active_ms = since_reset_ms();
			err = 0;
		} else if (unknown_data_logs++ < 32) {
			say("mdm: 6: data from %u:%u to port %#x, %u bytes (no listener)%s\n", p.src_node, p.src_port,
			    p.dst_port, p.size, p.confirm_rx ? "; RESUME_TX sent" : "");
			/*
			 * (2026-12-08) A reply that lands on a port of ours and is not matched is either another
			 * service's notification or our own answer with a field read wrong, and the two look the same
			 * in the line above. The first bytes say which: QMI's type|txn and message id.
			 */
			if (p.size >= 7 && (p.dst_port == CC_QMI_PORT || p.dst_port == CC_WDA_PORT || p.dst_port == CC_WDS_PORT)) {
				say("mdm: 6:   QMI? type %#x txn %u msg %#x (waiting for txn %u msg %#x on port %#x)\n",
				    p.payload[0], p.payload[1] | (unsigned)p.payload[2] << 8,
				    p.payload[3] | (unsigned)p.payload[4] << 8, cc_wait.txn, cc_wait.msg, cc_wait.dst_port);
			}
		}
		if (err != 0 || !p.confirm_rx) {
			return err;
		}
		if (p.confirm_rx) {
			uint8_t resume[QRTR_CONTROL_SIZE] = { 0 };

			qrtr_put32(resume, QRTR_TYPE_RESUME_TX);
			qrtr_put32(resume + 4, QRTR_OUR_NODE);
			qrtr_put32(resume + 8, p.dst_port);
			return ipcr_send(out, qrtr_make(out, sizeof(out), QRTR_TYPE_RESUME_TX, QRTR_OUR_NODE, p.dst_port, p.src_node,
			    p.src_port, resume, QRTR_CONTROL_SIZE, false));
		}
		return 0;
	}
	default:
		say("mdm: 6: control %u from %u:%u (%u bytes)\n", p.type, p.src_node, p.src_port, p.size);
		return 0;
	}
}

static void cc_qmi_outcome(const uint8_t *qmi, uint32_t len, unsigned *result_out, unsigned *err_out);

static uint32_t
cc_nas_radio_tech(uint8_t qmi_radio)
{
	switch (qmi_radio) {
	case 4:  return 1;      /* GSM */
	case 5:  return 2;      /* UMTS/WCDMA */
	case 8:  return 8;      /* LTE */
	case 12: return 9;      /* 5G NR */
	default: return 0;
	}
}

static uint32_t
cc_nas_bars(int32_t dbm)
{
	if (dbm >= -85) {
		return 5;
	}
	if (dbm >= -95) {
		return 4;
	}
	if (dbm >= -105) {
		return 3;
	}
	if (dbm >= -115) {
		return 2;
	}
	return 1;
}

static void
cc_nas_dump_tlvs(const uint8_t *msg, uint32_t len, uint16_t msg_id, uint8_t qtype)
{
	static unsigned dumps;
	char line[112];
	uint32_t pos = 0, at = 7, part = 0;

	if (dumps >= 16) {
		return;
	}
	dumps++;
	while (at + 3 <= len) {
		uint32_t t = msg[at], l = (uint32_t)msg[at + 1] | ((uint32_t)msg[at + 2] << 8);
		char item[40];
		int ipos = 0;

		if (at + 3 + l > len) {
			break;
		}
		ipos = snprintf(item, sizeof(item), " %#x(%u):", t, l);
		for (uint32_t k = 0; k < l && k < 6 && ipos + 3 < (int)sizeof(item); k++) {
			ipos += snprintf(item + ipos, sizeof(item) - (size_t)ipos, "%02x", msg[at + 3 + k]);
		}
		if (l > 6 && ipos + 3 < (int)sizeof(item)) {
			ipos += snprintf(item + ipos, sizeof(item) - (size_t)ipos, "..");
		}
		if (pos != 0 && pos + (uint32_t)ipos + 1 >= sizeof(line)) {
			line[pos] = 0;
			say("mdm: cc: NAS tlvs (%s %#x #%u):%s\n", qtype == 0x04 ? "ind" : "rsp", msg_id, part++, line);
			pos = 0;
		}
		int w = snprintf(line + pos, sizeof(line) - pos, "%s", item);
		if (w > 0) {
			pos += (uint32_t)w < sizeof(line) - pos ? (uint32_t)w : sizeof(line) - pos - 1;
		}
		at += 3 + l;
	}
	if (pos != 0 || part == 0) {
		line[pos] = 0;
		say("mdm: cc: NAS tlvs (%s %#x #%u):%s\n", qtype == 0x04 ? "ind" : "rsp", msg_id, part, line);
	}
}

static void
cc_nas_apply(const uint8_t *msg, uint32_t len)
{
	uint8_t qtype = msg[0] & 0x06;
	uint16_t msg_id = (uint16_t)(msg[3] | ((uint16_t)msg[4] << 8));
	uint32_t size = 0;
	bool changed = false;

	if (qtype == 0x02) {
		unsigned res = ~0u, qerr = ~0u;

		cc_qmi_outcome(msg, len, &res, &qerr);
		if (res != ~0u && res != 0) {
			static unsigned err_logs;
			if (err_logs++ < 6) {
				say("mdm: cc: NAS msg %#x error res=%u err=%u\n", msg_id, res, qerr);
			}
			return;
		}
	}
	if (msg_id == 0x0024) {
		const uint8_t *ss = cc_qmi_tlv(msg, len, 0x01, &size);

		if (ss != NULL && size >= 5 && size >= 5u + ss[4]) {
			uint32_t reg = ss[0] == 1 ? 1u : 0u;
			uint32_t tech = (ss[4] > 0 && size >= 6) ? cc_nas_radio_tech(ss[5]) :
			    (reg != 0 && cell_state.radio_tech != 0xffffffffu ? cell_state.radio_tech : 0u);
			uint32_t bars = (reg != 0 && cell_state.dbm != 0xffffffffu) ?
			    cc_nas_bars(-(int32_t)cell_state.dbm) : 0u;

			if (cell_state.registered != reg || cell_state.radio_tech != tech ||
			    (cell_state.dbm != 0xffffffffu && cell_state.bars != bars)) {
				changed = true;
			}
			cell_state.registered = reg;
			cell_state.radio_tech = tech;
			if (reg == 0 || cell_state.dbm != 0xffffffffu) {
				cell_state.bars = bars;
			}
		}
		{
			const uint8_t *plmn = cc_qmi_tlv(msg, len, 0x12, &size);
			if (plmn == NULL || size < 5 || size < 5u + plmn[4]) {
				plmn = cc_qmi_tlv(msg, len, 0x10, &size);
			}
			if (plmn != NULL && size >= 5 && size >= 5u + plmn[4]) {
				uint32_t mcc = (uint32_t)plmn[0] | ((uint32_t)plmn[1] << 8);
				uint32_t mnc = (uint32_t)plmn[2] | ((uint32_t)plmn[3] << 8);
				uint32_t n = plmn[4] < sizeof(cell_state.operator) - 1 ? plmn[4] :
				    sizeof(cell_state.operator) - 1;
				char op[48];

				memcpy(op, plmn + 5, n);
				op[n] = 0;
				if ((mcc != 0xffffu && (cell_state.mcc != mcc || cell_state.mnc != mnc)) ||
				    cell_state.operator_len != n || memcmp(cell_state.operator, op, n) != 0) {
					changed = true;
				}
				if (mcc != 0xffffu) {
					cell_state.mcc = mcc;
					cell_state.mnc = mnc;
				}
				memcpy(cell_state.operator, op, n + 1);
				cell_state.operator_len = n;
			} else if (cell_state.registered == 1 && cell_state.mcc == 0xffffffffu) {
				cc_nas_dump_tlvs(msg, len, msg_id, qtype);
			}
		}
	} else if (msg_id == 0x004f || msg_id == 0x0051) {
		static const struct {
			uint8_t tlv;
			uint8_t min_len;
			uint8_t off;
			uint8_t width;
			uint8_t qmi_radio;
		} sig_map[] = {
			{ 0x17, 4, 0, 2, 12 },  /* NR5G RSSI/RSRP */
			{ 0x14, 6, 2, 2, 8 },   /* LTE RSRP */
			{ 0x13, 3, 0, 1, 5 },   /* WCDMA RSCP */
			{ 0x12, 1, 0, 1, 4 },   /* GSM RSSI */
		};
		int32_t level = 0;
		uint8_t sig_radio = 0;
		bool have_sig = false;

		for (unsigned i = 0; i < sizeof(sig_map) / sizeof(sig_map[0]); i++) {
			const uint8_t *v = cc_qmi_tlv(msg, len, sig_map[i].tlv, &size);

			if (v != NULL && size >= sig_map[i].min_len) {
				int32_t cand = sig_map[i].width == 2
				    ? (int16_t)((uint16_t)v[sig_map[i].off] | ((uint16_t)v[sig_map[i].off + 1] << 8))
				    : (int8_t)v[sig_map[i].off];

				if (cand >= -150 && cand <= -30) {
					level = cand;
					sig_radio = sig_map[i].qmi_radio;
					have_sig = true;
					break;
				}
			}
		}
		if (!have_sig) {
			cc_nas_dump_tlvs(msg, len, msg_id, qtype);
		} else {
			uint32_t dbm = (uint32_t)(-level);
			uint32_t bars = cell_state.registered == 1 ? cc_nas_bars(level) : 0u;
			uint32_t tech = (cell_state.radio_tech == 0xffffffffu || cell_state.radio_tech == 0) ?
			    cc_nas_radio_tech(sig_radio) : cell_state.radio_tech;

			if (cell_state.dbm != dbm || cell_state.bars != bars || cell_state.radio_tech != tech) {
				changed = true;
			}
			cell_state.dbm = dbm;
			cell_state.bars = bars;
			cell_state.radio_tech = tech;
		}
	}
	if (changed) {
		say("mdm: cc: NAS (%s %#x): reg=%u tech=%u plmn=%u-%u op=\"%s\" dbm=-%u bars=%u\n",
		    qtype == 0x04 ? "ind" : "rsp", msg_id, cell_state.registered, cell_state.radio_tech,
		    cell_state.mcc, cell_state.mnc, cell_state.operator,
		    cell_state.dbm != 0xffffffffu ? cell_state.dbm : 0u,
		    cell_state.bars != 0xffffffffu ? cell_state.bars : 0u);
	}
}

static bool
cc_nas_packet(const struct qrtr_packet *p)
{
	uint8_t qtype;
	uint16_t msg_id;

	if (p->dst_port != CC_QMI_PORT || p->size < 7) {
		return false;
	}
	qtype = p->payload[0] & 0x06;
	msg_id = (uint16_t)(p->payload[3] | ((uint16_t)p->payload[4] << 8));
	if (msg_id == 0x0034 && qtype == 0x02) {
		unsigned res = ~0u, qerr = ~0u;
		cc_qmi_outcome(p->payload, p->size, &res, &qerr);
		say("mdm: cc: NAS get_sys_sel_pref res=%u err=%u len=%u\n", res, qerr, p->size);
		cc_nas_dump_tlvs(p->payload, p->size, msg_id, qtype);
		return true;
	}
	if (!((msg_id == 0x0024 && (qtype == 0x02 || qtype == 0x04)) ||
	    (msg_id == 0x004f && qtype == 0x02) ||
	    (msg_id == 0x0051 && qtype == 0x04))) {
		return false;
	}
	cc_nas_apply(p->payload, p->size);
	return true;
}


/*
 * ---- the EFS channels (10 to the modem, 11 from it): the SDX55's remote file system over Sahara ----
 * (2026-11-14) 103 s into the first GNSS session every register read all ones: the modem had restarted. The OnePlus 8
 * Pro port names the cause: the modem's application processor (remotefs_sahara.c) talks Sahara to the host on these
 * channels about 75-100 s after the mission begins -- HELLO, then memory debug (the host is to read its EFS image and
 * keep it: Qualcomm's ks -m) -- and with nobody answering it gives up with "ssr:AP:remotefs_sahara.c:850". So it is
 * answered as theirs does: HELLO_RESP, the table read, each region read in 4 KB pieces and COUNTED AND THROWN AWAY
 * (an EFS holds the IMEI: nothing of it is said or kept, nothing written anywhere), then RESET.
 */
#define EFS_TO_DEVICE           10
#define EFS_FROM_DEVICE         11
#define EFS_EVENT_RING          1               /* (step 4's known channels: 10/11 on event ring 1) */
#define EFS_ELEMENTS            16
#define EFS_SLOT                0x2000
#define EFS_QUEUE               8
#define EFS_PIECE               0x1000u

static struct {
	unsigned head, tail, dropped;
	uint32_t length[EFS_QUEUE];
	uint8_t packet[EFS_QUEUE][EFS_SLOT];
} efsq;

enum { EFS_IDLE, EFS_TABLE, EFS_REGION };
static struct {
	int state;
	bool is64, open;
	uint32_t want, got, table_length;
	uint8_t table[1024];
	uint64_t base[16], length[16], done, piece, bytes;
	unsigned entries, entry, sessions, regions, said;
} efs;

static void
efs_received(__unused void *context, __unused unsigned channel, const uint8_t *bytes, uint32_t length, __unused bool end)
{
	unsigned slot = efsq.tail % EFS_QUEUE;

	if (efsq.tail - efsq.head == EFS_QUEUE || length > EFS_SLOT) {
		efsq.dropped++;
		return;
	}
	memcpy(efsq.packet[slot], bytes, length);
	efsq.length[slot] = length;
	efsq.tail++;
}

static int
efs_send(const uint32_t *words, uint32_t length)
{
	uint8_t b[0x30];

	for (uint32_t i = 0; i < length / 4; i++) {
		qrtr_put32(b + 4 * i, words[i]);
	}
	return lmi_mhi_send(&mhi, EFS_TO_DEVICE, b, length, true, 2000);
}

static int
efs_read(uint64_t address, uint64_t length)
{
	if (efs.is64) {
		const uint32_t w[6] = { 0x11, 0x20, (uint32_t)address, (uint32_t)(address >> 32), (uint32_t)length,
			                (uint32_t)(length >> 32) };   /* MEM_READ64 */
		uint32_t padded[8] = { w[0], w[1], w[2], w[3], w[4], w[5], 0, 0 };

		return efs_send(padded, 0x20);
	} else {
		const uint32_t w[4] = { 0x0a, 0x10, (uint32_t)address, (uint32_t)length };   /* MEM_READ */

		return efs_send(w, 0x10);
	}
}

/* the next piece of the region being read, or the next region, or the end of the session */
static int
efs_next(void)
{
	while (efs.entry < efs.entries) {
		uint64_t left = efs.length[efs.entry] - efs.done;

		if (left == 0) {
			efs.entry++;
			efs.done = 0;
			continue;
		}
		efs.piece = left > EFS_PIECE ? EFS_PIECE : left;
		efs.want = (uint32_t)efs.piece;
		efs.got = 0;
		efs.state = EFS_REGION;
		return efs_read(efs.base[efs.entry] + efs.done, efs.piece);
	}
	{
		const uint32_t reset[2] = { 0x07, 0x08 };     /* RESET */

		say("mdm: 6: efs: memory debug %u done: %u regions, %llu bytes read and thrown away\n", efs.sessions, efs.regions,
		    efs.bytes);
		efs.state = EFS_IDLE;
		return efs_send(reset, 8);
	}
}

static int
efs_packet(const uint8_t *p, uint32_t length)
{
	uint32_t cmd;

	if (efs.state == EFS_TABLE || efs.state == EFS_REGION) {
		uint32_t take = length < efs.want - efs.got ? length : efs.want - efs.got;

		if (efs.state == EFS_TABLE && efs.got < sizeof(efs.table)) {
			memcpy(efs.table + efs.got, p, take < sizeof(efs.table) - efs.got ? take : sizeof(efs.table) - efs.got);
		}
		efs.got += take;
		if (efs.state == EFS_REGION) {
			efs.bytes += take;
		}
		if (efs.got < efs.want) {
			return 0;
		}
		if (efs.state == EFS_TABLE) {
			uint32_t entry_size = efs.is64 ? 64 : 52;

			efs.entries = efs.table_length / entry_size;
			efs.entries = efs.entries > 16 ? 16 : efs.entries;
			for (unsigned i = 0; i < efs.entries; i++) {
				const uint8_t *e = efs.table + i * entry_size;

				if (efs.is64) {
					efs.base[i] = (uint64_t)loc_le32(e + 8) | (uint64_t)loc_le32(e + 12) << 32;
					efs.length[i] = (uint64_t)loc_le32(e + 16) | (uint64_t)loc_le32(e + 20) << 32;
				} else {
					efs.base[i] = loc_le32(e + 4);
					efs.length[i] = loc_le32(e + 8);
				}
				say("mdm: 6: efs: region %u: %llu bytes\n", i, efs.length[i]);
			}
			efs.regions = efs.entries;
			efs.entry = 0;
			efs.done = 0;
		} else {
			efs.done += efs.piece;
		}
		return efs_next();
	}
	if (length < 8) {
		return 0;
	}
	cmd = loc_le32(p);
	if (efs.said++ < 20) {
		say("mdm: 6: efs: Sahara command %#x, %u bytes\n", cmd, length);
	}
	switch (cmd) {
	case 0x01: {                                    /* HELLO: answered with its own mode */
		const uint32_t reply[12] = { 0x02, 0x30, 2, 1, 0, length >= 24 ? loc_le32(p + 20) : 0, 0, 0, 0, 0, 0, 0 };

		return efs_send(reply, 0x30);
	}
	case 0x09:                                      /* MEM_DEBUG: table address, length */
	case 0x10: {                                    /* MEM_DEBUG64 */
		uint64_t address, table_length;

		efs.is64 = cmd == 0x10;
		if (length < (efs.is64 ? 24u : 16u)) {
			return 0;
		}
		address = efs.is64 ? ((uint64_t)loc_le32(p + 12) << 32 | loc_le32(p + 8)) : loc_le32(p + 8);
		table_length = efs.is64 ? ((uint64_t)loc_le32(p + 20) << 32 | loc_le32(p + 16)) : loc_le32(p + 12);
		efs.sessions++;
		efs.table_length = table_length > sizeof(efs.table) ? (uint32_t)sizeof(efs.table) : (uint32_t)table_length;
		efs.want = efs.table_length;
		efs.got = 0;
		efs.bytes = 0;
		efs.state = EFS_TABLE;
		say("mdm: 6: efs: memory debug %u (%s): a table of %llu bytes\n", efs.sessions, efs.is64 ? "64-bit" : "32-bit",
		    table_length);
		return efs_read(address, efs.table_length);
	}
	case 0x08:                                      /* RESET_RESP */
		say("mdm: 6: efs: reset answered\n");
		return 0;
	default:
		return 0;
	}
}

/* ---- mdm_cc: CommCenter AppleBaseband + QMAP (IP_HW0) bridge (ported from hakios-thyme) ---------------- */

#define IPHW_TO_DEVICE          100u
#define IPHW_FROM_DEVICE        101u
#define IPHW_TX_ER              7u
#define IPHW_RX_ER              8u
#define IPHW_ELEMENTS           32u
#define IPHW_PACKET             32768u
#define LMI_CELL_QUEUE          64u
#define LMI_CELL_MTU_MAX        2048u

static bool iphw_open, iphw_tx_open, iphw_rx_open;
static uint64_t iphw_tx_count, iphw_rx_count, iphw_drop_count;
static uint8_t iphw_rx_buf[IPHW_PACKET], iphw_tx_buf[IPHW_PACKET];
static uint32_t iphw_rx_partial;
static bool iphw_rx_skip;

static LCK_GRP_DECLARE(lmi_cell_lock_grp, "hakios-lmi-cell");
static LCK_MTX_DECLARE(lmi_cell_lock, &lmi_cell_lock_grp);
struct lmi_cell_ring {
	unsigned        head, tail;
	uint32_t        dropped;
	uint16_t        length[LMI_CELL_QUEUE];
	uint8_t         mux[LMI_CELL_QUEUE];
	uint8_t         packet[LMI_CELL_QUEUE][LMI_CELL_MTU_MAX];
};
static struct lmi_cell_ring lmi_cell_tx, lmi_cell_rx;

static bool
lmi_cell_ready(void)
{
	return __atomic_load_n(&iphw_open, __ATOMIC_ACQUIRE);
}

static bool
lmi_cell_tx_pending(void)
{
	return __atomic_load_n(&lmi_cell_tx.head, __ATOMIC_RELAXED) !=
	    __atomic_load_n(&lmi_cell_tx.tail, __ATOMIC_ACQUIRE);
}

static void
lmi_cell_rings_reset(void)
{
	lck_mtx_lock(&lmi_cell_lock);
	lmi_cell_tx.head = lmi_cell_tx.tail = 0;
	lmi_cell_rx.head = lmi_cell_rx.tail = 0;
	lck_mtx_unlock(&lmi_cell_lock);
}

/* Queue an outgoing IPv4 packet from hakios.cell (en1) for mdm_thread to send in QMAP over IP_HW0. */
static bool
lmi_cell_transmit(uint8_t mux, const void *packet, size_t length)
{
	unsigned slot;

	if (!lmi_cell_ready() || packet == NULL || length == 0 || length > LMI_CELL_MTU_MAX) {
		return false;
	}
	lck_mtx_lock(&lmi_cell_lock);
	if (lmi_cell_tx.tail - lmi_cell_tx.head >= LMI_CELL_QUEUE) {
		lmi_cell_tx.dropped++;
		lck_mtx_unlock(&lmi_cell_lock);
		return false;
	}
	slot = lmi_cell_tx.tail % LMI_CELL_QUEUE;
	lmi_cell_tx.mux[slot] = mux;
	lmi_cell_tx.length[slot] = (uint16_t)length;
	memcpy(lmi_cell_tx.packet[slot], packet, length);
	__atomic_store_n(&lmi_cell_tx.tail, lmi_cell_tx.tail + 1, __ATOMIC_RELEASE);
	lck_mtx_unlock(&lmi_cell_lock);
	umi_modem_wake();
	return true;
}

static uint32_t
lmi_cell_tx_take(uint8_t *mux_out, uint8_t *buf, uint32_t max)
{
	uint32_t len = 0;

	lck_mtx_lock(&lmi_cell_lock);
	if (lmi_cell_tx.head != lmi_cell_tx.tail) {
		unsigned slot = lmi_cell_tx.head % LMI_CELL_QUEUE;
		uint32_t n = lmi_cell_tx.length[slot];

		if (n <= max) {
			*mux_out = lmi_cell_tx.mux[slot];
			memcpy(buf, lmi_cell_tx.packet[slot], n);
			len = n;
		} else {
			lmi_cell_tx.dropped++;
		}
		__atomic_store_n(&lmi_cell_tx.head, lmi_cell_tx.head + 1, __ATOMIC_RELEASE);
	}
	lck_mtx_unlock(&lmi_cell_lock);
	return len;
}

static bool
lmi_cell_rx_push(uint8_t mux, const uint8_t *bytes, uint32_t length)
{
	unsigned slot;

	if (length == 0 || length > LMI_CELL_MTU_MAX) {
		return false;
	}
	lck_mtx_lock(&lmi_cell_lock);
	if (lmi_cell_rx.tail - lmi_cell_rx.head >= LMI_CELL_QUEUE) {
		lmi_cell_rx.dropped++;
		lck_mtx_unlock(&lmi_cell_lock);
		return false;
	}
	slot = lmi_cell_rx.tail % LMI_CELL_QUEUE;
	lmi_cell_rx.mux[slot] = mux;
	lmi_cell_rx.length[slot] = (uint16_t)length;
	memcpy(lmi_cell_rx.packet[slot], bytes, length);
	lmi_cell_rx.tail++;
	lck_mtx_unlock(&lmi_cell_lock);
	return true;
}

/* Drain received QMAP packets from IP_HW0 into hakios.cell on its poll thread without holding lmi_cell_lock. */
static unsigned
lmi_cell_poll(void (*receive)(uint8_t mux, const uint8_t *packet, size_t length))
{
	unsigned count = 0;

	if (receive == NULL) {
		return 0;
	}
	for (;;) {
		uint8_t pkt[LMI_CELL_MTU_MAX], mux = 0;
		uint16_t len = 0;

		lck_mtx_lock(&lmi_cell_lock);
		if (lmi_cell_rx.head != lmi_cell_rx.tail) {
			unsigned slot = lmi_cell_rx.head % LMI_CELL_QUEUE;

			mux = lmi_cell_rx.mux[slot];
			len = lmi_cell_rx.length[slot];
			memcpy(pkt, lmi_cell_rx.packet[slot], len);
			lmi_cell_rx.head++;
		}
		lck_mtx_unlock(&lmi_cell_lock);
		if (len == 0) {
			break;
		}
		receive(mux, pkt, len);
		count++;
	}
	return count;
}

static void
lmi_cell_status(char *to, size_t size)
{
	snprintf(to, size, "IP_HW0 tx=%llu rx=%llu drop=%llu ring_drop=%u/%u",
	    (unsigned long long)iphw_tx_count, (unsigned long long)iphw_rx_count,
	    (unsigned long long)iphw_drop_count, lmi_cell_tx.dropped, lmi_cell_rx.dropped);
}

static const struct hakios_cell_ops lmi_cell_ops = {
	.ready = lmi_cell_ready,
	.transmit = lmi_cell_transmit,
	.poll = lmi_cell_poll,
	.status = lmi_cell_status,
};

static struct {
	uint16_t primary_gw, secondary_gw;
	unsigned card_present;
	unsigned ready_slot, logical_aid_len;
	uint8_t logical_aid[32];
} cc_uim_state;
static bool cc_dms_warmed, cc_uim_dig_switched;
static bool mdm_data_on;            /* mdm_data=1: open the data path (it lost the link on 12-08) */
static bool mdm_ims_on;             /* mdm_data=1 and mdm_ims!=0: also bring up secondary IMS PDN (mux 2) */

void
umi_modem_wake(void)
{
	os_atomic_inc(&mdm_wake_seq, relaxed);
	thread_wakeup((event_t)&mdm_irqs);
}

int
umi_modem_state(void)
{
	return __atomic_load_n(&mdm_link_state, __ATOMIC_ACQUIRE);
}

int
umi_modem_restart(void)
{
	if (!mdm_cc || umi_modem_state() != 2 || mdm_restart_count >= 6 || mdm_quiescing) {
		return 0;
	}
	__atomic_store_n(&mdm_restart_req, 1, __ATOMIC_RELEASE);
	umi_modem_wake();
	return 1;
}

unsigned
umi_modem_restarts(void)
{
	return mdm_restart_count;
}

int
umi_bb_announce(uint32_t service, uint32_t version, uint32_t instance, uint32_t port)
{
	uint32_t vi = (version & 0xffu) | (instance << 8);
	int slot = -1;

	for (int i = 0; i < BB_HOST_SVCS_MAX; i++) {
		if (bb_host_svcs[i].used && bb_host_svcs[i].service == service &&
		    bb_host_svcs[i].version_instance == vi && bb_host_svcs[i].port == port) {
			slot = i;
			break;
		}
		if (!bb_host_svcs[i].used && slot < 0) {
			slot = i;
		}
	}
	if (slot < 0) {
		return ENOSPC;
	}
	bb_host_svcs[slot].used = true;
	bb_host_svcs[slot].service = service;
	bb_host_svcs[slot].version_instance = vi;
	bb_host_svcs[slot].port = port;
	if (mhi.ready && mdm_hello_heard) {
		return host_announce_one(mdm_modem_node, QRTR_PORT_CTRL, service, vi, port);
	}
	return 0;
}

static void
iphw_received(__unused void *context, __unused unsigned channel, const uint8_t *bytes, uint32_t length, bool end)
{
	if (iphw_rx_partial == 0 && !iphw_rx_skip && length > IPHW_PACKET) {
		iphw_rx_skip = true;
	}
	if (!iphw_rx_skip) {
		if (iphw_rx_partial + length <= IPHW_PACKET) {
			memcpy(iphw_rx_buf + iphw_rx_partial, bytes, length);
			iphw_rx_partial += length;
		} else {
			iphw_rx_skip = true;
		}
	}
	if (!end) {
		return;
	}
	if (iphw_rx_skip) {
		iphw_drop_count++;
		iphw_rx_partial = 0;
		iphw_rx_skip = false;
		return;
	}
	uint32_t rx_len = iphw_rx_partial, at = 0;

	iphw_rx_partial = 0;
	while (at + 4 <= rx_len) {
		uint32_t pad = iphw_rx_buf[at] & 0x3fu;
		bool cmd = (iphw_rx_buf[at] & 0xc0u) != 0;
		uint8_t mux = iphw_rx_buf[at + 1];
		uint32_t pkt = ((uint32_t)iphw_rx_buf[at + 2] << 8) | iphw_rx_buf[at + 3];

		if (pkt == 0 || pad > pkt || at + 4 + pkt > rx_len) {
			iphw_drop_count++;
			break;
		}
		if (!cmd) {
			if (umi_bb_data_input(mux, iphw_rx_buf + at + 4, pkt - pad) ||
			    lmi_cell_rx_push(mux, iphw_rx_buf + at + 4, pkt - pad)) {
				iphw_rx_count++;
			} else {
				iphw_drop_count++;
			}
			cc_bb_active_ms = since_reset_ms();
		}
		at += 4 + pkt;
	}
}

#define MDM_DIAG_TO_DEV         4u
#define MDM_DIAG_FROM_DEV       5u
#define MDM_DIAG_RING           256u
#define MDM_DIAG_LINE           400u
#define MDM_DIAG_QSR_RING       64u
#define MDM_DIAG_V99_RING       256u
#define MDM_DIAG_Q              16u
#define MDM_DIAG_SLOT           0x1000u
#define MDM_DIAG_SIP_ITEM       0x56eu  /* Equipment 1, IMS SIP Message (0x156e). */


static struct {
	bool wanted, open, enabled, escaped, voice_window;
	uint64_t voice_window_until_ms;
	uint8_t frame[4096];
	uint32_t frame_len;
	char ring[MDM_DIAG_RING][MDM_DIAG_LINE];
	char qsr_ring[MDM_DIAG_QSR_RING][96];
	char v99_ring[MDM_DIAG_V99_RING][160];
	uint32_t head, printed, qsr_head, qsr_printed, v99_head, v99_printed, frames, printed_lines, voice_lines, voice_win_lines;
	/* (2026-12-11) which commands arrive wrapped in 0x98, and how often */
	uint8_t  wrapped_cmd[64];
	uint32_t wrapped_cnt[64];
	uint32_t wrapped_seen;
	uint32_t v99_live, v99_win_live, v99_vrange_live, qsr_live, qsr_win_live;
	uint32_t v99_idx[1024];
	uint16_t v99_cnt[1024];
	uint32_t non79_logs;
	uint32_t pkt_cnt[256];
	bool sip_capture, sip_valid, sip_saved, sip_started, sip_restore, sip_done;
	uint32_t sip_items, sip_records;
	uint64_t sip_deadline;
	uint8_t sip_mask[512];

	unsigned qhead, qtail;
	uint32_t qlen[MDM_DIAG_Q];
	uint8_t qbuf[MDM_DIAG_Q][MDM_DIAG_SLOT];
} mdm_diag_st;

static bool
mdm_has_ci(const char *hay, const char *needle)
{
	size_t nlen = strlen(needle);

	for (; *hay != 0; hay++) {
		size_t i = 0;
		for (; i < nlen; i++) {
			char a = hay[i], b = needle[i];
			if (a == 0) return false;
			if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
			if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
			if (a != b) break;
		}
		if (i == nlen) return true;
	}
	return false;
}

static void
mdm_diag_received(__unused void *context, __unused unsigned channel, const uint8_t *bytes, uint32_t length, __unused bool end)
{
	unsigned slot = mdm_diag_st.qtail % MDM_DIAG_Q;

	if (mdm_diag_st.qtail - mdm_diag_st.qhead >= MDM_DIAG_Q || length > MDM_DIAG_SLOT) {
		return;
	}
	memcpy(mdm_diag_st.qbuf[slot], bytes, length);
	mdm_diag_st.qlen[slot] = length;
	mdm_diag_st.qtail++;
}

static uint16_t
mdm_diag_crc(const uint8_t *d, uint32_t n)
{
	uint16_t crc = 0xffffu;

	while (n-- > 0) {
		crc ^= *d++;
		for (unsigned b = 0; b < 8; b++) {
			crc = (crc & 1u) ? (uint16_t)((crc >> 1) ^ 0x8408u) : (uint16_t)(crc >> 1);
		}
	}
	return (uint16_t)~crc;
}

static int
mdm_diag_send(const uint8_t *payload, uint32_t n)
{
	uint8_t out[2u * (16u + sizeof(mdm_diag_st.sip_mask) + 2u) + 1u];
	uint32_t o = 0;
	if (n > (sizeof(out) - 1u) / 2u - 2u) {
		return EMSGSIZE;
	}
	uint16_t crc = mdm_diag_crc(payload, n);
	uint8_t tail[2] = { (uint8_t)crc, (uint8_t)(crc >> 8) };

	for (uint32_t i = 0; i < n + 2u; i++) {
		uint8_t b = i < n ? payload[i] : tail[i - n];
		if (b == 0x7eu || b == 0x7du) {
			out[o++] = 0x7du;
			out[o++] = (uint8_t)(b ^ 0x20u);
		} else {
			out[o++] = b;
		}
	}
	out[o++] = 0x7eu;
	return lmi_mhi_send(&mhi, MDM_DIAG_TO_DEV, out, o, true, 2000);
}

static bool
mdm_ascii_equal_ci(const uint8_t *p, const char *word, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		unsigned a = p[i], b = (uint8_t)word[i];
		if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
		if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
		if (a != b) return false;
	}
	return true;
}

/* Only emit codec parameters from the SDP body; SIP headers can contain credentials. */
static void
mdm_diag_sip_record(const uint8_t *f, uint32_t n)
{
	if (n < 32u || f[16 + 1] > 1u || f[16 + 2] == 0) return;
	uint32_t method = f[24] | ((uint32_t)f[25] << 8);
	uint32_t status = f[26] | ((uint32_t)f[27] << 8);
	if (method != 2u || (status != 0u && status != 183u && status != 200u)) return;
	uint32_t start = 32u + f[19];
	uint32_t used = f[22] | ((uint32_t)f[23] << 8);
	if (start > n || used > n - start || !used || mdm_diag_st.sip_records >= 24u) return;
	mdm_diag_st.sip_records++;
	const uint8_t *msg = f + start;
	if (msg[used - 1] == 0) used--;
	bool body = false, audio = false;
	unsigned maps = 0;
	for (uint32_t i = 0; i < used;) {
		uint32_t j = i;
		while (j < used && msg[j] != '\n') j++;
		uint32_t len = j - i;
		const uint8_t *line = msg + i;
		i = j < used ? j + 1 : used;
		if (len && line[len - 1] == '\r') len--;
		if (!body) { body = len == 0; continue; }
		if (len >= 2 && !memcmp(line, "m=", 2)) {
			audio = len >= 8 && !memcmp(line, "m=audio ", 8);
			continue;
		}
		if (!audio) continue;
		if (len > 9 && !memcmp(line, "a=rtpmap:", 9)) {
			uint32_t at = 9, pt = 0;
			while (at < len && at < 12 && line[at] >= '0' && line[at] <= '9') pt = pt * 10 + line[at++] - '0';
			if (at == 9 || at >= len || line[at++] != ' ' || pt > 127) continue;
			static const char *const codecs[] = { "AMR/8000", "AMR-WB/16000", "EVS/16000", "telephone-event/8000", "telephone-event/16000" };
			for (unsigned k = 0; k < sizeof(codecs)/sizeof(codecs[0]); k++) {
				size_t width = strlen(codecs[k]);
				if (len - at >= width && (len - at == width || line[at + width] == '/') &&
				    mdm_ascii_equal_ci(line + at, codecs[k], width)) {
					say("mdm: sdp: status=%u dir=%u pt=%u rtpmap=%s\n", status, f[17], pt, codecs[k]);
					maps++; break;
				}
			}
		} else if (len > 7 && !memcmp(line, "a=fmtp:", 7)) {
			uint32_t at = 7, pt = 0;
			while (at < len && at < 10 && line[at] >= '0' && line[at] <= '9') pt = pt * 10 + line[at++] - '0';
			if (at == 7 || at >= len || line[at++] != ' ' || pt > 127) continue;
			while (at < len) {
				while (at < len && (line[at] == ' ' || line[at] == ';')) at++;
				uint32_t end = at; while (end < len && line[end] != ';') end++;
				static const char *const keys[] = {"octet-align=", "mode-set=", "mode-change-capability="};
				for (unsigned k = 0; k < sizeof(keys)/sizeof(keys[0]); k++) {
					size_t width = strlen(keys[k]);
					if (end - at <= width || !mdm_ascii_equal_ci(line + at, keys[k], width)) continue;
					uint32_t v = at + (uint32_t)width, last = v;
					while (last < end && ((line[last] >= '0' && line[last] <= '9') || line[last] == ',')) last++;
					if (last == end && last - v <= 24) say("mdm: sdp: status=%u pt=%u %s%.*s\n", status, pt, keys[k], (int)(last-v), (const char *)line+v);
				}
				at = end;
			}
		}
	}
	say("mdm: sdp: IMS SIP status=%u dir=%u saved=%u body=%u known_maps=%u\n", status, f[17], used, body, maps);
	if (body && maps && status == 183u && f[17] == 0) mdm_diag_st.sip_restore = true;
}

static void
mdm_sip_mask_tick(uint64_t now)
{
	if (!mdm_diag_st.sip_capture || mdm_diag_st.sip_done || !mdm_diag_st.sip_valid || !mdm_diag_st.sip_saved) return;
	bool restore = mdm_diag_st.sip_restore || (mdm_diag_st.sip_started && now >= mdm_diag_st.sip_deadline);
	if (mdm_diag_st.sip_started && !restore) return;
	uint8_t req[16u + sizeof(mdm_diag_st.sip_mask)] = {0x73,0,0,0,3,0,0,0,1};
	uint32_t n = (mdm_diag_st.sip_items + 7u) / 8u;
	memcpy(req + 12, &mdm_diag_st.sip_items, 4);
	memcpy(req + 16, mdm_diag_st.sip_mask, n);
	if (!restore) req[16 + MDM_DIAG_SIP_ITEM / 8] |= 1u << (MDM_DIAG_SIP_ITEM % 8);
	int error = mdm_diag_send(req, 16u + n);
	say("mdm: diag: SIP item 156e %s send=%d\n", restore ? "restore" : "enable", error);
	mdm_diag_st.sip_started = true;
	mdm_diag_st.sip_deadline = now + 180000u;
	if (restore || error != 0) mdm_diag_st.sip_done = true;
}

static bool
mdm_diag_is_noise(const char *s)
{
	static const char *const drop[] = {
		"lte_ll1", "lte_ml1", "ipa_", "a2_ul_phy", "a2_dl", "rf_lte", "rf_nr", "nr5g_ll1",
		"mcs_", "wcdma", "geran", "hdr", "qpSipAddValTail", "ParseVia", "qpSipAddValHead",
		"remotefs_", "mc_msgr", "VAdcLog", "modem_stats_diag", "modem_stats_task",
		"modem_stats_new", "modem_stats_ret", "modem_stats_data", "modem_stats_print",
		"xiaomi_stats", "RF_DPDT", "Unknown event_id", "DPL_M#", "ds_3gpp_",
		"ps_sys_conf", "ps_logging_helper", "lte_rrc_", "dsat", "subs_prio",
		"ps_clat", "SingoConfig"
		/*
		 * (2026-12-11) The SIP lines are NOT dropped any more: "OutGoing:LogSipMsg" prints a SIP message
		 * itself (the SDP offer and answer included), and "qpSipValidate" / "qpSipRearrange" /
		 * "qpSipAddVal*" say what the modem made of it. A call dies here with "Internal Codec Failure"
		 * the moment the modem starts its own vocoder, and the media offer is the one layer that has not
		 * been compared against this phone's own Android -- every other layer (firmware, session name,
		 * channel format, rate, ports, state timing) already matches. Reading the offer means reading
		 * these lines, so they stay in.
		 */
	};

	for (unsigned i = 0; i < sizeof(drop) / sizeof(drop[0]); i++) {
		if (mdm_has_ci(s, drop[i])) {
			return true;
		}
	}
	return false;
}

static void
mdm_diag_msg(const uint8_t *f, uint32_t n)
{
	uint8_t cmd = n > 0 ? f[0] : 0u;
	uint32_t args, at;
	const char *fmt, *file;
	char text[48];
	char tmp[MDM_DIAG_LINE];

	if (n == 0) {
		return;
	}
	mdm_diag_st.pkt_cnt[cmd]++;
	if (cmd == 0x98u && n > 12u) {
		if (mdm_diag_st.non79_logs < 16u && mdm_diag_st.pkt_cnt[cmd] == 1u) {
			mdm_diag_st.non79_logs++;
			say("mdm: diag: pkt 0x98 len=%u hdr=[%02x %02x %02x %02x %02x %02x %02x %02x]\n",
			    n, f[0], f[1], f[2], f[3], n > 12 ? f[12] : 0, n > 13 ? f[13] : 0, n > 14 ? f[14] : 0, n > 15 ? f[15] : 0);
		}
		f += 8;
		n -= 8;
		cmd = f[0];
		/*
		 * (2026-12-11) 0x98 wraps another command; say which ones arrive. The SIP message bodies are
		 * known to exist (sipConnection logs "ActualMsgLen: 1663 LoggedMsgLen: 1664" for the 183 that
		 * decides the call) but their text never reaches this side, so the question is which of these
		 * inner commands carries it. A census answers that without guessing.
		 */
		if (mdm_diag_st.wrapped_seen < 64u) {
			bool known = false;

			for (uint32_t i = 0; i < mdm_diag_st.wrapped_seen; i++) {
				if (mdm_diag_st.wrapped_cmd[i] == cmd) {
					mdm_diag_st.wrapped_cnt[i]++;
					known = true;
					break;
				}
			}
			if (!known) {
				mdm_diag_st.wrapped_cmd[mdm_diag_st.wrapped_seen] = cmd;
				mdm_diag_st.wrapped_cnt[mdm_diag_st.wrapped_seen] = 1;
				mdm_diag_st.wrapped_seen++;
			}
		}
	}
	if (cmd == 0x10u && n >= 8u && f[6] == 0x6eu && f[7] == 0x15u) {
		if (mdm_diag_st.sip_capture && !mdm_diag_st.sip_done) mdm_diag_sip_record(f, n);
		return;
	}
	/* LOG_CONFIG is distinct from the 0x7d extended-message mask. */
	if (cmd == 0x73u && n >= 12u) {
		uint32_t op = loc_le32(f + 4);
		uint32_t status = loc_le32(f + 8);
		if (op == 2u || op == 3u || op == 4u) {
			const char *kind = op == 2u ? "valid" : (op == 4u ? "enabled" : "applied");
			if (status == 0 && n >= 20u && loc_le32(f + 12) == 1u) {
				uint32_t items = loc_le32(f + 16);
				if (items > MDM_DIAG_SIP_ITEM && items <= 4096u && (items + 7u) / 8u <= n - 20u) {
					unsigned bit = (f[20u + MDM_DIAG_SIP_ITEM / 8u] >> (MDM_DIAG_SIP_ITEM % 8u)) & 1u;
					say("mdm: diag: SIP item 156e %s=%u items=%u\n", kind, bit, items);
					if (op == 2u) mdm_diag_st.sip_valid = bit != 0;
					if (op == 4u && !mdm_diag_st.sip_saved) {
						memcpy(mdm_diag_st.sip_mask, f + 20, (items + 7u) / 8u);
						mdm_diag_st.sip_items = items;
						mdm_diag_st.sip_saved = true;
						if (bit) { mdm_diag_st.sip_started = true; mdm_diag_st.sip_deadline = since_reset_ms() + 180000u; }
					}

				} else {
					say("mdm: diag: SIP item 156e %s unknown: items=%u bytes=%u\n", kind, items, n);
				}
			} else {
				say("mdm: diag: SIP item 156e %s unknown: status=%u bytes=%u\n", kind, status, n);
			}
			return;
		}
	}
	if (cmd != 0x79u) {
		if (cmd == 0x99u && n >= 18u) {
			uint32_t idx99 = 0, seen99 = 0;
			bool is_vrange;

			memcpy(&idx99, f + 12u, 4);
			is_vrange = (idx99 >= 0x110u && idx99 <= 0x1b0u) ||
			    (idx99 >= 0x2600u && idx99 <= 0x2660u) ||
			    (idx99 >= 0x4270u && idx99 <= 0x4290u) ||
			    (idx99 >= 0x17aa0u && idx99 <= 0x17ec0u) ||
			    (idx99 >= 0x18780u && idx99 <= 0x187b5u) ||
			    (idx99 >= 0xef2a0u && idx99 <= 0xef3a0u);
			for (unsigned si = 0; si < 1024u; si++) {
				if (mdm_diag_st.v99_cnt[si] == 0u || mdm_diag_st.v99_idx[si] == idx99) {
					mdm_diag_st.v99_idx[si] = idx99;
					if (mdm_diag_st.v99_cnt[si] < 0xffffu) {
						mdm_diag_st.v99_cnt[si]++;
					}
					seen99 = mdm_diag_st.v99_cnt[si];
					break;
				}
			}
			if (seen99 == 0u) {
				unsigned slot = ((idx99 * 2654435761u) >> 22) & 1023u;
				mdm_diag_st.v99_idx[slot] = idx99;
				mdm_diag_st.v99_cnt[slot] = 1u;
				seen99 = 1u;
			}
			/*
	 * (2026-12-11) During a call keep every occurrence of each index, not the first two. The
	 * voice state machine's progression (VOC_STATE_RESET -> map_memory -> set_mbox_config ->
	 * set_vfr_config, vs_state_control.c 0xec4e..0xec59) is a sequence of repeats of a few
	 * indices, so a per-index cap of two threw away exactly the lines that say where it stopped.
	 */
	uint32_t max_rep = is_vrange ? 16u : (mdm_diag_st.voice_window ? 32u : 1u);
			if (seen99 <= max_rep) {
				char *dst = mdm_diag_st.v99_ring[mdm_diag_st.v99_head % MDM_DIAG_V99_RING];
				int pos = snprintf(dst, 160, "n=%u ", n);
				uint32_t lim = n < 64u ? n : 64u;
				for (uint32_t hi = 0; hi < lim && pos < 157; hi++) {
					pos += snprintf(dst + pos, (size_t)(160 - pos), "%02x", f[hi]);
				}
				mdm_diag_st.v99_head++;
				if (is_vrange && mdm_diag_st.v99_vrange_live < 300u) {
					say("mdm: v99v: %s\n", dst);
					mdm_diag_st.v99_vrange_live++;
				} else if (mdm_diag_st.voice_window && mdm_diag_st.v99_win_live < 1500u) {
					say("mdm: v99l: %s\n", dst);
					mdm_diag_st.v99_win_live++;
				} else if (!mdm_diag_st.voice_window && mdm_diag_st.v99_live < 200u) {
					say("mdm: v99l: %s\n", dst);
					mdm_diag_st.v99_live++;
				}
			}
		} else if (mdm_diag_st.voice_window && cmd == 0x92u) {
			char *dst = mdm_diag_st.v99_ring[mdm_diag_st.v99_head % MDM_DIAG_V99_RING];
			int pos = snprintf(dst, 160, "n=%u ", n);
			uint32_t lim = n < 64u ? n : 64u;
			for (uint32_t hi = 0; hi < lim && pos < 93; hi++) {
				pos += snprintf(dst + pos, (size_t)(96 - pos), "%02x", f[hi]);
			}
			mdm_diag_st.v99_head++;
		}
		if (cmd == 0x92u && n >= 20u) {
			uint16_t line_no = (uint16_t)(f[12] | ((uint16_t)f[13] << 8));
			uint16_t ssid = (uint16_t)(f[14] | ((uint16_t)f[15] << 8));
			uint32_t qsr = 0;
			uint32_t args92 = f[2];
			if (n >= 24u) {
				memcpy(&qsr, f + 20u, 4);
			} else if (n >= 16u) {
				memcpy(&qsr, f + 16u, 4);
			}
			uint32_t a0 = (args92 >= 1u && n >= 28u) ? (uint32_t)(f[24] | ((uint32_t)f[25] << 8) | ((uint32_t)f[26] << 16) | ((uint32_t)f[27] << 24)) : 0u;
			uint32_t a1 = (args92 >= 2u && n >= 32u) ? (uint32_t)(f[28] | ((uint32_t)f[29] << 8) | ((uint32_t)f[30] << 16) | ((uint32_t)f[31] << 24)) : 0u;
			if (ssid != 128u && ssid != 4600u) {
				snprintf(mdm_diag_st.qsr_ring[mdm_diag_st.qsr_head % MDM_DIAG_QSR_RING], 96,
				    "ss%u ln=%u qsr=%#x a=[%x %x]", ssid, line_no, qsr, a0, a1);
				mdm_diag_st.qsr_head++;
				if (mdm_diag_st.voice_window && mdm_diag_st.qsr_win_live < 200u) {
					say("mdm: qsrl: ss%u ln=%u qsr=%#x a=[%x %x]\n", ssid, line_no, qsr, a0, a1);
					mdm_diag_st.qsr_win_live++;
				} else if (!mdm_diag_st.voice_window && mdm_diag_st.qsr_live < 150u) {
					say("mdm: qsrl: ss%u ln=%u qsr=%#x a=[%x %x]\n", ssid, line_no, qsr, a0, a1);
					mdm_diag_st.qsr_live++;
				}
			}
		}
		if (mdm_diag_st.non79_logs < 16u && mdm_diag_st.pkt_cnt[cmd] == 1u) {
			mdm_diag_st.non79_logs++;
			say("mdm: diag: pkt %#02x len=%u hdr=[%02x %02x %02x %02x %02x %02x %02x %02x]\n",
			    cmd, n,
			    n > 0 ? f[0] : 0, n > 1 ? f[1] : 0, n > 2 ? f[2] : 0, n > 3 ? f[3] : 0,
			    n > 12 ? f[12] : 0, n > 13 ? f[13] : 0, n > 14 ? f[14] : 0, n > 15 ? f[15] : 0);
		}
		return;
	}
	if (n < 22u) {
		return;
	}
	args = f[2];
	at = 20u + 4u * args;
	if (at >= n) {
		return;
	}
	fmt = (const char *)f + at;
	size_t flen = strnlen(fmt, n - at);
	file = fmt + flen + 1;
	if ((size_t)(file - (const char *)f) >= n) {
		file = "";
	}
	text[0] = 0;
	for (uint32_t i = 0; i < args && i < 4u && 20u + 4u * i + 4u <= n; i++) {
		uint32_t v;
		char one[12];
		memcpy(&v, f + 20u + 4u * i, 4);
		snprintf(one, sizeof(one), " %x", v);
		strlcat(text, one, sizeof(text));
	}
	snprintf(tmp, sizeof(tmp), "ss%u %s:%u |%.*s|%s",
	    (uint32_t)f[16] | ((uint32_t)f[17] << 8), file,
	    (uint32_t)f[14] | ((uint32_t)f[15] << 8),
	    (int)(flen < 300 ? flen : 300), fmt, text);
	if (mdm_diag_is_noise(tmp)) {
		return;
	}
	bool is_voice = mdm_has_ci(tmp, "LogSipMsg") || mdm_has_ci(tmp, "qpSip") ||
	    mdm_has_ci(tmp, "sdp") || mdm_has_ci(tmp, "SDP") || mdm_has_ci(tmp, "m=audio") ||
	    mdm_has_ci(tmp, "mode-set") || mdm_has_ci(tmp, "AMR") ||
	    mdm_has_ci(tmp, "vs_") || mdm_has_ci(tmp, "vs ") || mdm_has_ci(tmp, "csd") ||
	    mdm_has_ci(tmp, "cvd") || mdm_has_ci(tmp, "mvm") || mdm_has_ci(tmp, "cvs") ||
	    mdm_has_ci(tmp, "qipcall") || mdm_has_ci(tmp, "codec") || mdm_has_ci(tmp, "apr") ||
	    mdm_has_ci(tmp, "audio_pd") || mdm_has_ci(tmp, "servreg") || mdm_has_ci(tmp, "pdr") ||
	    mdm_has_ci(tmp, "mhi_ipc") || mdm_has_ci(tmp, "mhi_sat") || mdm_has_ci(tmp, "rtp") ||
	    mdm_has_ci(tmp, "volte") || mdm_has_ci(tmp, "amr") || mdm_has_ci(tmp, "evs") ||
	    mdm_has_ci(tmp, "audio") || mdm_has_ci(tmp, "qvp") || mdm_has_ci(tmp, "vagent") ||
	    mdm_has_ci(tmp, "qimf");
	if (mdm_diag_st.voice_window && (mdm_has_ci(tmp, "vagent") || mdm_has_ci(tmp, "qipcallcodec"))) {
		if (mdm_diag_st.v99_win_live > 250u) {
			mdm_diag_st.v99_win_live = 250u;
		}
	}
	memcpy(mdm_diag_st.ring[mdm_diag_st.head % MDM_DIAG_RING], tmp, sizeof(tmp));
	mdm_diag_st.head++;
	if (mdm_diag_st.voice_window && (mdm_diag_st.voice_win_lines < 6000u || (is_voice && mdm_diag_st.voice_lines < 1500u))) {
		say("mdm: vf3: %s\n", tmp);
		mdm_diag_st.voice_win_lines++;
		if (is_voice) {
			mdm_diag_st.voice_lines++;
		}
		mdm_diag_st.printed = mdm_diag_st.head;
	} else if (is_voice && mdm_diag_st.voice_lines < 1500u) {
		say("mdm: f3v: %s\n", tmp);
		mdm_diag_st.voice_lines++;
		mdm_diag_st.printed = mdm_diag_st.head;
	} else if (mdm_diag_st.printed_lines < 1200u) {
		say("mdm: f3: %s\n", tmp);
		mdm_diag_st.printed_lines++;
		mdm_diag_st.printed = mdm_diag_st.head;
	}
}

static void
mdm_diag_drain(void)
{
	while (mdm_diag_st.qhead != mdm_diag_st.qtail) {
		unsigned slot = mdm_diag_st.qhead++ % MDM_DIAG_Q;
		const uint8_t *d = mdm_diag_st.qbuf[slot];
		uint32_t len = mdm_diag_st.qlen[slot];

		for (uint32_t i = 0; i < len; i++) {
			uint8_t b = d[i];
			if (b == 0x7eu) {
				if (mdm_diag_st.frame_len > 3u) {
					mdm_diag_st.frames++;
					mdm_diag_msg(mdm_diag_st.frame, mdm_diag_st.frame_len - 2u);
				}
				mdm_diag_st.frame_len = 0;
				mdm_diag_st.escaped = false;
			} else if (b == 0x7du) {
				mdm_diag_st.escaped = true;
			} else {
				if (mdm_diag_st.escaped) {
					b ^= 0x20u;
					mdm_diag_st.escaped = false;
				}
				if (mdm_diag_st.frame_len < sizeof(mdm_diag_st.frame)) {
					mdm_diag_st.frame[mdm_diag_st.frame_len++] = b;
				}
			}
		}
	}
}

static void
mdm_diag_flush(uint32_t count)
{
	uint32_t from = mdm_diag_st.printed;

	if (!mdm_diag_st.enabled) {
		return;
	}
	if (mdm_diag_st.open && mdm_diag_st.qhead != mdm_diag_st.qtail) {
		mdm_diag_drain();
	}
	if (mdm_diag_st.head - from > count) {
		from = mdm_diag_st.head - count;
	}
	if (mdm_diag_st.head - from > MDM_DIAG_RING) {
		from = mdm_diag_st.head - MDM_DIAG_RING;
	}
	say("mdm: f3: %u msgs (%u frames, qsr=%u), dumping newest %u:\n",
	    mdm_diag_st.head, mdm_diag_st.frames, mdm_diag_st.qsr_head, mdm_diag_st.head - from);
	for (; from < mdm_diag_st.head; from++) {
		say("mdm: f3: %s\n", mdm_diag_st.ring[from % MDM_DIAG_RING]);
	}
	mdm_diag_st.printed = mdm_diag_st.head;
	uint32_t qfrom = mdm_diag_st.qsr_printed;
	if (mdm_diag_st.qsr_head - qfrom > 32u) {
		qfrom = mdm_diag_st.qsr_head - 32u;
	}
	if (mdm_diag_st.qsr_head - qfrom > MDM_DIAG_QSR_RING) {
		qfrom = mdm_diag_st.qsr_head - MDM_DIAG_QSR_RING;
	}
	for (; qfrom < mdm_diag_st.qsr_head; qfrom++) {
		say("mdm: qsr: %s\n", mdm_diag_st.qsr_ring[qfrom % MDM_DIAG_QSR_RING]);
	}
	mdm_diag_st.qsr_printed = mdm_diag_st.qsr_head;
	{
		char obuf[160];
		int oa = 0;
		for (unsigned c = 0; c < 256u && oa < (int)sizeof(obuf) - 24; c++) {
			if (mdm_diag_st.pkt_cnt[c] != 0) {
				oa += snprintf(obuf + oa, sizeof(obuf) - (size_t)oa, " %#02x=%u", c, mdm_diag_st.pkt_cnt[c]);
			}
		}
		if (oa > 0) {
			say("mdm: diag: opcodes:%s\n", obuf);
		}
	}
	{
		uint32_t vfrom = mdm_diag_st.v99_printed;
		if (mdm_diag_st.v99_head - vfrom > 128u) {
			vfrom = mdm_diag_st.v99_head - 128u;
		}
		if (mdm_diag_st.v99_head - vfrom > MDM_DIAG_V99_RING) {
			vfrom = mdm_diag_st.v99_head - MDM_DIAG_V99_RING;
		}
		if (vfrom < mdm_diag_st.v99_head) {
			say("mdm: v99: total=%u dumping=%u:\n", mdm_diag_st.v99_head - mdm_diag_st.v99_printed,
			    mdm_diag_st.v99_head - vfrom);
		}
		for (; vfrom < mdm_diag_st.v99_head; vfrom++) {
			say("mdm: v99: %s\n", mdm_diag_st.v99_ring[vfrom % MDM_DIAG_V99_RING]);
		}
		mdm_diag_st.v99_printed = mdm_diag_st.v99_head;
		if (mdm_diag_st.voice_window_until_ms == 0) {
			mdm_diag_st.voice_window = false;
		}
	}
}

#define SAT_DEVICE_ID           (0x0306u << 16 | 2u << 12 | 1u << 4 | 0u)
/*
 * (2026-12-10) The event rings the DSP may post to, as the vendor's mhi_satellite hands them over: the
 * HELLO says a RANGE (first ring, count), and lmi_mhi marks exactly two rings as the DSP's own
 * (event_offload[]: index 4 and 5, 512 elements each). Saying "ring 4, one ring" -- as this did -- left the
 * second one unannounced, so anything the DSP posted there was dropped: the driver's log from the sat70 run
 * holds 0x65 (map), 0x64 (context) and 0x12 (start) requests and not one 0x21 (command completion).
 *
 * That is the failure the apollo port names for this exact symptom -- "the modem fails every VoLTE call at
 * alerting ('Internal Codec Failure') once the ADSP is up" -- so the range is what its satellite driver says
 * (mhi_satellite.c: MHI_TRE_EVT_CFG_D0(er_base, er_max - er_base + 1), both counted from the rings it found).
 */
#define SAT_EVENT_RING          4u
/*
 * (2026-12-11) One ring, not two. ER4 is the ADSP's (lmi-live.dts: mhi_chan@50 "ADSP_0" -> event-ring 4);
 * ER5 belongs to the SLPI (mhi_chan@52 "SLPI_0" -> event-ring 5), a different subsystem, and announcing it
 * to the DSP says the ADSP owns a ring it does not. The OnePlus 8's working VoLTE port announces
 * SAT_EVENT_RING << 16 | 1u (instantnoodle_cell.c:2444) and still marks both rings offload in its own MHI
 * table (7145-7147) -- the same split lmi_mhi keeps here.
 */
#define SAT_EVENT_RINGS         1u
#define SAT_SLOTS               8u
#define SAT_BYTES               1024u
#define SAT_ID_CMD              0xc
#define SAT_ID_EVT              0xe
#define SAT_MHI_M0              2u
#define SAT_MHI_EE_AMSS         2u
#define SAT_CC_SUCCESS          1u
#define SAT_CC_BAD_TRE          0x11u

struct __attribute__((packed)) sat_header {
	uint16_t major, minor, id, seq, reply_seq, payload;
	uint32_t device;
	uint8_t reserved[8];
};

struct __attribute__((packed)) sat_tre {
	uint64_t pointer;
	uint32_t word[2];
};

static bool sat_on;
static bool sat_hello;
static uint16_t sat_seq;
static unsigned sat_said;
static struct {
	uint32_t length;
	uint8_t data[SAT_BYTES];
} sat_in[SAT_SLOTS];
static volatile uint32_t sat_in_head, sat_in_tail;

void
hakios_mdm_sat_from_dsp(const void *data, uint32_t length)
{
	uint32_t head, tail;

	if (!sat_on || data == NULL || length == 0) {
		return;
	}
	head = __atomic_load_n(&sat_in_head, __ATOMIC_RELAXED);
	tail = __atomic_load_n(&sat_in_tail, __ATOMIC_ACQUIRE);
	if (head - tail >= SAT_SLOTS || length > SAT_BYTES) {
		say("mdm: sat: dropped %u bytes from the DSP\n", length);
		return;
	}
	sat_in[head % SAT_SLOTS].length = length;
	memcpy(sat_in[head % SAT_SLOTS].data, data, length);
	__atomic_store_n(&sat_in_head, head + 1, __ATOMIC_RELEASE);
	umi_modem_wake();
}

static void
sat_send(uint16_t id, uint16_t reply_seq, void *message, uint32_t length)
{
	struct sat_header *header = message;
	int err;

	sat_seq = (sat_seq + 1u == 0xffffu) ? 0u : (uint16_t)(sat_seq + 1u);
	header->major = 1;
	header->minor = 0;
	header->id = id;
	header->seq = sat_seq;
	header->reply_seq = reply_seq;
	header->payload = (uint16_t)(length - sizeof(*header));
	header->device = SAT_DEVICE_ID;
	memset(header->reserved, 0, sizeof(header->reserved));
	err = hakios_adsp_sat_send(message, length);
	if (err != 0) {
		say("mdm: sat: send to DSP failed (%d)\n", err);
	}
}

static void
sat_modem_gone(void)
{
	struct {
		struct sat_header header;
		struct sat_tre tre;
	} __attribute__((packed)) message;

	if (!sat_hello) {
		return;
	}
	sat_hello = false;
	memset(&message, 0, sizeof(message));
	message.tre.word[1] = 0xffu << 16;
	say("mdm: sat: telling DSP modem is gone\n");
	sat_send(SAT_ID_CMD, 0xffff, &message, sizeof(message));
}

/* (2026-12-10) what the satellite channel did, kept apart from the log: it happens once, early, and the
 * log's ring has lost it by the time a call is placed. The DSP talking to the modem over mhi_sat is the
 * whole voice path; whether the hello went out and whether the DSP asked for anything are the two facts. */
static struct {
	uint32_t polls, opened, hellos, sent, received, cmd_tres, ctx_tres, start_tres, completions, failed;
} sat_hist;

static bool
sat_poll(void)
{
	bool any = false;
	uint32_t tail;

	sat_hist.polls++;
	if (hakios_adsp_sat_open()) {
		sat_hist.opened++;
	}
	if (!sat_on || mdm_quiescing || mhi.poisoned) {
		return false;
	}
	if (!sat_hello && hakios_adsp_sat_open()) {
		struct {
			struct sat_header header;
			struct sat_tre tre[3];
		} __attribute__((packed)) message;

		sat_hello = true;
		memset(&message, 0, sizeof(message));
		message.tre[0].pointer = BAR_PHYS;
		message.tre[0].word[0] = (SAT_EVENT_RING << 16) | SAT_EVENT_RINGS;
		message.tre[0].word[1] = 0x6eu << 16;
		message.tre[1].word[0] = SAT_MHI_M0 << 24;
		message.tre[1].word[1] = 0x20u << 16;
		message.tre[2].word[0] = SAT_MHI_EE_AMSS << 24;
		message.tre[2].word[1] = 0x40u << 16;
		sat_hist.hellos++;
		say("mdm: sat: hello to the DSP (bar=%#lx, er=%u..%u, M0, AMSS)\n", BAR_PHYS, SAT_EVENT_RING,
		    SAT_EVENT_RING + SAT_EVENT_RINGS - 1);
		sat_send(SAT_ID_EVT, 0xffff, &message, sizeof(message));
		any = true;
	}
	tail = __atomic_load_n(&sat_in_tail, __ATOMIC_RELAXED);
	while (tail != __atomic_load_n(&sat_in_head, __ATOMIC_ACQUIRE)) {
		uint8_t *data = sat_in[tail % SAT_SLOTS].data;
		uint32_t length = sat_in[tail % SAT_SLOTS].length;
		struct sat_header *header = (struct sat_header *)data;

		any = true;
		if (length < sizeof(*header) || length != sizeof(*header) + header->payload || header->major != 1) {
			say("mdm: sat: invalid message from DSP (%u bytes)\n", length);
		} else if (header->id == SAT_ID_CMD) {
			struct sat_tre *tre = (struct sat_tre *)(data + sizeof(*header));

			for (uint32_t i = 0; i < header->payload / sizeof(*tre); i++, tre++) {
				uint32_t type = (tre->word[1] >> 16) & 0xffu;
				uint32_t number = tre->word[1] >> 24;
				uint32_t code = SAT_CC_BAD_TRE;
				uint64_t pointer = tre->pointer, answer = 0;
				uint32_t size = tre->word[0];
				bool event = (tre->word[1] & 1u) != 0;

				switch (type) {
				case 0x65:
					if (sat_map_contig(pointer, size, &answer)) {
						code = SAT_CC_SUCCESS;
					}
					break;
				case 0x64:
					if (lmi_mhi_sat_context(&mhi, event, number, pointer, size) == 0) {
						code = SAT_CC_SUCCESS;
					}
					break;
				case 0x12:
					if (lmi_mhi_sat_command(&mhi, number, true) == 0) {
						code = SAT_CC_SUCCESS;
					}
					break;
				case 0x10:
					(void)lmi_mhi_sat_command(&mhi, number, false);
					code = SAT_CC_SUCCESS;
					break;
				default:
					break;
				}
				sat_hist.received++;
				if (type == 0x64) {
					sat_hist.ctx_tres++;
				} else if (type == 0x12) {
					sat_hist.start_tres++;
				} else if (type == 0x10) {
					sat_hist.cmd_tres++;
				} else if (type == 0x21) {
					/* (the DSP saying a command finished: see SAT_EVENT_RINGS on why this was never seen) */
					sat_hist.completions++;
				}
				if (code != SAT_CC_SUCCESS) {
					sat_hist.failed++;
				}
				if (sat_said++ < 80) {
					say("mdm: sat: the DSP asks %#x: %#llx, %u bytes, id %u%s: %s, %#llx\n",
					    type, (unsigned long long)pointer, size, number, event ? " (event)" : "",
					    code == SAT_CC_SUCCESS ? "done" : "FAILED", (unsigned long long)answer);
				}
				tre->pointer = answer;
				tre->word[0] = code << 24;
				tre->word[1] = 0x21u << 16;
			}
			sat_send(SAT_ID_EVT, header->seq, data, length);
		} else if (sat_said++ < 80) {
			say("mdm: sat: from the DSP: id %#x, seq %u, %u bytes\n", header->id, header->seq, header->payload);
		}
		tail++;
		__atomic_store_n(&sat_in_tail, tail, __ATOMIC_RELEASE);
	}
	return any;
}

static int
cc_service_drain(unsigned *handled_out)
{
	int err = lmi_mhi_poll(&mhi);
	unsigned n = 0;

	if (err == 0 && sat_poll()) {
		n++;
	}
	if (err == 0 && mdm_cc && qrtr_bridge_drain()) {
		n++;
	}
	if (mdm_diag_st.open && mdm_diag_st.qhead != mdm_diag_st.qtail) {
		mdm_diag_drain();
		n++;
	}

	while (err == 0 && ipcr.head != ipcr.tail) {
		unsigned slot = ipcr.head++ % IPCR_QUEUE;

		err = ipcr_handle(ipcr.packet[slot], ipcr.length[slot]);
		n++;
	}
	while (err == 0 && efsq.head != efsq.tail) {
		unsigned slot = efsq.head++ % EFS_QUEUE;

		err = efs_packet(efsq.packet[slot], efsq.length[slot]);
		n++;
	}
	if (handled_out != NULL) {
		*handled_out = n;
	}
	return err;
}

static unsigned
cc_qrtr_pump(unsigned ms)
{
	uint64_t end = since_reset_ms() + ms;
	unsigned total = 0;

	while (!mdm_quiescing && !mhi.poisoned) {
		unsigned n = 0;

		if (cc_service_drain(&n) != 0) {
			break;
		}
		total += n;
		if (since_reset_ms() >= end) {
			break;
		}
		if (n == 0) {
			delay(1000);
		}
	}
	return total;
}

static bool
cc_find_service(uint32_t svc, uint32_t *node_out, uint32_t *port_out)
{
	int best = -1;

	for (unsigned i = 0; i < server_count; i++) {
		if (servers[i].service == svc && (best < 0 || servers[i].instance < servers[best].instance)) {
			best = (int)i;
		}
	}
	if (best < 0) {
		return false;
	}
	*node_out = servers[best].node;
	*port_out = servers[best].port;
	return true;
}

static uint32_t
cc_qmi_call_wait(uint32_t src_port, uint32_t node, uint32_t port, const uint8_t *req, uint32_t req_len,
    const char *what, uint8_t *rsp, uint32_t rsp_room, uint32_t wait_ms);

static uint32_t
cc_qmi_call(uint32_t src_port, uint32_t node, uint32_t port, const uint8_t *req, uint32_t req_len,
    const char *what, uint8_t *rsp, uint32_t rsp_room)
{
	return cc_qmi_call_wait(src_port, node, port, req, req_len, what, rsp, rsp_room, 5000);
}

static uint32_t
cc_qmi_call_wait(uint32_t src_port, uint32_t node, uint32_t port, const uint8_t *req, uint32_t req_len,
    const char *what, uint8_t *rsp, uint32_t rsp_room, uint32_t wait_ms)
{
	uint8_t frame[QRTR_V1_HEADER + 128];

	if (req_len < 7 || QRTR_V1_HEADER + req_len > sizeof(frame)) {
		return 0;
	}
	cc_wait.active = true;
	cc_wait.dst_port = src_port;
	cc_wait.txn = (uint16_t)(req[1] | ((uint16_t)req[2] << 8));
	cc_wait.msg = (uint16_t)(req[3] | ((uint16_t)req[4] << 8));
	cc_wait.rsp = rsp;
	cc_wait.room = rsp_room;
	cc_wait.got = 0;

	if (ipcr_send(frame, qrtr_make(frame, sizeof(frame), QRTR_TYPE_DATA, QRTR_OUR_NODE, src_port, node, port,
	    req, req_len, false)) != 0) {
		cc_wait.active = false;
		return 0;
	}
	uint64_t deadline = since_reset_ms() + wait_ms;
	while (cc_wait.got == 0 && !mdm_quiescing && !mhi.poisoned && since_reset_ms() < deadline) {
		unsigned n = 0;

		if (cc_service_drain(&n) != 0) {
			break;
		}
		if (cc_wait.got == 0 && n == 0) {
			delay(1000);
		}
	}
	uint32_t got = cc_wait.got;

	cc_wait.active = false;
	if (got == 0) {
		say("mdm: cc: %s: timed out\n", what);
	}
	return got;
}

/*
 * Non-blocking NAS poll (Serving System 0x0024 + Signal Info 0x004f): replies and spontaneous 0x0024/0x0051
 * indications are consumed asynchronously by cc_nas_packet() inside cc_service_drain().
 */
static void
cc_nas_poll(uint32_t node, uint32_t port)
{
	static uint16_t txn = 0x30;
	static bool sys_pref_queried;
	static const uint16_t msgs[] = { 0x0024, 0x004f };
	uint8_t frame[QRTR_V1_HEADER + 16];

	if (!sys_pref_queried) {
		sys_pref_queried = true;
		uint16_t id = txn++;
		const uint8_t req[7] = { 0x00, (uint8_t)id, (uint8_t)(id >> 8), 0x34, 0x00, 0x00, 0x00 };
		if (txn == 0) txn = 1;
		(void)ipcr_send(frame, qrtr_make(frame, sizeof(frame), QRTR_TYPE_DATA, QRTR_OUR_NODE, CC_QMI_PORT,
		    node, port, req, sizeof(req), false));
	}

	for (unsigned i = 0; i < sizeof(msgs) / sizeof(msgs[0]); i++) {
		uint16_t id = txn++;
		const uint8_t req[7] = {
			0x00, (uint8_t)id, (uint8_t)(id >> 8), (uint8_t)msgs[i], (uint8_t)(msgs[i] >> 8), 0x00, 0x00
		};

		if (txn == 0) {
			txn = 1;
		}
		(void)ipcr_send(frame, qrtr_make(frame, sizeof(frame), QRTR_TYPE_DATA, QRTR_OUR_NODE, CC_QMI_PORT,
		    node, port, req, sizeof(req), false));
	}
}


static void
cc_qmi_outcome(const uint8_t *qmi, uint32_t len, unsigned *result_out, unsigned *err_out)
{
	unsigned at = 7;

	*result_out = ~0u;
	*err_out = ~0u;
	if (len < 7) {
		return;
	}
	while (at + 3 <= len) {
		unsigned t = qmi[at], l = (unsigned)(qmi[at + 1] | (qmi[at + 2] << 8));

		if (at + 3 + l > len) {
			break;
		}
		if (t == 0x02 && l >= 4) {
			*result_out = (unsigned)(qmi[at + 3] | (qmi[at + 4] << 8));
			*err_out = (unsigned)(qmi[at + 5] | (qmi[at + 6] << 8));
			return;
		}
		at += 3 + l;
	}
}

static const uint8_t *
cc_qmi_rsp_tlv(const uint8_t *qmi, uint32_t len, unsigned type, uint32_t *size_out)
{
	return cc_qmi_tlv(qmi, len, type, size_out);
}

static unsigned
cc_dms_mode(const uint8_t *qmi, uint32_t len)
{
	uint32_t sz = 0;
	const uint8_t *v = cc_qmi_rsp_tlv(qmi, len, 0x01, &sz);

	return (v != NULL && sz >= 1) ? v[0] : ~0u;
}

static unsigned
cc_dms_warmup(uint32_t node, uint32_t port, uint8_t *ans, uint32_t room)
{
	static const uint8_t event_report[] = { 0x00, 0x90, 0x00, 0x01, 0x00, 0x0c, 0x00, 0x14, 0x01, 0x00, 0x01, 0x17, 0x01, 0x00, 0x01, 0x19, 0x01, 0x00, 0x01 };
	static const uint8_t vendor_0003_pin[] = { 0x00, 0x91, 0x00, 0x03, 0x00, 0x04, 0x00, 0x12, 0x01, 0x00, 0x01 };
	static const uint8_t capabilities[] = { 0x00, 0x92, 0x00, 0x20, 0x00, 0x00, 0x00 };
	static const uint8_t vendor_005e[] = { 0x00, 0x93, 0x00, 0x5e, 0x00, 0x04, 0x00, 0x10, 0x01, 0x00, 0x01 };
	static const uint8_t ap_version[] = {
		0x00, 0x94, 0x00, 0x69, 0x00, 0x19, 0x00, 0x11, 0x16, 0x00,
		'M', 'I', 'U', 'I', 'O', 'S', '3', '.', '0', '.', '1', '0', '.', '0', '.', 'W', 'P', 'A', 'C', 'N', 'X', 'M'
	};
	static const uint8_t get_mode[] = { 0x00, 0x95, 0x00, 0x2d, 0x00, 0x00, 0x00 };
	static const uint8_t get_mfg[] = { 0x00, 0x96, 0x00, 0x21, 0x00, 0x00, 0x00 };
	static const uint8_t vendor_0003_rep[] = { 0x00, 0x97, 0x00, 0x03, 0x00, 0x08, 0x00, 0x14, 0x01, 0x00, 0x01, 0x15, 0x01, 0x00, 0x01 };
	static const struct {
		const uint8_t *msg;
		uint32_t sz;
		const char *what;
	} steps[] = {
		{ event_report, sizeof(event_report), "DMS set event report" },
		{ vendor_0003_pin, sizeof(vendor_0003_pin), "DMS vendor 0x0003 pin" },
		{ capabilities, sizeof(capabilities), "DMS get capabilities" },
		{ vendor_005e, sizeof(vendor_005e), "DMS vendor 0x005e" },
		{ ap_version, sizeof(ap_version), "DMS set AP version" },
		{ get_mode, sizeof(get_mode), "DMS get mode (warmup)" },
		{ get_mfg, sizeof(get_mfg), "DMS get mfg" },
		{ vendor_0003_rep, sizeof(vendor_0003_rep), "DMS vendor 0x0003 reports" },
	};
	unsigned mode = ~0u;

	for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
		uint32_t got = cc_qmi_call(CC_QMI_PORT, node, port, steps[i].msg, steps[i].sz, steps[i].what, ans, room);

		if (got != 0 && steps[i].msg == get_mode) {
			mode = cc_dms_mode(ans, got);
		}
	}
	return mode;
}

static bool
cc_dms_online(uint32_t node, uint32_t port, unsigned txn, uint8_t *ans, uint32_t room)
{
	uint8_t low[11] = { 0x00, (uint8_t)(txn + 0x10), 0x00, 0x2e, 0x00, 0x04, 0x00, 0x01, 0x01, 0x00, 0x01 };
	uint8_t set[11] = { 0x00, (uint8_t)(txn + 0x20), 0x00, 0x2e, 0x00, 0x04, 0x00, 0x01, 0x01, 0x00, 0x00 };
	unsigned res = ~0u, err = ~0u;
	uint32_t got = cc_qmi_call(CC_QMI_PORT, node, port, low, sizeof(low), "DMS LOW POWER", ans, room);

	cc_qmi_outcome(ans, got, &res, &err);
	if (got != 0 && res == 0) {
		(void)cc_qrtr_pump(2000);
	}
	got = cc_qmi_call(CC_QMI_PORT, node, port, set, sizeof(set), "DMS ONLINE", ans, room);
	cc_qmi_outcome(ans, got, &res, &err);
	return got != 0 && res == 0;
}

static void
cc_dms_early(uint32_t node, uint32_t port, uint8_t *ans, uint32_t room)
{
	uint8_t get_mode[7] = { 0x00, 0x20, 0x00, 0x2d, 0x00, 0x00, 0x00 };
	unsigned mode = ~0u;
	bool lowered = false;
	uint32_t got = cc_qmi_call(CC_QMI_PORT, node, port, get_mode, sizeof(get_mode), "DMS early get mode", ans, room);

	if (got != 0) {
		mode = cc_dms_mode(ans, got);
	}
	if (mode == 5 && !cc_dms_warmed) {
		uint8_t low[11] = { 0x00, 0x31, 0x00, 0x2e, 0x00, 0x04, 0x00, 0x01, 0x01, 0x00, 0x01 };
		unsigned res = ~0u, err = ~0u;

		got = cc_qmi_call(CC_QMI_PORT, node, port, low, sizeof(low), "DMS shutdown-window low power", ans, room);
		cc_qmi_outcome(ans, got, &res, &err);
		lowered = (got != 0 && res == 0);
	}
	if (mode != 0 && !cc_dms_warmed) {
		cc_dms_warmed = true;
		mode = cc_dms_warmup(node, port, ans, room);
	}
	if (mode == 0) {
		return;
	}
	if (lowered) {
		uint8_t set[11] = { 0x00, 0x41, 0x00, 0x2e, 0x00, 0x04, 0x00, 0x01, 0x01, 0x00, 0x00 };
		unsigned res = ~0u, err = ~0u;

		got = cc_qmi_call(CC_QMI_PORT, node, port, set, sizeof(set), "DMS online after shutdown low power", ans, room);
		cc_qmi_outcome(ans, got, &res, &err);
		if (got != 0 && res == 0) {
			return;
		}
	}
	(void)cc_dms_online(node, port, 0x21, ans, room);
}

static bool
cc_uim_parse_card_status(const uint8_t *qmi, uint32_t len)
{
	struct uim_inventory inv;
	unsigned res = ~0u, err = ~0u;
	uint32_t st_len = 0, at = 9;
	const uint8_t *st;

	memset(&cc_uim_state, 0, sizeof(cc_uim_state));
	cc_uim_state.primary_gw = UIM_NO_SESSION;
	cc_uim_state.secondary_gw = UIM_NO_SESSION;
	cc_qmi_outcome(qmi, len, &res, &err);
	if (res != 0) {
		/* (2026-12-10) said, not swallowed: a SIM Android serves and this code could not describe is
		 * exactly the case where the reason matters (the second card here) */
		say("mdm: cc: UIM card status: the modem refused it: result %u error %u (%u bytes)\n", res, err, len);
		return false;
	}
	st = cc_qmi_rsp_tlv(qmi, len, 0x10, &st_len);
	if (st == NULL) {
		say("mdm: cc: UIM card status: no inventory TLV 0x10 among %u bytes (result %u error %u)\n", len, res, err);
		return false;
	}
	if (!uim_status_inventory(st, st_len, &inv)) {
		say("mdm: cc: UIM card status: the inventory (%u bytes) did not parse: %02x %02x %02x %02x %02x %02x\n",
		    st_len, st_len > 0 ? st[0] : 0, st_len > 1 ? st[1] : 0, st_len > 2 ? st[2] : 0,
		    st_len > 3 ? st[3] : 0, st_len > 4 ? st[4] : 0, st_len > 5 ? st[5] : 0);
		return false;
	}
	cc_uim_state.primary_gw = (uint16_t)inv.primary_gw;
	cc_uim_state.secondary_gw = (uint16_t)inv.secondary_gw;
	cc_uim_state.card_present = inv.present;
	for (unsigned slot = 0; slot < inv.slots && at + 6 <= st_len; slot++) {
		unsigned card = st[at], apps = st[at + 5];

		at += 6;
		for (unsigned a = 0; a < apps && at + 7 <= st_len; a++) {
			unsigned type = st[at], state = st[at + 1], aid = st[at + 6];
			bool complete = at + 7 + aid <= st_len;
			bool ready = complete && card == 1 && (state == 7 || state == 1) && (type == 1 || type == 2) && aid <= 32;

			if (ready) {
				if (cc_uim_state.ready_slot == 0) {
					cc_uim_state.ready_slot = slot + 1;
				}
				if (slot == 0 && cc_uim_state.logical_aid_len == 0) {
					cc_uim_state.logical_aid_len = aid;
					memcpy(cc_uim_state.logical_aid, st + at + 7, aid);
				}
			}
			at += 7 + aid + 7;
		}
	}
	say("mdm: cc: UIM slots=%u present=%u ready=%u gw=%#x ready_slot=%u aid=%u\n",
	    inv.slots, inv.present, inv.ready, cc_uim_state.primary_gw, cc_uim_state.ready_slot, cc_uim_state.logical_aid_len);
	cell_state_sim(inv.present != 0, inv.ready != 0);
	return true;
}

static bool
cc_uim_ask_status(uint32_t node, uint32_t port, unsigned txn, unsigned tries, uint8_t *ans, uint32_t room)
{
	for (unsigned t = 0; t < tries; t++) {
		uint8_t req[7] = { 0x00, (uint8_t)(txn + t), 0x00, 0x2f, 0x00, 0x00, 0x00 };
		uint32_t got = cc_qmi_call(CC_QMI_PORT, node, port, req, sizeof(req), "UIM get card status", ans, room);

		if (got != 0 && cc_uim_parse_card_status(ans, got)) {
			return true;
		}
		/*
		 * (2026-12-10) A card that Android registers but this code could not describe said nothing at all:
		 * with the second SIM in, not one "UIM slots=" line appeared and the reason was nowhere, while the
		 * first SIM described itself in the first try. Both ways it can fail are said here -- no answer,
		 * or an answer this cannot read -- with the first bytes of what did come back.
		 */
		if (got == 0) {
			say("mdm: cc: UIM get card status: no answer (try %u of %u, txn %#x)\n", t + 1, tries, txn + t);
		} else {
			say("mdm: cc: UIM get card status: %u bytes that could not be read (try %u of %u): %02x %02x %02x "
			    "%02x %02x %02x %02x\n", got, t + 1, tries, got > 0 ? ans[0] : 0, got > 1 ? ans[1] : 0,
			    got > 2 ? ans[2] : 0, got > 3 ? ans[3] : 0, got > 4 ? ans[4] : 0, got > 5 ? ans[5] : 0,
			    got > 6 ? ans[6] : 0);
		}
		if (t + 1 < tries) {
			(void)cc_qrtr_pump(3000);
		}
	}
	return false;
}

static bool
cc_uim_switch_allowed(void)
{
	int on = 1;

	PE_parse_boot_argn("pcie2_uiswitch", &on, sizeof(on));
	return on != 0 && cc_uim_state.card_present <= 1;
}

static bool
cc_uim_switch_slot(uint32_t node, uint32_t port, unsigned txn, unsigned physical, uint8_t *ans, uint32_t room)
{
	uint8_t sw[18] = { 0x00, (uint8_t)txn, 0x00, 0x46, 0x00, 0x0b, 0x00, 0x01, 0x01, 0x00, 0x01, 0x02, 0x04, 0x00, (uint8_t)physical, 0, 0, 0 };

	if (!cc_uim_switch_allowed()) {
		return false;
	}
	say("mdm: cc: UIM switching logical slot 1 -> physical slot %u\n", physical);
	return cc_qmi_call(CC_QMI_PORT, node, port, sw, sizeof(sw), "UIM switch slot", ans, room) != 0;
}

static bool
cc_uim_provision(uint32_t node, uint32_t port, unsigned txn, uint8_t *ans, uint32_t room)
{
	uint8_t pr[17 + 32];
	unsigned aid = cc_uim_state.logical_aid_len;

	if (!cc_uim_switch_allowed() || aid == 0 || aid > 32) {
		return false;
	}
	memset(pr, 0, sizeof(pr));
	pr[0] = 0x00; pr[1] = (uint8_t)txn; pr[2] = 0x00;
	pr[3] = 0x38; pr[4] = 0x00;
	pr[5] = (uint8_t)(10 + aid); pr[6] = 0x00;
	pr[7] = 0x01; pr[8] = 0x02; pr[9] = 0x00; pr[10] = 0x00; pr[11] = 0x01;
	pr[12] = 0x10; pr[13] = (uint8_t)(2 + aid); pr[14] = 0x00; pr[15] = 0x01; pr[16] = (uint8_t)aid;
	memcpy(pr + 17, cc_uim_state.logical_aid, aid);
	say("mdm: cc: UIM provisioning primary GW session (%u-byte AID)\n", aid);
	return cc_qmi_call(CC_QMI_PORT, node, port, pr, 17 + aid, "UIM provision", ans, room) != 0;
}

static bool
cc_uim_wait_ready(uint32_t node, uint32_t port, unsigned txn, unsigned tries, uint8_t *ans, uint32_t room)
{
	bool described = false;
	unsigned switches = 0;

	for (unsigned t = 0; t < tries; t++) {
		(void)cc_qrtr_pump(5000);
		described = cc_uim_ask_status(node, port, txn + t, 1, ans, room);
		if (described && (cc_uim_state.logical_aid_len != 0 || cc_uim_state.primary_gw != UIM_NO_SESSION)) {
			break;
		}
		if (described && cc_uim_state.primary_gw == UIM_NO_SESSION && cc_uim_state.logical_aid_len == 0 &&
		    cc_uim_state.ready_slot > 1 && switches < 2) {
			(void)cc_uim_switch_slot(node, port, txn + 0x10, cc_uim_state.ready_slot, ans, room);
			switches++;
		}
	}
	return described;
}

static uint32_t
cc_qmi_open(uint8_t *req, uint16_t txn, uint16_t msg)
{
	req[0] = 0x00;
	req[1] = (uint8_t)txn;
	req[2] = (uint8_t)(txn >> 8);
	req[3] = (uint8_t)msg;
	req[4] = (uint8_t)(msg >> 8);
	req[5] = 0;
	req[6] = 0;
	return 7;
}

static uint32_t
cc_qmi_put(uint8_t *req, uint32_t at, uint8_t type, const void *val, uint16_t sz)
{
	req[at] = type;
	req[at + 1] = (uint8_t)sz;
	req[at + 2] = (uint8_t)(sz >> 8);
	memcpy(req + at + 3, val, sz);
	return at + 3u + sz;
}

static void
cc_qmi_seal(uint8_t *req, uint32_t at)
{
	uint32_t b = at - 7;

	req[5] = (uint8_t)b;
	req[6] = (uint8_t)(b >> 8);
}

static void
cc_dsd_settings_client(uint8_t *ans, uint32_t room)
{
	static const struct {
		uint16_t message;
		uint8_t length;
		uint8_t tlvs[20];
	} cfg[] = {
		{ 0x0027, 7, { 0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00 } },
		{ 0x0027, 7, { 0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00 } },
		{ 0x0027, 7, { 0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00 } },
		{ 0x0034, 7, { 0x12, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00 } },
		{ 0x0065, 14, { 0x11, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00, 0x12, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00 } },
		{ 0x006d, 0, { 0 } },
		{ 0x0025, 4, { 0x13, 0x01, 0x00, 0x01 } },
		{ 0x0038, 4, { 0x15, 0x01, 0x00, 0x01 } },
		{ 0x0047, 0, { 0 } },
		{ 0x004f, 0, { 0 } },
		{ 0x0038, 4, { 0x18, 0x01, 0x00, 0x01 } },
		{ 0x0065, 7, { 0x10, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00 } },
		{ 0x0069, 12, { 0x10, 0x01, 0x00, 0x01, 0x11, 0x01, 0x00, 0x01, 0x12, 0x01, 0x00, 0x01 } },
		{ 0x0068, 0, { 0 } },
		{ 0x0068, 0, { 0 } },
		{ 0x0038, 8, { 0x1e, 0x01, 0x00, 0x01, 0x1f, 0x01, 0x00, 0x01 } },
		{ 0x0068, 0, { 0 } },
	}, sta[] = {
		{ 0x0027, 7, { 0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00 } },
		{ 0x0038, 12, { 0x15, 0x01, 0x00, 0x01, 0x18, 0x01, 0x00, 0x01, 0x1a, 0x01, 0x00, 0x01 } },
		{ 0x0024, 0, { 0 } },
		{ 0x0025, 0, { 0 } },
		{ 0x0047, 0, { 0 } },
		{ 0x0025, 4, { 0x10, 0x01, 0x00, 0x00 } },
		{ 0x0024, 0, { 0 } },
		{ 0x0025, 4, { 0x10, 0x01, 0x00, 0x01 } },
		{ 0x0024, 0, { 0 } },
	};
	uint32_t node = 0, port = 0;

	if (!cc_find_service(0x2au, &node, &port)) {
		uint8_t lframe[QRTR_V1_HEADER + QRTR_CONTROL_SIZE];
		const uint32_t lmsg[5] = { QRTR_TYPE_NEW_LOOKUP, 0x2au, 1u, 0u, 0u };

		(void)ipcr_send(lframe, qrtr_make(lframe, sizeof(lframe), QRTR_TYPE_NEW_LOOKUP, QRTR_OUR_NODE, CC_DSD_CFG_PORT,
		    QRTR_NODE_BCAST, QRTR_PORT_CTRL, lmsg, sizeof(lmsg), false));
		(void)cc_qrtr_pump(800);
		if (!cc_find_service(0x2au, &node, &port)) {
			return;
		}
	}
	for (unsigned i = 0, silent = 0; i < sizeof(cfg) / sizeof(cfg[0]); i++) {
		uint8_t req[64];
		uint32_t at = cc_qmi_open(req, (uint16_t)(0x1600 + i), cfg[i].message);

		if (cfg[i].length != 0) {
			memcpy(req + at, cfg[i].tlvs, cfg[i].length);
			at += cfg[i].length;
		}
		cc_qmi_seal(req, at);
		if (cc_qmi_call(CC_DSD_CFG_PORT, node, port, req, at, "DSD settings cfg", ans, room) != 0) {
			silent = 0;
		} else if (++silent >= 3) {
			break;
		}
	}
	for (unsigned i = 0, silent = 0; i < sizeof(sta) / sizeof(sta[0]); i++) {
		uint8_t req[64];
		uint32_t at = cc_qmi_open(req, (uint16_t)(0x1700 + i), sta[i].message);

		if (sta[i].length != 0) {
			memcpy(req + at, sta[i].tlvs, sta[i].length);
			at += sta[i].length;
		}
		cc_qmi_seal(req, at);
		if (cc_qmi_call(CC_DSD_STA_PORT, node, port, req, at, "DSD settings sta", ans, room) != 0) {
			silent = 0;
		} else if (++silent >= 3) {
			break;
		}
	}
}

static void
cc_dsd_arm(uint8_t *ans, uint32_t room)
{
	uint32_t node = 0, port = 0, at;
	uint8_t req[32];
	static const uint8_t on = 1, off = 0;

	if (!cc_find_service(0x2au, &node, &port)) {
		return;
	}
	at = cc_qmi_open(req, 0x1df, 0x0025);
	at = cc_qmi_put(req, at, 0x10, &on, 1);
	cc_qmi_seal(req, at);
	(void)cc_qmi_call(CC_DSD_ARM_PORT, node, port, req, at, "DSD status change 1", ans, room);

	at = cc_qmi_open(req, 0x1e0, 0x0069);
	at = cc_qmi_put(req, at, 0x10, &off, 1);
	cc_qmi_seal(req, at);
	(void)cc_qmi_call(CC_DSD_ARM_PORT, node, port, req, at, "DSD 0x0069 zero", ans, room);

	at = cc_qmi_open(req, 0x1e1, 0x0025);
	at = cc_qmi_put(req, at, 0x10, &off, 1);
	cc_qmi_seal(req, at);
	(void)cc_qmi_call(CC_DSD_ARM_PORT, node, port, req, at, "DSD status change 0", ans, room);

	at = cc_qmi_open(req, 0x1e2, 0x0024);
	cc_qmi_seal(req, at);
	(void)cc_qmi_call(CC_DSD_ARM_PORT, node, port, req, at, "DSD get system status", ans, room);

	at = cc_qmi_open(req, 0x1e3, 0x0069);
	at = cc_qmi_put(req, at, 0x10, &on, 1);
	at = cc_qmi_put(req, at, 0x11, &on, 1);
	at = cc_qmi_put(req, at, 0x12, &on, 1);
	cc_qmi_seal(req, at);
	(void)cc_qmi_call(CC_DSD_ARM_PORT, node, port, req, at, "DSD 0x0069 ones", ans, room);

	at = cc_qmi_open(req, 0x1e4, 0x0068);
	cc_qmi_seal(req, at);
	(void)cc_qmi_call(CC_DSD_ARM_PORT, node, port, req, at, "DSD get 0x0068", ans, room);
}

static void
cc_ssctl_notify_adsp(uint8_t *ans, uint32_t room)
{
	uint32_t node = 0, port = 0;
	uint8_t req[64];
	uint8_t sub[5] = { 4, 'a', 'd', 's', 'p' };
	uint32_t ev = 1u;
	uint32_t notif = 0u;
	uint32_t at, got;
	unsigned res = 0xffffu, qerr = 0xffffu;

	if (!cc_find_service(0x2bu, &node, &port)) {
		say("mdm: cc: ssctl 0x2b not on modem\n");
		return;
	}
	at = cc_qmi_open(req, 0x1f0, 0x0023);
	at = cc_qmi_put(req, at, 0x01, sub, sizeof(sub));
	at = cc_qmi_put(req, at, 0x02, &ev, sizeof(ev));
	at = cc_qmi_put(req, at, 0x10, &notif, sizeof(notif));
	cc_qmi_seal(req, at);
	got = cc_qmi_call(CC_SSCTL_PORT, node, port, req, at, "SSCTL adsp up", ans, room);
	if (got >= 7) {
		(void)cc_qmi_outcome(ans, got, &res, &qerr);
	}
	say("mdm: cc: ssctl \"adsp\" -> %u:%u got=%u res=%u err=%#x\n", node, port, got, res, qerr);
}

static int
cc_data_link(uint32_t wda_node, uint32_t wda_port, uint32_t *dl_max_out)
{
	static const uint8_t wda_req[] = {
		0x00, 0x01, 0x00, 0x20, 0x00, 0x2e, 0x00,
		0x11, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00,
		0x12, 0x04, 0x00, 0x05, 0x00, 0x00, 0x00,
		0x13, 0x04, 0x00, 0x05, 0x00, 0x00, 0x00,
		0x15, 0x04, 0x00, 0x20, 0x00, 0x00, 0x00,
		0x16, 0x04, 0x00, 0x00, 0x80, 0x00, 0x00,
		0x17, 0x08, 0x00, 0x03, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
	};
	uint8_t ans[256];
	uint32_t got, proto = 0, ul = 0, dl = 0, dl_max = 0;
	unsigned res = ~0u, qerr = ~0u;
	int err;

	got = cc_qmi_call(CC_WDA_PORT, wda_node, wda_port, wda_req, sizeof(wda_req), "WDA set data format", ans, sizeof(ans));
	if (got == 0) {
		return ETIMEDOUT;
	}
	cc_qmi_outcome(ans, got, &res, &qerr);
	if (res != 0 || qerr != 0) {
		say("mdm: cc: WDA format refused res=%u err=%u\n", res, qerr);
		return EIO;
	}
	for (uint32_t at = 7; at + 3 <= got; ) {
		uint32_t t = ans[at], l = (uint32_t)ans[at + 1] | ((uint32_t)ans[at + 2] << 8);

		if (at + 3 + l > got) {
			break;
		}
		if (l == 4) {
			uint32_t v = qrtr_le32(ans + at + 3);

			if (t == 0x11) proto = v;
			else if (t == 0x12) ul = v;
			else if (t == 0x13) dl = v;
			else if (t == 0x16) dl_max = v;
		}
		at += 3 + l;
	}
	say("mdm: cc: WDA format proto=%u ul=%u dl=%u dl_max=%u\n", proto, ul, dl, dl_max);
	if (proto == 2 && dl_max != 0 && dl_max <= IPHW_PACKET) {
		cell_state.data_mtu = dl_max;
	}
	if (proto != 2 || ul != 5 || dl != 5 || dl_max == 0 || dl_max > IPHW_PACKET) {
		return EPROTONOSUPPORT;
	}
	if (!iphw_open) {
		err = lmi_mhi_enable_hw_events(&mhi);
		if (err != 0) {
			say("mdm: cc: IP_HW0 enable_hw_events failed (%d)\n", err);
			return err;
		}
		if (!iphw_tx_open) {
			err = lmi_mhi_open(&mhi, IPHW_TO_DEVICE, LMI_MHI_TO_DEVICE, IPHW_TX_ER, IPHW_ELEMENTS,
			    IPHW_PACKET, NULL, NULL);
			if (err != 0) {
				say("mdm: cc: IP_HW0 ch 100 failed (%d)\n", err);
				mdm_link_diag("cc: IP_HW0 ch 100");
				return err;
			}
			iphw_tx_open = true;
		}
		if (!iphw_rx_open) {
			err = lmi_mhi_open(&mhi, IPHW_FROM_DEVICE, LMI_MHI_FROM_DEVICE, IPHW_RX_ER, IPHW_ELEMENTS,
			    IPHW_PACKET, iphw_received, NULL);
			if (err != 0) {
				say("mdm: cc: IP_HW0 ch 101 failed (%d)\n", err);
				mdm_link_diag("cc: IP_HW0 ch 101");
				return err;
			}
			iphw_rx_open = true;
		}
		__atomic_store_n(&iphw_open, true, __ATOMIC_RELEASE);
		hakios_cell_set_ops(&lmi_cell_ops);
		hakios_cell_attach();
	}
	*dl_max_out = dl_max;
	return 0;
}

/* ---- 4G + IMS Dual-PDN QMI WDS sessions (mux 1 -> en1, mux 2 -> IMS PDN) ---- */

enum { WDS_IDLE = 0, WDS_BINDING, WDS_FAMILY, WDS_BOUND, WDS_STARTING, WDS_SETTINGS, WDS_UP };

static const struct {
	uint32_t        port;
	uint8_t         mux;
	const char     *tag;
	const char     *apn_arg;
	const char     *apn_default;
} cc_wds_cfg[2] = {
	{ CC_WDS_PORT,     1, "4G",  "mdm_apn",     "" },
	{ CC_IMS_WDS_PORT, 2, "IMS", "mdm_ims_apn", "ims" },
};

static struct {
	int             state;
	uint16_t        txn;
	uint32_t        node, port, handle;
	uint32_t        attempts;
	uint64_t        next_ms, wait_deadline_ms;
} cc_wds[2];

static void
cc_wds_reset(bool drop_session)
{
	memset(cc_wds, 0, sizeof(cc_wds));
	if (drop_session) {
		cc_ims_ipv6_str[0] = 0;
		cc_dcm.activate_pending = false;
		cc_dcm.has_seq = false;
		cc_dcm.cli_port = 0;
		cell_state.data_state = 0;
		cell_state.data_address = 0;
		cell_state.data_gateway = 0;
		cell_state.ims_data_state = 0;
		cell_state.ims_data_address = 0;
		hakios_cell_session(false, 0, 0, 0, 0, 0, 0);
		hakios_cell_set_ops(NULL);
	}
}

static bool
cc_wds_send_req(unsigned idx, const uint8_t *req, uint32_t req_len, uint64_t now)
{
	uint8_t frame[QRTR_V1_HEADER + 192];
	size_t flen = qrtr_make(frame, sizeof(frame), QRTR_TYPE_DATA, QRTR_OUR_NODE, cc_wds_cfg[idx].port,
	    cc_wds[idx].node, cc_wds[idx].port, req, req_len, false);

	if (flen == 0 || ipcr_send(frame, flen) != 0) {
		cc_wds[idx].wait_deadline_ms = now + 1000;
		return false;
	}
	cc_wds[idx].wait_deadline_ms = now + 5000;
	return true;
}

static void
cc_wds_send(unsigned idx, uint16_t msg, const uint8_t *tlvs, uint32_t tlv_len, uint64_t now)
{
	uint8_t req[160];
	uint32_t at;

	if (++cc_wds[idx].txn == 0) {
		cc_wds[idx].txn = 1;
	}
	at = cc_qmi_open(req, cc_wds[idx].txn, msg);
	if (tlv_len != 0 && at + tlv_len <= sizeof(req)) {
		memcpy(req + at, tlvs, tlv_len);
		at += tlv_len;
	}
	cc_qmi_seal(req, at);
	(void)cc_wds_send_req(idx, req, at, now);
}

/*
 * The user's data switch, at the modem: WDS Stop Network Interface tears the
 * PDP down, so the carrier stops carrying our traffic and the socket really
 * dies. Nothing is filtered in the kernel and no address is faked -- this is
 * the same call a stock iPhone makes when the switch goes off.
 */
int
umi_data_session_set(int on)
{
	uint64_t now = since_reset_ms();

	if (cc_wds[0].port == 0) {
		return 0;
	}
	if (on) {
		cc_wds_user_off = 0;
		/*
		 * If the session is already up (the kernel brings it up at boot, and
		 * the switch may have been showing off), starting it again resets the
		 * handle and the modem refuses the second start (err 26). Switching on
		 * when it is already running is a no-op.
		 */
		if (cc_wds[0].state == WDS_UP || cc_wds[0].handle != 0) {
			say("data session: already up (switch on ignored)\n");
			return 1;
		}
		cc_wds[0].state = WDS_IDLE;
		cc_wds[0].attempts = 0;
		cc_wds[0].next_ms = now;
		say("data session: START requested (switch on)\n");
		return 1;
	}
	cc_wds_user_off = 1;
	if (cc_wds[0].handle == 0) {
		say("data session: already down (switch off)\n");
		return 0;
	}
	if (++cc_wds[0].txn == 0) {
		cc_wds[0].txn = 1;
	}
	{
		uint8_t req[64];
		uint32_t at = cc_qmi_open(req, cc_wds[0].txn, 0x0021);
		uint32_t h = cc_wds[0].handle;

		at = cc_qmi_put(req, at, 0x01, &h, 4);
		cc_qmi_seal(req, at);
		cc_wds_send_req(0, req, at, now);
	}
	cc_wds[0].state = WDS_IDLE;
	cc_wds[0].handle = 0;
	cell_state.data_state = 0;
	cell_state.data_address = 0;
	cell_state.data_gateway = 0;
	hakios_cell_session(false, 0, 0, 0, 0, 0, 0);
	say("data session: STOP sent to the modem (switch off)\n");
	return 1;
}

static const char *
cc_carrier_data_apn(uint32_t mcc, uint32_t mnc)
{
	if (mcc == 460u) {
		switch (mnc) {
		case 0u: case 2u: case 4u: case 7u: case 8u:
			return "cmnet";
		case 1u: case 6u: case 9u:
			return "3gnet";
		case 3u: case 5u: case 11u:
			return "ctnet";
		case 15u:
			return "cbnet";
		default:
			break;
		}
	}
	return "";
}

static bool
cc_carrier_is_ctcc(uint32_t mcc, uint32_t mnc)
{
	return mcc == 460u && (mnc == 3u || mnc == 5u || mnc == 11u);
}

static void
cc_wds_send_start(unsigned idx, uint64_t now)
{
	uint8_t req[160];
	char apn[64] = "";
	uint32_t at;
	uint8_t ipfam = 0;
	bool have_apn_arg = PE_parse_boot_argn(cc_wds_cfg[idx].apn_arg, apn, sizeof(apn)) && apn[0] != 0;
	bool is_ctcc = cc_carrier_is_ctcc(cell_state.mcc, cell_state.mnc);

	if (!have_apn_arg && cc_wds_cfg[idx].apn_default[0] != 0) {
		strlcpy(apn, cc_wds_cfg[idx].apn_default, sizeof(apn));
	}
	cc_wds[idx].attempts++;
	if (++cc_wds[idx].txn == 0) {
		cc_wds[idx].txn = 1;
	}
	at = cc_qmi_open(req, cc_wds[idx].txn, 0x0020);
	if (idx == 0) {
		ipfam = 4; /* QMI_WDS_IP_FAMILY_IPV4 */
		at = cc_qmi_put(req, at, 0x19, &ipfam, 1);
		/* Retry once with the carrier's standard data APN if the default attach profile fails. */
		if (!have_apn_arg && cc_wds[idx].attempts == 2) {
			const char *capn = cc_carrier_data_apn(cell_state.mcc, cell_state.mnc);
			if (capn[0] != 0) {
				strlcpy(apn, capn, sizeof(apn));
			}
		}
	} else if (cc_wds[idx].attempts == 1) {
		static const uint8_t prof2 = 2, prof3gpp2 = 102, ctype = 1;
		ipfam = 6; /* QMI_WDS_IP_FAMILY_IPV6 */
		at = cc_qmi_put(req, at, 0x19, &ipfam, 1);
		at = cc_qmi_put(req, at, 0x31, &prof2, 1);
		if (is_ctcc) {
			/* Preserve proven China Telecom 3GPP2/IMS profile parameters. */
			at = cc_qmi_put(req, at, 0x32, &prof3gpp2, 1);
			if (!have_apn_arg) {
				strlcpy(apn, "IMS", sizeof(apn));
			}
		}
		at = cc_qmi_put(req, at, 0x35, &ctype, 1);
	} else if (cc_wds[idx].attempts == 2) {
		ipfam = 6; /* QMI_WDS_IP_FAMILY_IPV6 */
		at = cc_qmi_put(req, at, 0x19, &ipfam, 1);
	} else if (cc_wds[idx].attempts == 3) {
		ipfam = 8; /* QMI_WDS_IP_FAMILY_UNSPECIFIED (fixed from invalid 7) */
		at = cc_qmi_put(req, at, 0x19, &ipfam, 1);
	} else {
		static const uint8_t prof3 = 3;
		at = cc_qmi_put(req, at, 0x31, &prof3, 1);
		apn[0] = 0;
	}
	if (apn[0] != 0) {
		size_t n = strlen(apn);
		if (at + 3 + n <= sizeof(req)) {
			at = cc_qmi_put(req, at, 0x14, apn, (uint16_t)n);
		}
	}
	cc_qmi_seal(req, at);
	if (cc_wds_send_req(idx, req, at, now)) {
		cc_wds[idx].state = WDS_STARTING;
		say("mdm: cc: WDS[%s] start_network_interface sent (mux=%u try=%u ipfam=%u apn=%s)\n",
		    cc_wds_cfg[idx].tag, cc_wds_cfg[idx].mux, cc_wds[idx].attempts, ipfam, apn[0] ? apn : "<default>");
	}
}

static bool
cc_wds_packet(const struct qrtr_packet *p)
{
	unsigned idx = 2;
	uint16_t msg_id;
	uint32_t sz = 0;
	unsigned res = ~0u, qerr = ~0u;
	uint64_t now = since_reset_ms();

	for (unsigned i = 0; i < 2; i++) {
		if (p->dst_port == cc_wds_cfg[i].port) {
			idx = i;
			break;
		}
	}
	if (idx >= 2 || p->size < 7 || (p->payload[0] & 0x06) != 0x02) {
		return false;
	}
	msg_id = (uint16_t)(p->payload[3] | ((uint16_t)p->payload[4] << 8));
	if (cc_wds[idx].state == WDS_IDLE) {
		return true;
	}
	cc_qmi_outcome(p->payload, p->size, &res, &qerr);
	if (msg_id == 0x00a2) {
		const uint8_t fam[4] = { 0x01, 0x01, 0x00, idx == 1 ? 0x06 : 0x04 };

		say("mdm: cc: WDS[%s] bind mux=%u ep=3:4 res=%u err=%u\n",
		    cc_wds_cfg[idx].tag, cc_wds_cfg[idx].mux, res, qerr);
		if (idx == 1) {
			static const uint8_t plist_req[] = { 0x10, 0x01, 0x00, 0x00 };
			cc_wds_send(idx, 0x002a, plist_req, sizeof(plist_req), now);
		}
		cc_wds_send(idx, 0x004d, fam, sizeof(fam), now);
		cc_wds[idx].state = WDS_FAMILY;
	} else if (msg_id == 0x002a) {
		const uint8_t *pl = res == 0 ? cc_qmi_rsp_tlv(p->payload, p->size, 0x01, &sz) : NULL;
		if (pl != NULL && sz >= 1) {
			uint8_t n = pl[0];
			uint32_t off = 1;
			say("mdm: cc: WDS[%s] profiles n=%u\n", cc_wds_cfg[idx].tag, n);
			for (uint8_t i = 0; i < n && off + 3 <= sz; i++) {
				uint8_t ptype = pl[off], pidx = pl[off + 1], nlen = pl[off + 2];
				off += 3;
				if (off + nlen > sz) break;
				char pname[48];
				size_t cp = nlen < sizeof(pname) - 1 ? nlen : sizeof(pname) - 1;
				memcpy(pname, pl + off, cp);
				pname[cp] = 0;
				say("mdm: cc: WDS[%s]   prof type=%u idx=%u name=\"%s\"\n",
				    cc_wds_cfg[idx].tag, ptype, pidx, pname);
				off += nlen;
			}
		} else {
			say("mdm: cc: WDS[%s] get_profile_list res=%u err=%u\n", cc_wds_cfg[idx].tag, res, qerr);
		}
	} else if (msg_id == 0x004d) {
		say("mdm: cc: WDS[%s] %s family res=%u err=%u\n", cc_wds_cfg[idx].tag,
		    idx == 1 ? "IPv6" : "IPv4", res, qerr);
		cc_wds[idx].state = WDS_BOUND;
		cc_wds[idx].next_ms = now + 100;
	} else if (msg_id == 0x0020) {
		const uint8_t *h = cc_qmi_rsp_tlv(p->payload, p->size, 0x01, &sz);

		if (res == 0 && h != NULL && sz >= 4) {
			static const uint8_t ask4[] = { 0x10, 0x04, 0x00, 0x10, 0xa3, 0x00, 0x00 };
			static const uint8_t ask6[] = { 0x10, 0x04, 0x00, 0xff, 0xff, 0x01, 0x00 };
			const uint8_t *ask = (idx == 1) ? ask6 : ask4;

			cc_wds[idx].handle = qrtr_le32(h);
			say("mdm: cc: WDS[%s] started handle=%#x; reading %s settings\n",
			    cc_wds_cfg[idx].tag, cc_wds[idx].handle, idx == 1 ? "IPv6" : "IPv4");
			cc_wds_send(idx, 0x002d, ask, 7u, now);
			cc_wds[idx].state = WDS_SETTINGS;
		} else {
			const uint8_t *r = cc_qmi_rsp_tlv(p->payload, p->size, 0x10, &sz);
			unsigned reason = (r != NULL && sz >= 2) ? (unsigned)(r[0] | (r[1] << 8)) : ~0u;

			if (idx == 1 && cc_wds[idx].attempts >= 4) {
				say("mdm: cc: WDS[IMS] refused res=%u err=%u reason=%u (modem internal IMS owns PDN; stopping AP retries)\n",
				    res, qerr, reason);
				cc_wds[idx].state = WDS_UP;
			} else {
				unsigned dsec = idx == 0 ? 5u : 2u;
				say("mdm: cc: WDS[%s] start refused res=%u err=%u reason=%u (retry in %us)\n",
				    cc_wds_cfg[idx].tag, res, qerr, reason, dsec);
				cc_wds[idx].state = WDS_BOUND;
				cc_wds[idx].next_ms = now + dsec * 1000u;
			}
		}
	} else if (msg_id == 0x002d) {
		static const uint8_t tags[] = { 0x1e, 0x20, 0x21, 0x15, 0x16, 0x29 };
		uint32_t vals[6] = { 0 };

		for (unsigned i = 0; i < 6; i++) {
			const uint8_t *v = cc_qmi_rsp_tlv(p->payload, p->size, tags[i], &sz);

			if (v != NULL && sz >= 4) {
				vals[i] = qrtr_le32(v);
			}
		}
		if (res == 0 && vals[0] != 0) {
			uint32_t ip = vals[0], gw = vals[1], mask = vals[2], dns1 = vals[3], dns2 = vals[4], mtu = vals[5];

			say("mdm: cc: %s WDS UP ip=%u.%u.%u.%u gw=%u.%u.%u.%u mask=%u.%u.%u.%u dns=%u.%u.%u.%u/%u.%u.%u.%u mtu=%u\n",
			    cc_wds_cfg[idx].tag,
			    ip >> 24, (ip >> 16) & 0xff, (ip >> 8) & 0xff, ip & 0xff,
			    gw >> 24, (gw >> 16) & 0xff, (gw >> 8) & 0xff, gw & 0xff,
			    mask >> 24, (mask >> 16) & 0xff, (mask >> 8) & 0xff, mask & 0xff,
			    dns1 >> 24, (dns1 >> 16) & 0xff, (dns1 >> 8) & 0xff, dns1 & 0xff,
			    dns2 >> 24, (dns2 >> 16) & 0xff, (dns2 >> 8) & 0xff, dns2 & 0xff, mtu);
			if (idx == 0) {
				cell_state.data_state = 1;
				cell_state.data_address = ip;
				cell_state.data_gateway = gw;
				if (mtu != 0) {
					cell_state.data_mtu = mtu;
				}
				hakios_cell_set_ops(&lmi_cell_ops);
				hakios_cell_attach();
				hakios_cell_session(true, ip, mask, gw, dns1, dns2, mtu);
			} else {
				cell_state.ims_data_state = 1;
				cell_state.ims_data_address = ip;
			}
			cc_wds[idx].state = WDS_UP;
		} else if (idx == 1 && res == 0) {
			const uint8_t *v6 = cc_qmi_rsp_tlv(p->payload, p->size, 0x25, &sz);

			if (v6 != NULL && sz >= 17) {
				snprintf(cc_ims_ipv6_str, sizeof(cc_ims_ipv6_str),
				    "%x:%x:%x:%x:%x:%x:%x:%x",
				    ((uint16_t)v6[0] << 8) | v6[1], ((uint16_t)v6[2] << 8) | v6[3],
				    ((uint16_t)v6[4] << 8) | v6[5], ((uint16_t)v6[6] << 8) | v6[7],
				    ((uint16_t)v6[8] << 8) | v6[9], ((uint16_t)v6[10] << 8) | v6[11],
				    ((uint16_t)v6[12] << 8) | v6[13], ((uint16_t)v6[14] << 8) | v6[15]);
				say("mdm: cc: %s WDS UP ipv6=%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x/%u\n",
				    cc_wds_cfg[idx].tag,
				    v6[0], v6[1], v6[2], v6[3], v6[4], v6[5], v6[6], v6[7],
				    v6[8], v6[9], v6[10], v6[11], v6[12], v6[13], v6[14], v6[15], v6[16]);
				cc_dcm_send_activate_ind();
			} else {
				say("mdm: cc: %s WDS UP (IPv6/IMS PDN active, no IPv4 addr res=%u)\n", cc_wds_cfg[idx].tag, res);
			}
			{
				char tlist[128];
				int tp = 0;
				for (uint32_t off = 7; off + 3 <= p->size && tp < 112;) {
					uint8_t tt = p->payload[off];
					uint16_t tl = (uint16_t)(p->payload[off + 1] | ((uint16_t)p->payload[off + 2] << 8));
					if (off + 3u + tl > p->size) break;
					if (tl == 1) {
						tp += snprintf(tlist + tp, sizeof(tlist) - (size_t)tp, " %02x=%02x", tt, p->payload[off + 3]);
					} else if (tl == 2) {
						tp += snprintf(tlist + tp, sizeof(tlist) - (size_t)tp, " %02x=%02x%02x", tt,
						    p->payload[off + 3], p->payload[off + 4]);
					} else {
						tp += snprintf(tlist + tp, sizeof(tlist) - (size_t)tp, " %02x(%u)", tt, tl);
					}
					off += 3u + tl;
				}
				say("mdm: cc: WDS[IMS] settings:%s\n", tlist);
			}
			cell_state.ims_data_state = 1;
			cc_wds[idx].state = WDS_UP;
		} else {
			say("mdm: cc: WDS[%s] settings failed res=%u err=%u (retry in 5s)\n", cc_wds_cfg[idx].tag, res, qerr);
			cc_wds[idx].state = WDS_BOUND;
			cc_wds[idx].next_ms = now + 5000;
		}
	}
	return true;
}

static void
cc_wds_tick_one(unsigned idx, uint64_t now)
{
	if (cc_wds[idx].state == WDS_UP || !cc_find_service(0x01u, &cc_wds[idx].node, &cc_wds[idx].port)) {
		return;
	}
	if ((cc_wds[idx].state == WDS_BINDING || cc_wds[idx].state == WDS_FAMILY) && now >= cc_wds[idx].wait_deadline_ms) {
		say("mdm: cc: WDS[%s] bind/family timed out; retrying\n", cc_wds_cfg[idx].tag);
		cc_wds[idx].state = WDS_IDLE;
		cc_wds[idx].next_ms = now + 2000;
	} else if ((cc_wds[idx].state == WDS_STARTING || cc_wds[idx].state == WDS_SETTINGS) && now >= cc_wds[idx].wait_deadline_ms) {
		say("mdm: cc: WDS[%s] start/settings timed out; retrying in 5s\n", cc_wds_cfg[idx].tag);
		cc_wds[idx].state = WDS_BOUND;
		cc_wds[idx].next_ms = now + 5000;
	}
	if (cc_wds[idx].state == WDS_IDLE && now >= cc_wds[idx].next_ms) {
		uint8_t bind[] = {
			0x10, 0x08, 0x00, 0x03, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
			0x11, 0x01, 0x00, cc_wds_cfg[idx].mux,
		};

		cc_wds_send(idx, 0x00a2, bind, sizeof(bind), now);
		cc_wds[idx].state = WDS_BINDING;
	} else if (cc_wds[idx].state == WDS_BOUND && now >= cc_wds[idx].next_ms) {
		cc_wds_send_start(idx, now);
	}
}

static void
cc_wds_tick(uint64_t now)
{
	/*
	 * While the user's data switch is off the 4G session is left down:
	 * without this the state machine saw its idle state and reconnected
	 * immediately, so WDS Stop was undone by our own tick.
	 */
	if (cc_wds_user_off) {
		return;
	}
	if (!mdm_data_on || !lmi_cell_ready() || cell_state.registered != 1) {
		return;
	}
	cc_wds_tick_one(0, now);
	if (mdm_ims_on && cc_wds[0].state == WDS_UP) {
		cc_wds_tick_one(1, now);
	}
}

/* ---- 4G/VoLTE QMI VOICE (0x09) + IMSA (0x22) -> kern.hakios.voice_state / voice_cmd ---- */

static struct {
	bool            voice_ind_sent;
	bool            imsa_ind_sent;
	bool            imss_queried;
	bool            pdc_queried;
	uint16_t        voice_txn;
	uint16_t        imsa_txn;
	uint16_t        imss_txn;
	uint16_t        pdc_txn;
	uint32_t        voice_node, voice_port;
	uint32_t        imsa_node, imsa_port;
	uint32_t        imss_node, imss_port;
	uint32_t        pdc_node, pdc_port;
	uint64_t        next_info_ms;
	uint64_t        next_imsa_ms;
	bool            dtmf_stop_pending;
	uint8_t         dtmf_call_id;
	uint64_t        dtmf_stop_ms;
	bool            cvd_armed;
	/* (2026-12-11) the AP's session, held back until the modem's own VS has opened; see cc_voice_arm */
	bool            arm_pending;
	uint64_t        arm_at_ms;
	uint32_t        arm_rate;
} cc_voice;

static void
sat_diag(const char *tag)
{
	smmu_faults();
	if (sat_ctx_va != 0) {
		const volatile uint32_t *er4 = (const volatile uint32_t *)(sat_ctx_va + 0x010);
		const volatile uint32_t *c50 = (const volatile uint32_t *)(sat_ctx_va + 0x810);
		const volatile uint32_t *c51 = (const volatile uint32_t *)(sat_ctx_va + 0xc10);

		say("mdm: sat: er4(%s): %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x\n",
		    tag != NULL ? tag : "?",
		    er4[0], er4[1], er4[2], er4[3], er4[4], er4[5],
		    er4[6], er4[7], er4[8], er4[9], er4[10], er4[11],
		    er4[12], er4[13], er4[14], er4[15]);
		say("mdm: sat: c50(%s): %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x\n",
		    tag != NULL ? tag : "?",
		    c50[0], c50[1], c50[2], c50[3], c50[4], c50[5],
		    c50[6], c50[7], c50[8], c50[9], c50[10],
		    c50[11], c50[12], c50[13], c50[14], c50[15]);
		say("mdm: sat: c51(%s): %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x\n",
		    tag != NULL ? tag : "?",
		    c51[0], c51[1], c51[2], c51[3], c51[4], c51[5],
		    c51[6], c51[7], c51[8], c51[9], c51[10],
		    c51[11], c51[12], c51[13], c51[14], c51[15]);
		{
			uint32_t asvcs = 0, ah = 0, arx = 0, atx = 0;
			hakios_adsp_bridge_stats(&asvcs, &ah, &arx, &atx);
			say("mdm: bridge: stat(%s): told=%u br=%u/%u adsp_svcs=%u h=%u rx=%u tx=%u servreg=%u\n",
			    tag != NULL ? tag : "?", bridge_told ? 1u : 0u, bridge_in, bridge_out, asvcs, ah, arx, atx, servreg_hist.count);
			for (uint32_t si = 0; si < servreg_hist.count && si < 8u; si++) {
				say("mdm: servreg[%u]: msg=%#x found=%u len=%u \"%s\"\n",
				    si, servreg_hist.entries[si].msg_id, servreg_hist.entries[si].found,
				    servreg_hist.entries[si].len, servreg_hist.entries[si].wanted);
			}
		}
		if (tag != NULL && strcmp(tag, "codec") == 0 && sat_buf_va != 0) {
			const volatile uint32_t *t50 = (const volatile uint32_t *)(sat_ctx_va + 0xa00);
			const volatile uint32_t *t51 = (const volatile uint32_t *)(sat_ctx_va + 0xe00);
			for (unsigned ch = 0; ch < 2; ch++) {
				const volatile uint32_t *ring = ch == 0 ? t50 : t51;
				uint32_t base_iova = ch == 0 ? c50[3] : c51[3];
				uint32_t rp_iova = ch == 0 ? c50[9] : c51[9];
				uint32_t cnt = (rp_iova >= base_iova) ? ((rp_iova - base_iova) / 16u) : 0u;
				if (cnt > 32u) cnt = 32u;
				for (unsigned i = 0; i < cnt; i++) {
					uint32_t p0 = ring[i * 4 + 0], p1 = ring[i * 4 + 1], len = ring[i * 4 + 2] & 0xffffu, ctl = ring[i * 4 + 3];
					uint32_t d[9] = { 0 };
					if (p1 == 0 && sat_buf_iova != 0 && p0 >= sat_buf_iova &&
					    (uint64_t)p0 + 36ull <= sat_buf_iova + 0x40000ull) {
						const volatile uint32_t *buf = (const volatile uint32_t *)(sat_buf_va + ((uint64_t)p0 - sat_buf_iova));
						for (unsigned wi = 0; wi < 9u; wi++) {
							d[wi] = buf[wi];
						}
					}
					say("mdm: sat:   c%u[%u] ptr=%#x len=%u ctl=%#x data=[%08x %08x %08x %08x | %08x %08x %08x %08x %08x]\n",
					    ch == 0 ? 50u : 51u, i, p0, len, ctl,
					    d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8]);
				}
			}
		}
	}
	hakios_voice_diag(tag);
}

static void
cc_voice_reset(void)
{
	memset(&cc_voice, 0, sizeof(cc_voice));
	voice_state.voice_ready = 0;
	voice_state.imsa_ready = 0;
	voice_state.ims_registered = 0xffffffffu;
	voice_state.volte_available = 0xffffffffu;
	voice_state.call_id = 0;
	voice_state.call_state = 0;
	voice_state.call_dir = 0;
	voice_state.call_type = 0;
	voice_state.number_len = 0;
	memset(voice_state.number, 0, sizeof(voice_state.number));
	voice_state.seq++;
	__atomic_store_n(&voice_cmd_pending, 0, __ATOMIC_RELEASE);
}

static bool
cc_qmi_send_port(uint32_t src_port, uint32_t dst_node, uint32_t dst_port, uint16_t *txn_io,
    uint16_t msg, const uint8_t *tlvs, uint32_t tlv_len)
{
	uint8_t req[192], frame[QRTR_V1_HEADER + 192];
	uint16_t txn;
	uint32_t at;
	size_t flen;

	if (*txn_io == 0 || ++(*txn_io) == 0) {
		*txn_io = 1;
	}
	txn = *txn_io;
	at = cc_qmi_open(req, txn, msg);
	if (tlv_len != 0) {
		if (at + tlv_len > sizeof(req)) {
			return false;
		}
		memcpy(req + at, tlvs, tlv_len);
		at += tlv_len;
	}
	cc_qmi_seal(req, at);
	flen = qrtr_make(frame, sizeof(frame), QRTR_TYPE_DATA, QRTR_OUR_NODE, src_port,
	    dst_node, dst_port, req, at, false);
	return flen != 0 && ipcr_send(frame, flen) == 0;
}

static uint32_t
cc_voice_map_state(uint8_t qmi_state)
{
	switch (qmi_state) {
	case 1:  return 1;      /* ORIGINATION */
	case 4:  return 1;      /* CC_IN_PROGRESS */
	case 5:  return 2;      /* ALERTING */
	case 2:  return 3;      /* INCOMING */
	case 10: return 3;      /* SETUP */
	case 3:  return 4;      /* CONVERSATION */
	case 6:  return 5;      /* HOLD */
	case 7:  return 6;      /* WAITING */
	case 8:  return 7;      /* DISCONNECTING */
	default: return 0;      /* END / IDLE */
	}
}

/*
 * (2026-12-11) The AP's CVD session, built when the call's path is wanted.
 *
 * The order matters and this side had it backwards. On Android the modem's own voice service opens
 * its session first (vs_cmd_handlers.c CMD_OPEN) and the DSP's MVM then broadcasts
 * VSS_IMVM_EVT_APPS_START to it; the modem's VS only maps the shared mailbox on receiving that
 * event (vs_state_control.c: "APPS_START event(0) NOT received" -> wait, vs "received or
 * platform_is_fusion" -> map_memory). Here the AP created its MVM session at origination, 793 log
 * lines before the modem's CMD_OPEN, so the broadcast went out with nobody subscribed and the modem
 * sat in MAP_wait for the whole call.
 *
 * voice_arm_delay_ms=N holds the AP's session back by N ms from the moment the call's path is
 * wanted, so it lands after CMD_OPEN. 0 (the default) keeps the old behaviour.
 */
static uint32_t
cc_voice_arm_ceiling_ms(void)
{
	static uint32_t ceiling;
	static bool read;

	if (!read) {
		read = true;
		if (!PE_parse_boot_argn("voice_arm_ceiling_ms", &ceiling, sizeof(ceiling)) || ceiling == 0) {
			ceiling = 4000u;
		}
	}
	return ceiling;
}

static bool
cc_voice_arm_after_vs(void)
{
	static uint32_t want;
	static bool read;

	if (!read) {
		read = true;
		/* (on unless voice_arm_after_vs=0; voice_arm_delay_ms keeps the old fixed delay for comparison) */
		want = 1;
		(void)PE_parse_boot_argn("voice_arm_after_vs", &want, sizeof(want));
	}
	return want != 0;
}

static void
cc_voice_arm(uint32_t rate)
{
	mdm_diag_st.voice_window_until_ms = 0;
	if (!mdm_diag_st.voice_window) {
		mdm_diag_st.v99_printed = mdm_diag_st.v99_head;
		mdm_diag_st.voice_win_lines = 0;
		mdm_diag_st.voice_window = true;
	}
	cc_voice.cvd_armed = true;
	hakios_voice_on(true, rate);
}

static void
cc_voice_apply_calls(const uint8_t *qmi, uint32_t len, uint8_t t_info, uint8_t t_num, uint8_t t_end)
{
	uint32_t sz = 0;
	const uint8_t *info = cc_qmi_rsp_tlv(qmi, len, t_info, &sz);
	uint32_t new_id = 0, new_st = 0, new_dir = 0, new_type = 0, new_cause = voice_state.end_cause;
	char new_num[32];
	uint32_t new_nlen = 0;
	bool changed = false;

	memset(new_num, 0, sizeof(new_num));
	if (info != NULL && sz >= 1) {
		uint8_t cnt = info[0];
		uint32_t off = 1;

		for (uint8_t i = 0; i < cnt && off + 7 <= sz; i++, off += 7) {
			uint8_t cid = info[off];
			uint32_t st = cc_voice_map_state(info[off + 1]);
			uint8_t ctype = info[off + 2];
			uint8_t dir = info[off + 3];

			if (st != 0) {
				new_id = cid;
				new_st = st;
				new_type = ctype;
				new_dir = dir;
				break;
			}
		}
	}
	if (new_id != 0 && t_num != 0) {
		uint32_t nsz = 0;
		const uint8_t *num = cc_qmi_rsp_tlv(qmi, len, t_num, &nsz);

		if (num != NULL && nsz >= 1) {
			uint8_t cnt = num[0];
			uint32_t off = 1;

			for (uint8_t i = 0; i < cnt && off + 3 <= nsz; i++) {
				uint8_t cid = num[off];
				uint8_t alen = num[off + 2];

				off += 3;
				if (off + alen > nsz) {
					break;
				}
				if (cid == new_id && alen > 0) {
					uint32_t cpy = alen < sizeof(new_num) - 1 ? alen : (uint32_t)(sizeof(new_num) - 1);
					memcpy(new_num, num + off, cpy);
					new_num[cpy] = 0;
					new_nlen = cpy;
					break;
				}
				off += alen;
			}
		}
	}
	/*
	 * (2026-12-11) The end reason is only read when the call is actually over.
	 *
	 * This read TLV 0x1a (or 0x14) on every call-info indication, including the ones that report a
	 * live call. The modem puts a cause in them too -- an incoming call that arrives already tagged
	 * cause 25 ("user ends call") was reported as state 3 WITH cause 25, and taking that at face value
	 * made this side treat a ringing call as finished: iOS never showed the incoming call, and a
	 * connected call flipped to "call ended" on screen while the audio was still up. Only a call
	 * that has left the active states has an end reason worth recording.
	 */
	if (t_end != 0 && new_st == 0) {
		uint32_t esz = 0;
		const uint8_t *ev = cc_qmi_rsp_tlv(qmi, len, t_end, &esz);

		if (ev != NULL && esz >= 4) {
			new_cause = (uint32_t)ev[2] | ((uint32_t)ev[3] << 8);
		} else {
			ev = cc_qmi_rsp_tlv(qmi, len, 0x14, &esz);
			if (ev != NULL && esz >= 4) {
				new_cause = (uint32_t)ev[2] | ((uint32_t)ev[3] << 8);
			}
		}
	} else if (new_st != 0) {
		new_cause = 0;          /* a live call has no end reason yet */
	}
	/*
	 * (2026-12-10) "Active" is the other end having answered, not this end having dialled.
	 *
	 * QMI VOICE's own numbering, as the OnePlus 8 port writes it out (instantnoodle_cell.c:5908):
	 *   1 origination, 2 incoming, 3 conversation, 4 call control in progress, 5 alerting,
	 *   6 hold, 7 waiting, 8 disconnecting, 9 end, 10 setup
	 * -- so 3 is the one that means both ends are connected. The comment on this driver's call_state
	 * said "4 active", which is call control in progress, and the test used 1..6: the DSP's call path
	 * was built the moment the number went out, for a call nobody had answered, and the modem ended it
	 * with "Internal Codec Failure" (cause 333) a moment later. The OnePlus 8 port builds the path "from
	 * the other end's ringing or the answer on"; 3 and 6 (hold: the path stays built) are the states
	 * that mean that here.
	 */
	/*
	 * (2026-12-10, second reading) Back to building the path as soon as the call exists: with it built only
	 * at 3 the modem ends the call at 1 -- the runs show the call getting no further than "origination" --
	 * while building it at 1 lets the same call reach "alerting" (2) and, with a number that answers,
	 * "conversation" (3). The channel between the modem and the DSP has to be up while the call is being
	 * set up, not once it has been answered.
	 */
	bool now_active = (new_st >= 1 && new_st <= 6);

	if (voice_state.call_id != new_id || voice_state.call_state != new_st ||
	    voice_state.call_dir != new_dir || voice_state.call_type != new_type ||
	    voice_state.end_cause != new_cause ||
	    (new_nlen != 0 && strcmp(voice_state.number, new_num) != 0) ||
	    (new_st == 0 && voice_state.number_len != 0)) {
		changed = true;
		voice_state.call_id = new_id;
		voice_state.call_state = new_st;
		voice_state.call_dir = new_dir;
		voice_state.call_type = new_type;
		voice_state.end_cause = new_cause;
		if (new_st == 0) {
			memset(voice_state.number, 0, sizeof(voice_state.number));
			voice_state.number_len = 0;
		} else if (new_nlen != 0) {
			memcpy(voice_state.number, new_num, sizeof(voice_state.number));
			voice_state.number_len = new_nlen;
		}
		voice_state.seq++;
		say("mdm: cc: VOICE id=%u state=%u dir=%u type=%u num=\"%s\" cause=%u\n",
		    voice_state.call_id, voice_state.call_state, voice_state.call_dir,
		    voice_state.call_type, voice_state.number, voice_state.end_cause);
	}
	if (new_st == 4) {
		sat_diag("active");
	}
	if (now_active && !cc_voice.cvd_armed && !cc_voice.arm_pending) {
		uint32_t rate = (new_type == 2 || new_type == 9) ? 16000u : 8000u;

		if (cc_voice_arm_after_vs()) {
			cc_voice.arm_pending = true;
			cc_voice.arm_at_ms = since_reset_ms() + cc_voice_arm_ceiling_ms();
			cc_voice.arm_rate = rate;
			say("mdm: cc: the call's path waits for the modem's own VS to open (ceiling %u ms):\n"
			    "    VSS_IMVM_EVT_APPS_START is broadcast only to a client already subscribed\n",
			    cc_voice_arm_ceiling_ms());
		} else {
			cc_voice_arm(rate);
		}
	} else if (new_st == 0 && (cc_voice.cvd_armed || cc_voice.arm_pending)) {
		cc_voice.arm_pending = false;
		sat_diag("ended");
		mdm_diag_st.voice_window_until_ms = since_reset_ms() + 2000u;
		if (new_cause != 0 && new_cause != 16u && new_cause != 25u) {
			mdm_diag_flush(160u);
		}
		cc_voice.cvd_armed = false;
		hakios_voice_on(false, 8000u);
	}
}

static bool
cc_voice_packet(const struct qrtr_packet *p)
{
	uint8_t qtype;
	uint16_t msg_id;
	uint32_t sz = 0;
	unsigned res = ~0u, qerr = ~0u;

	if (p->dst_port != CC_VOICE_PORT || p->size < 7) {
		return false;
	}
	qtype = p->payload[0] & 0x06;
	msg_id = (uint16_t)(p->payload[3] | ((uint16_t)p->payload[4] << 8));
	if (qtype == 0x02) {
		cc_qmi_outcome(p->payload, p->size, &res, &qerr);
	}
	if (msg_id == 0x0003 && qtype == 0x02) {
		voice_state.voice_ready = (res == 0) ? 1 : 0;
		say("mdm: cc: VOICE ind reg res=%u err=%u\n", res, qerr);
	} else if (msg_id == 0x0020 && qtype == 0x02) {
		const uint8_t *cid = cc_qmi_rsp_tlv(p->payload, p->size, 0x10, &sz);

		if (res == 0 && cid != NULL && sz >= 1) {
			voice_state.call_id = cid[0];
			if (voice_state.call_state == 0) {
				voice_state.call_state = 1;
				voice_state.call_dir = 1;
			}
			voice_state.seq++;
			say("mdm: cc: VOICE dial started call_id=%u\n", voice_state.call_id);
		} else {
			char hx[96];
			int ha = 0;
			for (uint32_t k = 7; k < p->size && ha < 88; k++) {
				ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, " %02x", p->payload[k]);
			}
			say("mdm: cc: VOICE dial refused (type=%u) res=%u err=%u tlvs:%s\n",
			    voice_state.call_type, res, qerr, hx);
			if (voice_state.call_type == 0 && voice_state.number[0] != 0) {
				uint8_t tlvs[64];
				uint32_t tlen = 0;
				size_t nlen = strlen(voice_state.number);
				if (nlen > 0 && nlen <= 31) {
					tlvs[tlen++] = 0x01;
					tlvs[tlen++] = (uint8_t)nlen;
					tlvs[tlen++] = 0x00;
					memcpy(tlvs + tlen, voice_state.number, nlen);
					tlen += (uint32_t)nlen;
					tlvs[tlen++] = 0x10;
					tlvs[tlen++] = 1;
					tlvs[tlen++] = 0;
					tlvs[tlen++] = 0x09;
					voice_state.call_type = 0x09;
					voice_state.call_state = 1;
					voice_state.call_dir = 1;
					voice_state.seq++;
					say("mdm: cc: VOICE retrying \"%s\" as VoLTE (type=0x09)\n", voice_state.number);
					(void)cc_qmi_send_port(CC_VOICE_PORT, cc_voice.voice_node, cc_voice.voice_port,
					    &cc_voice.voice_txn, 0x0020, tlvs, tlen);
					return true;
				}
			}
			voice_state.call_state = 0;
			voice_state.call_id = 0;
			voice_state.end_cause = qerr;
			voice_state.seq++;
		}
	} else if ((msg_id == 0x0021 || msg_id == 0x0022 || msg_id == 0x0031) && qtype == 0x02) {
		say("mdm: cc: VOICE %s res=%u err=%u\n",
		    msg_id == 0x0021 ? "end" : (msg_id == 0x0022 ? "answer" : "manage"), res, qerr);
		cc_voice.next_info_ms = 0;
	} else if (msg_id == 0x002e && qtype == 0x04) {
		uint32_t pay = p->size > 7 ? p->size - 7 : 0;
		for (uint32_t off = 0, part = 0; off < pay; off += 32, part++) {
			char hx[128];
			int ha = 0;
			for (uint32_t k = 0; k < 32 && off + k < pay && ha < (int)sizeof(hx) - 4; k++) {
				ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, " %02x", p->payload[7 + off + k]);
			}
			say("mdm: cc: VOICE 0x002e #%u (%u B):%s\n", part, pay, hx);
		}
		cc_voice_apply_calls(p->payload, p->size, 0x01, 0x10, 0x1a);
	} else if (msg_id == 0x0053 && qtype == 0x04) {
		uint32_t csz = 0, ssz = 0, rsz = 0;
		const uint8_t *vc = cc_qmi_rsp_tlv(p->payload, p->size, 0x10, &csz);
		const uint8_t *cod = cc_qmi_rsp_tlv(p->payload, p->size, 0x11, &ssz);
		const uint8_t *srl = cc_qmi_rsp_tlv(p->payload, p->size, 0x12, &rsz);
		uint32_t cid = (vc && csz >= 4) ? qrtr_le32(vc) : (vc && csz >= 1 ? vc[0] : 0);
		uint32_t codec = (cod && ssz >= 4) ? qrtr_le32(cod) : 0;
		uint32_t sr = (srl && rsz >= 4) ? qrtr_le32(srl) : 16000u;
		say("mdm: cc: VOICE codec call=%u codec=%#x rate=%u\n", cid, codec, sr);
		sat_diag("codec");
		/*
		 * (2026-12-10) The codec is agreed before the other end answers (the network's own codec
		 * negotiation), so building the call's path here did it for a call nobody has picked up. The
		 * state the QMI VOICE indication reports decides that, not this: kept only as the rate to use.
		 */
		if (!cc_voice.cvd_armed) {
			cc_voice.cvd_armed = true;
			hakios_voice_on(true, (sr == 8000u || sr == 16000u) ? sr : 16000u);
		}
	} else if (msg_id == 0x002f && qtype == 0x02 && res == 0) {
		uint32_t isz = 0;
		const uint8_t *info = cc_qmi_rsp_tlv(p->payload, p->size, 0x10, &isz);
		if (info != NULL && isz >= 1 && info[0] != 0) {
			char hx[256];
			int ha = 0;
			for (uint32_t k = 7; k < p->size && ha < (int)sizeof(hx) - 4; k++) {
				ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, " %02x", p->payload[k]);
			}
			say("mdm: cc: VOICE 0x002f rsp (%u B):%s\n", p->size > 7 ? p->size - 7 : 0, hx);
		}
		cc_voice_apply_calls(p->payload, p->size, 0x10, 0x11, 0);
	} else if (msg_id != 0x0024) {
		char hx[96];
		int ha = 0;
		for (uint32_t k = 7; k < p->size && ha < (int)sizeof(hx) - 4; k++) {
			ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, " %02x", p->payload[k]);
		}
		say("mdm: cc: VOICE msg=%#x type=%#x res=%u err=%u (%u B):%s\n",
		    msg_id, qtype, res, qerr, p->size > 7 ? p->size - 7 : 0, hx);
	}
	return true;
}

static void
cc_imsa_apply_reg(const uint8_t *qmi, uint32_t len)
{
	uint32_t sz = 0, reg = voice_state.ims_registered;
	const uint8_t *v12 = cc_qmi_rsp_tlv(qmi, len, 0x12, &sz);
	const uint8_t *v10 = cc_qmi_rsp_tlv(qmi, len, 0x10, &sz);

	if (v12 != NULL && sz >= 4) {
		uint32_t st = qrtr_le32(v12);
		reg = (st == 2) ? 1 : 0;
	} else if (v10 != NULL && sz >= 1) {
		reg = (v10[0] != 0) ? 1 : 0;
	} else if (reg == 0xffffffffu) {
		reg = 0;
	}
	if (reg != voice_state.ims_registered) {
		voice_state.ims_registered = reg;
		voice_state.seq++;
		say("mdm: cc: IMSA ims_registered=%u\n", reg);
		/*
		 * (2026-12-12) Warm the voice path once, the moment IMS comes up.
		 *
		 * A call this side originates builds the mhi_sat channel and the DSP's MVM/CVS/CVP
		 * sessions on its way out, and an incoming call placed BEFORE any call has ever been made
		 * does not get through -- the phone rings at the network and nothing reaches the screen.
		 * One outgoing call at any earlier point makes every later incoming call work, which is
		 * the whole of the symptom: the path, not the call, is what was missing.
		 *
		 * So build it here instead of waiting for the user to dial something. There is no call, so
		 * this is the same sequence with nothing attached to it: the sessions come up and are taken
		 * down again, and the channel stays initialised for the call that follows.
		 */
	}
}

static void
cc_imsa_apply_svc(const uint8_t *qmi, uint32_t len)
{
	uint32_t sz = 0, volte = voice_state.volte_available;
	const uint8_t *v11 = cc_qmi_rsp_tlv(qmi, len, 0x11, &sz);

	if (v11 != NULL && sz >= 4) {
		uint32_t st = qrtr_le32(v11);
		volte = (st == 2) ? 1 : 0;
	}
	if (volte != voice_state.volte_available) {
		voice_state.volte_available = volte;
		voice_state.seq++;
		say("mdm: cc: IMSA volte_available=%u\n", volte);
	}
}

static bool
cc_imsa_packet(const struct qrtr_packet *p)
{
	uint8_t qtype;
	uint16_t msg_id;
	unsigned res = ~0u, qerr = ~0u;

	if (p->dst_port != CC_IMSA_PORT || p->size < 7) {
		return false;
	}
	qtype = p->payload[0] & 0x06;
	msg_id = (uint16_t)(p->payload[3] | ((uint16_t)p->payload[4] << 8));
	if (qtype == 0x02) {
		cc_qmi_outcome(p->payload, p->size, &res, &qerr);
	}
	if (msg_id == 0x001e && qtype == 0x02) {
		cc_dump_supported_msgs("IMSA", p->payload, p->size, res, qerr);
	} else if (msg_id == 0x0033 && qtype == 0x02) {
		say("mdm: cc: IMSA bind_sub res=%u err=%u\n", res, qerr);
	} else if (msg_id == 0x0022 && qtype == 0x02) {
		voice_state.imsa_ready = (res == 0) ? 1 : 0;
		voice_state.seq++;
		say("mdm: cc: IMSA ind reg res=%u err=%u\n", res, qerr);
	} else if ((msg_id == 0x0020 && qtype == 0x02) || (msg_id == 0x0023 && qtype == 0x04)) {
		if (qtype == 0x02 && res != 0) {
			say("mdm: cc: IMSA reg rsp res=%u err=%u\n", res, qerr);
		} else {
			static uint8_t last_reg_buf[96];
			static uint32_t last_reg_sz = 0xffffffffu;
			uint32_t cmp_len = p->size > sizeof(last_reg_buf) ? sizeof(last_reg_buf) : p->size;
			if (p->size != last_reg_sz || qtype == 0x04 ||
			    (cmp_len > 7 && memcmp(last_reg_buf + 7, p->payload + 7, cmp_len - 7) != 0)) {
				last_reg_sz = p->size;
				memcpy(last_reg_buf, p->payload, cmp_len);
				char hx[128];
				int ha = 0;
				for (uint32_t k = 7; k < p->size && ha < 120; k++) {
					ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, " %02x", p->payload[k]);
				}
				say("mdm: cc: IMSA reg %s (%u B):%s\n", qtype == 0x04 ? "ind" : "tlvs",
				    p->size > 7 ? p->size - 7 : 0, hx);
			}
			cc_imsa_apply_reg(p->payload, p->size);
		}
	} else if ((msg_id == 0x0021 && qtype == 0x02) || (msg_id == 0x0024 && qtype == 0x04)) {
		static uint8_t last_svc_buf[96];
		static uint32_t last_svc_sz = 0xffffffffu;
		uint32_t cmp_len = p->size > sizeof(last_svc_buf) ? sizeof(last_svc_buf) : p->size;
		if (p->size != last_svc_sz || qtype == 0x04 ||
		    (cmp_len > 7 && memcmp(last_svc_buf + 7, p->payload + 7, cmp_len - 7) != 0)) {
			last_svc_sz = p->size;
			memcpy(last_svc_buf, p->payload, cmp_len);
			char hx[128];
			int ha = 0;
			for (uint32_t k = 7; k < p->size && ha < 120; k++) {
				ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, " %02x", p->payload[k]);
			}
			say("mdm: cc: IMSA svc %s (%u B):%s\n", qtype == 0x04 ? "ind" : "rsp",
			    p->size > 7 ? p->size - 7 : 0, hx);
		}
		if (qtype == 0x02 && res != 0) {
			if (voice_state.volte_available != 0) {
				voice_state.volte_available = 0;
				voice_state.seq++;
				say("mdm: cc: IMSA volte_available=0 (svc rsp res=%u err=%u)\n", res, qerr);
			}
		} else {
			cc_imsa_apply_svc(p->payload, p->size);
		}
	} else {
		say("mdm: cc: IMSA unhandled msg=%#x type=%#x res=%u err=%u (%u B)\n",
		    msg_id, qtype, res, qerr, p->size > 7 ? p->size - 7 : 0);
	}
	return true;
}

static void
cc_dump_supported_msgs(const char *tag, const uint8_t *qmi, uint32_t len, unsigned res, unsigned qerr)
{
	uint32_t sz = 0;
	const uint8_t *m = res == 0 ? cc_qmi_rsp_tlv(qmi, len, 0x10, &sz) : NULL;
	char line[128];
	int pos = 0;

	if (m == NULL || sz < 2) {
		say("mdm: cc: %s sup_msgs res=%u err=%u sz=%u\n", tag, res, qerr, sz);
		return;
	}
	uint16_t cnt = (uint16_t)m[0] | ((uint16_t)m[1] << 8);
	for (uint32_t i = 0; i < cnt && 2u + (i >> 3) < sz && i <= 0xffu; i++) {
		if ((m[2u + (i >> 3)] & (1u << (i & 7u))) == 0 || i < 0x1eu) {
			continue;
		}
		int w = snprintf(line + pos, sizeof(line) - (size_t)pos, " %02x", i);
		if (w > 0 && pos + w < (int)sizeof(line) - 4) {
			pos += w;
		} else {
			line[pos] = 0;
			say("mdm: cc: %s msgs:%s\n", tag, line);
			pos = snprintf(line, sizeof(line), " %02x", i);
		}
	}
	if (pos > 0) {
		line[pos] = 0;
		say("mdm: cc: %s msgs(n=%u):%s\n", tag, cnt, line);
	}
}

static bool
cc_imss_packet(const struct qrtr_packet *p)
{
	uint8_t qtype;
	uint16_t msg_id;
	unsigned res = ~0u, qerr = ~0u;

	if (p->dst_port != CC_IMSS_PORT || p->size < 7) {
		return false;
	}
	qtype = p->payload[0] & 0x06;
	msg_id = (uint16_t)(p->payload[3] | ((uint16_t)p->payload[4] << 8));
	if (qtype == 0x02) {
		cc_qmi_outcome(p->payload, p->size, &res, &qerr);
	}
	if (msg_id == 0x001e && qtype == 0x02) {
		cc_dump_supported_msgs("IMSS", p->payload, p->size, res, qerr);
		return true;
	}
	if (msg_id == 0x0090 && qtype == 0x02 && res == 0) {
		uint32_t sz = 0;
		const uint8_t *t11 = cc_qmi_rsp_tlv(p->payload, p->size, 0x11, &sz);
		const uint8_t *t12 = cc_qmi_rsp_tlv(p->payload, p->size, 0x12, &sz);
		const uint8_t *t15 = cc_qmi_rsp_tlv(p->payload, p->size, 0x15, &sz);
		const uint8_t *t19 = cc_qmi_rsp_tlv(p->payload, p->size, 0x19, &sz);
		const uint8_t *t1a = cc_qmi_rsp_tlv(p->payload, p->size, 0x1a, &sz);
		const uint8_t *t1b = cc_qmi_rsp_tlv(p->payload, p->size, 0x1b, &sz);
		const uint8_t *t1d = cc_qmi_rsp_tlv(p->payload, p->size, 0x1d, &sz);
		int v_lte = t11 ? t11[0] : -1, v_vt = t12 ? t12[0] : -1, v_wf = t15 ? t15[0] : -1;
		int v_reg = t19 ? t19[0] : -1, v_ut = t1a ? t1a[0] : -1, v_sms = t1b ? t1b[0] : -1;
		int v_ussd = t1d ? t1d[0] : -1;

		say("mdm: cc: IMSS enabled volte=%d vt=%d vowifi=%d reg=%d ut=%d sms=%d ussd=%d\n",
		    v_lte, v_vt, v_wf, v_reg, v_ut, v_sms, v_ussd);
		if (v_lte == 0 || v_reg == 0 || v_sms == 0) {
			static const uint8_t enable_tlvs[] = {
				0x10, 0x01, 0x00, 0x01, /* VoLTE enable */
				0x18, 0x01, 0x00, 0x01, /* IMS service enable */
				0x19, 0x01, 0x00, 0x01, /* UT enable */
				0x1a, 0x01, 0x00, 0x01, /* SMS over IMS enable */
			};
			say("mdm: cc: IMSS enabling VoLTE+IMS+UT+SMS via 0x008f\n");
			(void)cc_qmi_send_port(CC_IMSS_PORT, cc_voice.imss_node, cc_voice.imss_port,
			    &cc_voice.imss_txn, 0x008f, enable_tlvs, sizeof(enable_tlvs));
		}
		return true;
	}
	char hx[112];
	int ha = 0;
	for (uint32_t k = 7; k < p->size && ha < 104; k++) {
		ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, " %02x", p->payload[k]);
	}
	say("mdm: cc: IMSS msg=%#x type=%#x res=%u err=%u (%u B):%s\n",
	    msg_id, qtype, res, qerr, p->size > 7 ? p->size - 7 : 0, hx);
	return true;
}

static void
cc_pdc_query_info(uint32_t cfg_type, const uint8_t *id, uint8_t id_len)
{
	uint8_t buf[96];
	uint32_t pos = 0;

	if (id_len == 0 || 8u + id_len + 7u > sizeof(buf)) {
		return;
	}
	buf[pos++] = 0x01;
	buf[pos++] = (uint8_t)(5u + id_len);
	buf[pos++] = 0x00;
	buf[pos++] = (uint8_t)(cfg_type & 0xffu);
	buf[pos++] = (uint8_t)((cfg_type >> 8) & 0xffu);
	buf[pos++] = (uint8_t)((cfg_type >> 16) & 0xffu);
	buf[pos++] = (uint8_t)((cfg_type >> 24) & 0xffu);
	buf[pos++] = id_len;
	memcpy(buf + pos, id, id_len);
	pos += id_len;
	buf[pos++] = 0x10;
	buf[pos++] = 0x04;
	buf[pos++] = 0x00;
	buf[pos++] = 0x40;
	buf[pos++] = 0x00;
	buf[pos++] = 0x00;
	buf[pos++] = 0x00;
	(void)cc_qmi_send_port(CC_PDC_PORT, cc_voice.pdc_node, cc_voice.pdc_port,
	    &cc_voice.pdc_txn, 0x0028, buf, pos);
}

static bool
cc_pdc_packet(const struct qrtr_packet *p)
{
	uint8_t qtype;
	uint16_t msg_id;
	uint32_t sz = 0;
	unsigned res = ~0u, qerr = ~0u;

	if (p->dst_port != CC_PDC_PORT || p->size < 7) {
		return false;
	}
	qtype = p->payload[0] & 0x06;
	msg_id = (uint16_t)(p->payload[3] | ((uint16_t)p->payload[4] << 8));
	if (qtype == 0x02) {
		cc_qmi_outcome(p->payload, p->size, &res, &qerr);
	}
	if (msg_id == 0x001e && qtype == 0x02) {
		cc_dump_supported_msgs("PDC", p->payload, p->size, res, qerr);
		return true;
	}
	if (msg_id == 0x0022 && qtype == 0x04) {
		const uint8_t *t10 = cc_qmi_rsp_tlv(p->payload, p->size, 0x10, &sz);
		const uint8_t *act = cc_qmi_rsp_tlv(p->payload, p->size, 0x11, &sz);
		uint32_t tok = (t10 != NULL && sz >= 4) ? qrtr_le32(t10) : 0;
		const uint8_t *act_sz = cc_qmi_rsp_tlv(p->payload, p->size, 0x11, &sz);
		if (act_sz != NULL && sz >= 2 && 1u + act_sz[0] <= sz) {
			uint8_t ilen = act_sz[0];
			char hx[72];
			int ha = 0;
			for (uint8_t k = 0; k < ilen && ha < 64; k++) {
				ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, "%02x", act_sz[1 + k]);
			}
			say("mdm: cc: PDC selected tok=%u active_id=%s\n", tok, hx);
			cc_pdc_query_info(tok == 2 ? 0u : 1u, act_sz + 1, ilen);
		} else {
			say("mdm: cc: PDC selected tok=%u (none active)\n", tok);
		}
		(void)act;
		return true;
	}
	if (msg_id == 0x0024 && qtype == 0x04) {
		const uint8_t *lst = cc_qmi_rsp_tlv(p->payload, p->size, 0x11, &sz);
		if (lst != NULL && sz >= 1) {
			uint8_t cnt = lst[0];
			uint32_t off = 1;
			say("mdm: cc: PDC list configs cnt=%u\n", cnt);
			for (uint8_t i = 0; i < cnt && off + 5 <= sz && i < 12; i++) {
				uint32_t ctype = qrtr_le32(lst + off);
				uint8_t ilen = lst[off + 4];
				off += 5;
				if (off + ilen > sz) break;
				cc_pdc_query_info(ctype, lst + off, ilen);
				off += ilen;
			}
		}
		return true;
	}
	if (msg_id == 0x0028 && qtype == 0x04) {
		uint32_t dsz = 0, vsz = 0;
		const uint8_t *desc = cc_qmi_rsp_tlv(p->payload, p->size, 0x12, &dsz);
		const uint8_t *ver = cc_qmi_rsp_tlv(p->payload, p->size, 0x13, &vsz);
		uint32_t v = (ver != NULL && vsz >= 4) ? qrtr_le32(ver) : 0;
		char dbuf[96] = "";
		if (desc != NULL && dsz >= 1) {
			uint8_t n = desc[0];
			if (1u + n <= dsz) {
				size_t cp = n < sizeof(dbuf) - 1 ? n : sizeof(dbuf) - 1;
				memcpy(dbuf, desc + 1, cp);
				dbuf[cp] = 0;
			}
		}
		say("mdm: cc: PDC cfg info ver=%#x desc=\"%s\"\n", v, dbuf);
		return true;
	}
	char hx[112];
	int ha = 0;
	for (uint32_t k = 7; k < p->size && ha < 104; k++) {
		ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, " %02x", p->payload[k]);
	}
	say("mdm: cc: PDC msg=%#x type=%#x res=%u err=%u (%u B):%s\n",
	    msg_id, qtype, res, qerr, p->size > 7 ? p->size - 7 : 0, hx);
	return true;
}

static void
cc_dcm_send(uint8_t qtype, uint32_t node, uint32_t port, uint16_t txn, uint16_t msg_id,
    const uint8_t *tlvs, uint32_t tlen)
{
	uint8_t msg[192], frame[QRTR_V1_HEADER + 192];
	size_t flen;

	if (7u + tlen > sizeof(msg)) {
		return;
	}
	msg[0] = qtype;
	msg[1] = (uint8_t)(txn & 0xffu);
	msg[2] = (uint8_t)(txn >> 8);
	msg[3] = (uint8_t)(msg_id & 0xffu);
	msg[4] = (uint8_t)(msg_id >> 8);
	msg[5] = (uint8_t)(tlen & 0xffu);
	msg[6] = (uint8_t)(tlen >> 8);
	if (tlen != 0 && tlvs != NULL) {
		memcpy(msg + 7, tlvs, tlen);
	}
	flen = qrtr_make(frame, sizeof(frame), QRTR_TYPE_DATA, QRTR_OUR_NODE, CC_DCM_PORT,
	    node, port, msg, 7u + tlen, false);
	if (flen != 0) {
		(void)ipcr_send(frame, flen);
	}
}

static uint32_t
cc_dcm_put_ip_tlv(uint8_t *out, uint8_t tag, uint32_t family, const char *ipstr)
{
	uint32_t len = (uint32_t)strlen(ipstr);

	if (len > 40) {
		len = 40;
	}
	out[0] = tag;
	out[1] = (uint8_t)((5u + len) & 0xffu);
	out[2] = (uint8_t)((5u + len) >> 8);
	out[3] = (uint8_t)(family & 0xffu);
	out[4] = (uint8_t)((family >> 8) & 0xffu);
	out[5] = (uint8_t)((family >> 16) & 0xffu);
	out[6] = (uint8_t)((family >> 24) & 0xffu);
	out[7] = (uint8_t)len;
	memcpy(out + 8, ipstr, len);
	return 8u + len;
}

static void
cc_dcm_send_activate_ind(void)
{
	uint8_t tlvs[96];
	uint32_t at = 0;

	if (!cc_dcm.activate_pending || cc_ims_ipv6_str[0] == 0 || cc_dcm.cli_port == 0) {
		return;
	}
	cc_dcm.activate_pending = false;
	if (++cc_dcm.ind_txn == 0) {
		cc_dcm.ind_txn = 1;
	}
	/* TLV 0x02: qmi_response_type_v01 = SUCCESS */
	tlvs[at++] = 0x02; tlvs[at++] = 0x04; tlvs[at++] = 0x00;
	tlvs[at++] = 0x00; tlvs[at++] = 0x00; tlvs[at++] = 0x00; tlvs[at++] = 0x00;
	/* TLV 0x01: pdp_id = 1 */
	tlvs[at++] = 0x01; tlvs[at++] = 0x01; tlvs[at++] = 0x00; tlvs[at++] = 0x01;
	/* TLV 0x10: pdp_req_seq_no (if present) */
	if (cc_dcm.has_seq) {
		tlvs[at++] = 0x10; tlvs[at++] = 0x04; tlvs[at++] = 0x00;
		tlvs[at++] = (uint8_t)(cc_dcm.req_seq & 0xffu);
		tlvs[at++] = (uint8_t)((cc_dcm.req_seq >> 8) & 0xffu);
		tlvs[at++] = (uint8_t)((cc_dcm.req_seq >> 16) & 0xffu);
		tlvs[at++] = (uint8_t)((cc_dcm.req_seq >> 24) & 0xffu);
	}
	/* TLV 0x11: pdp_addr_info (family=1 IPv6, len, ip_str) */
	at += cc_dcm_put_ip_tlv(tlvs + at, 0x11, 1u, cc_ims_ipv6_str);
	/* TLV 0x12: eInstance_id (observed = 1 in Android QCSI) */
	if (cc_dcm.has_inst) {
		tlvs[at++] = 0x12; tlvs[at++] = 0x04; tlvs[at++] = 0x00;
		tlvs[at++] = (uint8_t)(cc_dcm.inst_id & 0xffu);
		tlvs[at++] = (uint8_t)((cc_dcm.inst_id >> 8) & 0xffu);
		tlvs[at++] = (uint8_t)((cc_dcm.inst_id >> 16) & 0xffu);
		tlvs[at++] = (uint8_t)((cc_dcm.inst_id >> 24) & 0xffu);
	}
	cc_dcm_send(0x04, cc_dcm.cli_node, cc_dcm.cli_port, cc_dcm.ind_txn, 0x0020, tlvs, at);
	say("mdm: cc: DCM sent PDP_ACTIVATE_IND pdp_id=1 ipv6=%s inst=%u\n",
	    cc_ims_ipv6_str, cc_dcm.has_inst ? cc_dcm.inst_id : 0u);
}

static bool
cc_dcm_packet(const struct qrtr_packet *p)
{
	uint8_t qtype;
	uint16_t txn, msg_id;
	uint32_t sz = 0;

	if (p->dst_port != CC_DCM_PORT || p->size < 7) {
		return false;
	}
	qtype = p->payload[0] & 0x06;
	txn = (uint16_t)(p->payload[1] | ((uint16_t)p->payload[2] << 8));
	msg_id = (uint16_t)(p->payload[3] | ((uint16_t)p->payload[4] << 8));
	if (qtype != 0x00) {
		say("mdm: cc: DCM non-req msg=%#x type=%#x (%u B)\n", msg_id, qtype, p->size - 7);
		return true;
	}
	cc_dcm.cli_node = p->src_node;
	cc_dcm.cli_port = p->src_port;
	{
		char hx[140];
		int ha = 0;
		for (uint32_t k = 7; k < p->size && ha < 130; k++) {
			ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, " %02x", p->payload[k]);
		}
		say("mdm: cc: DCM req %u:%u msg=%#x txn=%u (%u B):%s\n",
		    p->src_node, p->src_port, msg_id, txn, p->size - 7, hx);
	}
	if (msg_id == 0x0020) {
		const uint8_t *t10 = cc_qmi_tlv(p->payload, p->size, 0x10, &sz);
		uint32_t isz = 0;
		const uint8_t *t12 = cc_qmi_tlv(p->payload, p->size, 0x12, &isz);
		uint8_t rsp[32];
		uint32_t at = 0;

		cc_dcm.has_seq = (t10 != NULL && sz >= 4);
		cc_dcm.req_seq = cc_dcm.has_seq ? qrtr_le32(t10) : 0;
		cc_dcm.has_inst = (t12 != NULL && isz >= 4);
		cc_dcm.inst_id = cc_dcm.has_inst ? qrtr_le32(t12) : 1u;
		rsp[at++] = 0x02; rsp[at++] = 0x04; rsp[at++] = 0x00;
		rsp[at++] = 0x00; rsp[at++] = 0x00; rsp[at++] = 0x00; rsp[at++] = 0x00;
		rsp[at++] = 0x10; rsp[at++] = 0x01; rsp[at++] = 0x00; rsp[at++] = 0x01; /* pdp_id = 1 */
		if (cc_dcm.has_seq) {
			rsp[at++] = 0x11; rsp[at++] = 0x04; rsp[at++] = 0x00;
			rsp[at++] = (uint8_t)(cc_dcm.req_seq & 0xffu);
			rsp[at++] = (uint8_t)((cc_dcm.req_seq >> 8) & 0xffu);
			rsp[at++] = (uint8_t)((cc_dcm.req_seq >> 16) & 0xffu);
			rsp[at++] = (uint8_t)((cc_dcm.req_seq >> 24) & 0xffu);
		}
		if (cc_dcm.has_inst) {
			rsp[at++] = 0x12; rsp[at++] = 0x04; rsp[at++] = 0x00;
			rsp[at++] = (uint8_t)(cc_dcm.inst_id & 0xffu);
			rsp[at++] = (uint8_t)((cc_dcm.inst_id >> 8) & 0xffu);
			rsp[at++] = (uint8_t)((cc_dcm.inst_id >> 16) & 0xffu);
			rsp[at++] = (uint8_t)((cc_dcm.inst_id >> 24) & 0xffu);
		}
		cc_dcm_send(0x02, p->src_node, p->src_port, txn, 0x0020, rsp, at);
		cc_dcm.activate_pending = true;
		cc_dcm_send_activate_ind();
		return true;
	}
	if (msg_id == 0x0022) {
		const uint8_t *t10 = cc_qmi_tlv(p->payload, p->size, 0x10, &sz);
		uint32_t gseq = (t10 != NULL && sz >= 4) ? qrtr_le32(t10) : 0;
		bool ghas = (t10 != NULL && sz >= 4);
		uint8_t rsp[24], ind[96];
		uint32_t rat = 0, iat = 0;

		rsp[rat++] = 0x02; rsp[rat++] = 0x04; rsp[rat++] = 0x00;
		rsp[rat++] = 0x00; rsp[rat++] = 0x00; rsp[rat++] = 0x00; rsp[rat++] = 0x00;
		if (ghas) {
			rsp[rat++] = 0x10; rsp[rat++] = 0x04; rsp[rat++] = 0x00;
			rsp[rat++] = (uint8_t)(gseq & 0xffu);
			rsp[rat++] = (uint8_t)((gseq >> 8) & 0xffu);
			rsp[rat++] = (uint8_t)((gseq >> 16) & 0xffu);
			rsp[rat++] = (uint8_t)((gseq >> 24) & 0xffu);
		}
		rsp[rat++] = 0x11; rsp[rat++] = 0x01; rsp[rat++] = 0x00; rsp[rat++] = 0x01;
		cc_dcm_send(0x02, p->src_node, p->src_port, txn, 0x0022, rsp, rat);
		if (cc_ims_ipv6_str[0] != 0) {
			if (++cc_dcm.ind_txn == 0) cc_dcm.ind_txn = 1;
			ind[iat++] = 0x01; ind[iat++] = 0x01; ind[iat++] = 0x00; ind[iat++] = 0x01;
			iat += cc_dcm_put_ip_tlv(ind + iat, 0x10, 1u, cc_ims_ipv6_str);
			cc_dcm_send(0x04, p->src_node, p->src_port, cc_dcm.ind_txn, 0x0022, ind, iat);
			say("mdm: cc: DCM sent GET_IP_ADDR_IND ipv6=%s\n", cc_ims_ipv6_str);
		}
		return true;
	}
	/* Default SUCCESS TLV 0x02 response for LINK_ADDR (0x23), PDP_DEACTIVATE (0x21), 0x2e, 0x33, 0x34, etc. */
	{
		static const uint8_t ok_tlv[7] = { 0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
		cc_dcm_send(0x02, p->src_node, p->src_port, txn, msg_id, ok_tlv, sizeof(ok_tlv));
	}
	return true;
}

static void
cc_voice_exec_cmd(const char *cmd, uint64_t now)
{
	uint8_t tlvs[96];
	uint32_t tlen = 0;

	if (cc_voice.voice_port == 0 && !cc_find_service(0x09u, &cc_voice.voice_node, &cc_voice.voice_port)) {
		say("mdm: cc: VOICE cmd \"%s\" ignored (service 0x09 not found)\n", cmd);
		return;
	}
	/* (voice_port_probe=1: which AFE ports this DSP has, asked once at the first dial; see hakios.voice.c) */
	{
		extern void hakios_voice_probe_now(void) __attribute__((weak));

		if (hakios_voice_probe_now != NULL) {
			hakios_voice_probe_now();
		}
	}
	if (strncmp(cmd, "dial:", 5) == 0 || strncmp(cmd, "dial_volte:", 11) == 0) {
		bool force_volte = (strncmp(cmd, "dial_volte:", 11) == 0);
		const char *num = cmd + (force_volte ? 11 : 5);
		size_t nlen = strlen(num);
		uint8_t ctype = force_volte ? 0x09 : 0x00;

		if (nlen == 0 || nlen > 31) {
			return;
		}
		tlvs[tlen++] = 0x01;
		tlvs[tlen++] = (uint8_t)nlen;
		tlvs[tlen++] = 0x00;
		memcpy(tlvs + tlen, num, nlen);
		tlen += (uint32_t)nlen;
		tlvs[tlen++] = 0x10;
		tlvs[tlen++] = 1;
		tlvs[tlen++] = 0;
		tlvs[tlen++] = ctype;

		memcpy(voice_state.number, num, nlen);
		voice_state.number[nlen] = 0;
		voice_state.number_len = (uint32_t)nlen;
		voice_state.call_type = ctype;
		voice_state.call_dir = 1;
		voice_state.end_cause = 0;
		mdm_diag_st.voice_window_until_ms = 0;
		mdm_diag_st.v99_printed = mdm_diag_st.v99_head;
		mdm_diag_st.voice_win_lines = 0;
		mdm_diag_st.v99_win_live = 0;
		mdm_diag_st.v99_vrange_live = 0;
		mdm_diag_st.qsr_win_live = 0;
		memset(mdm_diag_st.v99_cnt, 0, sizeof(mdm_diag_st.v99_cnt));
		memset(mdm_diag_st.v99_idx, 0, sizeof(mdm_diag_st.v99_idx));
		mdm_diag_st.voice_window = true;
		say("mdm: cc: VOICE dialing \"%s\" (type=%#x)\n", voice_state.number, ctype);
		(void)cc_qmi_send_port(CC_VOICE_PORT, cc_voice.voice_node, cc_voice.voice_port,
		    &cc_voice.voice_txn, 0x0020, tlvs, tlen);
		cc_voice.next_info_ms = now + 500;
	} else if (strncmp(cmd, "answer", 6) == 0) {
		uint8_t cid = (cmd[6] == ':' && cmd[7] >= '0' && cmd[7] <= '9') ?
		    (uint8_t)strtoul(cmd + 7, NULL, 10) : (uint8_t)(voice_state.call_id ? voice_state.call_id : 1);
		uint8_t b[4] = { 0x01, 0x01, 0x00, cid };

		mdm_diag_st.voice_window_until_ms = 0;
		mdm_diag_st.v99_printed = mdm_diag_st.v99_head;
		mdm_diag_st.voice_win_lines = 0;
		mdm_diag_st.v99_win_live = 0;
		mdm_diag_st.v99_vrange_live = 0;
		mdm_diag_st.qsr_win_live = 0;
		memset(mdm_diag_st.v99_cnt, 0, sizeof(mdm_diag_st.v99_cnt));
		memset(mdm_diag_st.v99_idx, 0, sizeof(mdm_diag_st.v99_idx));
		mdm_diag_st.voice_window = true;
		say("mdm: cc: VOICE answering call_id=%u\n", cid);
		(void)cc_qmi_send_port(CC_VOICE_PORT, cc_voice.voice_node, cc_voice.voice_port,
		    &cc_voice.voice_txn, 0x0022, b, sizeof(b));
		cc_voice.next_info_ms = now + 300;
	} else if (strncmp(cmd, "hangup", 6) == 0) {
		uint8_t cid = (cmd[6] == ':' && cmd[7] >= '0' && cmd[7] <= '9') ?
		    (uint8_t)strtoul(cmd + 7, NULL, 10) : (uint8_t)(voice_state.call_id ? voice_state.call_id : 1);
		uint8_t b[4] = { 0x01, 0x01, 0x00, cid };

		say("mdm: cc: VOICE hanging up call_id=%u\n", cid);
		(void)cc_qmi_send_port(CC_VOICE_PORT, cc_voice.voice_node, cc_voice.voice_port,
		    &cc_voice.voice_txn, 0x0021, b, sizeof(b));
		cc_voice.next_info_ms = now + 300;
	} else if (strncmp(cmd, "dtmf:", 5) == 0 && cmd[5] != 0) {
		uint8_t cid = (uint8_t)(voice_state.call_id ? voice_state.call_id : 1);
		uint8_t b[5] = { 0x01, 0x02, 0x00, cid, (uint8_t)cmd[5] };

		(void)cc_qmi_send_port(CC_VOICE_PORT, cc_voice.voice_node, cc_voice.voice_port,
		    &cc_voice.voice_txn, 0x0023, b, sizeof(b));
		cc_voice.dtmf_stop_pending = true;
		cc_voice.dtmf_call_id = cid;
		cc_voice.dtmf_stop_ms = now + 150;
	} else if (strncmp(cmd, "hold", 4) == 0 || strncmp(cmd, "resume", 6) == 0 || strcmp(cmd, "swap") == 0) {
		uint8_t sups = (strncmp(cmd, "hold", 4) == 0 && cmd[4] == ':') ? 4 : 3;
		uint8_t cid = (sups == 4 && cmd[5] >= '0' && cmd[5] <= '9') ? (uint8_t)strtoul(cmd + 5, NULL, 10) : 0;
		uint8_t tlvs[8];
		uint32_t tlen = 0;

		tlvs[tlen++] = 0x01;
		tlvs[tlen++] = 1;
		tlvs[tlen++] = 0;
		tlvs[tlen++] = sups;
		if (cid != 0) {
			tlvs[tlen++] = 0x10;
			tlvs[tlen++] = 1;
			tlvs[tlen++] = 0;
			tlvs[tlen++] = cid;
		}
		say("mdm: cc: VOICE %s sups=%u call_id=%u\n", cmd, sups, cid);
		(void)cc_qmi_send_port(CC_VOICE_PORT, cc_voice.voice_node, cc_voice.voice_port,
		    &cc_voice.voice_txn, 0x0031, tlvs, tlen);
		cc_voice.next_info_ms = now + 300;
	} else if (strcmp(cmd, "refresh") == 0) {
		cc_voice.next_info_ms = now;
		cc_voice.next_imsa_ms = now;
	}
}

static bool
cc_ctl_services_ready(uint64_t now)
{
	return cell_state.modem_ready != 0 &&
	    (lmi_cell_ready() || (cc_live_since_ms != 0 && now >= cc_live_since_ms + 4500));
}

static void
cc_voice_tick(uint64_t now)
{
	if (!cc_ctl_services_ready(now)) {
		return;
	}
	if (cc_find_service(0x09u, &cc_voice.voice_node, &cc_voice.voice_port)) {
		if (!cc_voice.voice_ind_sent) {
			static const uint8_t reg_tlvs[] = {
				0x10, 0x01, 0x00, 0x01,
				0x11, 0x01, 0x00, 0x01,
				0x14, 0x01, 0x00, 0x01,
				0x15, 0x01, 0x00, 0x01,
			};

			cc_voice.voice_ind_sent = true;
			voice_state.voice_ready = 1;
			voice_state.seq++;
			(void)cc_qmi_send_port(CC_VOICE_PORT, cc_voice.voice_node, cc_voice.voice_port,
			    &cc_voice.voice_txn, 0x0003, reg_tlvs, sizeof(reg_tlvs));
			cc_voice.next_info_ms = now + 500;
		}
		if (cc_voice.dtmf_stop_pending && now >= cc_voice.dtmf_stop_ms) {
			uint8_t b[4] = { 0x01, 0x01, 0x00, cc_voice.dtmf_call_id };

			cc_voice.dtmf_stop_pending = false;
			(void)cc_qmi_send_port(CC_VOICE_PORT, cc_voice.voice_node, cc_voice.voice_port,
			    &cc_voice.voice_txn, 0x0024, b, sizeof(b));
		}
		if (__atomic_load_n(&voice_cmd_pending, __ATOMIC_ACQUIRE) != 0) {
			char cmd[64];

			memcpy(cmd, voice_cmd_buf, sizeof(cmd));
			cmd[sizeof(cmd) - 1] = 0;
			__atomic_store_n(&voice_cmd_pending, 0, __ATOMIC_RELEASE);
			cc_voice_exec_cmd(cmd, now);
		}
		/*
		 * (2026-12-11) Build the AP's session once the modem's own voice service has actually
		 * opened, not after a guessed delay. CMD_OPEN is inside the modem, so the observable
		 * proof from here is the satellite channel: c51 is the modem->DSP direction, and its
		 * device read pointer only moves once the modem's VS is sending the DSP its own
		 * commands. A ceiling still applies, so a call that never gets that far is not left
		 * without a path.
		 */
		/*
		 * (2026-12-12) the warm-up's other half: take the path down again once it has been built,
		 * so a call that arrives later finds it initialised and nothing else holding it.
		 */
		if (cc_voice.arm_pending) {
			bool vs_open = false;

			if (sat_ctx_va != 0) {
				const volatile uint32_t *c51 = (const volatile uint32_t *)(sat_ctx_va + 0xc10);
				uint32_t base = c51[3], rp = c51[9];

				vs_open = (base != 0 && rp != base);
			}
			if (vs_open || now >= cc_voice.arm_at_ms) {
				cc_voice.arm_pending = false;
				say("mdm: cc: the call's path is built now (%s)\n",
				    vs_open ? "the modem's VS is open: c51 has moved" : "the ceiling was reached");
				cc_voice_arm(cc_voice.arm_rate);
			}
		}
		if (now >= cc_voice.next_info_ms) {
			(void)cc_qmi_send_port(CC_VOICE_PORT, cc_voice.voice_node, cc_voice.voice_port,
			    &cc_voice.voice_txn, 0x002f, NULL, 0);
			cc_voice.next_info_ms = now + (voice_state.call_state != 0 ? 1000 : 15000);
			/*
			 * (2026-12-11) While a call is up, say whether the modem and the DSP are actually moving
			 * audio through the satellite channels. A ring's read and write pointers are what say that:
			 * the modem writes into c51 (towards the DSP) and the DSP writes into c50 (back towards the
			 * modem), and a pointer that does not move over successive seconds means no frames at all.
			 * "nz" (the number of non-zero words in the shared mailbox) is not a substitute: it counts
			 * memory, not traffic, and a stale block reads as busy.
			 */
			if (voice_state.call_state != 0 && sat_ctx_va != 0) {
				const volatile uint32_t *c50 = (const volatile uint32_t *)(sat_ctx_va + 0x810);
				const volatile uint32_t *c51 = (const volatile uint32_t *)(sat_ctx_va + 0xc10);

				/*
				 * A channel's context says: [3] the ring's base, [9] the device's read pointer, and the
				 * host's write pointer is kept in the same word for our own bookkeeping. What moves is the
				 * DEVICE's read pointer against the ring base: (rp - base) / 16 bytes is how many TREs the
				 * device has consumed since the ring was made. Prints both channels' bases and pointers so
				 * the difference is the traffic, not the bookkeeping.
				 */
				say("mdm: sat: while a call is up: c50 base=%#x rp=%#x c51 base=%#x rp=%#x\n",
				    c50[3], c50[9], c51[3], c51[9]);
				if (mdm_diag_st.wrapped_seen != 0) {
					char census[300];
					int at = 0;

					census[0] = 0;
					for (uint32_t wi = 0; wi < mdm_diag_st.wrapped_seen && at < (int)sizeof(census) - 24; wi++) {
						at += snprintf(census + at, sizeof(census) - (size_t)at, " %02x:%u",
						    mdm_diag_st.wrapped_cmd[wi], mdm_diag_st.wrapped_cnt[wi]);
					}
					say("mdm: sat: the commands wrapped in 0x98:%s\n", census);
				}
			}
		}
	}
	if (cc_find_service(0x21u, &cc_voice.imsa_node, &cc_voice.imsa_port)) {
		if (!cc_voice.imsa_ind_sent) {
			static const uint8_t bind_tlvs[] = {
				0x10, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
			};
			static const uint8_t imsa_tlvs[] = {
				0x10, 0x01, 0x00, 0x01,
				0x11, 0x01, 0x00, 0x01,
			};

			cc_voice.imsa_ind_sent = true;
			voice_state.imsa_ready = 1;
			voice_state.seq++;
			say("mdm: cc: IMSA (0x21) found at %u:%u\n", cc_voice.imsa_node, cc_voice.imsa_port);
			(void)cc_qmi_send_port(CC_IMSA_PORT, cc_voice.imsa_node, cc_voice.imsa_port,
			    &cc_voice.imsa_txn, 0x001e, NULL, 0);
			(void)cc_qmi_send_port(CC_IMSA_PORT, cc_voice.imsa_node, cc_voice.imsa_port,
			    &cc_voice.imsa_txn, 0x0033, bind_tlvs, sizeof(bind_tlvs));
			(void)cc_qmi_send_port(CC_IMSA_PORT, cc_voice.imsa_node, cc_voice.imsa_port,
			    &cc_voice.imsa_txn, 0x0022, imsa_tlvs, sizeof(imsa_tlvs));
			cc_voice.next_imsa_ms = now + 500;
		}
		if (now >= cc_voice.next_imsa_ms) {
			(void)cc_qmi_send_port(CC_IMSA_PORT, cc_voice.imsa_node, cc_voice.imsa_port,
			    &cc_voice.imsa_txn, 0x0020, NULL, 0);
			(void)cc_qmi_send_port(CC_IMSA_PORT, cc_voice.imsa_node, cc_voice.imsa_port,
			    &cc_voice.imsa_txn, 0x0021, NULL, 0);
			cc_voice.next_imsa_ms = now + (voice_state.volte_available == 1 ? 30000 : 8000);
		}
	}
	if (mdm_diag_st.voice_window_until_ms != 0 && now >= mdm_diag_st.voice_window_until_ms) {
		mdm_diag_st.voice_window_until_ms = 0;
		mdm_diag_flush(160u);
		mdm_diag_st.voice_window = false;
	}
	if (!cc_dcm.announced && cc_ctl_services_ready(now)) {
		cc_dcm.announced = true;
		int derr = umi_bb_announce(0x0302u, 1u, 0u, CC_DCM_PORT);
		say("mdm: cc: announced QMI_IMS_DCM 0x302@0x%x (err=%d)\n", CC_DCM_PORT, derr);
	}
	if (cc_dcm.activate_pending && cc_ims_ipv6_str[0] != 0) {
		cc_dcm_send_activate_ind();
	}
	if (!cc_voice.imss_queried && cc_find_service(0x12u, &cc_voice.imss_node, &cc_voice.imss_port)) {
		static const uint8_t imss_bind[] = { 0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
		cc_voice.imss_queried = true;
		say("mdm: cc: IMSS found at %u:%u; binding & querying settings\n",
		    cc_voice.imss_node, cc_voice.imss_port);
		(void)cc_qmi_send_port(CC_IMSS_PORT, cc_voice.imss_node, cc_voice.imss_port,
		    &cc_voice.imss_txn, 0x001e, NULL, 0);
		(void)cc_qmi_send_port(CC_IMSS_PORT, cc_voice.imss_node, cc_voice.imss_port,
		    &cc_voice.imss_txn, 0x0098, imss_bind, sizeof(imss_bind));
		(void)cc_qmi_send_port(CC_IMSS_PORT, cc_voice.imss_node, cc_voice.imss_port,
		    &cc_voice.imss_txn, 0x0090, NULL, 0);
		(void)cc_qmi_send_port(CC_IMSS_PORT, cc_voice.imss_node, cc_voice.imss_port,
		    &cc_voice.imss_txn, 0x0048, NULL, 0);
	}
	if (!cc_voice.pdc_queried && cc_find_service(0x24u, &cc_voice.pdc_node, &cc_voice.pdc_port)) {
		static const uint8_t pdc_reg[] = { 0x10, 0x01, 0x00, 0x01, 0x11, 0x01, 0x00, 0x01 };
		static const uint8_t pdc_sel_sw[] = {
			0x01, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,
			0x10, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,
		};
		static const uint8_t pdc_sel_hw[] = {
			0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x10, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00,
		};
		static const uint8_t pdc_lst_sw[] = {
			0x11, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,
			0x10, 0x04, 0x00, 0x03, 0x00, 0x00, 0x00,
		};
		cc_voice.pdc_queried = true;
		say("mdm: cc: PDC found at %u:%u; querying active & listed MBNs\n",
		    cc_voice.pdc_node, cc_voice.pdc_port);
		(void)cc_qmi_send_port(CC_PDC_PORT, cc_voice.pdc_node, cc_voice.pdc_port,
		    &cc_voice.pdc_txn, 0x001e, NULL, 0);
		(void)cc_qmi_send_port(CC_PDC_PORT, cc_voice.pdc_node, cc_voice.pdc_port,
		    &cc_voice.pdc_txn, 0x0020, pdc_reg, sizeof(pdc_reg));
		(void)cc_qmi_send_port(CC_PDC_PORT, cc_voice.pdc_node, cc_voice.pdc_port,
		    &cc_voice.pdc_txn, 0x0022, pdc_sel_sw, sizeof(pdc_sel_sw));
		(void)cc_qmi_send_port(CC_PDC_PORT, cc_voice.pdc_node, cc_voice.pdc_port,
		    &cc_voice.pdc_txn, 0x0022, pdc_sel_hw, sizeof(pdc_sel_hw));
		(void)cc_qmi_send_port(CC_PDC_PORT, cc_voice.pdc_node, cc_voice.pdc_port,
		    &cc_voice.pdc_txn, 0x0024, pdc_lst_sw, sizeof(pdc_lst_sw));
	}
}

/* ---- SMS: QMI WMS (0x05) -> kern.hakios.sms_state / sms_cmd ---- */

static struct {
	bool            reg_sent;
	bool            routes_sent;
	bool            listed_init;
	uint8_t         mr;
	uint8_t         last_storage;
	uint16_t        txn;
	uint32_t        node, port;
	uint64_t        next_poll_ms;
} cc_wms;

static void
cc_wms_reset(void)
{
	memset(&cc_wms, 0, sizeof(cc_wms));
	sms_state.wms_ready = 0;
	__atomic_store_n(&sms_cmd_pending, 0, __ATOMIC_RELEASE);
}

static size_t
sms_utf8_put(uint32_t cp, char *dst, size_t cap, size_t at)
{
	if (cp < 0x80u) {
		if (at + 1 < cap) dst[at++] = (char)cp;
	} else if (cp < 0x800u) {
		if (at + 2 < cap) {
			dst[at++] = (char)(0xc0u | (cp >> 6));
			dst[at++] = (char)(0x80u | (cp & 0x3fu));
		}
	} else if (cp < 0x10000u) {
		if (at + 3 < cap) {
			dst[at++] = (char)(0xe0u | (cp >> 12));
			dst[at++] = (char)(0x80u | ((cp >> 6) & 0x3fu));
			dst[at++] = (char)(0x80u | (cp & 0x3fu));
		}
	}
	return at;
}

static uint32_t
sms_gsm7_char(uint8_t c, bool esc)
{
	static const uint16_t gsm_basic[128] = {
		'@', 0xa3, '$', 0xa5, 0xe8, 0xe9, 0xf9, 0xec, 0xf2, 0xc7, '\n', 0xd8, 0xf8, '\r', 0xc5, 0xe5,
		0x394, '_', 0x3a6, 0x393, 0x39b, 0x3a9, 0x3a0, 0x3a8, 0x3a3, 0x398, 0x39e, 0, 0xc6, 0xe6, 0xdf, 0xc9,
		' ', '!', '"', '#', 0xa4, '%', '&', '\'', '(', ')', '*', '+', ',', '-', '.', '/',
		'0','1','2','3','4','5','6','7','8','9',':',';','<','=','>','?',
		0xa1,'A','B','C','D','E','F','G','H','I','J','K','L','M','N','O',
		'P','Q','R','S','T','U','V','W','X','Y','Z',0xc4,0xd6,0xd1,0xdc,0xa7,
		0xbf,'a','b','c','d','e','f','g','h','i','j','k','l','m','n','o',
		'p','q','r','s','t','u','v','w','x','y','z',0xe4,0xf6,0xf1,0xfc,0xe0,
	};
	if (esc) {
		switch (c) {
		case 0x0a: return 0x0c; case 0x14: return '^'; case 0x28: return '{'; case 0x29: return '}';
		case 0x2f: return '\\'; case 0x3c: return '['; case 0x3d: return '~'; case 0x3e: return ']';
		case 0x40: return '|'; case 0x65: return 0x20ac; default: return ' ';
		}
	}
	return (c < 128) ? gsm_basic[c] : '?';
}

static void
sms_unpack_gsm7(const uint8_t *src, uint32_t bytes, uint32_t septets, uint32_t skip_septets, char *out, size_t cap)
{
	size_t at = 0;
	bool esc = false;

	for (uint32_t i = skip_septets; i < septets; i++) {
		uint32_t bit = i * 7u;
		uint32_t byte_idx = bit >> 3;
		uint32_t shift = bit & 7u;
		uint16_t raw = 0;
		uint8_t c;

		if (byte_idx >= bytes) break;
		raw = src[byte_idx];
		if (shift > 1 && byte_idx + 1 < bytes) {
			raw |= (uint16_t)src[byte_idx + 1] << 8;
		}
		c = (uint8_t)((raw >> shift) & 0x7fu);
		if (!esc && c == 0x1bu) {
			esc = true;
			continue;
		}
		at = sms_utf8_put(sms_gsm7_char(c, esc), out, cap, at);
		esc = false;
	}
	if (cap > 0) out[at < cap ? at : cap - 1] = 0;
}

static void
sms_decode_addr(const uint8_t *buf, uint32_t digits, uint8_t toa, char *out, size_t cap)
{
	size_t at = 0;
	if ((toa & 0x70u) == 0x50u) {
		uint32_t byte_len = (digits + 1u) / 2u;
		uint32_t septets = (byte_len * 8u) / 7u;
		sms_unpack_gsm7(buf, byte_len, septets, 0, out, cap);
		return;
	}
	if ((toa & 0x70u) == 0x10u && cap > 1) {
		out[at++] = '+';
	}
	for (uint32_t i = 0; i < digits && at + 1 < cap; i++) {
		uint8_t b = buf[i >> 1];
		uint8_t n = (i & 1u) ? (b >> 4) : (b & 0x0fu);
		static const char h[] = "0123456789*#abc ";
		if (n < 15) out[at++] = h[n];
	}
	if (cap > 0) out[at < cap ? at : cap - 1] = 0;
}

static void
sms_decode_deliver_pdu(const uint8_t *pdu, uint32_t plen, bool has_smsc, char *sender, size_t scap, char *ts, size_t tcap,
    char *text, size_t xcap)
{
	uint32_t pos = 0;
	uint8_t fo, oa_digits, oa_toa, dcs, udl;
	uint32_t oa_bytes, udh_bytes = 0, skip_septets = 0;

	sender[0] = 0;
	ts[0] = 0;
	text[0] = 0;
	if (plen < 12) return;
	if (has_smsc) {
		uint8_t slen = pdu[0];
		if (slen == 0 || (1u + slen + 11u <= plen && (pdu[1] & 0x80u) != 0 && (pdu[1u + slen] & 0x03u) == 0)) {
			pos = 1u + slen;
		}
	} else if (pdu[0] == 0 && plen > 12 && (pdu[1] & 0x03u) == 0 && (pdu[3] & 0x80u) != 0) {
		pos = 1;
	}
	if (pos + 11u > plen) return;
	fo = pdu[pos++];
	oa_digits = pdu[pos++];
	oa_toa = pdu[pos++];
	oa_bytes = (oa_digits + 1u) / 2u;
	if (pos + oa_bytes + 10 > plen) return;
	sms_decode_addr(pdu + pos, oa_digits, oa_toa, sender, scap);
	pos += oa_bytes;
	pos++; /* TP-PID */
	dcs = pdu[pos++];
	if (pos + 8 > plen) return;
	{
		static const char hex[] = "0123456789abcdef";
		char bcd[12];
		for (int i = 0; i < 6; i++) {
			uint8_t v = pdu[pos + i];
			bcd[i * 2] = hex[v & 0x0fu];
			bcd[i * 2 + 1] = hex[v >> 4];
		}
		snprintf(ts, tcap, "20%c%c-%c%c-%c%c %c%c:%c%c:%c%c",
		    bcd[0], bcd[1], bcd[2], bcd[3], bcd[4], bcd[5],
		    bcd[6], bcd[7], bcd[8], bcd[9], bcd[10], bcd[11]);
	}
	pos += 7; /* SCTS */
	udl = pdu[pos++];
	if (pos > plen) return;
	if ((fo & 0x40u) != 0 && pos < plen) {
		udh_bytes = 1u + pdu[pos];
		skip_septets = (udh_bytes * 8u + 6u) / 7u;
	}
	if ((dcs & 0x0cu) == 0x08u) {
		uint32_t ubytes = udl < (plen - pos) ? udl : (plen - pos);
		uint32_t at_b = (udh_bytes < ubytes) ? udh_bytes : ubytes;
		size_t at = 0;
		while (at_b + 1 < ubytes) {
			uint16_t u16 = ((uint16_t)pdu[pos + at_b] << 8) | pdu[pos + at_b + 1];
			at_b += 2;
			if (u16 >= 0xd800u && u16 <= 0xdbffu && at_b + 1 < ubytes) {
				uint16_t lo = ((uint16_t)pdu[pos + at_b] << 8) | pdu[pos + at_b + 1];
				if (lo >= 0xdc00u && lo <= 0xdfffu) {
					at_b += 2;
					uint32_t cp = 0x10000u + (((uint32_t)(u16 - 0xd800u) << 10) | (lo - 0xdc00u));
					if (at + 4 < xcap) {
						text[at++] = (char)(0xf0u | (cp >> 18));
						text[at++] = (char)(0x80u | ((cp >> 12) & 0x3fu));
						text[at++] = (char)(0x80u | ((cp >> 6) & 0x3fu));
						text[at++] = (char)(0x80u | (cp & 0x3fu));
					}
					continue;
				}
			}
			at = sms_utf8_put(u16, text, xcap, at);
		}
		if (xcap > 0) text[at < xcap ? at : xcap - 1] = 0;
	} else if ((dcs & 0x0cu) == 0x04u) {
		uint32_t ubytes = udl < (plen - pos) ? udl : (plen - pos);
		uint32_t start = udh_bytes < ubytes ? udh_bytes : ubytes;
		uint32_t cpy = ubytes - start;
		if (cpy >= xcap) cpy = (uint32_t)(xcap - 1);
		memcpy(text, pdu + pos + start, cpy);
		text[cpy] = 0;
	} else {
		sms_unpack_gsm7(pdu + pos, plen - pos, udl, skip_septets, text, xcap);
	}
}

static uint32_t
sms_encode_submit_pdu(const char *number, const char *text, uint8_t mr, uint8_t *out, uint32_t max_out)
{
	char digits[32];
	uint32_t nd = 0, pos = 0;
	bool intl = false, is_ucs2 = false;
	size_t tlen = strlen(text);

	if (number[0] == '+') {
		intl = true;
		number++;
	}
	for (size_t i = 0; number[i] != 0 && nd + 1 < sizeof(digits); i++) {
		if ((number[i] >= '0' && number[i] <= '9') || number[i] == '*' || number[i] == '#') {
			digits[nd++] = number[i];
		}
	}
	if (nd == 0 || max_out < 32) return 0;
	for (size_t i = 0; i < tlen; i++) {
		if ((uint8_t)text[i] >= 0x80u) {
			is_ucs2 = true;
			break;
		}
	}
	out[pos++] = 0x00; /* default SMSC */
	out[pos++] = 0x11; /* SUBMIT + relative VP */
	out[pos++] = mr;
	out[pos++] = (uint8_t)nd;
	out[pos++] = intl ? 0x91u : 0x81u;
	for (uint32_t i = 0; i < nd; i += 2) {
		char c0 = digits[i];
		char c1 = (i + 1 < nd) ? digits[i + 1] : 0;
		uint8_t lo = (c0 >= '0' && c0 <= '9') ? (uint8_t)(c0 - '0') : (c0 == '*' ? 0xau : 0xbu);
		uint8_t hi = c1 == 0 ? 0xfu : ((c1 >= '0' && c1 <= '9') ? (uint8_t)(c1 - '0') : (c1 == '*' ? 0xau : 0xbu));
		out[pos++] = (uint8_t)(lo | (hi << 4));
	}
	out[pos++] = 0x00; /* TP-PID */
	if (is_ucs2) {
		uint32_t udl_pos;
		out[pos++] = 0x08; /* UCS-2 */
		out[pos++] = 0xaa; /* VP: 4 days */
		udl_pos = pos++;
		uint32_t ubytes = 0;
		for (size_t i = 0; i < tlen && pos + 2 <= max_out && ubytes < 140;) {
			uint8_t b = (uint8_t)text[i];
			uint32_t cp = '?';
			if (b < 0x80u) { cp = b; i += 1; }
			else if ((b & 0xe0u) == 0xc0u && i + 1 < tlen) { cp = ((b & 0x1fu) << 6) | (text[i+1] & 0x3fu); i += 2; }
			else if ((b & 0xf0u) == 0xe0u && i + 2 < tlen) { cp = ((b & 0x0fu) << 12) | ((text[i+1] & 0x3fu) << 6) | (text[i+2] & 0x3fu); i += 3; }
			else if ((b & 0xf8u) == 0xf0u && i + 3 < tlen) { cp = ((b & 0x07u) << 18) | ((text[i+1] & 0x3fu) << 12) | ((text[i+2] & 0x3fu) << 6) | (text[i+3] & 0x3fu); i += 4; }
			else { i += 1; }
			if (cp >= 0x10000u && pos + 4 <= max_out && ubytes + 4 <= 140) {
				uint32_t v = cp - 0x10000u;
				uint16_t hi = (uint16_t)(0xd800u + (v >> 10));
				uint16_t lo = (uint16_t)(0xdc00u + (v & 0x3ffu));
				out[pos++] = (uint8_t)(hi >> 8); out[pos++] = (uint8_t)hi;
				out[pos++] = (uint8_t)(lo >> 8); out[pos++] = (uint8_t)lo;
				ubytes += 4;
			} else {
				out[pos++] = (uint8_t)(cp >> 8);
				out[pos++] = (uint8_t)cp;
				ubytes += 2;
			}
		}
		out[udl_pos] = (uint8_t)ubytes;
	} else {
		uint32_t sep = tlen > 160 ? 160u : (uint32_t)tlen;
		uint32_t packed = (sep * 7u + 7u) / 8u;
		out[pos++] = 0x00; /* GSM 7-bit */
		out[pos++] = 0xaa; /* VP: 4 days */
		out[pos++] = (uint8_t)sep;
		if (pos + packed > max_out) return 0;
		memset(out + pos, 0, packed);
		for (uint32_t i = 0; i < sep; i++) {
			uint32_t bit = i * 7u;
			uint32_t bidx = bit >> 3;
			uint32_t sh = bit & 7u;
			uint8_t c = (uint8_t)text[i] & 0x7fu;
			out[pos + bidx] |= (uint8_t)(c << sh);
			if (sh > 1 && bidx + 1 < packed) {
				out[pos + bidx + 1] |= (uint8_t)(c >> (8u - sh));
			}
		}
		pos += packed;
	}
	return pos;
}

static void
cc_wms_record_entry(uint32_t id, uint32_t storage, uint32_t status, const char *sender, const char *ts, const char *text)
{
	if (sms_state.count >= LMI_SMS_MAX) {
		memmove(&sms_state.entries[1], &sms_state.entries[0],
		    sizeof(sms_state.entries[0]) * (LMI_SMS_MAX - 1));
		sms_state.count = LMI_SMS_MAX;
	} else {
		if (sms_state.count > 0) {
			memmove(&sms_state.entries[1], &sms_state.entries[0],
			    sizeof(sms_state.entries[0]) * sms_state.count);
		}
		sms_state.count++;
	}
	struct lmi_sms_entry *e = &sms_state.entries[0];
	memset(e, 0, sizeof(*e));
	e->id = id;
	e->storage = storage;
	e->status = status;
	strlcpy(e->sender, sender, sizeof(e->sender));
	strlcpy(e->timestamp, ts, sizeof(e->timestamp));
	strlcpy(e->text, text, sizeof(e->text));
	e->text_len = (uint32_t)strlen(e->text);
	if (status == 0) {
		sms_state.unread_count++;
		sms_state.total_received++;
		cell_state.sms_pending = sms_state.unread_count;
	}
	sms_state.seq++;
	say("mdm: cc: SMS %s from/to=\"%s\" ts=\"%s\" len=%u\n",
	    status == 2 ? "MO" : "MT", e->sender, e->timestamp, e->text_len);
}

static bool
cc_wms_send_large(uint16_t msg, const uint8_t *tlvs, uint32_t tlv_len)
{
	uint8_t req[256], frame[QRTR_V1_HEADER + 256];
	uint16_t txn;
	uint32_t at;
	size_t flen;

	if (cc_wms.txn == 0 || ++cc_wms.txn == 0) cc_wms.txn = 1;
	txn = cc_wms.txn;
	at = cc_qmi_open(req, txn, msg);
	if (tlv_len != 0) {
		if (at + tlv_len > sizeof(req)) return false;
		memcpy(req + at, tlvs, tlv_len);
		at += tlv_len;
	}
	cc_qmi_seal(req, at);
	flen = qrtr_make(frame, sizeof(frame), QRTR_TYPE_DATA, QRTR_OUR_NODE, CC_WMS_PORT,
	    cc_wms.node, cc_wms.port, req, at, false);
	return flen != 0 && ipcr_send(frame, flen) == 0;
}

static void
cc_wms_handle_pdu(const uint8_t *pdu, uint32_t plen, uint32_t id, uint32_t storage, bool has_smsc)
{
	char sender[32], ts[24], text[160];
	sms_decode_deliver_pdu(pdu, plen, has_smsc, sender, sizeof(sender), ts, sizeof(ts), text, sizeof(text));
	cc_wms_record_entry(id, storage, 0, sender, ts, text);
}

static uint8_t cc_wms_nw_reg;

static bool
cc_wms_packet(const struct qrtr_packet *p)
{
	uint8_t qtype;
	uint16_t msg_id;
	uint32_t sz = 0;
	unsigned res = ~0u, qerr = ~0u;

	if (p->dst_port != CC_WMS_PORT || p->size < 7) {
		return false;
	}
	qtype = p->payload[0] & 0x06;
	msg_id = (uint16_t)(p->payload[3] | ((uint16_t)p->payload[4] << 8));
	if (qtype == 0x02) {
		cc_qmi_outcome(p->payload, p->size, &res, &qerr);
	}
	if (msg_id == 0x0001 && qtype == 0x02) {
		sms_state.wms_ready = (res == 0) ? 1 : 0;
		say("mdm: cc: WMS event report reg res=%u err=%u\n", res, qerr);
	} else if (msg_id == 0x0030 && qtype == 0x02) {
		const uint8_t *pr = res == 0 ? cc_qmi_rsp_tlv(p->payload, p->size, 0x01, &sz) : NULL;
		say("mdm: cc: WMS msg_proto res=%u err=%u proto=%d\n", res, qerr, (pr && sz >= 1) ? pr[0] : -1);
	} else if ((msg_id == 0x004a && qtype == 0x02) || (msg_id == 0x004b && qtype == 0x04)) {
		const uint8_t *st = cc_qmi_rsp_tlv(p->payload, p->size, 0x10, &sz);
		if (st != NULL && sz >= 1) {
			cc_wms_nw_reg = st[0];
		}
		say("mdm: cc: WMS transport nw_reg=%d (res=%u err=%u)\n",
		    (st && sz >= 1) ? st[0] : -1, res, qerr);
	} else if (msg_id == 0x0046 && qtype == 0x04) {
		const uint8_t *ad = cc_qmi_rsp_tlv(p->payload, p->size, 0x01, &sz);
		char dbuf[32] = "";
		if (ad != NULL && sz >= 4) {
			uint8_t n = ad[3];
			if (4u + n <= sz) {
				size_t cp = n < sizeof(dbuf) - 1 ? n : sizeof(dbuf) - 1;
				memcpy(dbuf, ad + 4, cp);
				dbuf[cp] = 0;
			}
		}
		say("mdm: cc: WMS SMSC=\"%s\" (%u B)\n", dbuf, sz);
	} else if (msg_id == 0x0047 && qtype == 0x02) {
		say("mdm: cc: WMS ind_reg res=%u err=%u\n", res, qerr);
	} else if (msg_id == 0x0032 && qtype == 0x02) {
		say("mdm: cc: WMS set_routes res=%u err=%u\n", res, qerr);
	} else if (msg_id == 0x0033 && qtype == 0x02) {
		char hx[96];
		int ha = 0;
		for (uint32_t k = 7; k < p->size && ha < 88; k++) {
			ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, " %02x", p->payload[k]);
		}
		say("mdm: cc: WMS get_routes res=%u err=%u:%s\n", res, qerr, hx);
	} else if (msg_id == 0x0020 && qtype == 0x02) {
		const uint8_t *mref = cc_qmi_rsp_tlv(p->payload, p->size, 0x01, &sz);
		const uint8_t *gw = cc_qmi_rsp_tlv(p->payload, p->size, 0x12, &sz);
		uint32_t gwsz = sz;
		const uint8_t *ft = cc_qmi_rsp_tlv(p->payload, p->size, 0x13, &sz);
		uint32_t ftsz = sz;
		const uint8_t *cd = cc_qmi_rsp_tlv(p->payload, p->size, 0x10, &sz);
		sms_state.last_send_res = res;
		sms_state.last_send_ref = (mref != NULL && sz >= 2) ? (uint32_t)(mref[0] | ((uint32_t)mref[1] << 8)) : 0;
		sms_state.seq++;
		say("mdm: cc: WMS send rsp res=%u err=%u ref=%u rp=%d tp=%d fail=%d cdma=%d\n",
		    res, qerr, sms_state.last_send_ref,
		    (gw && gwsz >= 2) ? (int)(gw[0] | ((uint16_t)gw[1] << 8)) : -1,
		    (gw && gwsz >= 3) ? (int)gw[2] : -1,
		    (ft && ftsz >= 1) ? (int)ft[0] : -1,
		    (cd && sz >= 2) ? (int)(cd[0] | ((uint16_t)cd[1] << 8)) : -1);
	} else if (msg_id == 0x0001 && qtype == 0x04) {
		uint32_t sz10 = 0, sz11 = 0, sz16 = 0;
		const uint8_t *t10 = cc_qmi_rsp_tlv(p->payload, p->size, 0x10, &sz10);
		const uint8_t *t11 = cc_qmi_rsp_tlv(p->payload, p->size, 0x11, &sz11);
		const uint8_t *t16 = cc_qmi_rsp_tlv(p->payload, p->size, 0x16, &sz16);
		bool on_ims = (t16 != NULL && sz16 >= 1 && t16[0] != 0);
		char hx[192];
		int ha = 0;
		for (uint32_t k = 7; k < p->size && ha < (int)sizeof(hx) - 4; k++) {
			ha += snprintf(hx + ha, sizeof(hx) - (size_t)ha, " %02x", p->payload[k]);
		}
		say("mdm: cc: WMS 0x0001 ind (%u B):%s\n", p->size > 7 ? p->size - 7 : 0, hx);
		if (t11 != NULL && sz11 >= 8) {
			uint8_t ack_ind = t11[0];
			uint32_t tid = qrtr_le32(t11 + 1);
			uint8_t fmt = t11[5];
			uint16_t rlen = (uint16_t)(t11[6] | ((uint16_t)t11[7] << 8));
			say("mdm: cc: WMS mt route ack_ind=%u tid=%u fmt=%u rlen=%u ims=%d\n",
			    ack_ind, tid, fmt, rlen, on_ims ? 1 : 0);
			if (8u + rlen <= sz11) {
				cc_wms_handle_pdu(t11 + 8, rlen, sms_state.total_received + 1u, 1, !on_ims);
			}
			if (ack_ind == 0) { /* QMI_WMS_ACK_INDICATOR_SEND */
				uint8_t ack[13] = {
					0x01, 0x06, 0x00, t11[1], t11[2], t11[3], t11[4],
					(uint8_t)(fmt == 0 ? 0x00 : 0x01), 0x01,
					0x12, 0x01, 0x00, 0x01
				};
				uint32_t alen = on_ims ? 13u : 9u;
				(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x0037, ack, alen);
			}
		} else if (t10 != NULL && sz10 >= 5) {
			uint8_t rd[16] = {
				0x01, 0x05, 0x00, t10[0], t10[1], t10[2], t10[3], t10[4],
				0x10, 0x01, 0x00, 0x01,
				0x11, 0x01, 0x00, 0x01
			};
			cc_wms.last_storage = t10[0];
			say("mdm: cc: WMS mt stored storage=%u idx=%u ims=%d\n",
			    t10[0], qrtr_le32(t10 + 1), on_ims ? 1 : 0);
			(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x0022,
			    rd, on_ims ? 16u : 12u);
		}
	} else if (msg_id == 0x0037 && qtype == 0x02) {
		say("mdm: cc: WMS send_ack res=%u err=%u\n", res, qerr);
	} else if (msg_id == 0x0031 && qtype == 0x02) {
		if (res != 0) {
			say("mdm: cc: WMS list storage=%u res=%u err=%u\n", cc_wms.last_storage, res, qerr);
		}
		const uint8_t *lst = res == 0 ? cc_qmi_rsp_tlv(p->payload, p->size, 0x01, &sz) : NULL;
		if (lst != NULL && sz >= 4) {
			uint32_t cnt = qrtr_le32(lst);
			say("mdm: cc: WMS list storage=%u cnt=%u\n", cc_wms.last_storage, cnt);
			for (uint32_t i = 0, taken = 0; i < cnt && 4u + (i + 1) * 5u <= sz && taken < LMI_SMS_MAX; i++) {
				const uint8_t *it = lst + 4u + i * 5u;
				if (it[4] == 1) { /* 1 = MT_NOT_READ */
					uint8_t rd[12] = { 0x01, 0x05, 0x00, cc_wms.last_storage, it[0], it[1], it[2], it[3], 0x10, 0x01, 0x00, 0x01 };
					(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x0022, rd, sizeof(rd));
					taken++;
				}
			}
		}
		if (cc_wms.last_storage == 1) {
			uint8_t lst_uim[8] = { 0x01, 0x01, 0x00, 0x00, 0x11, 0x01, 0x00, 0x01 };
			cc_wms.last_storage = 0;
			(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x0031, lst_uim, sizeof(lst_uim));
		}
	} else if (msg_id == 0x0022 && qtype == 0x02 && res == 0) {
		const uint8_t *raw = cc_qmi_rsp_tlv(p->payload, p->size, 0x01, &sz);
		if (raw != NULL && sz >= 4) {
			uint16_t rlen = (uint16_t)(raw[2] | ((uint16_t)raw[3] << 8));
			if (4u + rlen <= sz) {
				cc_wms_handle_pdu(raw + 4, rlen, sms_state.total_received + 1, cc_wms.last_storage, true);
			}
		}
	} else if (msg_id == 0x001e && qtype == 0x02) {
		cc_dump_supported_msgs("WMS", p->payload, p->size, res, qerr);
	} else if (msg_id != 0x0031 && msg_id != 0x0022 && msg_id != 0x0001 && msg_id != 0x0037 && msg_id != 0x0044) {
		say("mdm: cc: WMS unhandled msg=%#x type=%#x res=%u err=%u\n", msg_id, qtype, res, qerr);
	}
	return true;
}

static void
cc_wms_exec_cmd(const char *cmd, uint64_t now)
{
	if (strcmp(cmd, "clear") == 0) {
		sms_state.unread_count = 0;
		for (uint32_t i = 0; i < sms_state.count && i < LMI_SMS_MAX; i++) {
			if (sms_state.entries[i].status == 0) sms_state.entries[i].status = 1;
		}
		cell_state.sms_pending = 0;
		sms_state.seq++;
	} else if (strcmp(cmd, "refresh") == 0) {
		cc_wms.next_poll_ms = now;
	} else if (strncmp(cmd, "send:", 5) == 0 || strncmp(cmd, "send_ims:", 9) == 0) {
		bool force_ims = (strncmp(cmd, "send_ims:", 9) == 0);
		const char *num = cmd + (force_ims ? 9 : 5);
		const char *colon = strchr(num, ':');
		char numbuf[32];
		size_t nlen;
		uint8_t tlvs[224];
		uint32_t plen, tlen;
		bool use_ims = force_ims || voice_state.ims_registered == 1 || cc_wms_nw_reg == 4;

		if (colon == NULL || colon == num || colon[1] == 0) return;
		nlen = (size_t)(colon - num);
		if (nlen >= sizeof(numbuf)) nlen = sizeof(numbuf) - 1;
		memcpy(numbuf, num, nlen);
		numbuf[nlen] = 0;
		if (++cc_wms.mr == 0) cc_wms.mr = 1;
		plen = sms_encode_submit_pdu(numbuf, colon + 1, cc_wms.mr, tlvs + 6, sizeof(tlvs) - 10);
		if (plen == 0) return;
		tlvs[0] = 0x01;
		tlvs[1] = (uint8_t)((plen + 3u) & 0xffu);
		tlvs[2] = (uint8_t)((plen + 3u) >> 8);
		tlvs[3] = 0x06; /* GW 3GPP */
		tlvs[4] = (uint8_t)(plen & 0xffu);
		tlvs[5] = (uint8_t)(plen >> 8);
		tlen = 6u + plen;
		if (use_ims) {
			tlvs[tlen++] = 0x13;
			tlvs[tlen++] = 0x01;
			tlvs[tlen++] = 0x00;
			tlvs[tlen++] = 0x01;
		}
		sms_state.last_send_res = 0xffffffffu;
		bool wms_ok = cc_wms_send_large(0x0020, tlvs, tlen);
		say("mdm: cc: WMS raw_send sent (plen=%u mr=%u ims=%d txn=%u ok=%d)\n",
		    plen, cc_wms.mr, use_ims ? 1 : 0, cc_wms.txn, wms_ok ? 1 : 0);
		cc_wms_record_entry(cc_wms.mr, 2, 2, numbuf, "sent", colon + 1);
	}
}

static void
cc_wms_tick(uint64_t now)
{
	if (!cc_ctl_services_ready(now) || !cc_find_service(0x05u, &cc_wms.node, &cc_wms.port)) {
		return;
	}
	if (!cc_wms.reg_sent) {
		static const uint8_t ev[] = { 0x10, 0x01, 0x00, 0x01 };
		cc_wms.reg_sent = true;
		sms_state.wms_ready = 1;
		sms_state.seq++;
		(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x0001, ev, sizeof(ev));
		cc_wms.next_poll_ms = now + 1500;
	}
	if (!cc_wms.routes_sent) {
		static const uint8_t ind_nw[] = { 0x11, 0x01, 0x00, 0x01 };
		cc_wms.routes_sent = true;
		(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x001e, NULL, 0);
		(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x0030, NULL, 0);
		(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x0033, NULL, 0);
		(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x0047, ind_nw, sizeof(ind_nw));
		(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x004a, NULL, 0);
	}
	if (__atomic_load_n(&sms_cmd_pending, __ATOMIC_ACQUIRE) != 0) {
		char cmd[224];
		memcpy(cmd, sms_cmd_buf, sizeof(cmd));
		cmd[sizeof(cmd) - 1] = 0;
		__atomic_store_n(&sms_cmd_pending, 0, __ATOMIC_RELEASE);
		cc_wms_exec_cmd(cmd, now);
	}
	if ((!cc_wms.listed_init && cell_state.sim_ready == 1 && now >= cc_wms.next_poll_ms) || now >= cc_wms.next_poll_ms) {
		uint8_t lst[8] = { 0x01, 0x01, 0x00, 0x01, 0x11, 0x01, 0x00, 0x01 };
		cc_wms.listed_init = true;
		cc_wms.last_storage = 1;
		(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x0031, lst, sizeof(lst));
		if (cc_wms_nw_reg != 4) {
			(void)cc_qmi_send_port(CC_WMS_PORT, cc_wms.node, cc_wms.port, &cc_wms.txn, 0x004a, NULL, 0);
		}
		cc_wms.next_poll_ms = now + 30000;
	}
}

static void
cc_bb_send(uint32_t local_port, uint32_t node, uint32_t port, const void *message, uint32_t length)
{
	static uint8_t frame[QRTR_V1_HEADER + IPCR_PACKET_MAX + 8];
	uint32_t sp = local_port == 0xfffe ? QRTR_PORT_CTRL : local_port;
	uint32_t dn = node == 0xffff ? QRTR_NODE_BCAST : node;
	uint32_t dp = port == 0xfffe ? QRTR_PORT_CTRL : port;

	if (length > IPCR_PACKET_MAX - 64) {
		say("mdm: cc: tx port %#x dropped (%u bytes)\n", local_port, length);
		return;
	}
	size_t n = qrtr_make(frame, sizeof(frame), QRTR_TYPE_DATA, QRTR_OUR_NODE, sp, dn, dp, message, length, false);

	if (n == 0 || ipcr_send(frame, n) != 0) {
		say("mdm: cc: tx port %#x send failed\n", local_port);
	}
}

static void
cc_bb_release(uint32_t local_port)
{
	uint8_t frame[QRTR_V1_HEADER + QRTR_CONTROL_SIZE];
	const uint32_t del[5] = { QRTR_TYPE_DEL_CLIENT, QRTR_OUR_NODE, local_port, 0, 0 };

	(void)ipcr_send(frame, qrtr_make(frame, sizeof(frame), QRTR_TYPE_DEL_CLIENT, QRTR_OUR_NODE, local_port,
	    QRTR_NODE_BCAST, QRTR_PORT_CTRL, del, sizeof(del), false));
}

static bool
step_cc(void)
{
	static uint8_t ans[1024], hello[64], lookup[64];
	uint32_t uim_node = 0, uim_port = 0, dms_node = 0, dms_port = 0, wda_node = 0, wda_port = 0, tmp_n, tmp_p;
	bool dms_early_done = false, announced = false;
	unsigned data_retries = 0;
	uint64_t data_retry_ms = 0;
	int err;

	memset(&ipcr, 0, sizeof(ipcr));
	memset(&efsq, 0, sizeof(efsq));
	memset(&cc_wait, 0, sizeof(cc_wait));
	memset(&cc_uim_state, 0, sizeof(cc_uim_state));
	cc_uim_state.primary_gw = UIM_NO_SESSION;
	cc_uim_state.secondary_gw = UIM_NO_SESSION;
	server_count = 0;
	mdm_modem_node = 2;
	mdm_hello_heard = false;
	bridge_on = false;
	bridge_told = false;
	bridge_gate_said = false;
	bridge_said = 0;
	bridge_in = 0;
	bridge_out = 0;
	mcfg_dig_done = false;
	cc_dms_warmed = false;
	cc_uim_dig_switched = false;
	__atomic_store_n(&iphw_open, false, __ATOMIC_RELEASE);
	cc_live_since_ms = 0;
	cc_wds_reset(true);
	cc_voice_reset();
	cc_wms_reset();
	lmi_cell_rings_reset();
	iphw_tx_open = false;
	iphw_rx_open = false;
	iphw_rx_partial = 0;
	iphw_rx_skip = false;
	memset(&mdm_diag_st, 0, sizeof(mdm_diag_st));
	sat_hello = false;
	sat_said = 0;
	sat_in_head = 0;
	sat_in_tail = 0;
	{
		uint32_t want_voice = 0, want_sat = 0, want_bridge = 0, want_diag = 0;

		sat_on = PE_parse_boot_argn("voice_audio", &want_voice, sizeof(want_voice)) && want_voice != 0;
		if (PE_parse_boot_argn("voice_sat", &want_sat, sizeof(want_sat))) {
			sat_on = want_sat != 0;
		}
		if (PE_parse_boot_argn("voice_bridge", &want_bridge, sizeof(want_bridge))) {
			bridge_on = want_bridge != 0;
		}
		mdm_diag_st.wanted = PE_parse_boot_argn("mdm_diag", &want_diag, sizeof(want_diag)) && want_diag != 0;
	}

	err = lmi_mhi_open(&mhi, IPCR_TO_DEVICE, LMI_MHI_TO_DEVICE, IPCR_EVENT_RING, IPCR_ELEMENTS, IPCR_SLOT, NULL, NULL);
	if (err == 0) {
		err = lmi_mhi_open(&mhi, IPCR_FROM_DEVICE, LMI_MHI_FROM_DEVICE, IPCR_EVENT_RING, IPCR_ELEMENTS, IPCR_SLOT,
		    ipcr_received, NULL);
	}
	if (err != 0) {
		say("mdm: cc: IPCR open failed (%d)\n", err);
		return false;
	}
	(void)lmi_mhi_open(&mhi, EFS_TO_DEVICE, LMI_MHI_TO_DEVICE, EFS_EVENT_RING, EFS_ELEMENTS, EFS_SLOT, NULL, NULL);
	efs.open = lmi_mhi_open(&mhi, EFS_FROM_DEVICE, LMI_MHI_FROM_DEVICE, EFS_EVENT_RING, EFS_ELEMENTS, EFS_SLOT,
	    efs_received, NULL) == 0;
	if (mdm_diag_st.wanted) {
		int de = lmi_mhi_open(&mhi, MDM_DIAG_TO_DEV, LMI_MHI_TO_DEVICE, 1, 16, MDM_DIAG_SLOT, NULL, NULL);
		if (de == 0) {
			de = lmi_mhi_open(&mhi, MDM_DIAG_FROM_DEV, LMI_MHI_FROM_DEVICE, 1, 32, MDM_DIAG_SLOT,
			    mdm_diag_received, NULL);
		}
		mdm_diag_st.open = de == 0;
		say("mdm: cc: diag: channels 4/5 %s (%d)\n", mdm_diag_st.open ? "open" : "DID NOT OPEN", de);
	}

	/* Hello + wildcard lookup + early announcement */
	for (unsigned r = 0; r < 12 && !mdm_quiescing && !mhi.poisoned && !cc_find_service(0x0bu, &uim_node, &uim_port); r++) {
		unsigned quiet = 0, heard = 0;
		size_t hlen = qrtr_make_control(hello, sizeof(hello), QRTR_TYPE_HELLO, QRTR_OUR_NODE,
		    r == 0 ? QRTR_NODE_BCAST : mdm_modem_node, NULL);

		if (ipcr_send(hello, hlen) != 0) {
			break;
		}
		if (r == 0) {
			const uint32_t lwords[4] = { 0, 0, 0, 0 };
			size_t llen = qrtr_make_control(lookup, sizeof(lookup), QRTR_TYPE_NEW_LOOKUP, QRTR_OUR_NODE,
			    QRTR_NODE_BCAST, lwords);

			(void)ipcr_send(lookup, llen);
		}
		while (quiet < 2 && heard < 240 && !mdm_quiescing && !mhi.poisoned) {
			unsigned n = 0;
			int derr = cc_service_drain(&n);

			if (derr != 0) {
				break;
			}
			if (n == 0) {
				uint32_t wait_ms = (r == 0 && heard == 0) ? 3000u : 1200u;
				uint64_t deadline = since_reset_ms() + wait_ms;

				while (n == 0 && !mdm_quiescing && !mhi.poisoned) {
					derr = cc_service_drain(&n);
					if (derr != 0 || n != 0 || since_reset_ms() >= deadline) {
						break;
					}
					delay(1000);
				}
				if (derr != 0) {
					break;
				}
				if (n == 0) {
					quiet++;
					continue;
				}
			}
			quiet = 0;
			heard += n;
			if (!announced && mdm_hello_heard) {
				(void)tftp_announce();
				announced = true;
			}
			if (!dms_early_done && cc_find_service(0x02u, &dms_node, &dms_port)) {
				dms_early_done = true;
				say("mdm: cc: early DMS contact at %u:%u (round %u)\n", dms_node, dms_port, r);
				cc_dms_early(dms_node, dms_port, ans, sizeof(ans));
			}
		}
		if (!announced) {
			(void)tftp_announce();
			announced = true;
		}
		(void)cc_find_service(0x02u, &dms_node, &dms_port);
		(void)cc_find_service(0x0bu, &uim_node, &uim_port);
		say("mdm: cc: round %u: %u msgs, %u svcs, dms=%u uim=%u\n", r, heard, server_count, dms_port, uim_port);
		if (dms_early_done) {
			(void)cc_qrtr_pump(800);
		}
	}

	/* Wait for mbn_sw.dig TFTP window, switch UIM at dig, and move DMS ONLINE */
	if (cc_find_service(0x02u, &dms_node, &dms_port)) {
		uint8_t get_mode[7] = { 0x00, 0x50, 0x00, 0x2d, 0x00, 0x00, 0x00 };
		unsigned mode = ~0u;
		uint32_t got = cc_qmi_call(CC_QMI_PORT, dms_node, dms_port, get_mode, sizeof(get_mode), "DMS pre-card mode",
		    ans, sizeof(ans));
		bool online;

		if (got != 0) {
			mode = cc_dms_mode(ans, got);
		}
		online = (mode == 0);
		if (!online && !cc_dms_warmed) {
			cc_dms_warmed = true;
			mode = cc_dms_warmup(dms_node, dms_port, ans, sizeof(ans));
			online = (mode == 0);
		}
		(void)cc_find_service(0x0bu, &uim_node, &uim_port);
		for (unsigned slice = 0; slice < 80; slice++) {
			if (mcfg_dig_done) {
				if (uim_port != 0) {
					bool desc = cc_uim_ask_status(uim_node, uim_port, 0x70, 1, ans, sizeof(ans));

					if (desc && cc_uim_state.primary_gw == UIM_NO_SESSION && cc_uim_state.logical_aid_len == 0 &&
					    cc_uim_state.ready_slot > 1 && cc_uim_switch_slot(uim_node, uim_port, 0x71,
					    cc_uim_state.ready_slot, ans, sizeof(ans))) {
						cc_uim_dig_switched = true;
						for (unsigned p = 0; p < 8; p++) {
							(void)cc_qrtr_pump(700);
							(void)cc_uim_ask_status(uim_node, uim_port, 0x72 + p, 1, ans, sizeof(ans));
							if (cc_uim_state.card_present == 0 && cc_uim_state.logical_aid_len == 0) {
								break;
							}
						}
					} else {
						(void)cc_uim_ask_status(uim_node, uim_port, 0x72, 1, ans, sizeof(ans));
					}
				}
				if (!online) {
					uint8_t set_on[11] = { 0x00, 0x58, 0x00, 0x2e, 0x00, 0x04, 0x00, 0x01, 0x01, 0x00, 0x00 };

					(void)cc_qmi_call(CC_QMI_PORT, dms_node, dms_port, set_on, sizeof(set_on),
					    "DMS ONLINE at dig", ans, sizeof(ans));
					online = cc_dms_online(dms_node, dms_port, 0x59, ans, sizeof(ans));
				}
				break;
			}
			(void)cc_qrtr_pump(250);
		}
	}

	/* Ensure UIM logical slot 1 & primary GW provisioning before handing off to CommCenter */
	if (cc_find_service(0x0bu, &uim_node, &uim_port)) {
		bool desc = cc_uim_ask_status(uim_node, uim_port, 0x40, 3, ans, sizeof(ans));

		if (desc) {
			if (cc_uim_state.primary_gw == UIM_NO_SESSION && cc_uim_state.logical_aid_len == 0 &&
			    cc_uim_state.ready_slot > 1 && !cc_uim_dig_switched) {
				if (cc_uim_switch_slot(uim_node, uim_port, 0x43, cc_uim_state.ready_slot, ans, sizeof(ans)) &&
				    cc_uim_switch_allowed()) {
					desc = cc_uim_wait_ready(uim_node, uim_port, 0x44, 6, ans, sizeof(ans));
				}
			} else if (cc_uim_state.logical_aid_len == 0 && cc_uim_dig_switched) {
				desc = cc_uim_wait_ready(uim_node, uim_port, 0x45, 6, ans, sizeof(ans));
			}
			if (desc && cc_uim_state.primary_gw == UIM_NO_SESSION && cc_uim_state.logical_aid_len != 0) {
				if (cc_uim_provision(uim_node, uim_port, 0x4b, ans, sizeof(ans))) {
					(void)cc_qrtr_pump(2000);
					(void)cc_uim_ask_status(uim_node, uim_port, 0x4c, 2, ans, sizeof(ans));
				}
			}
		}
	}

	/* Wait briefly for NAS (0x03), WDS (0x01), WDA (0x1a) */
	for (unsigned w = 0; w < 20 && !mdm_quiescing && !mhi.poisoned && (!cc_find_service(0x03u, &tmp_n, &tmp_p) ||
	    !cc_find_service(0x01u, &tmp_n, &tmp_p) || !cc_find_service(0x1au, &tmp_n, &tmp_p)); w++) {
		(void)cc_qrtr_pump(500);
	}
	if (mdm_quiescing || mhi.poisoned) {
		if (mhi.poisoned) {
			mdm_link_diag("cc: warmup MHI fault");
		}
		sat_modem_gone();
		__atomic_store_n(&mdm_link_state, 2, __ATOMIC_RELEASE);
		umi_bb_modem_lost();
		return false;
	}
	/*
	 * (2026-12-08) The data path is opt-in (mdm_data=1). Opening IP_HW0's channel killed the link in
	 * the measurement with the SIM in: "MHI: channel open 0x64" and then every register read all ones
	 * ("SYSTEM ERROR"), so the modem was lost and with it the registration the status bar wants. Nothing
	 * else needs it -- NAS, UIM and DMS all answer without the data session -- so it waits until it is
	 * asked for, and a run that only wants the cellular state never touches it.
	 */
	{
		uint32_t want_data = 0, want_ims = 1;

		mdm_data_on = PE_parse_boot_argn("mdm_data", &want_data, sizeof(want_data)) && want_data != 0;
		if (PE_parse_boot_argn("mdm_ims", &want_ims, sizeof(want_ims))) {
			mdm_ims_on = mdm_data_on && want_ims != 0;
		} else {
			mdm_ims_on = mdm_data_on;
		}
		if (!mdm_data_on) {
			say("mdm: cc: IP_HW0 left alone (mdm_data=1 opens it; opening it lost the link on 12-08)\n");
		}
	}
	if (mdm_data_on) {
		data_retries = 0;
		data_retry_ms = since_reset_ms() + 3000;
		say("mdm: cc: IP_HW0 scheduled 3000 ms after bridge live\n");
	}
	cc_dsd_settings_client(ans, sizeof(ans));
	cc_dsd_arm(ans, sizeof(ans));
	cc_ssctl_notify_adsp(ans, sizeof(ans));
	if (mdm_diag_st.open) {
		static const uint8_t ver_cmd[1] = { 0x1cu };
		static const uint8_t masks_cmd[8] = { 0x7du, 0x05u, 0x00u, 0x00u, 0xffu, 0xffu, 0xffu, 0xffu };
		static const uint32_t valid_mask[] = { 0x73u, 2u, 1u, 0u };
		static const uint32_t current_mask[] = { 0x73u, 4u, 1u, 0u };
		uint32_t sip_query = 0;
		if (PE_parse_boot_argn("sip_log_query", &sip_query, sizeof(sip_query)) && sip_query != 0) {
			mdm_diag_st.sip_capture = sip_query == 2u;
			int valid_rc = mdm_diag_send((const uint8_t *)valid_mask, sizeof(valid_mask));
			int current_rc = mdm_diag_send((const uint8_t *)current_mask, sizeof(current_mask));
			say("mdm: diag: SIP item 156e query sent: valid=%d enabled=%d\n", valid_rc, current_rc);
		}
		int r1 = mdm_diag_send(ver_cmd, sizeof(ver_cmd));
		int r2 = mdm_diag_send(masks_cmd, sizeof(masks_cmd));
		mdm_diag_st.enabled = (r2 == 0);
		say("mdm: cc: diag: armed (ver=%d masks=%d)\n", r1, r2);
	}

	/*
	 * (2026-12-10) AUDIO_VOICE_0 (channel 80) is the modem's own voice channel: apollo's port says the DSP
	 * drives it ("hold the modem's device wake through its AUDIO_VOICE_0 channel"), and op8pro's comment
	 * says the same ("the DSP drives it, not us"). Here the DSP never asked for it -- its requests are
	 * 50, 51 and nothing else -- so this opens it from our side instead, as an experiment: voice_ch80=1.
	 * Nothing else changes with it off.
	 */
	{
		uint32_t want80 = 0;

		if (PE_parse_boot_argn("voice_ch80", &want80, sizeof(want80)) && want80 != 0) {
			int e80 = lmi_mhi_open(&mhi, 80u, LMI_MHI_FROM_DEVICE, SAT_EVENT_RING, 32u, 0x1000u,
			    NULL, NULL);

			say("mdm: voice: channel 80 (AUDIO_VOICE_0) opened by us: %d\n", e80);
		}
	}
	mdm_irq_on = mdm_irq_attach();
	__atomic_store_n(&mdm_link_state, 1, __ATOMIC_RELEASE);
	hakios_voice_register_mdm_mapper(mdm_map_voice_mailbox);
	hakios_voice_mdm_up(true);
	umi_bb_modem_ready();
	(void)cc_find_service(0x02u, &dms_node, &dms_port);
	(void)cc_find_service(0x0bu, &uim_node, &uim_port);
	(void)cc_find_service(0x1au, &wda_node, &wda_port);
	say("mdm: cc: CommCenter bridge live (%u services, dms=%u uim=%u wda=%u dig=%u sim=%u gw=%#x, IP_HW0 %s)\n",
	    server_count, dms_port, uim_port, wda_port, mcfg_dig_done ? 1u : 0u, cc_uim_state.card_present,
	    cc_uim_state.primary_gw, iphw_open ? "up" : "deferred");
	{
		uint32_t asvcs = 0, ah = 0, arx = 0, atx = 0;
		hakios_adsp_bridge_stats(&asvcs, &ah, &arx, &atx);
		say("mdm: bridge: live told=%u br=%u/%u adsp_svcs=%u h=%u rx=%u tx=%u ready=%u\n",
		    bridge_told ? 1u : 0u, bridge_in, bridge_out, asvcs, ah, arx, atx,
		    hakios_adsp_qrtr_ready() ? 1u : 0u);
		/*
		 * (2026-12-10) Which services those are, from the summary that survives the log's ring: the
		 * count alone said "eight" while nothing in the log said which eight, because the DSP's
		 * announcements happen early and a run long enough to place a call pushes them out.
		 */
		{
			extern void hakios_adsp_qrtr_dump(void);

			hakios_adsp_qrtr_dump();
		}
		say("mdm: sat summary: polls=%u opened=%u hellos=%u received=%u ctx=%u start=%u stop=%u "
		    "completions=%u failed=%u sat_on=%u\n", sat_hist.polls, sat_hist.opened, sat_hist.hellos,
		    sat_hist.received, sat_hist.ctx_tres, sat_hist.start_tres, sat_hist.cmd_tres, sat_hist.completions,
		    sat_hist.failed, sat_on ? 1u : 0u);
	}
	for (unsigned bi = 0; bi < server_count; bi += 8) {
		char sb[192];
		int sa = 0;
		for (unsigned bj = bi; bj < server_count && bj < bi + 8 && sa < (int)sizeof(sb) - 24; bj++) {
			sa += snprintf(sb + sa, sizeof(sb) - (size_t)sa, " %#x@%u(%u:%u)",
			    servers[bj].service, servers[bj].instance, servers[bj].node, servers[bj].port);
		}
		say("mdm: cc: svcs[%u..]:%s\n", bi, sb);
	}

	/*
	 * NAS's registration is what the status bar shows, and it arrives after the SIM's session is
	 * provisioned -- seconds after the bridge is live, not before. So it is asked for here, once, and
	 * the answer goes into kern.hakios.cell_state for hk_telephony to read.
	 */
	uint64_t quiet_ms = since_reset_ms(), report_ms = quiet_ms + 30000, nas_poll_ms = quiet_ms + 2000;
	if (cc_find_service(0x03u, &tmp_n, &tmp_p)) {
		say("mdm: cc: NAS at %u:%u: polling serving system and signal info\n", tmp_n, tmp_p);
		cc_nas_poll(tmp_n, tmp_p);
	} else {
		say("mdm: cc: NAS not yet registered at bridge live; will poll on discovery\n");
	}
	cc_bb_active_ms = cc_live_since_ms = quiet_ms;
	mhi.event_budget = mdm_irq_on ? IPCR_QUEUE / 2 : 0;

	while (!mdm_quiescing) {
		unsigned did = 0;
		uint32_t ev_before = mhi.events;
		uint32_t ev_delta;
		bool hit_budget;

		err = cc_service_drain(&did);
		if (err != 0) {
			say("mdm: cc: MHI fault (%d); stopping link\n", err);
			mdm_link_diag("cc: MHI fault");
			break;
		}
		ev_delta = mhi.events - ev_before;
		hit_budget = mhi.event_budget != 0 && ev_delta >= mhi.event_budget;
		if (did != 0 || ev_delta != 0) {
			quiet_ms = cc_bb_active_ms = since_reset_ms();
		}
		if (mdm_data_on && !iphw_open && data_retries < 8 && since_reset_ms() >= data_retry_ms &&
		    cc_find_service(0x1au, &wda_node, &wda_port)) {
			uint32_t dl_max = 0;
			int derr = cc_data_link(wda_node, wda_port, &dl_max);

			umi_bb_link(derr == 0 ? dl_max : 0);
			if (derr == 0) {
				say("mdm: cc: IP_HW0 up on retry #%u (dl_max=%u)\n", data_retries, dl_max);
			} else {
				data_retries++;
				data_retry_ms = since_reset_ms() + 2000;
			}
		}
		while (__atomic_load_n(&iphw_open, __ATOMIC_ACQUIRE) && lmi_mhi_tx_room(&mhi, IPHW_TO_DEVICE) > 0) {
			uint8_t mux = 1;
			uint32_t n = umi_bb_data_take(&mux, iphw_tx_buf + 4, IPHW_PACKET - 4);

			if (n == 0) {
				n = lmi_cell_tx_take(&mux, iphw_tx_buf + 4, IPHW_PACKET - 4);
			}
			if (n == 0) {
				break;
			}
			iphw_tx_buf[0] = 0;
			iphw_tx_buf[1] = mux;
			iphw_tx_buf[2] = (uint8_t)(n >> 8);
			iphw_tx_buf[3] = (uint8_t)n;
			if (lmi_mhi_send(&mhi, IPHW_TO_DEVICE, iphw_tx_buf, n + 4, true, 0) != 0) {
				break;
			}
			iphw_tx_count++;
			cc_bb_active_ms = since_reset_ms();
		}
		if (umi_bb_poll(cc_bb_send, cc_bb_release) != 0) {
			cc_bb_active_ms = since_reset_ms();
		}
		if (loc.wanted || __atomic_load_n(&gnss_enable, __ATOMIC_ACQUIRE) != 0 || loc.step >= 7) {
			(void)loc_tick();
		}
		uint64_t now = since_reset_ms();
		cc_wds_tick(now);
		mdm_sip_mask_tick(now);
		cc_voice_tick(now);
		cc_wms_tick(now);
		if (now >= nas_poll_ms) {
			static unsigned nas_polls;
			uint32_t nn = 0, np = 0;

			if (cc_find_service(0x03u, &nn, &np)) {
				cc_nas_poll(nn, np);
				if (nas_polls++ < 4) {
					say("mdm: cc: NAS poll #%u at %llu ms (reg=%u dbm=%u)\n",
					    nas_polls, now, cell_state.registered, cell_state.dbm);
				}
			}
			nas_poll_ms = now + (cell_state.registered == 1 && cell_state.dbm != 0xffffffffu ? 5000 : 2000);
		}
		if (now >= report_ms) {
			say("mdm: cc: IP_HW0 tx=%llu rx=%llu drop=%llu\n",
			    (unsigned long long)iphw_tx_count, (unsigned long long)iphw_rx_count, (unsigned long long)iphw_drop_count);
			umi_bb_report((unsigned)(now / 1000));
			report_ms = now + 60000;
		}
		if (!hit_budget && did == 0 && ipcr.head == ipcr.tail && efsq.head == efsq.tail &&
		    !(__atomic_load_n(&iphw_open, __ATOMIC_ACQUIRE) && lmi_cell_tx_pending() &&
		    lmi_mhi_tx_room(&mhi, IPHW_TO_DEVICE) > 0)) {
			uint64_t sq = now - quiet_ms, sa = now - cc_bb_active_ms;
			uint32_t hold_ms = (sq < 50 || sa < 50) ? 1 : (sq < 200 || sa < 200) ? 10 :
			    (sq < 500 || sa < 500) ? 50 : mdm_irq_on ? 1000 : 100;
			uint32_t irqs_before = os_atomic_load(&mdm_irqs, relaxed);
			uint32_t wake_before = os_atomic_load(&mdm_wake_seq, relaxed);

			assert_wait_timeout((event_t)&mdm_irqs, THREAD_UNINT, hold_ms, NSEC_PER_MSEC);
			if (os_atomic_load(&mdm_irqs, relaxed) != irqs_before ||
			    os_atomic_load(&mdm_wake_seq, relaxed) != wake_before) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				(void)thread_block(THREAD_CONTINUE_NULL);
			}
		}
	}
	if (mdm_diag_st.sip_started && !mdm_diag_st.sip_done && !mhi.poisoned) {
		mdm_diag_st.sip_restore = true;
		mdm_sip_mask_tick(since_reset_ms());
	}
	__atomic_store_n(&iphw_open, false, __ATOMIC_RELEASE);
	cc_wds_reset(true);
	cc_voice_reset();
	sat_modem_gone();
	hakios_voice_mdm_up(false);
	lmi_cell_rings_reset();
	mhi.event_budget = 0;
	__atomic_store_n(&mdm_link_state, 2, __ATOMIC_RELEASE);
	umi_bb_modem_lost();
	return false;
}

static bool
step_qrtr(void)
{
	uint8_t hello[64];
	unsigned locations = 0;
	int error;

	say("mdm: 6: QRTR on the IPCR channels: our HELLO, then what the modem tells of its services\n");
	memset(&ipcr, 0, sizeof(ipcr));
	server_count = 0;
	{
		uint32_t want = 0;

		loc.wanted = PE_parse_boot_argn("mdm_loc", &want, sizeof(want)) && want != 0;
		loc.opmode_wanted = 1;                          /* low power (airplane): GNSS on, cellular radio off */
		(void)PE_parse_boot_argn("mdm_opmode", &loc.opmode_wanted, sizeof(loc.opmode_wanted));
		{
			uint32_t time_arg = 0;

			/*
			 * (2026-11-14, the owner: "能加的辅助就都要给") every assistance ON with the session: the time (mdm_time=0
			 * leaves it out), XTRA (mdm_xtra=0), and the seed position and precise time from userland
			 * (kern.hakios.gnss_seed / gnss_time, always taken when written)
			 */
			time_arg = 1;
			(void)PE_parse_boot_argn("mdm_time", &time_arg, sizeof(time_arg));
			loc.time_wanted = loc.wanted && time_arg != 0;
			/* (kern.hakios.gnss_xtra waits for the file from userland; mdm_xtra_part=N bytes a part) */
			time_arg = 1;
			(void)PE_parse_boot_argn("mdm_xtra", &time_arg, sizeof(time_arg));
			if (loc.wanted && time_arg != 0) {
				xtra.part_size = XTRA_PART_MAX;
				(void)PE_parse_boot_argn("mdm_xtra_part", &xtra.part_size, sizeof(xtra.part_size));
				time_arg = 0;
				if (PE_parse_boot_argn("mdm_xtra_msg", &time_arg, sizeof(time_arg)) &&
				    (time_arg == LOC_INJECT_PREDICTED || time_arg == LOC_INJECT_XTRA_DATA)) {
					xtra.msg = (uint16_t)time_arg;
					xtra.msg_forced = true;
				}
				__atomic_store_n(&xtra.state, 1, __ATOMIC_RELEASE);
			}
		}
		say("mdm: 7: loc: %s\n", loc.wanted ? "a GNSS session once LOC is there (mdm_loc=1), listened to for 240 s" :
		    "not asked for (mdm_loc=1 starts a GNSS session)");
	}
	error = lmi_mhi_open(&mhi, IPCR_TO_DEVICE, LMI_MHI_TO_DEVICE, IPCR_EVENT_RING, IPCR_ELEMENTS, IPCR_SLOT, NULL, NULL);
	if (error == 0) {
		error = lmi_mhi_open(&mhi, IPCR_FROM_DEVICE, LMI_MHI_FROM_DEVICE, IPCR_EVENT_RING, IPCR_ELEMENTS, IPCR_SLOT,
		    ipcr_received, NULL);
	}
	if (error == 0) {
		error = ipcr_send(hello, qrtr_make_control(hello, sizeof(hello), QRTR_TYPE_HELLO, QRTR_OUR_NODE, QRTR_NODE_BCAST, NULL));
	}
	if (error == 0) {
		error = tftp_announce();
	}
	if (error == 0) {
		/* the EFS channels for the modem's remote file system (see efs_packet); not fatal if they do not open */
		int e;

		memset(&efsq, 0, sizeof(efsq));
		e = lmi_mhi_open(&mhi, EFS_TO_DEVICE, LMI_MHI_TO_DEVICE, EFS_EVENT_RING, EFS_ELEMENTS, EFS_SLOT, NULL, NULL);
		if (e == 0) {
			e = lmi_mhi_open(&mhi, EFS_FROM_DEVICE, LMI_MHI_FROM_DEVICE, EFS_EVENT_RING, EFS_ELEMENTS, EFS_SLOT,
			    efs_received, NULL);
		}
		efs.open = e == 0;
		say("mdm: 6: efs: channels 10/11 %s (%d)\n", efs.open ? "open" : "DID NOT OPEN", e);
	}
	/*
	 * (2026-11-13) Listened to for IPCR_LISTEN_MS by the clock, with a line every second: the first listen on the phone
	 * went silent for good after the modem's second HELLO (15 services in), with no line to say where it was.
	 */
	{
		uint64_t start = since_reset_ms(), beat = start + 1000, hello_at = start + 5000, now;
		uint64_t listen_ms = loc.wanted ? 240000 : IPCR_LISTEN_MS;      /* (a GNSS cold start with no help: minutes) */
		uint32_t listen_s = 0;
		unsigned handled = 0;
		/*
		 * boot-arg mdm_idle=N (1..100; 11-23, WEEK-1121 N17): the loop looks every millisecond (~880 wakes a second on
		 * an idle phone, the census 192936/194009) for ~12 packets a second. With N, from MDM_IDLE_AFTER_MS into the
		 * listen, once nothing has come or gone (no MHI event) for MDM_IDLE_QUIET_MS, it looks N ms apart; any event
		 * brings back the millisecond. Nothing is lost waiting: the modem's completions stay in its rings until read.
		 * But a nap's packets come in one poll, and ipcr's queue holds IPCR_QUEUE: a poll then takes at most
		 * IPCR_QUEUE / 2 events of a ring (mhi.event_budget), the rest on the next look (the beat line's "dropped"
		 * says whether that holds). 0 / absent, the default: every millisecond, every event a poll, the old way.
		 */
		uint32_t idle_ms = 0, seen_events = mhi.events;
		uint64_t quiet_from = start, idle_say = start + MDM_IDLE_AFTER_MS + 60000, naps = 0, looks = 0;
		uint64_t irq_waits = 0, irq_woken = 0;
		uint32_t irqs_before = 0, events_before = 0;

		/* boot-arg mdm_listen=S: listened to for S seconds (run the kernel longer than that: loader_return_after) */
		if (PE_parse_boot_argn("mdm_listen", &listen_s, sizeof(listen_s)) && listen_s != 0) {
			listen_ms = (uint64_t)listen_s * 1000;
		}
		if (hakios_idle_arg("mdm_idle", &idle_ms, HAKIOS_IDLE_MDM) && idle_ms > 100) {
			idle_ms = 100;
		}
		say("mdm: 6: listening for %llu s\n", listen_ms / 1000);
		if (idle_ms != 0) {
			mdm_irq_on = mdm_irq_attach();
		}
		if (idle_ms != 0) {
			say("mdm: 6: idle: after %u s, quiet %u ms: a look every %u ms, %u events a poll (mdm_idle)\n",
			    MDM_IDLE_AFTER_MS / 1000, MDM_IDLE_QUIET_MS, idle_ms, IPCR_QUEUE / 2);
		}

		while (error == 0 && (now = since_reset_ms()) - start < listen_ms) {
			/* (a line a second for the first 20 s, then every 10 s: the kept lines have room for the GNSS session) */
			if (now >= beat) {
				say("mdm: 6: listening, %llu ms after the reset: %u packets handled, %u services, %u dropped, %u partial bytes, "
				    "%u events in all; tftp %u reads, %u writes, %u blocks; loc step %u, %u reports, %u fixes, best %u m, "
				    "%u satellites at most\n", now, handled, server_count, ipcr.dropped, ipcr.partial, mhi.events, tftp_reads,
				    tftp_writes, tftp_blocks, loc.step, loc.reports, loc.fixes, loc.best_m, loc.most_sats);
				beat += now - start < 20000 ? 1000 : 10000;
			}
			if (error == 0) {
				error = loc_tick();
			}
			/* (our HELLO again every 5 s: does the router's answer -- its list of services -- grow?) */
			if (now >= hello_at) {
				error = ipcr_send(hello, qrtr_make_control(hello, sizeof(hello), QRTR_TYPE_HELLO, QRTR_OUR_NODE,
				    QRTR_NODE_BCAST, NULL));
				hello_at += 5000;
			}
			irqs_before = os_atomic_load(&mdm_irqs, relaxed);   /* (mdm_irq: one coming from here on ends the wait) */
			events_before = mhi.events;
			error = lmi_mhi_poll(&mhi);
			while (error == 0 && ipcr.head != ipcr.tail) {
				unsigned slot = ipcr.head++ % IPCR_QUEUE;

				error = ipcr_handle(ipcr.packet[slot], ipcr.length[slot]);
				handled++;
			}
			while (error == 0 && efsq.head != efsq.tail) {
				unsigned slot = efsq.head++ % EFS_QUEUE;

				error = efs_packet(efsq.packet[slot], efsq.length[slot]);
			}
			if (idle_ms != 0 && now - start >= MDM_IDLE_AFTER_MS) {
				mhi.event_budget = IPCR_QUEUE / 2;
				if (mhi.events != seen_events) {
					seen_events = mhi.events;
					quiet_from = now;
				}
				if (mdm_irq_on && mhi.events - events_before < mhi.event_budget) {
					/* (mdm_irq, N30) wait for an interrupt: at most MDM_IRQ_WAIT_MS, or until the next HELLO / beat line */
					uint64_t until = hello_at < beat ? hello_at : beat;
					uint32_t wait_ms = until <= now ? 1 : until - now > MDM_IRQ_WAIT_MS ? MDM_IRQ_WAIT_MS : (uint32_t)(until - now);

					assert_wait_timeout((event_t)&mdm_irqs, THREAD_UNINT, wait_ms, NSEC_PER_MSEC);
					if (os_atomic_load(&mdm_irqs, relaxed) != irqs_before) {
						clear_wait(current_thread(), THREAD_AWAKENED);
						irq_woken++;
					} else if (thread_block(THREAD_CONTINUE_NULL) == THREAD_AWAKENED) {
						irq_woken++;
					}
					irq_waits++;
				} else if (mdm_irq_on) {
					looks++;                        /* (its whole budget taken: again at once) */
				} else if (now - quiet_from >= MDM_IDLE_QUIET_MS) {
					delay(idle_ms * 1000);
					naps++;
				} else {
					delay(1000);
					looks++;
				}
				if (now >= idle_say && mdm_irq_on) {
					say("mdm: 6: irq: a minute: %llu waits, %llu of them ended by an interrupt; %u interrupts in all, %u "
					    "events, %u dropped (mdm_irq)\n", irq_waits, irq_woken, os_atomic_load(&mdm_irqs, relaxed), mhi.events,
					    ipcr.dropped + efsq.dropped);
					if (os_atomic_load(&mdm_irqs, relaxed) == 0) {
						say("mdm: 6: irq: no interrupt in a minute: mdm_idle's looks as before (mdm_irq)\n");
						mdm_irq_mask();
					}
					irq_waits = irq_woken = 0;
				}
				if (now >= idle_say) {
					say("mdm: 6: idle: a minute: %llu naps of %u ms, %llu short looks; %u events, %u dropped in all "
					    "(mdm_idle)\n", naps, idle_ms, looks, mhi.events, ipcr.dropped + efsq.dropped);
					naps = looks = 0;
					idle_say = now + 60000;
				}
			} else {
				delay(1000);
			}
		}
		mhi.event_budget = 0;
		if (error != 0) {
			say("mdm: 6: the listen stopped on an error (%d) after %llu ms, %u packets handled\n",
			    error, since_reset_ms() - start, handled);
			mdm_link_diag("6: QRTR error");
		}
	}
	for (unsigned i = 0; i < server_count; i++) {
		locations += servers[i].service == QRTR_SERVICE_LOC;
	}
	say("mdm: 6: %s (%d): %u services of the modem's; location (QMI LOC, 0x10) %s; %u packets dropped; tftp: %u reads "
	    "(%u served, %u of them from the image, %llu bytes; %u not in it), %u writes, %u blocks, %llu bytes written "
	    "(%u kept in memory)\n",
	    error ? "QRTR STOPPED" : "listened", error, server_count, locations ? "IS THERE" : "not seen", ipcr.dropped,
	    tftp_reads, tftp_served, tftp_from_image, tftp_image_bytes, tftp_missing, tftp_writes, tftp_blocks, tftp_written,
	    tftp_kept);
	say("mdm: 6: efs: %u memory debug sessions, %u regions, %llu bytes thrown away, %u packets dropped, state %d\n",
	    efs.sessions, efs.regions, efs.bytes, efsq.dropped, efs.state);
	if (loc.wanted) {
		say("mdm: 7: loc: %s: step %u, %u responses, %u position reports (last status %u), %u FIXES (status 0; best %u m, "
		    "the first %u ms after the reset), %u positions of either kind (best %u m); %u satellites in view at most, %u "
		    "with a signal, %u tracked, best SNR %u dB-Hz; operating mode %u (wanted %u, asked %u times), %u restarts\n",
		    loc.done_fixes ? "A GNSS FIX" : loc.fixes ? "positions in progress only, NO FIX" : "no position", loc.step,
		    loc.responses, loc.reports, loc.last_status, loc.done_fixes, loc.best_done_m, loc.first_done_ms, loc.fixes,
		    loc.best_m, loc.most_sats, loc.most_heard, loc.most_tracked, loc.best_snr, loc.opmode, loc.opmode_wanted,
		    loc.retries, loc.restarts);
	}
	return error == 0 && server_count > 0;
}

/* On the way back to the loader (osfmk/arm64/loader_return.c), the other cores stopped: the modem held in reset,
 * the SMMU as it was found. */
void lmi_mdm_quiesce(void);

void
lmi_mdm_quiesce(void)
{
	mdm_quiescing = true;
	thread_wakeup((event_t)&mdm_irqs);
	if (dma_on || smmu_match != ~0u) {
		mdm_stop(true);
	}
	if (mdm_kept_len != 0) {
		for (const char *c = "mdm: what happened in this run, again (the log's middle is not kept):\n"; *c != 0; c++) {
			loader_log_putc(*c);
		}
		for (uint32_t i = 0; i < mdm_kept_len; i++) {
			if (i == 0 || mdm_kept[i - 1] == '\n') {
				loader_log_putc('>');
				loader_log_putc(' ');
			}
			loader_log_putc(mdm_kept[i]);
		}
		if (mdm_kept[mdm_kept_len - 1] != '\n') {
			loader_log_putc('\n');
		}
		if (mdm_kept_full) {
			for (const char *c = "> (and more: the kept lines filled their 48 KB)\n"; *c != 0; c++) {
				loader_log_putc(*c);
			}
		}
	}
}

/* ---- the steps ------------------------------------------------------------------------------------------ */

/*
 * What the device tree says about a baseband, once: MobileGestalt answers HasBaseband and cellular-data
 * from IODeviceTree:/arm-io/baseband, and the loader adds that node when the command line asks for the
 * modem. If it is missing, iOS believes the phone has no radio however well the modem runs.
 */
static void
mdm_check_device_tree(void)
{
	DTEntry armio = NULL, entry = NULL;
	/* (kSuccess is 1 and kError is -1 in this device tree's own terms: not a POSIX return) */
	int rc = SecureDTLookupEntry(NULL, "/arm-io", &armio);

	hakios_tl("mdm: the device tree: /arm-io lookup returned %d (kSuccess is 1; entry %p)\n", rc, armio);
	if (rc != 1 || armio == NULL) {
		return;
	}
	/*
	 * (MobileGestalt answers HasBaseband from IODeviceTree:/arm-io/baseband; the loader writes that node
	 * when the command line asks for the modem. Whether it is really there is only knowable by walking
	 * the node's children, which is what this does -- a literal lookup says "not there" for a name that
	 * is there under another spelling too.)
	 */
	{
		/* (an iterator is a fixed-size record: 4 pointers' worth is what the header's own struct uses) */
		unsigned char iter_storage[64];
		int found = 0;

		if (SecureDTInitEntryIterator(armio, (DTEntryIterator)iter_storage) == 1) {
			while (SecureDTIterateEntries((DTEntryIterator)iter_storage, &entry) == 1 && entry != NULL) {
				const void *name = NULL;
				unsigned int size = 0;

				if (SecureDTGetProperty(entry, "name", &name, &size) == 1 && name != NULL) {
					hakios_tl("mdm: the device tree: /arm-io child \"%.*s\"\n", (int)(size < 40 ? size : 40),
					    (const char *)name);
					if (size >= 8 && memcmp(name, "baseband", 8) == 0) {
						found++;
					}
				}
			}
		}
		hakios_tl("mdm: the device tree: %s among /arm-io's children\n",
		    found ? "baseband IS" : "baseband is NOT");
	}
	rc = SecureDTLookupEntry(NULL, "/arm-io/baseband", &entry);
	hakios_tl("mdm: the device tree: the literal /arm-io/baseband lookup returned %d (entry %p)\n", rc, entry);
}

static void
mdm_thread(__unused void *arg, __unused wait_result_t wr_result)
{
	mdm_check_device_tree();

	bool ok = true;

	gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
	tlmm = ml_io_map(TLMM_SOUTH_PHYS, TLMM_SIZE);
	parf = ml_io_map(PARF_PHYS, 0x3000);
	phy = ml_io_map(PHY_PHYS, 0x2000);
	dbi = ml_io_map(DBI_PHYS, 0x1000);
	atu = ml_io_map(ATU_PHYS, 0x1000);
	conf = ml_io_map(CONF_PHYS, 0x1000);
	bar = ml_io_map(BAR_PHYS, 0x100000);
	arb_core = ml_io_map(ARB_CORE_PHYS, 0x1100);
	arb_cnfg = ml_io_map(ARB_CNFG_PHYS, 0x1000);
	arb_obs = ml_io_map(ARB_OBS_PHYS, 0x10000);
	if (!gcc || !tlmm || !parf || !phy || !dbi || !atu || !conf || !bar || !arb_core || !arb_cnfg || !arb_obs) {
		say("mdm: the registers could not be mapped\n");
		thread_terminate(current_thread());
		return;
	}
	ok = step_pon_find();
	if (ok && mdm_step >= 4) {
		ok = images_ready();
	}
	for (;;) {
		__atomic_store_n(&mdm_link_state, 2, __ATOMIC_RELEASE);
		if (ok && mdm_step >= 2) {
			ok = step_power();
		}
		if (ok && mdm_step >= 3) {
			ok = step_pcie2();
		}
		if (ok && mdm_step >= 4) {
			ok = step_mhi();
		}
		if (ok && mdm_step >= 5) {
			ok = step_sahara();
		}
		if (ok && mdm_step >= 6) {
			ok = mdm_cc ? step_cc() : step_qrtr();
		}
		if (mdm_step >= 3 && (!ok || mdm_step < 5 || !mdm_keep || mdm_cc)) {
			mdm_stop(false);
		}
		if (!mdm_cc || mdm_quiescing || mdm_restart_count >= 6) {
			break;
		}
		__atomic_store_n(&mdm_link_state, 2, __ATOMIC_RELEASE);
		if (!ok && mdm_restart_count < 6) {
			say("mdm: cc: auto-restarting after link drop (%u/6)\n", mdm_restart_count + 1);
			delay(500 * 1000);
			if (mdm_quiescing) {
				break;
			}
			mdm_restart_count++;
			ok = step_pon_find() && images_ready();
			continue;
		}
		say("mdm: cc: waiting for restart request (restarts %u/6)\n", mdm_restart_count);
		while (!mdm_quiescing && __atomic_load_n(&mdm_restart_req, __ATOMIC_ACQUIRE) == 0) {
			uint32_t wake_before = os_atomic_load(&mdm_wake_seq, relaxed);

			assert_wait_timeout((event_t)&mdm_irqs, THREAD_UNINT, 1000, NSEC_PER_MSEC);
			if (os_atomic_load(&mdm_wake_seq, relaxed) != wake_before) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				(void)thread_block(THREAD_CONTINUE_NULL);
			}
		}
		if (mdm_quiescing) {
			break;
		}
		__atomic_store_n(&mdm_restart_req, 0, __ATOMIC_RELEASE);
		mdm_restart_count++;
		ok = step_pon_find() && images_ready();
	}
	__atomic_store_n(&mdm_link_state, 0, __ATOMIC_RELEASE);
	say("mdm: steps 1..%u %s\n", mdm_step, ok ? "done" : "STOPPED (see above)");
	thread_terminate(current_thread());
}

/* Called while the system starts (bsd/dev/hakios.input.c), with the other device's drivers. */
void lmi_mdm_init(void);

void
lmi_mdm_init(void)
{
	thread_t thread;
	uint32_t cc_arg = 0, mhi_mode = 0;

	if ((PE_parse_boot_argn("mdm_cc", &cc_arg, sizeof(cc_arg)) && cc_arg != 0) ||
	    (PE_parse_boot_argn("pcie2_mhi", &mhi_mode, sizeof(mhi_mode)) && mhi_mode == 2)) {
		mdm_cc = true;
		mdm_step = 6;
	} else if (!PE_parse_boot_argn("mdm_step", &mdm_step, sizeof(mdm_step)) || mdm_step == 0) {
		return;
	}
	if (mdm_step > 6) {
		mdm_step = 6;
	}
	PE_parse_boot_argn("mdm_keep", &mdm_keep, sizeof(mdm_keep));
	if (mdm_cc) {
		umi_bb_publish();
	}
	if (kernel_thread_start(mdm_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "lmi_mdm:mdm_thread");
		thread_deallocate(thread);
	}
}
