/* Board-specific, one-shot transaction: rails, clocks, CCI bring-up, sensor register
 * table load. No CSI, no DMA. */
/* Must match the same knob in hakios.umi_camera_dma.c: it selects which ISP pair
 * the sensor path drives, so the glue maps the right blocks. */
#ifndef LMI_FULL_ISP
#define LMI_FULL_ISP	0
#endif

/* 1 = probe which full-IFE client blocks accept writes. */
#define LMI_PROBE_CLIENTS	0

/* How far the ID transaction goes: 1 = rails/clock only, 2 = sensor power too,
 * 3 = CCI read. Overridable at boot with cam_stage=. */
#ifndef LMI_ID_STAGE
#define LMI_ID_STAGE	6
#endif

/* Which rails the transaction votes: 1 = cx.lvl, 2 = mmcx.lvl. Both are the stock
 * camera path's votes; they are separable so one run can blame one of them. */
#define LMI_VOTE_CX	1u
#define LMI_VOTE_MMCX	2u
#ifndef LMI_VOTE_MASK
#define LMI_VOTE_MASK	LMI_VOTE_CX
#endif

/* Which sensor supplies this run switches on: one bit per rail so a reset can be
 * attributed to a single rail instead of the whole group. */
#define LMI_POWER_VANA		1u
#define LMI_POWER_CUSTOM1	2u
#define LMI_POWER_VDIG		4u
#define LMI_POWER_VIO		8u
#ifndef LMI_POWER_MASK
#define LMI_POWER_MASK	(LMI_POWER_VANA | LMI_POWER_CUSTOM1 | LMI_POWER_VDIG | LMI_POWER_VIO)
#endif

/* Stock values measured on the running phone: mmcx.lvl picks 128 (SVS_L1) while the
 * camera is open, cx.lvl stays at 256. Voting 64 (rest) under-volts the very rail that
 * feeds CamCC, which is what the earlier power-up attempts ran into. */
#define LMI_MMCX_LEVEL	128u
#define LMI_CX_LEVEL	256u

extern int umi_rpmh_level(const char *, uint32_t);
extern int umi_rpmh_camera_vreg(unsigned, bool);
extern int umi_rpmh_camera_arc_lookup(const char *, uint32_t, uint32_t *, uint32_t *);
extern void umi_rpmh_camera_arc_dump(void);
extern int umi_camera_tpg_lmi(void);
extern int umi_camera_sensor_release(void);
extern int lmi_cam_alloc_ring(unsigned, unsigned, unsigned);
extern void lmi_cam_register_dev(void);
extern void lmi_ios_enable(void);
extern void lmi_ios_get_ae(uint32_t *, uint32_t *, uint32_t *);
extern bool lmi_ios_wait_wanted(void);
extern void lmi_ios_note_session_end(bool, bool);
extern void lmi_ios_request_quiesce(void);
extern void lmi_ios_set_af_state(bool, uint32_t);
/* The CPAS ife2-rdi-all-wr port is on cam_hf_0 in the lmi device tree. */
#define LMI_SENSOR_HF_AXI 1

static int
lmi_arc_preflight(void)
{
	static const uint32_t probes[] = { 16, 32, 48, 64, 96, 128, 160, 192, 224, 256, 288, 320, 384, 448 };
	uint32_t addr = 0, sel = 0, addr2 = 0, sel2 = 0;
	int m = umi_rpmh_camera_arc_lookup("mmcx.lvl", LMI_MMCX_LEVEL, &addr, &sel);
	int c = umi_rpmh_camera_arc_lookup("cx.lvl", LMI_CX_LEVEL, &addr2, &sel2);
	hakios_tl("lmi-id-v1 db mmcx.lvl level=%u rc=%d address=%#x selector=%u\n", LMI_MMCX_LEVEL, m, addr, sel);
	hakios_tl("lmi-id-v1 db cx.lvl level=%u rc=%d address=%#x selector=%u\n", LMI_CX_LEVEL, c, addr2, sel2);
	/* The ARC aux list is the rail's own level table; a selector step marks an entry. */
	for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); ++i) {
		uint32_t a = 0, s = 0, a2 = 0, s2 = 0;
		int rm = umi_rpmh_camera_arc_lookup("mmcx.lvl", probes[i], &a, &s);
		int rcx = umi_rpmh_camera_arc_lookup("cx.lvl", probes[i], &a2, &s2);
		hakios_tl("lmi-id-v1 arc level=%u mmcx=%d/%u cx=%d/%u\n", probes[i], rm, s, rcx, s2);
	}
	umi_rpmh_camera_arc_dump();
	return m ? m : c;
}

/* Temporary switch: run the CSID test-generator frame path instead of the sensor
 * sequence, so the IFE/DMA/SMMU half can be proven on its own. */
/* The settle count the sensor's own module file gives this board's mode 3:
 * 0x0e, not the 0x22 the Mi 10 / OnePlus 8 reference code uses. */
#ifndef LMI_SETTLE
#define LMI_SETTLE	0x0e
#endif

/* 0 = tell the CSID the receiver is D-PHY even though the board wires C-PHY:
 * the test generator delivers its payload with a D-PHY receiver configuration
 * and this board's C-PHY receiver has never produced a byte. */
#ifndef LMI_SENSOR_CPHY
#define LMI_SENSOR_CPHY	true
#endif

#ifndef LMI_TPG_TEST
#define LMI_TPG_TEST	0
#endif

