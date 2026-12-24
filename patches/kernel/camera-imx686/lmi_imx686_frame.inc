
/* lmi (SM8250/Kona): camera clock tree at real rates and the C-PHY receiver.
 *
 * Offsets come from the SM8250 camera-frame-path research note (cam_cc RCG/CBCR
 * list, cam_csiphy 1.2.1 register set). Nothing here touches a sensor, CSI or
 * DMA; it only raises the clocks the ISP blocks need and brings CSIPHY0 up so
 * the next stage can hand CSI0 to it.
 */

/* Mirrors umi_rpmh.c's rail table so the shared voter can be called from here. */
struct umi_rpmh_rail {
	const char *resource;
	unsigned    mv;
};
extern int umi_rpmh_vote_table(const struct umi_rpmh_rail *, unsigned);

/* 1 = also power the full IFE480 (its GDSC and branch clocks). */
#ifndef LMI_FULL_IFE_CLK
#define LMI_FULL_IFE_CLK	0
#endif

#define LMI_CPAS_TOP		0x0ac40000UL
#define LMI_CSIPHY0		0x0ac6a000UL
#define LMI_CSIPHY_PHYS(n)	(0x0ac6a000UL + 0x2000UL * (unsigned long)(n))
#define LMI_REFGEN		0x088e7000UL
/* lite0 = 0xacd9000 / csid 0xacd9200; lite1 = 0xacdb200 / csid 0xacdb400.
 * LMI_LITE_INSTANCE picks which of the two lite pairs the sensor path drives. */
#ifndef LMI_LITE_INSTANCE
#define LMI_LITE_INSTANCE	0
#endif
#define LMI_IFELITE		(LMI_LITE_INSTANCE ? 0x0acdb200UL : 0x0acd9000UL)
#define LMI_CSID		0x0acd9200UL

/* Lucid PLL layout, the same IP block the other port drives (lmi_ prefixed so
 * it cannot collide with the other port's macros in this translation unit). */
#define LMI_PLL_MODE		0x00
#define LMI_PLL_L_VAL		0x04
#define LMI_PLL_CAL_L_VAL		0x08
#define LMI_PLL_USER_CTL		0x0c
#define LMI_PLL_USER_CTL_U		0x10
#define LMI_PLL_USER_CTL_U1		0x14
#define LMI_PLL_CONFIG_CTL		0x18
#define LMI_PLL_CONFIG_CTL_U	0x1c
#define LMI_PLL_CONFIG_CTL_U1	0x20
#define LMI_PLL_OPMODE		0x38
#define LMI_PLL_ALPHA_VAL		0x40

struct lmi_rcg {
	uint32_t	cmd;		/* CFG_RCGR is cmd+4 */
	unsigned	parent;		/* CFG_RCGR[10:8] */
	unsigned	div;		/* CFG_RCGR[4:0], 2*div-1 for an even divider */
};

/* 400 MHz clocks: odd/1 through PLL0's 400 MHz output. */
static const struct lmi_rcg lmi_rcgs[] = {
	{ 0x7058, 2, 14 },	/* slow_ahb_clk_src   80 MHz */
	{ 0xc0f8, 2, 3 },	/* camnoc_axi        300 MHz */
	{ 0xa068, 3, 1 },	/* cphy_rx           400 MHz */
	{ 0x6000, 2, 3 },	/* csiNphytimer      300 MHz (+0x20*phy) */
	{ 0xc01c, 3, 1 },	/* ife_lite_csid     400 MHz */
	{ 0xc000, 3, 1 },	/* ife_lite          400 MHz */
};

static const struct { uint32_t cbc; bool poll; } lmi_camcc_branches[] = {
	{ 0xc0f4, true },	/* cpas_ahb */
	{ 0xc150, false },	/* cpas_core_ahb (BRANCH_HALT_DELAY) */
	{ 0xc114, true },	/* camnoc_axi */
	{ 0x601c, true },	/* csiphyN (+0x20*phy) */
	{ 0x6018, true },	/* csiNphytimer (+0x20*phy) */
	{ 0xc034, true },	/* ife_lite_csid */
	{ 0xc03c, true },	/* ife_lite_cphy_rx */
	{ 0xc040, true },	/* ife_lite_ahb */
	{ 0xc044, true },	/* ife_lite_axi */
	{ 0xc018, true },	/* ife_lite */
};

