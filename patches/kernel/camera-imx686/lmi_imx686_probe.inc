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
extern int umi_camera_sensor_start(vm_offset_t, vm_offset_t, unsigned, unsigned, unsigned, unsigned, unsigned, uint32_t, bool);
extern int umi_camera_sensor_wait(unsigned, int (*)(void));
extern int umi_camera_sensor_ife_arm(void);
extern int lmi_cam_alloc_ring(unsigned, unsigned, unsigned);
extern void lmi_cam_register_dev(void);
extern void lmi_ios_enable(void);
extern void lmi_ios_get_ae(uint32_t *, uint32_t *, uint32_t *);
extern bool lmi_ios_wait_wanted(void);
extern void lmi_ios_note_session_end(bool, bool);
extern void lmi_ios_request_quiesce(void);
extern void lmi_ios_set_af_state(bool, uint32_t);
extern void lmi_ios_set_sensor_params(uint32_t, uint32_t, uint32_t, uint32_t,
    uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
extern void lmi_ios_init_default_sensor(uint32_t);
extern uint32_t lmi_ios_active_req_sensor(void);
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
#include "lmi_ov13b10_tables.h"
#include "lmi_ov08a10_tables.h"
#include "lmi_s5k3t2_tables.h"
#include "lmi_imx686_frame.inc"

#define LMI_TILE_NORTH 0
#define LMI_TILE_SOUTH 1
struct lmi_sensor_desc {
	uint32_t id;
	const char *name;
	uint8_t slave;
	uint16_t id_reg, id_val;
	uint8_t phy_idx, lanes, settle;
	bool cphy, has_af, is_sony, is_samsung;
	uint32_t lane_cfg;
	uint8_t cci_sda, cci_scl;
	uint8_t rst_tile, rst_pin;
	uint8_t vana_tile, vana_pin;
	uint8_t cust_tile, cust_pin;
	uint8_t mclk_pin, mclk_idx;
	uint8_t vdig_rail, vio_rail;
	uint32_t width, height, stride, bayer, line_ns;
	uint32_t min_fl, def_fl, max_fl, def_exp, margin;
	uint32_t gain_unity, gain_max, def_gain;
	const struct lmi_sensor_entry *init_tbl; unsigned init_n;
	const struct lmi_sensor_entry *mode_tbl; unsigned mode_n;
	/* a second mode the wide camera can stream instead (cam_wide16=1): IMX686's 2x2 binned 4624x3472 */
	const struct lmi_sensor_entry *alt_tbl; unsigned alt_n;
	uint32_t alt_width, alt_height, alt_stride, alt_line_ns;
	uint32_t alt_min_fl, alt_def_fl, alt_max_fl, alt_def_exp;
	const struct lmi_sensor_entry *on_tbl;
	const struct lmi_sensor_entry *off_tbl;
};


/* cam_wide16=1: the wide camera streams its 2x2 binned 16MP mode (4624x3472) instead of the 2312x1300 one. */
static bool
lmi_wide16_on(void)
{
	static int32_t cached = -1;
	uint32_t on = 0;

	if (cached < 0) {
		cached = (PE_parse_boot_argn("cam_wide16", &on, sizeof(on)) && on != 0) ? 1 : 0;
	}
	return cached == 1;
}

static const struct lmi_sensor_desc lmi_sensors[4] = {
	{
		.id = 1, .name = "wide", .slave = LMI_IMX686_SLAVE,
		.id_reg = LMI_IMX686_ID_REG, .id_val = LMI_IMX686_ID,
		.phy_idx = 0, .lanes = 3, .settle = 0x0e, .cphy = true, .has_af = true, .is_sony = true,
		.lane_cfg = 0x210,
		.cci_sda = 101, .cci_scl = 102,
		.rst_tile = LMI_TILE_NORTH, .rst_pin = 109,
		.vana_tile = LMI_TILE_NORTH, .vana_pin = 12,
		.cust_tile = LMI_TILE_NORTH, .cust_pin = 11,
		.mclk_pin = 94, .mclk_idx = 0, .vdig_rail = 2, .vio_rail = 1,
		.width = 2312, .height = 1300, .stride = 2896, .bayer = 0, .line_ns = 5935,
		.min_fl = 0x15f0u, .def_fl = 0x15f0u, .max_fl = 0xfff0u, .def_exp = 0x15b0u, .margin = 64,
		.gain_unity = 32, .gain_max = 512, .def_gain = 128,
		.init_tbl = lmi_imx686_init, .init_n = 505,
		.mode_tbl = lmi_imx686_mode3, .mode_n = 108,
		.alt_tbl = lmi_imx686_mode1, .alt_n = 108,
		.alt_width = 4624, .alt_height = 3472, .alt_stride = 5792, .alt_line_ns = 9469,
		.alt_min_fl = 3520, .alt_def_fl = 3520, .alt_max_fl = 0xfff0u, .alt_def_exp = 3456,
		.on_tbl = lmi_imx686_stream_on, .off_tbl = lmi_imx686_stream_off,
	},
	{
		.id = 2, .name = "front", .slave = 0x56,
		.id_reg = 0x0000, .id_val = 0x3142,
		.phy_idx = 5, .lanes = 4, .settle = 0x13, .cphy = false, .has_af = false, .is_samsung = true,
		.lane_cfg = 0x3210,
		/* DT: qcom,cam-sensor@2 (csiphy5) has cci-master = 1 and no cci-device,
		 * so it sits on CCI0 master 1 = TLMM 103/104, not CCI1 (107/108). */
		.cci_sda = 103, .cci_scl = 104,
		.rst_tile = LMI_TILE_NORTH, .rst_pin = 93,
		.vana_tile = LMI_TILE_NORTH, .vana_pin = 15,
		.cust_tile = LMI_TILE_NORTH, .cust_pin = 0xff,
		.mclk_pin = 97, .mclk_idx = 3, .vdig_rail = 6, .vio_rail = 1,
		.width = 1280, .height = 720, .stride = 1600, .bayer = 1, .line_ns = 8400,
		.min_fl = 992, .def_fl = 3968, .max_fl = 0xfff0u, .def_exp = 3900, .margin = 16,
		.gain_unity = 32, .gain_max = 512, .def_gain = 128,
		.init_tbl = lmi_s5k3t2_init, .init_n = 281,
		.mode_tbl = lmi_s5k3t2_mode2, .mode_n = 66,
		.on_tbl = lmi_s5k3t2_stream_on, .off_tbl = lmi_s5k3t2_stream_off,
	},
	{
		.id = 3, .name = "ultra", .slave = 0x10,
		.id_reg = 0x300b, .id_val = 0x0d42,
		.phy_idx = 1, .lanes = 4, .settle = 0x13, .cphy = false, .has_af = false,
		.lane_cfg = 0x3210,
		.cci_sda = 107, .cci_scl = 108,
		.rst_tile = LMI_TILE_SOUTH, .rst_pin = 91,
		.vana_tile = LMI_TILE_SOUTH, .vana_pin = 63,
		.cust_tile = LMI_TILE_NORTH, .cust_pin = 0xff,
		.mclk_pin = 96, .mclk_idx = 2, .vdig_rail = 5, .vio_rail = 1,
		.width = 2104, .height = 1560, .stride = 2640, .bayer = 3, .line_ns = 10430,
		.min_fl = 1598, .def_fl = 3196, .max_fl = 0x7ff0u, .def_exp = 3100, .margin = 8,
		.gain_unity = 32, .gain_max = 496, .def_gain = 128,
		.init_tbl = lmi_ov13b10_init, .init_n = 127,
		.mode_tbl = lmi_ov13b10_mode1, .mode_n = 41,
		.on_tbl = lmi_ov13b10_stream_on, .off_tbl = lmi_ov13b10_stream_off,
	},
	{
		.id = 4, .name = "tele", .slave = 0x36,
		.id_reg = 0x300b, .id_val = 0x0841,
		.phy_idx = 4, .lanes = 4, .settle = 0x0e, .cphy = false, .has_af = false,
		.lane_cfg = 0x3210,
		.cci_sda = 101, .cci_scl = 102,
		.rst_tile = LMI_TILE_NORTH, .rst_pin = 92,
		.vana_tile = LMI_TILE_NORTH, .vana_pin = 15,
		.cust_tile = LMI_TILE_NORTH, .cust_pin = 0xff,
		.mclk_pin = 98, .mclk_idx = 4, .vdig_rail = 4, .vio_rail = 1,
		.width = 1632, .height = 1224, .stride = 2048, .bayer = 0, .line_ns = 11270,
		.min_fl = 2956, .def_fl = 2956, .max_fl = 0x7ff0u, .def_exp = 2900, .margin = 8,
		.gain_unity = 32, .gain_max = 496, .def_gain = 128,
		.init_tbl = lmi_ov08a10_init, .init_n = 232,
		.mode_tbl = NULL, .mode_n = 0,
		.on_tbl = lmi_ov08a10_stream_on, .off_tbl = lmi_ov08a10_stream_off,
	},
};
static const struct lmi_sensor_desc *lmi_active_desc = &lmi_sensors[0];
static vm_offset_t lmi_south;

static vm_offset_t
lmi_tile_pin(uint8_t tile, unsigned pin)
{
	return (tile == LMI_TILE_SOUTH ? lmi_south : lmi_tile) + 0x1000UL * pin;
}

static void
lmi_tile_gpio_out(uint8_t tile, unsigned pin, bool high)
{
	vm_offset_t p = lmi_tile_pin(tile, pin);
	uint32_t cfg = rd(p);
	wr(p + 4, high ? 2u : 0u);
	wr(p, ((cfg & ~0x3ffu) | 0x200u) | ((cfg & 0x800u) ? 0x1000u : 0));
}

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
	if (!cci.ready || !lmi_active_desc) return ENXIO;
	uint8_t sl = lmi_active_desc->slave;
	if (lmi_active_desc->is_sony) {
		uint32_t code = (gain_q32 <= 32u) ? 0u : (1024u - (1024u * 32u) / gain_q32);
		if (code > 0x03c0u) code = 0x03c0u;
		bool ok = lmi_sensor_write(sl, 0x0104, 1, 1);
		ok = ok && lmi_sensor_write(sl, 0x0340, (uint16_t)frame_lines, 2);
		ok = ok && lmi_sensor_write(sl, 0x0202, (uint16_t)exp_lines, 2);
		ok = ok && lmi_sensor_write(sl, 0x0204, (uint16_t)code, 2);
		ok = ok && lmi_sensor_write(sl, 0x0104, 0, 1);
		return ok ? 0 : EIO;
	}
	if (lmi_active_desc->is_samsung) {
		uint32_t code = gain_q32 < 32u ? 32u : (gain_q32 > 512u ? 512u : gain_q32);
		bool ok = lmi_sensor_write(sl, 0x0104, 1, 1);
		ok = ok && lmi_sensor_write(sl, 0x0340, (uint16_t)frame_lines, 2);
		ok = ok && lmi_sensor_write(sl, 0x0202, (uint16_t)exp_lines, 2);
		ok = ok && lmi_sensor_write(sl, 0x0204, (uint16_t)code, 2);
		ok = ok && lmi_sensor_write(sl, 0x0104, 0, 1);
		return ok ? 0 : EIO;
	}
	/* OmniVision OV13B10 / OV08A10: 0x380e/f VTS, 0x3501/2 exposure lines, 0x3508/9 gain. */
	uint32_t ov_gain = (gain_q32 < 32u ? 32u : gain_q32) << 3;
	if (ov_gain > 0x0f80u) ov_gain = 0x0f80u;
	bool ok = lmi_sensor_write(sl, 0x380e, (uint16_t)frame_lines, 2);
	ok = ok && lmi_sensor_write(sl, 0x3501, (uint16_t)exp_lines, 2);
	ok = ok && lmi_sensor_write(sl, 0x3508, (uint16_t)ov_gain, 2);
	return ok ? 0 : EIO;
}