/* 1 = lengthen the frame (fewer frames a second) before streaming. */
#ifndef LMI_SLOW_FRAME
#define LMI_SLOW_FRAME	0
#endif
#ifndef LMI_SLOW_LINES
#define LMI_SLOW_LINES	8000u
#endif
/* 1 = ask the sensor for a 640x480 frame, so the DMA carries 1/12 of the data. */
#ifndef LMI_SMALL_FRAME
#define LMI_SMALL_FRAME	0
#endif

#include "lmi_imx686_tables.h"
#include "lmi_imx686_frame.inc"

static bool
lmi_sensor_write(uint8_t slave, uint16_t reg, uint16_t val, uint8_t data_bytes)
{
	bool ok;

	if (!cci.ready || slave > 0x7f || (data_bytes != 1 && data_bytes != 2)) {
		return false;
	}
	ok = cci_start() &&
	    cci_write((uint8_t)(slave << 1)) == CCI_ACK &&
	    cci_write((uint8_t)(reg >> 8)) == CCI_ACK &&
	    cci_write((uint8_t)reg) == CCI_ACK;
	if (ok && data_bytes == 2) {
		ok = cci_write((uint8_t)(val >> 8)) == CCI_ACK;
	}
	if (ok) {
		ok = cci_write((uint8_t)val) == CCI_ACK;
	}
	return cci_stop() && ok;
}

static bool
lmi_sensor_read8(uint8_t slave, uint16_t reg, uint8_t *value)
{
	bool ok;
	uint8_t byte = 0;

	if (!cci.ready || value == NULL || slave > 0x7f || !cci_start()) {
		return false;
	}
	ok = cci_write((uint8_t)(slave << 1)) == CCI_ACK &&
	    cci_write((uint8_t)(reg >> 8)) == CCI_ACK && cci_write((uint8_t)reg) == CCI_ACK &&
	    cci_start() && cci_write((uint8_t)((slave << 1) | 1)) == CCI_ACK &&
	    cci_read(&byte, false);
	if (!cci_stop() || !ok) {
		return false;
	}
	*value = byte;
	return true;
}

int lmi_imx686_set_ae(uint32_t frame_lines, uint32_t exp_lines, uint32_t gain_q32);
int lmi_imx686_set_focus(uint32_t pos);

#define LMI_AK7377_SLAVE 0x0fu
#define LMI_DW9800_SLAVE 0x0cu
enum lmi_af_kind { LMI_AF_NONE = 0, LMI_AF_AK7377, LMI_AF_DW9800 };
static enum lmi_af_kind lmi_af_kind;
static uint8_t lmi_af_slave;
static bool lmi_vaf_owned;
static bool lmi_af_active;
static uint32_t lmi_af_pos;
static unsigned lmi_af_log_n;

static bool
lmi_af_write(uint8_t slave, uint8_t reg, uint16_t val, uint8_t data_bytes)
{
	bool ok;
	if (!cci.ready || (data_bytes != 1 && data_bytes != 2)) return false;
	ok = cci_start() &&
	    cci_write((uint8_t)(slave << 1)) == CCI_ACK &&
	    cci_write(reg) == CCI_ACK;
	if (ok && data_bytes == 2) ok = cci_write((uint8_t)(val >> 8)) == CCI_ACK;
	if (ok) ok = cci_write((uint8_t)val) == CCI_ACK;
	return cci_stop() && ok;
}

static bool
lmi_af_read(uint8_t slave, uint8_t reg, uint8_t *buf, uint8_t data_bytes)
{
	bool ok;
	if (!cci.ready || buf == NULL || (data_bytes != 1 && data_bytes != 2)) return false;
	if (!cci_start()) return false;
	ok = cci_write((uint8_t)(slave << 1)) == CCI_ACK &&
	    cci_write(reg) == CCI_ACK &&
	    cci_start() &&
	    cci_write((uint8_t)((slave << 1) | 1)) == CCI_ACK;
	for (uint8_t i = 0; ok && i < data_bytes; ++i) {
		ok = cci_read(&buf[i], i + 1 < data_bytes);
	}
	return cci_stop() && ok;
}

static bool
lmi_af_write_pos(uint32_t pos)
{
	if (pos > 1023u) pos = 1023u;
	if (lmi_af_kind == LMI_AF_AK7377) {
		/* AK7377 has 12-bit DAC in reg 0x00..0x01 ([15:4]); scale 0..1023 -> 0..4092 << 4. */
		return lmi_af_write(lmi_af_slave, 0x00, (uint16_t)(pos << 6), 2);
	}
	if (lmi_af_kind == LMI_AF_DW9800) {
		return lmi_af_write(lmi_af_slave, 0x03, (uint16_t)pos, 2);
	}
	return false;
}