static struct {
	uint32_t rcg_cmd[sizeof(lmi_rcgs) / sizeof(lmi_rcgs[0])];
	uint32_t rcg_saved[sizeof(lmi_rcgs) / sizeof(lmi_rcgs[0])];
	bool	 rcg_done[sizeof(lmi_rcgs) / sizeof(lmi_rcgs[0])];
	unsigned rcg_count;
	uint32_t branch_done[sizeof(lmi_camcc_branches) / sizeof(lmi_camcc_branches[0])];
	unsigned branch_count;
	uint32_t refgen_saved;
	bool	 refgen_changed;
	bool	 pll_running;
	bool	 phy_up;
	unsigned phy_idx;
	unsigned settle;
	uint32_t full_gd_saved;
	bool	 full_gd_changed;
} lmi_cc;

static bool
lmi_wait_bits(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t want, unsigned usec)
{
	for (unsigned i = 0; i < usec; ++i) {
		if ((rd(base + off) & mask) == want) {
			return true;
		}
		delay(1);
	}
	return false;
}

/* A POLL_CFG_GDSCR power domain: clear SW_COLLAPSE and wait for
 * GDSC_POWER_UP_COMPLETE, which lives at gdscr+4 bit16 - not at gdscr bit31. */
static bool
lmi_full_gdsc(vm_offset_t cc, uint32_t gdscr, uint32_t cfg, const char *what)
{
	uint32_t v = rd(cc + gdscr);

	wr(cc + gdscr, v & ~1u);
	bool on = lmi_wait_bits(cc, cfg, 1u << 16, 1u << 16, 2000);

	if (on) {
		/* The node is marked "retain-regs": the driver then also sets
		 * RETAIN_FF_ENABLE in the config register. */
		wr(cc + cfg, rd(cc + cfg) | (1u << 11));
	}

	hakios_tl("lmi-str: full %s gdscr %#x %#x->%#x cfg %#x (bit16=%u)\n",
	    what, gdscr, v, rd(cc + gdscr), rd(cc + cfg), on ? 1u : 0u);
	return on;
}

static int
lmi_pll0_up(vm_offset_t cc)
{
	static const struct { uint32_t off, value; } config[] = {
		{ LMI_PLL_L_VAL, 0x3e }, { LMI_PLL_CAL_L_VAL, 0x44 }, { LMI_PLL_ALPHA_VAL, 0x8000 },
		{ LMI_PLL_CONFIG_CTL, 0x20485699 }, { LMI_PLL_CONFIG_CTL_U, 0x00002261 },
		{ LMI_PLL_CONFIG_CTL_U1, 0x329a699c },	/* Kona value */
		{ LMI_PLL_USER_CTL, 0x00003100 },		/* Kona value */
		{ LMI_PLL_USER_CTL_U, 0x00000805 }, { LMI_PLL_USER_CTL_U1, 0x00000000 },
	};
	uint32_t mode = rd(cc + LMI_PLL_MODE);

	if (mode == ~0u) {
		return EIO;
	}
	if (mode & ((1u << 31) | 1u)) {
		hakios_tl("lmi-str: PLL0 already running (MODE=%#x); leaving it alone\n", mode);
		return 0;
	}
	for (unsigned i = 0; i < sizeof(config) / sizeof(config[0]); ++i) {
		wr(cc + config[i].off, config[i].value);
		if (rd(cc + config[i].off) != config[i].value) {
			hakios_tl("lmi-str: PLL0 %#x did not keep %#x (reads %#x)\n",
			    config[i].off, config[i].value, rd(cc + config[i].off));
			return EIO;
		}
	}
	/* update bypass, outputs off, standby, out of reset, then run and lock */
	wr(cc + LMI_PLL_MODE, rd(cc + LMI_PLL_MODE) | (1u << 23));
	wr(cc + LMI_PLL_MODE, rd(cc + LMI_PLL_MODE) & ~1u);
	wr(cc + LMI_PLL_OPMODE, 0);
	wr(cc + LMI_PLL_MODE, rd(cc + LMI_PLL_MODE) | (1u << 2));
	wr(cc + LMI_PLL_OPMODE, 1);
	if (!lmi_wait_bits(cc, LMI_PLL_MODE, 1u << 31, 1u << 31, 1000)) {
		hakios_tl("lmi-str: PLL0 did not lock, MODE=%#x\n", rd(cc + LMI_PLL_MODE));
		return EIO;
	}
	wr(cc + LMI_PLL_USER_CTL, rd(cc + LMI_PLL_USER_CTL) | 7u);
	wr(cc + LMI_PLL_MODE, rd(cc + LMI_PLL_MODE) | 1u);
	lmi_cc.pll_running = true;
	hakios_tl("lmi-str: PLL0 locked, MODE=%#x USER_CTL=%#x\n", rd(cc + LMI_PLL_MODE), rd(cc + LMI_PLL_USER_CTL));
	return 0;
}