static int
lmi_table_load_slave(uint8_t slave, const struct lmi_sensor_entry *table, unsigned count, const char *name)
{
	for (unsigned i = 0; i < count; ++i) {
		if (table[i].reg == 0x0000 && slave == 0x56) continue;
		if (!lmi_sensor_write(slave, table[i].reg, table[i].val, table[i].data_bytes)) {
			hakios_tl("lmi-id-v1 table %s stopped at %u/%u reg=%#06x\n", name, i, count, table[i].reg);
			return EIO;
		}
		if (table[i].delay_us) {
			if (table[i].delay_us >= 1000) delay_for_interval(table[i].delay_us / 1000, NSEC_PER_MSEC);
			else delay(table[i].delay_us);
		}
	}
	hakios_tl("lmi-id-v1 table %s wrote %u entries\n", name, count);
	return 0;
}

static int
lmi_table_load(const struct lmi_sensor_entry *table, unsigned count, const char *name)
{
	return lmi_table_load_slave(LMI_IMX686_SLAVE, table, count, name);
}

/* Wait for sensor standby before permitting the DMA owner to release its CB. */
static int
lmi_sensor_standby_checked(void)
{
	uint8_t mode = 0xff;
	if (!lmi_active_desc) return 0;
	if (lmi_table_load_slave(lmi_active_desc->slave, lmi_active_desc->off_tbl, 1, "off")) return EIO;
	delay_for_interval(30, NSEC_PER_MSEC);
	return lmi_sensor_read8(lmi_active_desc->slave, 0x0100, &mode) && !(mode & 1u) ? 0 : EIO;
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

static const struct lmi_sensor_desc *
lmi_desc_by_id(uint32_t id)
{
	for (unsigned i = 0; i < 4; ++i) {
		if (lmi_sensors[i].id == id) return &lmi_sensors[i];
	}
	return &lmi_sensors[0];
}

static uint32_t
lmi_parse_default_sensor(void)
{
	char sbuf[32] = {0};
	uint32_t val = 1;
	if (PE_parse_boot_argn("cam_sensor", sbuf, sizeof(sbuf))) {
		if (strcmp(sbuf, "front") == 0 || strcmp(sbuf, "s5k3t2") == 0 || strcmp(sbuf, "2") == 0) return 2;
		if (strcmp(sbuf, "ultra") == 0 || strcmp(sbuf, "ov13b10") == 0 || strcmp(sbuf, "3") == 0) return 3;
		if (strcmp(sbuf, "tele") == 0 || strcmp(sbuf, "ov08a10") == 0 || strcmp(sbuf, "4") == 0) return 4;
		if (strcmp(sbuf, "wide") == 0 || strcmp(sbuf, "imx686") == 0 || strcmp(sbuf, "1") == 0) return 1;
	} else if (PE_parse_boot_argn("cam_sensor", &val, sizeof(val)) && val >= 1 && val <= 4) {
		return val;
	}
	return 1;
}

static int
lmi_sensor_run_session(bool ios_mode, uint32_t sensor_id, bool probe_only)
{
#if LMI_TPG_TEST
	hakios_tl("lmi-id-v1 tpg-test begin (sensor sequence skipped)\n");
	(void)ios_mode; (void)sensor_id; (void)probe_only;
	int tpg_rc = umi_camera_tpg_lmi();
	hakios_tl("lmi-id-v1 tpg-test end rc=%d\n", tpg_rc);
	return tpg_rc;
#else
	const struct lmi_sensor_desc *desc = lmi_desc_by_id(sensor_id);
	uint32_t cci_sda = desc->cci_sda, cci_scl = desc->cci_scl;
	static vm_offset_t gcc_base, cc;
	uint8_t tiles[4] = { desc->rst_tile, desc->vana_tile, desc->cust_tile, LMI_TILE_NORTH };
	unsigned pins[4] = { desc->rst_pin, desc->vana_pin, desc->cust_pin, desc->mclk_pin };
	uint32_t cfg[4] = {0}, latch[4] = {0}, ahb0 = 0, xo0 = 0, gd = 0, rcfg = 0;
	bool pin_valid[4] = { true, true, desc->cust_pin != 0xff, true };
	bool arc = false, bus = false, domain = false, root = false, branch = false;
	bool dig = false, vio = false, pins_owned = false, cci_owned = false;
	bool stream_owned = false, path_owned = false, sensor_streaming = false, hf_owned = false;
	uint16_t id[2] = {0, 0};
	int rc = EIO, cleanup = 0;
	const char *where = "map";
	uint32_t stage = probe_only ? 3 : LMI_ID_STAGE;
	uint32_t mclk_cmd = 0x5000u + 0x1cu * desc->mclk_idx;
	uint32_t mclk_cfg = mclk_cmd + 4u;
	uint32_t mclk_cbcr = mclk_cmd + 0x18u;

	if (!ios_mode && !probe_only) (void)PE_parse_boot_argn("cam_stage", &stage, sizeof(stage));
	if (stage > 6) stage = 6;
	lmi_active_desc = desc;
	hakios_tl("lmi-id-v1 begin sensor=%s(%u) stage=%u ios=%u probe=%u\n",
	    desc->name, desc->id, stage, ios_mode, probe_only);
	{
		uint32_t ov_sda = 0, ov_scl = 0;
		if (PE_parse_boot_argn("cam_cci_sda", &ov_sda, sizeof(ov_sda)) && ov_sda >= 60 && ov_sda <= 120) {
			cci_sda = ov_sda;
		}
		if (PE_parse_boot_argn("cam_cci_scl", &ov_scl, sizeof(ov_scl)) && ov_scl >= 60 && ov_scl <= 120) {
			cci_scl = ov_scl;
		}
		if (cci_sda != desc->cci_sda || cci_scl != desc->cci_scl) {
			hakios_tl("lmi-probe: %s CCI pins overridden to %u/%u (default %u/%u)\n",
			    desc->name, cci_sda, cci_scl, desc->cci_sda, desc->cci_scl);
		}
	}
	if (!lmi_tile) lmi_tile = ml_io_map(LMI_CAM_TILE, 0x70000);
	if (!lmi_south) lmi_south = ml_io_map(0x0f500000UL, 0xa0000);
	if (!gcc_base) gcc_base = ml_io_map(0x00100000, 0xc000);
	if (!cc) cc = ml_io_map(LMI_CAMCC_PHYS, LMI_CAMCC_SIZE);
	if (!lmi_tile || !lmi_south || !gcc_base || !cc) { rc = ENOMEM; goto out; }
	for (unsigned i = 0; i < 4; ++i) {
		if (!pin_valid[i]) continue;
		vm_offset_t p = lmi_tile_pin(tiles[i], pins[i]);
		cfg[i] = rd(p); latch[i] = rd(p + 4) & 2u;
		if (cfg[i] == ~0u || (i != 3 && ((cfg[i] & 0x3cu) || ((cfg[i] & 512u) && latch[i])))) {
			hakios_tl("lmi-id-v1 pin-busy %s tile=%u gpio%u cfg=%#x out=%u\n",
			    desc->name, tiles[i], pins[i], cfg[i], latch[i] >> 1);
			where = "pin-busy"; rc = EBUSY; goto out;
		}
	}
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
	if (rd(cc + mclk_cbcr) & 1u) { rc = EBUSY; goto out; }
	gd = rd(cc + LMI_TITAN_TOP_GDSCR); rcfg = rd(cc + mclk_cfg);
	if (gd == ~0u || rcfg == ~0u) goto out;
	if (!(gd & 0x80000000u) && !(gd & 1u)) { where = "domain-transition"; rc = EBUSY; goto out; }
	if (!(gd & 0x80000000u)) {
		where = "power-domain"; domain = true;
		wr(cc + LMI_TITAN_TOP_GDSCR, gd & ~1u);
		if (!lmi_id_wait(cc + LMI_TITAN_TOP_GDSCR, 1u << 31, 1u << 31)) goto out;
	}
	where = "board-switches"; pins_owned = true;
	lmi_tile_gpio_out(tiles[0], pins[0], false); delay(1000);
	if (LMI_POWER_MASK & LMI_POWER_VANA) { lmi_tile_gpio_out(tiles[1], pins[1], true); delay(135); }
	if (pin_valid[2] && (LMI_POWER_MASK & LMI_POWER_CUSTOM1)) { lmi_tile_gpio_out(tiles[2], pins[2], true); delay(135); }
	where = "vdig";
	if (LMI_POWER_MASK & LMI_POWER_VDIG) {
		if ((rc = umi_rpmh_camera_vreg(desc->vdig_rail, true))) goto out;
		dig = true;
	}
	where = "vio";
	if (LMI_POWER_MASK & LMI_POWER_VIO) {
		if ((rc = umi_rpmh_camera_vreg(desc->vio_rail, true))) goto out;
		vio = true; delay(1000);
	}
	where = "mclk-update"; rc = EIO; root = true;
	wr(cc + mclk_cfg, (rcfg & ~0x371fu) | 1u);
	wr(cc + mclk_cmd, rd(cc + mclk_cmd) | 1u);
	if (!lmi_id_wait(cc + mclk_cmd, 1u, 0)) goto out;
	where = "mclk-branch"; branch = true;
	wr(cc + mclk_cbcr, rd(cc + mclk_cbcr) | 1u);
	if (!lmi_id_wait(cc + mclk_cbcr, 0x80000001u, 1u)) goto out;
	vm_offset_t pclk = lmi_tile_pin(LMI_TILE_NORTH, pins[3]);
	wr(pclk, (cfg[3] & ~0x3ffu) | (3u << 6) | (1u << 2) | ((cfg[3] & 0x800u) ? 0x1000u : 0));
	if ((rd(pclk) & 0x3ffu) != 0xc4u) { where = "mclk-pin"; goto out; }
	lmi_tile_gpio_out(tiles[0], pins[0], true); delay(3000);
	if (stage < 3) { where = "stage-2-only"; rc = 0; goto out; }
	where = "cci-idle";
	if (!cci_prepare_bus(cci_sda, cci_scl, LMI_CAM_TILE)) goto out;
	cci_owned = true;
	hakios_tl("lmi-probe: %s cci pins %u/%u idle sda=%u scl=%u\n", desc->name,
	    cci_sda, cci_scl, (unsigned)(rd(cci.sda + 4) & 1u), (unsigned)(rd(cci.scl + 4) & 1u));
	where = "cci-read";
	if (desc->is_samsung) { (void)lmi_sensor_write(desc->slave, 0x6028, 0x4000, 2); }
	for (unsigned i = 0; i < 2; ++i) {
		if (!lmi_sensor_read16(desc->slave, desc->id_reg, &id[i])) {
			id[i] = 0; break;
		}
	}
	rc = (id[0] == desc->id_val && id[1] == id[0]) ? 0 : ENODEV;
	hakios_tl("lmi-probe: %s slave=%#x reg=%#06x got=%#06x/%#06x expect=%#06x rc=%d\n",
	    desc->name, desc->slave, desc->id_reg, id[0], id[1], desc->id_val, rc);
	if (rc != 0 && cci.ready) {
		unsigned ack_n = 0;
		for (uint32_t a = 0x08; a <= 0x77; a++) {
			bool ack = cci_start() && cci_write((uint8_t)(a << 1)) == CCI_ACK;
			(void)cci_stop();
			if (ack) {
				ack_n++;
				hakios_tl("lmi-probe: %s bus ack at 7bit=%#04x (8bit=%#04x)\n",
				    desc->name, a, a << 1);
			}
		}
		hakios_tl("lmi-probe: %s bus scan on %u/%u found %u device(s)\n",
		    desc->name, cci_sda, cci_scl, ack_n);
	}
	if (probe_only || rc != 0) goto out;
	if (stage >= 4 && desc->id == 1) {
		uint16_t id_after = 0;
		where = "table-load";
		lmi_imx686_load_and_check(&id_after, &rc);
		id[0] = id_after;
	} else if (stage >= 4) {
		where = "sensor-init";
		rc = lmi_table_load_slave(desc->slave, desc->init_tbl, desc->init_n, desc->name);
	}
	if (stage >= 5 && rc == 0) {
		where = "clocks";
		rc = lmi_clocks_prepare(desc->phy_idx);
		stream_owned = rc == 0;
	}
	if (stage >= 6 && rc == 0) {
		vm_offset_t isp = ml_io_map(LMI_IFELITE, 0x2200);
		vm_offset_t csid_isp = isp ? isp + 0x200 : 0;
		const struct lmi_sensor_entry *mtbl = desc->mode_tbl;
		unsigned mn = desc->mode_n;
		uint32_t mw = desc->width, mh = desc->height, mst = desc->stride, mln = desc->line_ns;
		uint32_t mnf = desc->min_fl, mdf = desc->def_fl, mxf = desc->max_fl, mde = desc->def_exp;

		if (desc->id == 1 && desc->alt_tbl && lmi_wide16_on()) {
			mtbl = desc->alt_tbl; mn = desc->alt_n;
			mw = desc->alt_width; mh = desc->alt_height; mst = desc->alt_stride; mln = desc->alt_line_ns;
			mnf = desc->alt_min_fl; mdf = desc->alt_def_fl; mxf = desc->alt_max_fl; mde = desc->alt_def_exp;
			hakios_tl("lmi-cam: wide 16MP mode: %ux%u stride %u line_ns %u\n", mw, mh, mst, mln);
		}
		if (mtbl && mn) {
			where = "mode";
			rc = lmi_table_load_slave(desc->slave, mtbl, mn, "mode");
		}
		if (rc == 0 && isp) {
			lmi_ios_set_sensor_params(desc->id, desc->bayer, mnf, mdf,
			    mxf, mde, desc->margin, mln,
			    desc->gain_unity, desc->gain_max, desc->def_gain);
			where = "path-arm";
			rc = umi_camera_sensor_start(isp, csid_isp, mw, mh,
			    mst, desc->phy_idx, desc->lanes, desc->lane_cfg, desc->cphy);
			path_owned = rc == 0;
		} else if (!isp) {
			rc = ENOMEM;
		}
		if (path_owned && rc == 0) {
			for (unsigned n = 0; n < 4; n++) {
				if (rd(isp + 0x1c00u + n * 0x100u) & 1u) { rc = EBUSY; goto out; }
			}
			uint32_t hf = rd(gcc_base + 0xb02c);
			where = "hf-axi";
			if (hf == ~0u) { rc = EIO; goto out; }
			if (!(hf & 1u)) { hf_owned = true; wr(gcc_base + 0xb02c, hf | 1u); }
			if (!lmi_id_wait(gcc_base + 0xb02c, 0x80000001u, 1u)) { rc = ETIMEDOUT; goto out; }
		}
		if (rc == 0) { where = "ife-arm"; rc = umi_camera_sensor_ife_arm(); }
		if (rc == 0) { extern int umi_camera_sensor_csid_config(void); where = "csid-config"; rc = umi_camera_sensor_csid_config(); }
		if (rc == 0) { where = "csiphy"; rc = lmi_csiphy_prepare(desc->phy_idx, desc->cphy, desc->settle); }
		if (rc == 0) { extern int umi_camera_csid_clear(void); where = "csid-clear"; rc = umi_camera_csid_clear(); }
		if (rc == 0) { extern int umi_camera_sensor_rdi_rearm(void); where = "rdi-resume"; rc = umi_camera_sensor_rdi_rearm(); }
		if (rc == 0) {
			if (desc->id == 1) {
				(void)lmi_sensor_write(desc->slave, 0x0600, 0, 1);
				(void)lmi_sensor_write(desc->slave, 0x0601, 0, 1);
			}
			where = "gain";
			if (ios_mode) {
				uint32_t fl = desc->def_fl, exp = desc->def_exp, g = desc->def_gain;
				lmi_ios_get_ae(&fl, &exp, &g);
				if (lmi_imx686_set_ae(fl, exp, g)) { rc = EIO; goto out; }
				if (desc->has_af) lmi_af_up();
				else lmi_ios_set_af_state(false, 0);
			}
			where = "stream-on";
			rc = lmi_table_load_slave(desc->slave, desc->on_tbl, 1, "on") ? EIO : 0;
			sensor_streaming = rc == 0;
		}
		if (rc == 0) {
			where = "frame-wait";
			rc = umi_camera_sensor_wait(ios_mode ? 0 : 2000, lmi_sensor_standby_checked);
			sensor_streaming = false;
		}
		if (sensor_streaming) { (void)lmi_table_load_slave(desc->slave, desc->off_tbl, 1, "off"); sensor_streaming = false; }
	}
out:
	if (sensor_streaming) (void)lmi_table_load_slave(desc->slave, desc->off_tbl, 1, "off");
	if (path_owned && umi_camera_sensor_release()) cleanup = EIO;
	if (hf_owned) {
		wr(gcc_base + 0xb02c, rd(gcc_base + 0xb02c) & ~1u);
		(void)lmi_id_wait(gcc_base + 0xb02c, 0x80000001u, 0x80000000u);
	}
	if (stream_owned) lmi_stream_down();
	if (ios_mode) lmi_af_down();
	if (cci_owned) cci_restore();
	if (pins_owned) { lmi_tile_gpio_out(tiles[0], pins[0], false); delay(1000); }
	if (branch) {
		wr(cc + mclk_cbcr, rd(cc + mclk_cbcr) & ~1u);
		if (!lmi_id_wait(cc + mclk_cbcr, 0x80000001u, 0x80000000u)) cleanup = EIO;
	}
	if (root) {
		wr(cc + mclk_cfg, rcfg); wr(cc + mclk_cmd, rd(cc + mclk_cmd) | 1u);
		if (!lmi_id_wait(cc + mclk_cmd, 1u, 0)) cleanup = EIO;
	}
	if (vio && umi_rpmh_camera_vreg(desc->vio_rail, false)) cleanup = EIO;
	if (dig && umi_rpmh_camera_vreg(desc->vdig_rail, false)) cleanup = EIO;
	if (pins_owned) {
		if (pin_valid[2]) lmi_tile_gpio_out(tiles[2], pins[2], false);
		lmi_tile_gpio_out(tiles[1], pins[1], false);
		for (unsigned i = 4; i-- > 0;) {
			if (!pin_valid[i]) continue;
			vm_offset_t p = lmi_tile_pin(tiles[i], pins[i]);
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
	hakios_tl("lmi-id-v1 end sensor=%s step=%s rc=%d cleanup=%d id=%#06x/%#06x\n",
	    desc->name, where, rc, cleanup, id[0], id[1]);
	return rc ? rc : cleanup;
#endif
}

static int
lmi_imx686_verify(void)
{
	return lmi_sensor_run_session(false, lmi_parse_default_sensor(), false);
}

static void
lmi_popup_motor_guarded(bool raise)
{
	/* Safety interlock: requires explicit cam_popup_motor=1 boot-arg. */
	static bool up;
	uint32_t allow = 0;
	int rc;

	if (!PE_parse_boot_argn("cam_popup_motor", &allow, sizeof(allow)) || !allow) return;
	if (raise == up) return;
	hakios_popup_move_async(raise);   /* 540 ms of travel, in parallel with the session start */
	rc = 0;
	hakios_tl("lmi-popup: cam_popup_motor=1 raise=%u rc=%d\n", raise, rc);
	if (rc == 0) up = raise;
}

static void
lmi_probe_all_sensors(void)
{
	hakios_tl("lmi-probe-all: scanning all 4 K30 Pro Zoom camera sensors (motor untouched)\n");
	for (unsigned i = 0; i < 4; ++i) {
		int prc = lmi_sensor_run_session(false, lmi_sensors[i].id, true);
		hakios_tl("lmi-probe-all: %s(%u) rc=%d\n", lmi_sensors[i].name, lmi_sensors[i].id, prc);
	}
}

static void
lmi_imx686_ios_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t probe_all = 0;
	if (PE_parse_boot_argn("cam_probe_all", &probe_all, sizeof(probe_all)) && probe_all) {
		lmi_probe_all_sensors();
	}
	hakios_tl("lmi-cam: iOS camera server ready (default sensor=%u)\n", lmi_ios_active_req_sensor());
	while (lmi_ios_wait_wanted()) {
		uint32_t sid = lmi_ios_active_req_sensor();
		if (sid == 2) lmi_popup_motor_guarded(true);
		int rc = lmi_sensor_run_session(true, sid, false);
		if (sid == 2) lmi_popup_motor_guarded(false);
		if (rc != 0) {
			bool fatal = (rc == ETIMEDOUT);
			hakios_tl("lmi-cam: session(%u) ended with rc=%d fatal=%u\n", sid, rc, fatal);
			lmi_ios_note_session_end(fatal, !fatal);
			if (!fatal) delay_for_interval(500, NSEC_PER_MSEC);
		}
	}
	hakios_tl("lmi-cam: iOS camera server stopped\n");
	thread_terminate(current_thread());
}

static void
lmi_popup_probe_readonly(void)
{
	vm_offset_t west = ml_io_map(0x0f100000UL, 0xa0000);
	vm_offset_t south = ml_io_map(0x0f500000UL, 0xa0000);
	vm_offset_t north = lmi_tile ? lmi_tile : ml_io_map(LMI_CAM_TILE, 0x70000);
	static const struct { const char *name; uint8_t pin; } wpins[] = {
		{ "dir", 137 }, { "pwren", 153 }, { "mode1", 154 }, { "mode0", 158 },
	};
	static const struct { const char *name; uint8_t pin; } npins[] = {
		{ "front-rst", 93 }, { "tele-rst", 92 }, { "cci1-sda", 107 }, { "cci1-scl", 108 },
	};
	if (south) {
		vm_offset_t p = south + 0x1000UL * 70;
		hakios_tl("lmi-popup: sleep(south gpio70) cfg=%#x io=%#x\n", rd(p), rd(p + 4));
	}
	if (west) {
		for (unsigned i = 0; i < sizeof(wpins) / sizeof(wpins[0]); ++i) {
			vm_offset_t p = west + 0x1000UL * wpins[i].pin;
			hakios_tl("lmi-popup: %s(west gpio%u) cfg=%#x io=%#x\n",
			    wpins[i].name, wpins[i].pin, rd(p), rd(p + 4));
		}
	}
	if (north) {
		for (unsigned i = 0; i < sizeof(npins) / sizeof(npins[0]); ++i) {
			vm_offset_t p = north + 0x1000UL * npins[i].pin;
			hakios_tl("lmi-popup: %s(north gpio%u) cfg=%#x io=%#x\n",
			    npins[i].name, npins[i].pin, rd(p), rd(p + 4));
		}
	}
}

static void
lmi_imx686_ios_init(void)
{
	uint32_t popup_probe = 0;
	if (PE_parse_boot_argn("cam_popup_probe", &popup_probe, sizeof(popup_probe)) && popup_probe) {
		lmi_popup_probe_readonly();
	}
	uint32_t def_s = lmi_parse_default_sensor();
	lmi_ios_init_default_sensor(def_s);
	const struct lmi_sensor_desc *d = lmi_desc_by_id(def_s);
	thread_t thread;
	uint32_t rw = d->width, rh = d->height, rs = d->stride;

	if (d->id == 1 && d->alt_tbl && lmi_wide16_on()) {
		rw = d->alt_width; rh = d->alt_height; rs = d->alt_stride;
	}
	int alloc_rc = lmi_cam_alloc_ring(rw, rh, rs);
	hakios_tl("lmi-cam: prealloc ring (%s %ux%u) rc=%d\n", d->name, rw, rh, alloc_rc);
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