static void
lmi_af_up(void)
{
	uint8_t pre_ctrl = 0xff, ctrl = 0xff, pos_b[2] = { 0xff, 0xff };
	lmi_af_active = false;
	lmi_af_kind = LMI_AF_NONE;
	lmi_af_slave = 0;
	lmi_af_log_n = 0;
	if (umi_rpmh_camera_vreg(3, true) != 0) {
		hakios_tl("lmi-af: ldoc4 2800 mV failed; focus disabled\n");
		lmi_ios_set_af_state(false, 0);
		return;
	}
	lmi_vaf_owned = true;
	delay_for_interval(5, NSEC_PER_MSEC);

	/* Primary: AK7377 at 7-bit 0x0f (lmi_sunny_imx686_wide_mp_st). */
	(void)lmi_af_read(LMI_AK7377_SLAVE, 0x02, &pre_ctrl, 1);
	if (lmi_af_write(LMI_AK7377_SLAVE, 0x02, 0x00, 1)) {
		delay_for_interval(2, NSEC_PER_MSEC);
		if (lmi_af_write(LMI_AK7377_SLAVE, 0x00, (uint16_t)(0x012cu << 6), 2)) {
			delay_for_interval(10, NSEC_PER_MSEC);
			(void)lmi_af_read(LMI_AK7377_SLAVE, 0x02, &ctrl, 1);
			(void)lmi_af_read(LMI_AK7377_SLAVE, 0x00, pos_b, 2);
			lmi_af_kind = LMI_AF_AK7377;
			lmi_af_slave = LMI_AK7377_SLAVE;
			lmi_af_active = true;
			lmi_af_pos = 0x012cu;
			lmi_ios_set_af_state(true, lmi_af_pos);
			hakios_tl("lmi-af: AK7377 ready at %u (pre_ctrl=%#04x ctrl=%#04x raw=%#06x ldoc4 on)\n",
			    lmi_af_pos, pre_ctrl, ctrl, (unsigned)((pos_b[0] << 8) | pos_b[1]));
			return;
		}
	}

	/* Fallback: DW9800 at 7-bit 0x0c (lmi_sunny_imx686_wide). */
	if (lmi_af_write(LMI_DW9800_SLAVE, 0x02, 0x01, 1) &&
	    lmi_af_write(LMI_DW9800_SLAVE, 0x02, 0x00, 1)) {
		delay_for_interval(1, NSEC_PER_MSEC);
		if (lmi_af_write(LMI_DW9800_SLAVE, 0x02, 0x02, 1) &&
		    lmi_af_write(LMI_DW9800_SLAVE, 0x06, 0x40, 1) &&
		    lmi_af_write(LMI_DW9800_SLAVE, 0x07, 0x07, 1) &&
		    lmi_af_write(LMI_DW9800_SLAVE, 0x03, 0x0190u, 2)) {
			delay_for_interval(20, NSEC_PER_MSEC);
			if (lmi_af_write(LMI_DW9800_SLAVE, 0x03, 0x012cu, 2)) {
				lmi_af_kind = LMI_AF_DW9800;
				lmi_af_slave = LMI_DW9800_SLAVE;
				lmi_af_active = true;
				lmi_af_pos = 0x012cu;
				lmi_ios_set_af_state(true, lmi_af_pos);
				hakios_tl("lmi-af: DW9800 ready at %u (ldoc4 on)\n", lmi_af_pos);
				return;
			}
		}
	}

	hakios_tl("lmi-af: no actuator answered at 0x0f or 0x0c (ldoc4 on); scanning CCI0 m0...\n");
	for (uint8_t a = 0x08; a <= 0x77; ++a) {
		if (a == LMI_IMX686_SLAVE) continue;
		bool ack = cci_start() && cci_write((uint8_t)(a << 1)) == CCI_ACK;
		(void)cci_stop();
		if (ack) hakios_tl("lmi-af: CCI0 m0 ACK at 7bit=%#04x (8bit=%#04x)\n", a, a << 1);
	}
	(void)umi_rpmh_camera_vreg(3, false);
	lmi_vaf_owned = false;
	lmi_ios_set_af_state(false, 0);
}

static void
lmi_af_down(void)
{
	if (lmi_af_active && cci.ready) {
		while (lmi_af_pos > 0) {
			uint32_t next = lmi_af_pos > 48u ? lmi_af_pos - 48u : 0u;
			if (!lmi_af_write_pos(next)) break;
			lmi_af_pos = next;
			delay_for_interval(10, NSEC_PER_MSEC);
		}
		(void)lmi_af_write(lmi_af_slave, 0x02,
		    lmi_af_kind == LMI_AF_AK7377 ? 0x40 : 0x01, 1);
	}
	lmi_af_active = false;
	lmi_af_kind = LMI_AF_NONE;
	lmi_af_slave = 0;
	lmi_ios_set_af_state(false, 0);
	if (lmi_vaf_owned) {
		(void)umi_rpmh_camera_vreg(3, false);
		lmi_vaf_owned = false;
	}
}

int
lmi_imx686_set_focus(uint32_t pos)
{
	if (!lmi_af_active || !cci.ready) return ENXIO;
	if (pos > 1023u) pos = 1023u;
	if (!lmi_af_write_pos(pos)) return EIO;
	lmi_af_pos = pos;
	if (lmi_af_log_n < 12) {
		++lmi_af_log_n;
		hakios_tl("lmi-af: set_focus #%u pos=%u raw=%#06x\n", lmi_af_log_n, pos,
		    lmi_af_kind == LMI_AF_AK7377 ? (unsigned)(pos << 6) : (unsigned)pos);
	}
	return 0;
}


int
lmi_imx686_set_ae(uint32_t frame_lines, uint32_t exp_lines, uint32_t gain_q32)
{
	if (!cci.ready) return ENXIO;
	uint32_t code = (gain_q32 <= 32u) ? 0u : (1024u - (1024u * 32u) / gain_q32);
	if (code > 0x03c0u) code = 0x03c0u;
	bool ok = lmi_sensor_write(LMI_IMX686_SLAVE, 0x0104, 1, 1);
	ok = ok && lmi_sensor_write(LMI_IMX686_SLAVE, 0x0340, (uint16_t)frame_lines, 2);
	ok = ok && lmi_sensor_write(LMI_IMX686_SLAVE, 0x0202, (uint16_t)exp_lines, 2);
	ok = ok && lmi_sensor_write(LMI_IMX686_SLAVE, 0x0204, (uint16_t)code, 2);
	ok = ok && lmi_sensor_write(LMI_IMX686_SLAVE, 0x0104, 0, 1);
	return ok ? 0 : EIO;
}