static void
lmi_pll0_down(vm_offset_t cc)
{
	if (!lmi_cc.pll_running) {
		return;
	}
	wr(cc + LMI_PLL_MODE, rd(cc + LMI_PLL_MODE) & ~1u);
	wr(cc + LMI_PLL_USER_CTL, rd(cc + LMI_PLL_USER_CTL) & ~7u);
	wr(cc + LMI_PLL_OPMODE, 0);
	wr(cc + LMI_PLL_MODE, rd(cc + LMI_PLL_MODE) | (1u << 23));
	lmi_cc.pll_running = false;
}

static int
lmi_clocks_up(vm_offset_t cc, unsigned phy_idx)
{
	int rc = lmi_pll0_up(cc);

	if (rc) {
		return rc;
	}
	lmi_cc.phy_idx = phy_idx;
	lmi_cc.rcg_count = 0;
	for (unsigned i = 0; i < sizeof(lmi_rcgs) / sizeof(lmi_rcgs[0]); ++i) {
		uint32_t cmd = lmi_rcgs[i].cmd == 0x6000u ? (0x6000u + 0x20u * phy_idx) : lmi_rcgs[i].cmd;
		uint32_t cfg_off = cmd + 4;

		lmi_cc.rcg_cmd[i] = cmd;
		lmi_cc.rcg_saved[i] = rd(cc + cfg_off);
		lmi_cc.rcg_done[i] = false;
		if (lmi_cc.rcg_saved[i] == ~0u) {
			return EIO;
		}
		wr(cc + cfg_off, (lmi_cc.rcg_saved[i] & ~0x371fu) |
		    ((lmi_rcgs[i].parent & 7u) << 8) | (lmi_rcgs[i].div & 0x1fu));
		wr(cc + cmd, rd(cc + cmd) | 1u);
		if (!lmi_wait_bits(cc, cmd, 1u, 0, 1000)) {
			hakios_tl("lmi-str: RCG %#x did not update\n", cmd);
			return ETIMEDOUT;
		}
		lmi_cc.rcg_done[i] = true;
		lmi_cc.rcg_count = i + 1;
	}
	lmi_cc.branch_count = 0;
	for (unsigned i = 0; i < sizeof(lmi_camcc_branches) / sizeof(lmi_camcc_branches[0]); ++i) {
		uint32_t cbc = lmi_camcc_branches[i].cbc;
		if (cbc == 0x601cu || cbc == 0x6018u) {
			cbc += 0x20u * phy_idx;
		}

		wr(cc + cbc, rd(cc + cbc) | 1u);
		if (lmi_camcc_branches[i].poll &&
		    !lmi_wait_bits(cc, cbc, 1u << 31, 0, 2000)) {
			hakios_tl("lmi-str: branch %#x did not start (%#x)\n", cbc, rd(cc + cbc));
			return EIO;
		}
		lmi_cc.branch_done[i] = cbc;
		lmi_cc.branch_count = i + 1;
	}
	hakios_tl("lmi-str: phy%u %u RCGs and %u branches running\n", phy_idx, lmi_cc.rcg_count, lmi_cc.branch_count);
	return 0;
}

static void
lmi_clocks_down(vm_offset_t cc)
{
	for (unsigned n = lmi_cc.branch_count; n; --n) {
		uint32_t cbc = lmi_cc.branch_done[n - 1];

		wr(cc + cbc, rd(cc + cbc) & ~1u);
	}
	lmi_cc.branch_count = 0;
	for (unsigned n = lmi_cc.rcg_count; n; --n) {
		unsigned i = n - 1;

		if (!lmi_cc.rcg_done[i]) {
			continue;
		}
		uint32_t cmd = lmi_cc.rcg_cmd[i];
		wr(cc + cmd + 4, lmi_cc.rcg_saved[i]);
		wr(cc + cmd, rd(cc + cmd) | 1u);
		(void)lmi_wait_bits(cc, cmd, 1u, 0, 1000);
		lmi_cc.rcg_done[i] = false;
	}
	lmi_cc.rcg_count = 0;
	lmi_pll0_down(cc);
}

/* The 1.2 V CSI supply is pm8150_l9 (RPMh ldoa9); it is already up on a stock
 * boot, so this is only a level confirmation and never an enable. */