static int
lmi_table_load(const struct lmi_sensor_entry *table, unsigned count, const char *name)
{
	for (unsigned i = 0; i < count; ++i) {
		if (!lmi_sensor_write(LMI_IMX686_SLAVE, table[i].reg, table[i].val, table[i].data_bytes)) {
			hakios_tl("lmi-id-v1 table %s stopped at %u/%u reg=%#06x\n", name, i, count, table[i].reg);
			return EIO;
		}
		if (table[i].delay_us) {
			delay(table[i].delay_us);
		}
	}
	hakios_tl("lmi-id-v1 table %s wrote %u entries\n", name, count);
	return 0;
}

/* Wait for sensor standby before permitting the DMA owner to release its CB. */
static int
lmi_sensor_standby_checked(void)
{
	uint8_t mode = 0xff;
	if (lmi_table_load(lmi_imx686_stream_off, 1, "off")) return EIO;
	delay_for_interval(30, NSEC_PER_MSEC);
	return lmi_sensor_read8(LMI_IMX686_SLAVE, 0x0100, &mode) && !(mode & 1u) ? 0 : EIO;
}

static void
lmi_imx686_load_and_check(uint16_t *id_after, int *rc)
{
	static const uint16_t want[] = { 0x034c, 0x034d, 0x034e, 0x034f, 0x0340, 0x0341, 0x0342, 0x0343 };
	static const uint8_t  expect[] = { 0x24, 0x20, 0x1b, 0x20, 0x1b, 0x7e, 0x28, 0x60 };
	uint16_t id = 0;
	int error = 0;
	unsigned bad = 0;

	error = lmi_table_load(lmi_imx686_init, 505, "init");
	if (!error) {
		error = lmi_table_load(lmi_imx686_mode0, 108, "mode0");
	}
	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); ++i) {
		uint8_t got = 0;

		if (!lmi_sensor_read8(LMI_IMX686_SLAVE, want[i], &got)) {
			hakios_tl("lmi-id-v1 tbl read %#06x: no answer\n", want[i]);
			bad++;
			continue;
		}
		if (got != expect[i]) {
			hakios_tl("lmi-id-v1 tbl read %#06x = %#04x (table wanted %#04x)\n", want[i], got, expect[i]);
			bad++;
		}
	}
	if (!lmi_sensor_read16(LMI_IMX686_SLAVE, LMI_IMX686_ID_REG, &id)) {
		id = 0;
	}
	hakios_tl("lmi-id-v1 tbl load rc=%d mismatches=%u id_after=%#06x\n", error, bad, id);
	*id_after = id;
	*rc = error ? error : (bad ? ENODEV : 0);
}

static bool
lmi_id_wait(vm_offset_t addr, uint32_t mask, uint32_t want)
{
	for (unsigned i = 0; i < 2000; ++i) {
		if ((rd(addr) & mask) == want) return true;
		delay(10);
	}
	return false;
}