static int
lmi_csi_vdd(void)
{
	static const struct umi_rpmh_rail rails[] = { { "ldoa9", 1200 } };

	return umi_rpmh_vote_table(rails, 1);
}

static int
lmi_refgen(bool on)
{
	vm_offset_t g = ml_io_map(LMI_REFGEN, 0x1000);
	uint32_t v;

	if (!g) {
		return ENOMEM;
	}
	v = rd(g + 0x80);
	if (v == ~0u) {
		return EIO;
	}
	if (!lmi_cc.refgen_changed) {
		lmi_cc.refgen_saved = v;
		lmi_cc.refgen_changed = true;
	}
	wr(g + 0x80, on ? (v | 1u) : (v & ~1u));
	if (((rd(g + 0x80) ^ (on ? (v | 1u) : (v & ~1u))) & 1u) != 0) {
		hakios_tl("lmi-str: refgen did not take %u (reads %#x)\n", on, rd(g + 0x80));
		return EIO;
	}
	delay(10);
	return 0;
}

/* CSIPHY 1.2.1, C-PHY, three trios: reset, common config, per-trio table,
 * one data-rate row, IRQ masks. All writes are read back. */
static int
lmi_csiphy_up_dphy(vm_offset_t p, unsigned phy_idx, unsigned settle)
{
	static const uint8_t irq_masks[11] = { 0xff, 0xff, 0xfb, 0xff, 0x7f, 0xff, 0xff, 0xef, 0xff, 0xff, 0xff };
	static const struct { uint16_t b, m; bool clock; } lanes[5] = {
		{ 0x000, 0x900, false }, { 0x700, 0xc80, true }, { 0x200, 0xa00, false },
		{ 0x400, 0xb00, false }, { 0x600, 0xc00, false },
	};

	if (rd(p + 0x800) == ~0u) return EIO;
	wr(p + 0x814, 0); delay(5000); wr(p + 0x818, 0); wr(p + 0x81c, 0);
	wr(p + 0x800, 1); delay(1); wr(p + 0x800, 0);
	wr(p + 0x814, 0xd5);	/* four data lanes + clock lane */
	wr(p + 0x818, 0x01);
	wr(p + 0x81c, 0x02);
	wr(p + 0x800, 0x02);
	for (unsigned l = 0; l < 5; ++l) {
		uint32_t b = lanes[l].b, m = lanes[l].m;
		wr(p + b + 0x30, 0x00);
		wr(p + m + 0x00, 0x05); wr(p + m + 0x08, 0x10);
		wr(p + m + 0x04, 0x00); wr(p + m + 0x04, 0x03);
		wr(p + b + 0x04, 0x0c); wr(p + b + 0x2c, 0x01);
		wr(p + b + 0x34, 0x07); wr(p + b + 0x10, 0x02);
		wr(p + b + 0x1c, 0x08); wr(p + b + 0x3c, 0xb8);
		wr(p + b + 0x08, settle & 0xffu);
		wr(p + b + 0x00, lanes[l].clock ? 0x80 : 0x8d);
		if (lanes[l].clock) wr(p + b + 0x0c, 0xa5);
		wr(p + b + 0x38, lanes[l].clock ? 0x1f : 0xfe);
		wr(p + b + 0x14, 0x60);
		if (lanes[l].clock) wr(p + b + 0x28, 0x04);
		wr(p + 0x800, 0x02); wr(p + 0x884, 0x01);
	}
	for (unsigned i = 0; i < 11; ++i) {
		wr(p + 0x82c + 4 * i, irq_masks[i]);
		wr(p + 0x858 + 4 * i, 0xff);
	}
	wr(p + 0x828, 1); wr(p + 0x828, 0);
	lmi_cc.phy_up = true;
	hakios_tl("lmi-str: CSIPHY%u D-PHY up: ver=%#x/%#x/%#x cfg0=%#x settle=%u\n",
	    phy_idx, rd(p + 0x00), rd(p + 0x04), rd(p + 0x08), rd(p + 0x814), settle);
	return 0;
}