static int
lmi_imx686_run_session(bool ios_mode)
{
#if LMI_TPG_TEST
	/* CSID test pattern -> IFE-lite -> SMMU -> memory, no sensor access at all. */
	hakios_tl("lmi-id-v1 tpg-test begin (sensor sequence skipped)\n");
	(void)ios_mode;
	int tpg_rc = umi_camera_tpg_lmi();
	hakios_tl("lmi-id-v1 tpg-test end rc=%d\n", tpg_rc);
	return tpg_rc;
#else
	/* Hold bus votes until after the last CamCC read. Save only registers that we own. */
	static vm_offset_t gcc_base, cc;
	static const unsigned pins[] = { LMI_PIN_RESET, LMI_PIN_VANA_SW, LMI_PIN_CUSTOM1_SW, LMI_PIN_MCLK0 };
	uint32_t cfg[4], latch[4], ahb0 = 0, xo0 = 0, gd = 0, rcfg = 0;
	bool arc = false, bus = false, domain = false, root = false, branch = false;
	bool dig = false, vio = false, pins_owned = false, cci_owned = false;
	bool stream_owned = false, path_owned = false, sensor_streaming = false, hf_owned = false;
	uint16_t id[2] = {0, 0};
	int rc = EIO, cleanup = 0;
	const char *where = "map";
	uint32_t stage = LMI_ID_STAGE;

	if (!ios_mode) (void)PE_parse_boot_argn("cam_stage", &stage, sizeof(stage));
	if (stage > 6) stage = 6;
	hakios_tl("lmi-id-v1 begin stage=%u ios=%u\n", stage, ios_mode);
	if (!lmi_tile) lmi_tile = ml_io_map(LMI_CAM_TILE, 0x70000);
	if (!gcc_base) gcc_base = ml_io_map(0x00100000, 0xc000);
	if (!cc) cc = ml_io_map(LMI_CAMCC_PHYS, LMI_CAMCC_SIZE);
	if (!lmi_tile || !gcc_base || !cc) { rc = ENOMEM; goto out; }
	for (unsigned i = 0; i < 4; ++i) {
		vm_offset_t p = lmi_tile + 0x1000UL * pins[i];
		cfg[i] = rd(p); latch[i] = rd(p + 4) & 2u;
		hakios_tl("lmi-id-v1 gpio%u cfg=%#x out=%u\n", pins[i], cfg[i], latch[i] >> 1);
		if (cfg[i] == ~0u || (i != 3 && ((cfg[i] & 0x3cu) || ((cfg[i] & 512u) && latch[i])))) {
			where = "pin-busy"; rc = EBUSY; goto out;
		}
	}
	if (!ios_mode) (void)lmi_arc_preflight();
	/* Stock keeps cx.lvl at 256 whenever the phone runs and lifts mmcx.lvl to 128 while a
	 * camera is open. Both rails parent the CamCC clock island, so voting them at the
	 * levels the stock camera path uses is the difference from the resets seen before. */
	where = "cx-acquire";
	if (LMI_VOTE_MASK & LMI_VOTE_CX) {
		if ((rc = umi_rpmh_level("cx.lvl", LMI_CX_LEVEL))) goto out;
	}
	where = "mmcx-acquire";
	if (LMI_VOTE_MASK & LMI_VOTE_MMCX) {
		if ((rc = umi_rpmh_level("mmcx.lvl", LMI_MMCX_LEVEL))) goto out;
		arc = true;
	}
	where = "gcc-bus"; rc = EIO;
	ahb0 = rd(gcc_base + 0xb008); xo0 = rd(gcc_base + 0xb040);
	if (ahb0 == ~0u || xo0 == ~0u) goto out;
	bus = true;
	wr(gcc_base + 0xb008, ahb0 | 1u); wr(gcc_base + 0xb040, xo0 | 1u); delay(10);
	if (!(rd(gcc_base + 0xb008) & 1u) || !(rd(gcc_base + 0xb040) & 1u)) goto out;
	where = "mclk-busy";
	if (rd(cc + 0x5018) & 1u) { rc = EBUSY; goto out; }
	gd = rd(cc + LMI_TITAN_TOP_GDSCR); rcfg = rd(cc + 0x5004);
	if (gd == ~0u || rcfg == ~0u) goto out;
	/* If collapse is already deasserted but the island is still off, ownership is ambiguous. */
	if (!(gd & 0x80000000u) && !(gd & 1u)) { where = "domain-transition"; rc = EBUSY; goto out; }
	if (!(gd & 0x80000000u)) {
		where = "power-domain"; domain = true;
		wr(cc + LMI_TITAN_TOP_GDSCR, gd & ~1u);
		if (!lmi_id_wait(cc + LMI_TITAN_TOP_GDSCR, 1u << 31, 1u << 31)) goto out;
	}
	if (stage < 2) { where = "stage-1-only"; rc = 0; goto out; }
	where = "board-switches"; pins_owned = true;
	lmi_gpio_out(pins[0], false); delay(1000);
	if (LMI_POWER_MASK & LMI_POWER_VANA) { lmi_gpio_out(pins[1], true); delay(135); }
	if (LMI_POWER_MASK & LMI_POWER_CUSTOM1) { lmi_gpio_out(pins[2], true); delay(135); }
	for (unsigned i = 0; i < 3; ++i) {
		vm_offset_t p = lmi_tile + 0x1000UL * pins[i];
		uint32_t state = rd(p + 4);
		bool driven = i == 0 || (i == 1 && (LMI_POWER_MASK & LMI_POWER_VANA)) ||
		    (i == 2 && (LMI_POWER_MASK & LMI_POWER_CUSTOM1));
		hakios_tl("lmi-id-v1 switch gpio%u cfg=%#x io=%#x\n", pins[i], rd(p), state);
		if (!driven) continue;
		if ((state & 2u) != (i ? 2u : 0u) || !(rd(p) & 512u)) goto out;
	}
	where = "ldof1";
	if (LMI_POWER_MASK & LMI_POWER_VDIG) {
		if ((rc = umi_rpmh_camera_vreg(2, true))) goto out;
		dig = true;
	}
	where = "ldof7";
	if (LMI_POWER_MASK & LMI_POWER_VIO) {
		if ((rc = umi_rpmh_camera_vreg(1, true))) goto out;
		vio = true; delay(1000);
	}
	where = "mclk-update"; rc = EIO; root = true;
	wr(cc + 0x5004, (rcfg & ~0x371fu) | 1u);
	wr(cc + 0x5000, rd(cc + 0x5000) | 1u);
	if (!lmi_id_wait(cc + 0x5000, 1u, 0)) goto out;
	where = "mclk-branch"; branch = true;
	wr(cc + 0x5018, rd(cc + 0x5018) | 1u);
	if (!lmi_id_wait(cc + 0x5018, 0x80000001u, 1u)) goto out;
	vm_offset_t pclk = lmi_tile + 0x1000UL * pins[3];
	wr(pclk, (cfg[3] & ~0x3ffu) | (3u << 6) | (1u << 2) | ((cfg[3] & 0x800u) ? 0x1000u : 0));
	if ((rd(pclk) & 0x3ffu) != 0xc4u) { where = "mclk-pin"; goto out; }
	hakios_tl("lmi-id-v1 MCLK branch=%#x GPIO94=%#x\n", rd(cc + 0x5018), rd(pclk));
	lmi_gpio_out(pins[0], true); delay(3000);
	if (stage < 3) { where = "stage-2-only"; rc = 0; goto out; }
	where = "cci-idle";
	if (!cci_prepare()) goto out;
	cci_owned = true;
	where = "cci-read";
	for (unsigned i = 0; i < 2; ++i) {
		if (!lmi_sensor_read16(LMI_IMX686_SLAVE, LMI_IMX686_ID_REG, &id[i])) goto out;
		hakios_tl("lmi-id-v1 sensor reg=0016 sample=%u value=%#06x\n", i, id[i]);
	}
	rc = (id[0] == LMI_IMX686_ID && id[1] == id[0]) ? 0 : ENODEV; where = "identify";
	if (stage >= 4 && rc == 0) {
		uint16_t id_after = 0;

		where = "table-load";
		lmi_imx686_load_and_check(&id_after, &rc);
		where = "table-verify";
		id[0] = id_after;
	}
	if (stage >= 5 && rc == 0) {
		where = "clocks";
		rc = lmi_clocks_prepare();
		stream_owned = rc == 0;
		if (stream_owned) {
			/* Compare the sensor clock path with uisp_probe() before arming any DMA. */
			hakios_tl("lmi-id-v1 axi-preflight hf_b02c=%#x sf_b030=%#x camnoc_c114=%#x stage=%u\n",
			    rd(gcc_base + 0xb02c), rd(gcc_base + 0xb030), rd(cc + 0xc114), stage);
		}
		if (rc) {
			hakios_tl("lmi-str: clock prepare failed errno=%d\n", rc);
		}
	}
#if LMI_PROBE_CLIENTS
	if (rc == 0) {
		/* Which client blocks of the full IFE480 accept a write? A marker in
		 * image_addr is enough: a live WM keeps it, an absent one returns 0. */
		vm_offset_t f = ml_io_map(0x0acb4000UL, 0x10000);

		if (f) {
			hakios_tl("lmi-probe: full ife ver=%#x titan=%#x\n", rd(f + 0x00), rd(f + 0x04));
			for (unsigned n = 0; n < 32; ++n) {
				uint32_t off = 0xac00u + 0x100u * n;
				uint32_t before = rd(f + off + 4);
				wr(f + off + 4, 0xcafe0000u | n);
				uint32_t after = rd(f + off + 4);
				if (after != before) {
					hakios_tl("lmi-probe: client %u (%#x) addr %#x -> %#x\n", n, off, before, after);
				}
			}
			hakios_tl("lmi-probe: done\n");
		}
	}
#endif
	if (stage >= 6 && rc == 0) {
		extern int umi_camera_sensor_start(vm_offset_t, vm_offset_t, unsigned, unsigned,
		    unsigned, unsigned, unsigned, uint32_t, bool);
		extern int umi_camera_sensor_wait(unsigned, int (*)(void));
		extern int umi_camera_sensor_ife_arm(void);
#if LMI_FULL_ISP
		vm_offset_t isp = ml_io_map(0x0acb4000UL, 0x10000);	/* ife0; csid0 sits at 0xacb5200 */
		vm_offset_t csid_isp = ml_io_map(0x0acb5200UL, 0x1000);

		/* Reading an unpowered block is what resets this phone: check the full
		 * IFE's version before writing anything and fall back to the lite pair if
		 * it does not answer. */
		if (isp) {
			uint32_t ver = rd(isp + 0x00), titan = rd(isp + 0x04);

			hakios_tl("lmi-str: full ife0 version %#x titan %#x\n", ver, titan);
			if (ver == 0 || ver == 0xffffffffu) {
				hakios_tl("lmi-str: the full IFE0 does not answer; using the lite pair\n");
				isp = ml_io_map(LMI_IFELITE, 0x2200);
				csid_isp = isp ? isp + 0x200 : 0;
			}
		}
#else
		vm_offset_t isp = ml_io_map(LMI_IFELITE, 0x2200);
		vm_offset_t csid_isp = isp ? isp + 0x200 : 0;
#endif

		where = "mode3";
		rc = lmi_table_load(lmi_imx686_mode3, 108, "mode3");
#if LMI_SLOW_FRAME
		/* Frame length lines: 8000 instead of the mode's ~1350, so a frame takes
		 * ~6x longer. If the write master is starved by the frame rate, this is
		 * what gives it room. */
		if (rc == 0) {
			(void)lmi_sensor_write(LMI_IMX686_SLAVE, 0x0340, (uint8_t)(LMI_SLOW_LINES >> 8), 1);
			(void)lmi_sensor_write(LMI_IMX686_SLAVE, 0x0341, (uint8_t)(LMI_SLOW_LINES & 0xff), 1);
			hakios_tl("lmi-id-v1 frame length set to %u lines\n", (unsigned)LMI_SLOW_LINES);
		}
#endif
#if LMI_SMALL_FRAME
		/* Shrink the sensor's output to a small frame: separates "write master
		 * cannot carry 3.7 MB" from "the CSID never delivers the data". */
		if (rc == 0) {
			/* A 640x480 frame: the crop window, the output size and the line
			 * length all have to agree, or the sensor keeps its mode's size. */
			static const struct { uint16_t reg, val; } small[] = {
				{ 0x0342, 0x0a00 },	/* line length in pixels */
				{ 0x0344, 0x0000 }, { 0x0346, 0x027f },	/* X start / end */
				{ 0x0348, 0x0000 }, { 0x034a, 0x01df },	/* Y start / end */
				{ 0x034c, 0x0280 }, { 0x034e, 0x01e0 },	/* X / Y output size */
			};

			for (unsigned i = 0; i < sizeof(small) / sizeof(small[0]); ++i) {
				(void)lmi_sensor_write(LMI_IMX686_SLAVE, small[i].reg,
				    (uint8_t)(small[i].val >> 8), 1);
				(void)lmi_sensor_write(LMI_IMX686_SLAVE, small[i].reg + 1,
				    (uint8_t)(small[i].val & 0xff), 1);
			}
			hakios_tl("lmi-id-v1 sensor shrunk to 640x480 (line %#x)\n", 0x0a00);
		}
#endif
		if (rc == 0 && isp) {
			where = "path-arm";
#if LMI_SMALL_FRAME
			rc = umi_camera_sensor_start(isp, csid_isp, 640, 480, 800, 0, 3, 0x210, true);
#else
			rc = umi_camera_sensor_start(isp, csid_isp, LMI_MODE3_WIDTH, LMI_MODE3_HEIGHT,
			    LMI_MODE3_STRIDE, 0, 3, 0x210, LMI_SENSOR_CPHY);
#endif
			path_owned = rc == 0;
		} else if (!isp) {
			rc = ENOMEM;
		}
/* 1 = do not configure the IFE or its write master at all: this tells whether
 * the bus's "frame complete" bit belongs to the write master or to the camif. */
/* 1 = halt and resume the RDI once the bus is armed, so the path starts in the
 * same order the working test-generator path uses. */
/* 1 = hold the RDI in halt through the PHY bring-up and resume it as the very
 * last write before stream-on, which is where the vendor driver does it. */
#ifndef LMI_RDI_RESUME_LAST
#define LMI_RDI_RESUME_LAST	1
#endif
#ifndef LMI_RDI_REARM_AFTER_IFE
#define LMI_RDI_REARM_AFTER_IFE	0
#endif
/* 1 = clear the CSID RX/RDI status after the PHY is up and before stream-on,
 * which is where both reference implementations do it. */
#ifndef LMI_CSID_CLEAR_BEFORE_STREAM
#define LMI_CSID_CLEAR_BEFORE_STREAM	1
#endif
#ifndef LMI_SKIP_WM_ARM
#define LMI_SKIP_WM_ARM	0
#endif
		if (path_owned && rc == 0 && LMI_SENSOR_HF_AXI) {
			/* The CB is installed; verify all four lite writers are idle before enabling its external port. */
			for (unsigned n = 0; n < 4; n++) {
				if (rd(isp + 0x1c00u + n * 0x100u) & 1u) { rc = EBUSY; goto out; }
			}
			uint32_t hf = rd(gcc_base + 0xb02c);
			where = "hf-axi";
			if (hf == ~0u) { rc = EIO; goto out; }
			if (!(hf & 1u)) {
				hf_owned = true;
				wr(gcc_base + 0xb02c, hf | 1u);
			}
			if (!lmi_id_wait(gcc_base + 0xb02c, 0x80000001u, 1u)) {
				rc = ETIMEDOUT; goto out;
			}
		}
		if (path_owned) hakios_tl("lmi-id-v1 HF test=%u before WM hf=%#x sf=%#x\n", LMI_SENSOR_HF_AXI,
		    rd(gcc_base + 0xb02c), rd(gcc_base + 0xb030));
#if !LMI_SKIP_WM_ARM
		if (rc == 0) {
			where = "ife-arm";
			rc = umi_camera_sensor_ife_arm();
		}
#endif
#if LMI_CSID_CONFIG_AFTER_IFE
		/* The reference order: the IFE reset and bus init first, then the
		 * receiver and RDI0, then the write master, then the PHY. */
		if (rc == 0) {
			extern int umi_camera_sensor_csid_config(void);

			where = "csid-config";
			rc = umi_camera_sensor_csid_config();
		}
#endif
		if (rc == 0) {
			where = "csiphy";
			rc = lmi_csiphy_prepare(LMI_SETTLE);
		}
#if LMI_CSID_CLEAR_BEFORE_STREAM
		/* The reference order is: configure, clear the CSID's latched status,
		 * then start the sensor. */
		if (rc == 0) {
			extern int umi_camera_csid_clear(void);

			where = "csid-clear";
			rc = umi_camera_csid_clear();
		}
#endif
#if LMI_RDI_RESUME_LAST
		/* Vendor order: the receiver, the camif, the write master and its first
		 * address are all up before the RDI is resumed; the resume is the last
		 * register write ahead of the sensor's stream-on. */
		if (rc == 0) {
			where = "rdi-resume";
			extern int umi_camera_sensor_rdi_rearm(void);

			rc = umi_camera_sensor_rdi_rearm();
		}
#endif
		if (rc == 0) {
			/* Scene capture, then a deliberate analog-gain boost: the lit run was still
			 * pinned near the black level, so prove the gain path moves the picture. */
			uint8_t pat = 0xff;
			where = "scene-select";
			if (!lmi_sensor_write(LMI_IMX686_SLAVE, 0x0600, 0, 1) ||
			    !lmi_sensor_write(LMI_IMX686_SLAVE, 0x0601, 0, 1) ||
			    !lmi_sensor_read8(LMI_IMX686_SLAVE, 0x0601, &pat) || pat) { rc = EIO; goto out; }
			hakios_tl("lmi-id-v1 scene select 0601=%#x\n", pat);
			where = "gain";
			if (ios_mode) {
				uint32_t fl = 0x15f0u, exp = 0x15b0u, g = 128u;
				lmi_ios_get_ae(&fl, &exp, &g);
				if (lmi_imx686_set_ae(fl, exp, g)) { rc = EIO; goto out; }
				lmi_af_up();
			} else {
				/* Sony gain code: 1024 - 1024/gain, so 0x0380 is about 8x. */
				if (!lmi_sensor_write(LMI_IMX686_SLAVE, 0x0204, 0x03, 1) ||
				    !lmi_sensor_write(LMI_IMX686_SLAVE, 0x0205, 0x80, 1)) { rc = EIO; goto out; }
				{
					uint8_t g0 = 0, g1 = 0;
					(void)lmi_sensor_read8(LMI_IMX686_SLAVE, 0x0204, &g0);
					(void)lmi_sensor_read8(LMI_IMX686_SLAVE, 0x0205, &g1);
					hakios_tl("lmi-id-v1 gain 0205:0204=%#04x (about %.1fx)\n",
					    (g0 << 8) | g1, 1024.0 / (1024.0 - ((g0 << 8) | g1)));
				}
			}
			where = "stream-on";
			rc = lmi_table_load(lmi_imx686_stream_on, 1, "on") ? EIO : 0;
			sensor_streaming = rc == 0;
		}
		if (rc == 0) {
			where = "frame-wait";
			rc = umi_camera_sensor_wait(ios_mode ? 0 : 2000, lmi_sensor_standby_checked);
			/* wait issues stream-off before validating the DMA buffer. */
			sensor_streaming = false;
		}
		if (sensor_streaming) {
			(void)lmi_table_load(lmi_imx686_stream_off, 1, "off");
			sensor_streaming = false;
		}
		(void)path_owned;
	}
out:
	if (sensor_streaming) (void)lmi_table_load(lmi_imx686_stream_off, 1, "off");
	if (path_owned && umi_camera_sensor_release()) cleanup = EIO;
	if (hf_owned) {
		wr(gcc_base + 0xb02c, rd(gcc_base + 0xb02c) & ~1u);
		if (!lmi_id_wait(gcc_base + 0xb02c, 0x80000001u, 0x80000000u)) cleanup = EIO;
		hakios_tl("lmi-id-v1 hf restore b02c=%#x\n", rd(gcc_base + 0xb02c));
	}
	if (stream_owned) lmi_stream_down();
	if (ios_mode) lmi_af_down();
	if (cci_owned) cci_restore();
	if (pins_owned) { lmi_gpio_out(pins[0], false); delay(1000); }
	if (branch) {
		wr(cc + 0x5018, rd(cc + 0x5018) & ~1u);
		if (!lmi_id_wait(cc + 0x5018, 0x80000001u, 0x80000000u)) cleanup = EIO;
	}
	if (root) {
		wr(cc + 0x5004, rcfg); wr(cc + 0x5000, rd(cc + 0x5000) | 1u);
		if (!lmi_id_wait(cc + 0x5000, 1u, 0)) cleanup = EIO;
	}
	if (vio && umi_rpmh_camera_vreg(1, false)) cleanup = EIO;
	if (dig && umi_rpmh_camera_vreg(2, false)) cleanup = EIO;
	if (pins_owned) {
		lmi_gpio_out(pins[2], false); lmi_gpio_out(pins[1], false);
		for (unsigned i = 4; i-- > 0;) {
			vm_offset_t p = lmi_tile + 0x1000UL * pins[i];
			wr(p + 4, latch[i]); wr(p, cfg[i]);
			if ((rd(p) & 0x13ffu) != (cfg[i] & 0x13ffu) || (rd(p+4) & 2u) != latch[i]) cleanup = EIO;
		}
	}
	bool domain_ok = true;
	if (domain) {
		wr(cc + LMI_TITAN_TOP_GDSCR, rd(cc + LMI_TITAN_TOP_GDSCR) | 1u);
		domain_ok = lmi_id_wait(cc + LMI_TITAN_TOP_GDSCR, 1u << 31, 0);
		if (!domain_ok) cleanup = EIO;
	}
	if (bus && domain_ok) {
		wr(gcc_base+0xb040, (rd(gcc_base+0xb040) & ~1u) | (xo0 & 1u));
		wr(gcc_base+0xb008, (rd(gcc_base+0xb008) & ~1u) | (ahb0 & 1u));
	}
	if (arc && domain_ok && umi_rpmh_level("mmcx.lvl", 0)) cleanup = EIO;
	hakios_tl("lmi-id-v1 end step=%s rc=%d cleanup=%d id=%#06x/%#06x\n", where, rc, cleanup, id[0], id[1]);
	return rc ? rc : cleanup;
#endif
}