static int
lmi_csiphy_up(unsigned phy_idx, bool cphy)
{
	vm_offset_t p = ml_io_map(LMI_CSIPHY_PHYS(phy_idx), 0x2000);
	if (!p) return ENOMEM;
	if (!cphy) return lmi_csiphy_up_dphy(p, phy_idx, lmi_cc.settle);
	static const uint32_t irq_masks[11] = {
		0xff, 0xff, 0xfb, 0xff, 0x7f, 0xff, 0xff, 0xef, 0xff, 0xff, 0xff,
	};

	if (!p) {
		return ENOMEM;
	}
	if (rd(p + 0x800) == ~0u) {
		return EIO;
	}
	wr(p + 0x814, 0); delay(5000); wr(p + 0x818, 0); wr(p + 0x81c, 0);
	wr(p + 0x800, 1); delay(1); wr(p + 0x800, 0);
	wr(p + 0x814, 0x2a);	/* three C-PHY trios */
	wr(p + 0x818, 0x01);
	wr(p + 0x81c, 0x52);	/* three phase */
	wr(p + 0x800, 0x0e);
	for (unsigned t = 0; t < 3; ++t) {
		uint32_t b = 0x100 + 0x200 * t, m = 0x980 + 0x100 * t;

		wr(p + m + 0x10, 0); wr(p + m + 0x14, 0); wr(p + m + 0x18, 0);
		wr(p + m + 0x10, 0x08);
		wr(p + m + 0x14, t == 1 ? 0x00 : 0x08);
		wr(p + m + 0x18, t == 1 ? 0x1f : 0x1a);
		wr(p + m + 0x0c, t == 1 ? 0xbf : 0xaf);
		wr(p + b + 0x68, 0xac); wr(p + b + 0x04, 0x06);
		wr(p + b + 0x0c, lmi_cc.settle & 0xffu);
		wr(p + b + 0x08, (lmi_cc.settle >> 8) & 0xffu);
		wr(p + b + 0x14, 0x20); wr(p + b + 0x50, 0); wr(p + b + 0x88, 0);
		wr(p + b + 0x8c, 0x7f); wr(p + b + 0x90, 0x7f);
		wr(p + b + 0x18, 0x3e); wr(p + b + 0x1c, 0x41);
		wr(p + b + 0x20, 0x41); wr(p + b + 0x24, 0x7f);
		wr(p + b + 0x28, 0); wr(p + b + 0x2c, 0);
		wr(p + b + 0x60, 0x02); wr(p + b + 0xcc, 0x41);
		wr(p + b + 0x64, 0x33); wr(p + b + 0xdc, 0x50);
		wr(p + m + 0x40, 0x80); wr(p + m + 0x44, 0x7d); wr(p + m + 0x48, 0x7f);
		wr(p + m + 0x04, 0x20); wr(p + m + 0x08, 0x05);
		wr(p + m + 0x00, 0x60); wr(p + m + 0x30, 0x01);
		wr(p + 0x800, 0x0e);
	}
	/* Data-rate row 0 (bandwidth 5.7 Gbit/s, above the module's per-trio rate). */
	for (unsigned t = 0; t < 3; ++t) {
		uint32_t o = 0x200 * t;

		wr(p + 0x15c + o, 0x66);
		wr(p + 0x9b4 + o, 0x03);
		wr(p + 0x144 + o, 0x22);
		wr(p + 0x16c + o, 0xad);
	}
	for (unsigned i = 0; i < 11; ++i) {
		wr(p + 0x82c + 4 * i, irq_masks[i]);
	}
	/* fp_csiphy_up() also clears each trio's latched IRQ status; we only ever
	 * wrote the masks. A stale latched error keeps the PHY reporting a fault. */
	for (unsigned i = 0; i < 3; ++i) {
		wr(p + 0x858 + 4 * i, 0xff);
	}
	hakios_tl("lmi-str: CSIPHY0 irq cleared: 858=%#x 85c=%#x 860=%#x\n",
	    rd(p + 0x858), rd(p + 0x85c), rd(p + 0x860));
	wr(p + 0x828, 1); wr(p + 0x828, 0);
	lmi_cc.phy_up = true;
	hakios_tl("lmi-str: CSIPHY0 up: ver=%#x/%#x/%#x cfg0=%#x cfg1=%#x lane=%#x settle=%u irq=%#x\n",
	    rd(p + 0x00), rd(p + 0x04), rd(p + 0x08), rd(p + 0x814), rd(p + 0x818),
	    rd(p + 0x81c), lmi_cc.settle, rd(p + 0x8b0));
	return 0;
}

static void
lmi_csiphy_down(void)
{
	vm_offset_t p;

	if (!lmi_cc.phy_up) {
		return;
	}
	p = ml_io_map(LMI_CSIPHY_PHYS(lmi_cc.phy_idx), 0x2000);
	if (p) {
		wr(p + 0x814, 0); wr(p + 0x818, 0); wr(p + 0x81c, 0); wr(p + 0x800, 0);
	}
	lmi_cc.phy_up = false;
}

/* Local ISP layout probe: proves AHB + GDSCR + the new clocks, and records the
 * versions this silicon reports before any path is configured. */
static int
lmi_isp_ids(void)
{
	vm_offset_t cpas = ml_io_map(LMI_CPAS_TOP, 0x1000);
	vm_offset_t ife = ml_io_map(LMI_IFELITE, 0x2200);
	uint32_t cpas_id = 0, ife_id = 0, bus_id = 0, csid_id = 0;

	if (!cpas || !ife) {
		return ENOMEM;
	}
	cpas_id = rd(cpas + 0x0);
	ife_id = rd(ife + 0x0);
	bus_id = rd(ife + 0x1a00);
	csid_id = rd(ife + 0x200);
	hakios_tl("lmi-str: CPAS=%#x IFE=%#x bus=%#x CSID=%#x\n", cpas_id, ife_id, bus_id, csid_id);
	if (cpas_id == ~0u || ife_id == ~0u || csid_id == ~0u) {
		return EIO;
	}
	return 0;
}

static int
lmi_clocks_prepare(unsigned phy_idx)
{
	vm_offset_t cc = ml_io_map(LMI_CAMCC_PHYS, LMI_CAMCC_SIZE);
	int rc;

	if (!cc) {
		return ENOMEM;
	}
	if ((rc = lmi_csi_vdd())) {
		hakios_tl("lmi-str: ldoa9 vote failed errno=%d\n", rc);
		return rc;
	}
	if ((rc = lmi_refgen(true))) {
		return rc;
	}
	if ((rc = lmi_clocks_up(cc, phy_idx))) {
		lmi_clocks_down(cc);
		(void)lmi_refgen(false);
		return rc;
	}


	if (LMI_FULL_IFE_CLK) {
		/* Bringing the full IFE480 up safely.  What reset the phone before:
		 * (a) a POLL_CFG_GDSCR power domain reports "on" at gdscr+4 bit16
		 *     (GDSC_POWER_UP_COMPLETE), not at gdscr bit31;
		 * (b) cam_cc_gdsc_clk (0xc16c) has to run before any GDSC is touched,
		 *     it is the power domain state machine's clock;
		 * (c) reading a block whose GDSC is off does not return an error: the
		 *     bus hangs and the NoC turns that into a whole-phone reset.
		 * So every step below is written and then read back, and the block is
		 * only read after its power domain and its ahb/areg clocks are up. */
		/* cam_cc_gdsc_clk's parent is cam_cc_xo_clk_src; without it the power
		 * domain state machine has no clock and its collapse bit is re-asserted. */
		wr(cc + 0xc158, (rd(cc + 0xc158) & ~0x371fu) | 0x1u);
		wr(cc + 0xc154, rd(cc + 0xc154) | 3u);
		(void)lmi_wait_bits(cc, 0xc154, 1u, 0, 1000);
		hakios_tl("lmi-str: full xo_clk_src cmd=%#x cfg=%#x\n", rd(cc + 0xc154), rd(cc + 0xc158));
		/* core_ahb and areg are branches under these two root generators; a
		 * branch whose parent is stopped writes 1 and reads back 0. */
		{
			static const struct { uint32_t cmd, cfg; const char *what; } ahb[] = {
				{ 0x7058, 0x705c, "slow_ahb" }, { 0x703c, 0x7040, "fast_ahb" },
			};

			for (unsigned i = 0; i < 2; ++i) {
				wr(cc + ahb[i].cfg, (rd(cc + ahb[i].cfg) & ~0x371fu) | 1u);
				wr(cc + ahb[i].cmd, rd(cc + ahb[i].cmd) | 3u);
				(void)lmi_wait_bits(cc, ahb[i].cmd, 1u, 0, 1000);
				delay(10);
				hakios_tl("lmi-str: full %s src cmd=%#x cfg=%#x\n",
				    ahb[i].what, rd(cc + ahb[i].cmd), rd(cc + ahb[i].cfg));
			}
		}
		static const struct { uint32_t reg, bit; const char *what; bool poll; } gates[] = {
			{ 0xc16c, 0, "gdsc_clk", true }, { 0xc0f4, 0, "cpas_ahb", true },
			{ 0xc114, 0, "camnoc_axi", true },
			/* BRANCH_HALT_DELAY: bit0 is not a readable enable (see the lite
			 * table's own poll=false for this register), so write and settle. */
			{ 0xc150, 0, "cpas_core_ahb", false },
		};
		bool ok = true;

		for (unsigned i = 0; i < sizeof(gates) / sizeof(gates[0]) && ok; ++i) {
			uint32_t v = rd(cc + gates[i].reg);

			wr(cc + gates[i].reg, v | 1u);
			if (!gates[i].poll) { delay(10); continue; }
			uint32_t w = rd(cc + gates[i].reg);

			if ((w & 1u) == 0 || (w & (1u << 31))) {
				hakios_tl("lmi-str: full %s %#x stuck at %#x\n", gates[i].what, gates[i].reg, w);
				ok = false;
			}
		}
		/* camnoc_axi's source, then the two power domains, each polled where
		 * the driver polls them. */
		if (ok) {
			wr(cc + 0xc0fc, (rd(cc + 0xc0fc) & ~0x371fu) | 0x1u);
			wr(cc + 0xc0f8, rd(cc + 0xc0f8) | 1u);
			(void)lmi_wait_bits(cc, 0xc0f8, 1u, 0, 1000);
		}
		/* Proof that a write to camcc lands at all: the wait fields of a GDSCR are
		 * plain configuration, nothing re-asserts them. If they do not change, the
		 * whole camcc window is being dropped and even "titan_top is up" is just
		 * the state the boot firmware left behind. */
		{
			uint32_t before = rd(cc + 0xa004);
			uint32_t probe = (before & ~(0xfu << 12)) | (0x2u << 12);
			uint32_t after;

			wr(cc + 0xa004, probe);
			after = rd(cc + 0xa004);
			hakios_tl("lmi-str: camcc write probe 0xa004 %#x -> %#x (wrote %#x): %s\n",
			    before, after, probe,
			    ((after >> 12) & 0xfu) == 0x2u ? "WRITES LAND" : "WRITES DROPPED");
		}
		if (ok && !lmi_full_gdsc(cc, 0xc144, 0xc148, "titan_top")) ok = false;
		/* ife_0's own ahb/areg gates first: its domain would not come up while
		 * they were shut. */
		if (ok) {
			wr(cc + 0xa088, (rd(cc + 0xa088) & ~(1u << 31)) | 1u);
			wr(cc + 0xa030, (rd(cc + 0xa030) & ~(1u << 31)) | 1u);
			delay(10);
			hakios_tl("lmi-str: full ife0 pre-gates ahb=%#x areg=%#x\n",
			    rd(cc + 0xa088), rd(cc + 0xa030));
		}
		/* Configure the block's own root generators before asking its power
		 * domain to come up: the domain's handshake samples them, and with them
		 * stopped the collapse bit is put straight back. */
		if (ok) {
			for (unsigned i = 0; i < 3; ++i) {
				static const struct { uint32_t cmd, cfg; } pre[] = {
					{ 0xa010, 0xa014 }, { 0xa040, 0xa044 }, { 0xa068, 0xa06c },
				};
				/* Root on the always-on TCXO (src 0, divide by 1) and assert
				 * CMD_ROOT_EN|CMD_UPDATE: a shared RCG stays parked (CMD bit31)
				 * if only UPDATE is written. */
				wr(cc + pre[i].cfg, (rd(cc + pre[i].cfg) & ~0x371fu) | 1u);
				wr(cc + pre[i].cmd, (rd(cc + pre[i].cmd) & ~(1u << 31)) | 3u);
				(void)lmi_wait_bits(cc, pre[i].cmd, 1u, 0, 1000);
				delay(10);
			}
			hakios_tl("lmi-str: full ife0 rcgs pre-set: a010=%#x a014=%#x a040=%#x a044=%#x a068=%#x a06c=%#x\n",
			    rd(cc + 0xa010), rd(cc + 0xa014), rd(cc + 0xa040),
			    rd(cc + 0xa044), rd(cc + 0xa068), rd(cc + 0xa06c));
		}
		if (ok && !lmi_full_gdsc(cc, 0xa004, 0xa008, "ife_0")) ok = false;
		if (ok) {
			/* The block's reset controller: release it if it is asserted. */
			uint32_t bcr = rd(cc + 0xa000);

			if (bcr & 1u) {
				wr(cc + 0xa000, bcr & ~1u);
				hakios_tl("lmi-str: full ife0 BCR released (%#x)\n", bcr);
			}
			for (unsigned i = 0; i < 3; ++i) {
				static const struct { uint32_t cmd, cfg; } rcgs[] = {
					{ 0xa010, 0xa014 }, { 0xa040, 0xa044 }, { 0xa068, 0xa06c },
				};
				uint32_t cmdcfg = (i == 0 ? (6u << 8) : (3u << 8)) | 1u;

				wr(cc + rcgs[i].cfg, (rd(cc + rcgs[i].cfg) & ~0x371fu) | cmdcfg);
				wr(cc + rcgs[i].cmd, rd(cc + rcgs[i].cmd) | 1u);
				(void)lmi_wait_bits(cc, rcgs[i].cmd, 1u, 0, 1000);
			}
			static const struct { uint32_t reg; const char *what; } brs[] = {
				{ 0xa088, "ife_0_ahb" }, { 0xa030, "ife_0_areg" }, { 0xa028, "ife_0_clk" },
				{ 0xa058, "ife_0_csid" }, { 0xa080, "ife_0_cphy_rx" }, { 0xa084, "ife_0_axi" },
			};
			for (unsigned i = 0; i < sizeof(brs) / sizeof(brs[0]); ++i) {
				wr(cc + brs[i].reg, (rd(cc + brs[i].reg) & ~(1u << 31)) | 1u);
				uint32_t w = rd(cc + brs[i].reg);

				hakios_tl("lmi-str: full %s %#x = %#x\n", brs[i].what, brs[i].reg, w);
				if (w & (1u << 31)) ok = false;
			}
		}
		lmi_cc.full_gd_saved = rd(cc + 0xa004);
		lmi_cc.full_gd_changed = true;
		hakios_tl("lmi-str: full ife0 up=%u gdsc top=%#x/%#x ife0=%#x/%#x\n",
		    ok ? 1u : 0u, rd(cc + 0xc144), rd(cc + 0xc148), rd(cc + 0xa004), rd(cc + 0xa008));
	}
	{
		/* Read-only: find the full IFE480's clock block offsets by comparing the
		 * camcc window around 0xa000 with the lite block at 0xc000 that we drive. */
		for (unsigned base = 0xa000; base < 0xa100; base += 0x40) {
			hakios_tl("lmi-str: camcc %#x: %#x %#x %#x %#x %#x %#x %#x %#x | %#x %#x %#x %#x %#x %#x %#x %#x\n",
			    base, rd(cc + base), rd(cc + base + 4), rd(cc + base + 8), rd(cc + base + 0xc),
			    rd(cc + base + 0x10), rd(cc + base + 0x14), rd(cc + base + 0x18), rd(cc + base + 0x1c),
			    rd(cc + base + 0x20), rd(cc + base + 0x24), rd(cc + base + 0x28), rd(cc + base + 0x2c),
			    rd(cc + base + 0x30), rd(cc + base + 0x34), rd(cc + base + 0x38), rd(cc + base + 0x3c));
		}
		for (unsigned base = 0xc000; base < 0xc040; base += 0x40) {
			hakios_tl("lmi-str: camcc(lite ref) %#x: %#x %#x %#x %#x %#x %#x %#x %#x | %#x %#x %#x %#x %#x %#x %#x %#x\n",
			    base, rd(cc + base), rd(cc + base + 4), rd(cc + base + 8), rd(cc + base + 0xc),
			    rd(cc + base + 0x10), rd(cc + base + 0x14), rd(cc + base + 0x18), rd(cc + base + 0x1c),
			    rd(cc + base + 0x20), rd(cc + base + 0x24), rd(cc + base + 0x28), rd(cc + base + 0x2c),
			    rd(cc + base + 0x30), rd(cc + base + 0x34), rd(cc + base + 0x38), rd(cc + base + 0x3c));
		}
	}
	if ((rc = lmi_isp_ids())) {
		lmi_clocks_down(cc);
		(void)lmi_refgen(false);
		return rc;
	}
	return 0;
}

static int
lmi_csiphy_prepare(unsigned phy_idx, bool cphy, unsigned settle)
{
	lmi_cc.phy_idx = phy_idx;
	lmi_cc.settle = settle ? settle : 0x22;
	return lmi_csiphy_up(phy_idx, cphy);
}

static void
lmi_stream_down(void)
{
	vm_offset_t cc = ml_io_map(LMI_CAMCC_PHYS, LMI_CAMCC_SIZE);

	lmi_csiphy_down();
	if (cc) {
		lmi_clocks_down(cc);
	}
	(void)lmi_refgen(false);
}