static int
lmi_imx686_verify(void)
{
	return lmi_imx686_run_session(false);
}

static void
lmi_imx686_ios_thread(__unused void *parameter, __unused wait_result_t result)
{
	hakios_tl("lmi-cam: iOS camera server ready\n");
	while (lmi_ios_wait_wanted()) {
		int rc = lmi_imx686_run_session(true);
		if (rc != 0) {
			bool fatal = (rc == ETIMEDOUT);
			hakios_tl("lmi-cam: session ended with rc=%d fatal=%u\n", rc, fatal);
			lmi_ios_note_session_end(fatal, !fatal);
			if (!fatal) delay_for_interval(500, NSEC_PER_MSEC);
		}
	}
	hakios_tl("lmi-cam: iOS camera server stopped\n");
	thread_terminate(current_thread());
}

static void
lmi_imx686_ios_init(void)
{
	thread_t thread;
	int alloc_rc = lmi_cam_alloc_ring(LMI_MODE3_WIDTH, LMI_MODE3_HEIGHT, LMI_MODE3_STRIDE);
	hakios_tl("lmi-cam: prealloc ring rc=%d\n", alloc_rc);
	if (alloc_rc) {
		lmi_ios_enable();
		lmi_ios_note_session_end(true, false);
		return;
	}
	lmi_ios_enable();
	lmi_cam_register_dev();
	if (kernel_thread_start(lmi_imx686_ios_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static void
lmi_imx686_quiesce(void)
{
	lmi_ios_request_quiesce();
}
