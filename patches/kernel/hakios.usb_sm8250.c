/*
 * The SM8250's (Xiaomi lmi / Redmi K30 Pro) side of the USB device link for hakios.usb.c.
 *
 * The SoC has one DWC3 wrapper at 0xa600000 (core at +0xc100.., QSCRATCH at +0xf8800) and one USB2 High-Speed
 * PHY: the Synopsys femto HS PHY at 0x88e3000 (qcom,usb-hsphy-snps-femto), with its EUD enable register at
 * 0x88e2000. The board DT (lmi-live.dts; lmi dtbo-04 fragment@80) disables the QMP SuperSpeed/DP combo PHY at
 * 0x88e8000 and caps the link at high speed, so that PHY is never read or written here. There is no eUSB2.
 *
 * Where the numbers come from (all read, none guessed):
 *   - lmi live DT (lmi-live.dts:18291-18413, 18366-18380): base addresses, lengths, the HS PHY's supplies, reset
 *     GCC_QUSB2PHY_PRIM_BCR and param-override seq <0xc5 0x6c 0xe3 0x70 0x2c 0x74> (value, offset pairs).
 *   - downstream lmi-q-oss 7895144 drivers/usb/phy/phy-msm-snps-hs.c:27-78 (register offsets and bits), :297-314
 *     (msm_usb_write_readback), :316-331 (reset assert / 100-150 us / deassert), :346-474 (msm_hsphy_init, the
 *     sequence copied below row for row as R3 §4.2 numbered it).
 *   - drivers/usb/dwc3/{core.h,core.c,gadget.c} as tabulated in R3 §3.2 (offsets) and §8.3 (what survives the core
 *     soft reset in DWC3).
 *   - drivers/clk/qcom/gcc-kona.c:1660-1785, 3768-3822, 3920-3936, 4268-4311 (GCC offsets of the six USB0
 *     branches, USB30_PRIM_BCR, QUSB2PHY_PRIM_BCR), clk-branch.c:50-79 (bit31 CLK_OFF for clk_branch2_ops, which
 *     these six use), gdsc-regulator.c:27-37,205-370 (bit0 SW_COLLAPSE, bit31 PWR_ON), reset.c:31-56.
 *   - drivers/usb/dwc3/dwc3-msm.c:2640-2690 (resume order: TCXO, GDSC, core reset, sleep, iface, core, utmi, bus).
 *
 * What this glue writes, and when:
 *   look()     read only, nothing written at all.
 *   phy_on()   EUD==0 check; GCC QUSB2PHY_PRIM_BCR bit0 1 -> 120 us -> 0; then the 15 write-readback steps and 3
 *              param-override writes of msm_hsphy_init(), each read back under its mask. The DWC3's own registers
 *              are not touched here (hakios.usb.c does those in its step 3).
 *              GCC/GDSC writes beyond the PHY reset happen only when usb_gadget_clk=1 (USB_GLUE_CLK), i.e. only in
 *              phy_on(), which hakios.usb.c calls at step >= 2: GDSC on if bit31 is 0, USB30_PRIM_BCR assert/deassert,
 *              then the six GCC branches in the downstream resume order. Clock *rates* are not reprogrammed.
 *              Without the flag the boot's GCC/GDSC state is left exactly as it is (the normal case: UEFI has USB
 *              running, so they are on).
 *   phy_off()  VBUS valid force removed, PHY suspended, GCC PHY reset left asserted.
 *
 * Regulators (PM8150 L5/L12/L2): not touched. sat179 has a direct RPMh TCS write precedent (bsd/dev/hakios.adsp.c
 * rail_position()/rails(), RSC 0x18220000, TCS0, cmd-db 0x80860000) but no regulator API, and the PMIC5 VRM vote
 * encoding / cmd-db resource names for these three LDOs were not verified; voting from here would be a guess.
 * The boot's votes are relied on (UEFI keeps USB running, R6); usb_gadget_ldo=1 only says so in the log.
 *
 * Every read and write is said through the caller's say() so that a boot with only the loader log (oem log) still
 * shows the whole sequence; lines are kept short because hakios_tl()'s buffer is 192 bytes.
 */
#include <stdint.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include "hakios.usb_glue.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void delay(int usec);
extern int usb_quiesce_probe;   /* test: phy_off write limit (3..7 -> writes 1..5); -1 normal */

/* ---- addresses (R3 §2.2, §3.1, §5) --------------------------------------------------------------- */

#define DWC3_PA                 0xa600000ULL
#define DWC3_SIZE               0x100000u   /* wrapper window; the DWC3 core node is 0xd93c long */
#define HS_PHY_PA               0x88e3000ULL
#define HS_PHY_SIZE             0x1000u     /* DT reg 0x110; one page */
#define EUD_PA                  0x88e2000ULL
#define EUD_SIZE                0x1000u     /* DT reg 4; one page */

/* GCC is 0x100000..0x2f0000; only these three pages are touched by USB0. */
#define GCC_CORE_PA             0x10f000ULL /* USB30_PRIM_BCR, GDSC, the branch registers of §5.1 */
#define GCC_PHY_PA              0x112000ULL /* QUSB2PHY_PRIM_BCR */
#define GCC_XO_PA               0x18c000ULL /* USB3_SEC_CLKREF_EN (+0x8c010) */
#define GCC_PAGE_SIZE           0x1000u

/* offsets in the GCC pages */
#define GCC_USB30_PRIM_BCR      0x000u      /* gcc-kona.c:4303 -> 0xf000 + 0x100000 */
#define GCC_GDSC_USB30_PRIM     0x004u      /* lmi.dts gdsc@10f004 */
#define GCC_CLK_CORE_MASTER     0x010u      /* GCC_USB30_PRIM_MASTER_CLK, 182 */
#define GCC_CLK_SLEEP           0x018u      /* GCC_USB30_PRIM_SLEEP_CLK, 187 */
#define GCC_CLK_MOCK_UTMI       0x01cu      /* GCC_USB30_PRIM_MOCK_UTMI_CLK, 184 */
#define GCC_CLK_CFG_NOC_IFACE   0x07cu      /* GCC_CFG_NOC_USB3_PRIM_AXI_CLK, 15 (DT iface_clk) */
#define GCC_CLK_AGGRE_BUS       0x080u      /* GCC_AGGRE_USB3_PRIM_AXI_CLK, 8 (DT bus_aggr_clk) */
#define GCC_CLK_SEC_CLKREF      0x010u      /* GCC_USB3_SEC_CLKREF_EN, 199 (DT xo), in the 0x18c000 page */
#define GCC_QUSB2PHY_PRIM_BCR   0x000u      /* in the 0x112000 page; id 27 -> 0x12000 + 0x100000 */

#define GCC_CBCR_ENABLE         (1u << 0)   /* clk-branch: enable_reg bit0 */
#define GCC_CBCR_OFF            (1u << 31)  /* clk_branch2_ops status: set while the branch is off (clk-branch.c:50) */
#define GDSC_SW_COLLAPSE        (1u << 0)   /* gdsc-regulator.c:34 */
#define GDSC_HW_CONTROL         (1u << 1)   /* gdsc-regulator.c:33 */
#define GDSC_PWR_ON             (1u << 31)  /* gdsc-regulator.c:27 */

/* ---- DWC3 registers, offsets from 0xa600000 (R3 §3.2 / §3.3) ------------------------------------ */

#define GCTL                    0xc110u
#define GSNPSID                 0xc120u
#define GUCTL                   0xc12cu
#define GHWPARAMS0              0xc140u
#define GHWPARAMS1              0xc144u
#define GHWPARAMS3              0xc14cu
#define VER_NUMBER              0xc1a0u
#define VER_TYPE                0xc1a4u
#define GUSB2PHYCFG             0xc200u
#define GUSB3PIPECTL            0xc2c0u
#define GEVNTADRLO              0xc400u
#define GEVNTADRHI              0xc404u
#define GEVNTSIZ                0xc408u
#define GEVNTCOUNT              0xc40cu
#define GFLADJ                  0xc630u
#define DCFG                    0xc700u
#define DCTL                    0xc704u
#define DEVTEN                  0xc708u
#define DSTS                    0xc70cu
#define DALEPENA                0xc720u
/* QSCRATCH: same 1 MiB window, +0xf8800 (dwc3-msm.c:70-81) */
#define QSCRATCH_GENERAL_CFG        0xf8808u
#define QSCRATCH_HS_PHY_CTRL        0xf8810u
#define QSCRATCH_PWR_EVNT_IRQ_STAT  0xf8858u
#define QSCRATCH_PWR_EVNT_IRQ_MASK  0xf885cu

/* ---- HS PHY registers (phy-msm-snps-hs.c:27-78) -------------------------------------------------- */

#define PHY_UTMI_CTRL0          0x3cu
#define  PHY_SLEEPM             (1u << 0)
#define PHY_UTMI_CTRL5          0x50u
#define  PHY_POR                (1u << 1)
#define PHY_COMMON0             0x54u
#define  PHY_FSEL_MASK          (0x7u << 4)
#define PHY_COMMON1             0x58u
#define  PHY_VBUSVLDEXTSEL0     (1u << 4)
#define  PHY_PLLBTUNE           (1u << 5)
#define PHY_COMMON2             0x5cu
#define  PHY_VREGBYPASS         (1u << 0)
#define PHY_CTRL1               0x60u
#define  PHY_VBUSVLDEXT0        (1u << 0)
#define PHY_CTRL2               0x64u
#define  PHY_USB2_AUTO_RESUME   (1u << 0)
#define  PHY_USB2_SUSPEND_N     (1u << 2)
#define  PHY_USB2_SUSPEND_N_SEL (1u << 3)
#define PHY_PARAM_X0            0x6cu
#define PHY_PARAM_X1            0x70u
#define PHY_PARAM_X2            0x74u
#define PHY_CFG0                0x94u
#define  PHY_UTMI_CMN_CTRL_OVERRIDE_EN (1u << 1)
#define PHY_REFCLK_CTRL         0xa0u
#define  PHY_REFCLK_SEL_MASK    0x3u
#define  PHY_REFCLK_SEL_DEFAULT 0x2u

/* qcom,param-override-seq = <0xc5 0x6c 0xe3 0x70 0x2c 0x74>: value first, then offset (phy-msm-snps-hs.c:332-344).
 * These are the live lmi values (dtbo-04 fragment@115); the base DT's 0x43@0x70 is stale. */
static const struct {
	uint32_t off;
	uint32_t val;
} hsphy_param_override[] = {
	{ PHY_PARAM_X0, 0xc5u },
	{ PHY_PARAM_X1, 0xe3u },
	{ PHY_PARAM_X2, 0x2cu },
};

static vm_offset_t dwc, hsphy, eud, gcc, gcc_phy, gcc_xo;
static bool mapped;

static inline uint32_t
rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
wr(vm_offset_t base, uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
map_all(usb_glue_say_t say)
{
	if (!mapped) {
		dwc = ml_io_map(DWC3_PA, DWC3_SIZE);
		hsphy = ml_io_map(HS_PHY_PA, HS_PHY_SIZE);
		eud = ml_io_map(EUD_PA, EUD_SIZE);
		gcc = ml_io_map(GCC_CORE_PA, GCC_PAGE_SIZE);
		gcc_phy = ml_io_map(GCC_PHY_PA, GCC_PAGE_SIZE);
		gcc_xo = ml_io_map(GCC_XO_PA, GCC_PAGE_SIZE);
		if (dwc == 0 || hsphy == 0 || eud == 0 || gcc == 0 || gcc_phy == 0 || gcc_xo == 0) {
			say("usb: sm8250: could not map the DWC3, HS PHY, EUD or GCC registers\n");
			return false;
		}
		mapped = true;
	}
	return true;
}

/* The end state of msm_hsphy_init() (phy-msm-snps-hs.c:346-474; R3 §4.2): every check is under the mask of the
 * write that set it. 0x64 ends with bit2 (USB2_SUSPEND_N) 1 and bit3 (SUSPEND_N_SEL) cleared; 0x3c keeps SLEEPM. */
static bool
hsphy_end_state(void)
{
	uint32_t c94 = rd(hsphy, PHY_CFG0), c50 = rd(hsphy, PHY_UTMI_CTRL5), c54 = rd(hsphy, PHY_COMMON0);
	uint32_t c58 = rd(hsphy, PHY_COMMON1), c5c = rd(hsphy, PHY_COMMON2), c60 = rd(hsphy, PHY_CTRL1);
	uint32_t c64 = rd(hsphy, PHY_CTRL2), c3c = rd(hsphy, PHY_UTMI_CTRL0), ca0 = rd(hsphy, PHY_REFCLK_CTRL);

	return (c94 & PHY_UTMI_CMN_CTRL_OVERRIDE_EN) == 0 &&
	       (c50 & PHY_POR) == 0 &&
	       (c54 & PHY_FSEL_MASK) == 0 &&
	       (c58 & (PHY_PLLBTUNE | PHY_VBUSVLDEXTSEL0)) == (PHY_PLLBTUNE | PHY_VBUSVLDEXTSEL0) &&
	       (ca0 & PHY_REFCLK_SEL_MASK) == PHY_REFCLK_SEL_DEFAULT &&
	       (c60 & PHY_VBUSVLDEXT0) != 0 &&
	       (c5c & PHY_VREGBYPASS) != 0 &&
	       (c64 & (PHY_USB2_SUSPEND_N_SEL | PHY_USB2_SUSPEND_N)) == PHY_USB2_SUSPEND_N &&
	       (c3c & PHY_SLEEPM) != 0 &&
	       (rd(hsphy, PHY_PARAM_X0) & 0xffu) == 0xc5u &&
	       (rd(hsphy, PHY_PARAM_X1) & 0xffu) == 0xe3u &&
	       (rd(hsphy, PHY_PARAM_X2) & 0xffu) == 0x2cu;
}

/* ---- step 1: read what the boot left (no register is written here) ------------------------------- */

static bool
sm8250_look(usb_glue_say_t say, __unused uint32_t flags)
{
	uint32_t id, id_again, gctl, dctl, dsts, dcfg, devten, dalepen;
	uint32_t gv_lo, gv_hi, gv_siz, gv_cnt, u2cfg, u3ctl, guctl, gfladj, hw0, hw1, hw3;
	uint32_t eudval, gdsc;
	bool id_ok, id_dwc31;

	if (!map_all(say)) {
		return false;
	}

	/* core.c:704-724 (dwc3_core_is_valid): only 0x5533xxxx (DWC_usb3) and 0x3331xxxx (DWC_usb31) are a DWC3.
	 * Twice, because with UEFI's core0 still polling the window (R6 §7.1) one read can be a transient. */
	id = rd(dwc, GSNPSID);
	id_again = rd(dwc, GSNPSID);
	id_ok = (id & 0xffff0000u) == 0x55330000u || (id & 0xffff0000u) == 0x33310000u;
	id_dwc31 = (id & 0xffff0000u) == 0x33310000u;
	say("usb: sm8250: 1: GSNPSID %08x (again %08x)%s%s\n", id, id_again, id == id_again ? "" : " CHANGED",
	    id_ok ? "" : " NOT a DWC3 ID");

	if (id_ok) {
		if (id_dwc31) {
			say("usb: sm8250: 1: DWC_usb31 VER_NUMBER %08x VER_TYPE %08x\n", rd(dwc, VER_NUMBER), rd(dwc, VER_TYPE));
		}
		gctl = rd(dwc, GCTL);
		dctl = rd(dwc, DCTL);
		dsts = rd(dwc, DSTS);
		dcfg = rd(dwc, DCFG);
		devten = rd(dwc, DEVTEN);
		dalepen = rd(dwc, DALEPENA);
		gv_lo = rd(dwc, GEVNTADRLO);
		gv_hi = rd(dwc, GEVNTADRHI);
		gv_siz = rd(dwc, GEVNTSIZ);
		gv_cnt = rd(dwc, GEVNTCOUNT);
		u2cfg = rd(dwc, GUSB2PHYCFG);
		u3ctl = rd(dwc, GUSB3PIPECTL);
		guctl = rd(dwc, GUCTL);
		gfladj = rd(dwc, GFLADJ);
		hw0 = rd(dwc, GHWPARAMS0);
		hw1 = rd(dwc, GHWPARAMS1);
		hw3 = rd(dwc, GHWPARAMS3);

		say("usb: sm8250: 1: GCTL %08x [PRTCAPDIR %u DSBLCLKGTNG %u SOFITPSYNC %u]\n", gctl,
		    (gctl >> 12) & 3u, gctl & 1u, (gctl >> 10) & 1u);
		say("usb: sm8250: 1: DCTL %08x [RUN_STOP %u CSFTRST %u KEEP_CONNECT %u HIRD %u]\n", dctl,
		    (dctl >> 31) & 1u, (dctl >> 30) & 1u, (dctl >> 19) & 1u, (dctl >> 24) & 0x1fu);
		say("usb: sm8250: 1: DSTS %08x [DEVCTRLHLT %u USBLNKST %u CONNECTSPD %u SOFFN %#x]\n", dsts,
		    (dsts >> 22) & 1u, (dsts >> 18) & 0xfu, dsts & 7u, (dsts >> 3) & 0x1fffu);
		say("usb: sm8250: 1: DCFG %08x [SPEED %u DEVADDR %u NUMP %u LPM_CAP %u]\n", dcfg,
		    dcfg & 7u, (dcfg >> 3) & 0x7fu, (dcfg >> 17) & 0x1fu, (dcfg >> 22) & 1u);
		say("usb: sm8250: 1: DEVTEN %08x DALEPENA %08x\n", devten, dalepen);
		say("usb: sm8250: 1: GEVNTADRLO %08x GEVNTADRHI %08x GEVNTSIZ %08x GEVNTCOUNT %08x\n", gv_lo, gv_hi, gv_siz, gv_cnt);
		say("usb: sm8250: 1: GUSB2PHYCFG %08x GUSB3PIPECTL %08x GUCTL %08x GFLADJ %08x\n", u2cfg, u3ctl, guctl, gfladj);
		say("usb: sm8250: 1: GHWPARAMS0 %08x GHWPARAMS1 %08x GHWPARAMS3 %08x\n", hw0, hw1, hw3);
		say("usb: sm8250: 1: QSCRATCH general %08x hs_phy_ctrl %08x irq_stat %08x irq_mask %08x\n",
		    rd(dwc, QSCRATCH_GENERAL_CFG), rd(dwc, QSCRATCH_HS_PHY_CTRL), rd(dwc, QSCRATCH_PWR_EVNT_IRQ_STAT),
		    rd(dwc, QSCRATCH_PWR_EVNT_IRQ_MASK));
		if (rd(dwc, GSNPSID) != id || rd(dwc, DCTL) != dctl || rd(dwc, DSTS) != dsts || rd(dwc, GEVNTCOUNT) != gv_cnt) {
			say("usb: sm8250: 1: WARNING: core registers changed during the look (UEFI core0 still polling?)\n");
		}
	} else {
		say("usb: sm8250: 1: not a DWC3 ID: the core's registers are not read further\n");
	}

	eudval = rd(eud, 0);
	gdsc = rd(gcc, GCC_GDSC_USB30_PRIM);
	say("usb: sm8250: 1: EUD %08x (0 = off) GDSC %08x [PWR_ON %u SW_COLLAPSE %u HW_CONTROL %u]\n", eudval, gdsc,
	    (gdsc >> 31) & 1u, gdsc & 1u, (gdsc >> 1) & 1u);
	say("usb: sm8250: 1: GCC USB30_PRIM_BCR %08x core %08x sleep %08x utmi %08x\n", rd(gcc, GCC_USB30_PRIM_BCR),
	    rd(gcc, GCC_CLK_CORE_MASTER), rd(gcc, GCC_CLK_SLEEP), rd(gcc, GCC_CLK_MOCK_UTMI));
	say("usb: sm8250: 1: GCC iface %08x bus_aggr %08x xo %08x phy_bcr %08x\n", rd(gcc, GCC_CLK_CFG_NOC_IFACE),
	    rd(gcc, GCC_CLK_AGGRE_BUS), rd(gcc_xo, GCC_CLK_SEC_CLKREF), rd(gcc_phy, GCC_QUSB2PHY_PRIM_BCR));
	say("usb: sm8250: 1: HS PHY 94:%08x 50:%08x 54:%08x 58:%08x 5c:%08x 60:%08x\n", rd(hsphy, PHY_CFG0),
	    rd(hsphy, PHY_UTMI_CTRL5), rd(hsphy, PHY_COMMON0), rd(hsphy, PHY_COMMON1), rd(hsphy, PHY_COMMON2), rd(hsphy, PHY_CTRL1));
	say("usb: sm8250: 1: HS PHY 64:%08x 3c:%08x a0:%08x 6c:%08x 70:%08x 74:%08x\n", rd(hsphy, PHY_CTRL2),
	    rd(hsphy, PHY_UTMI_CTRL0), rd(hsphy, PHY_REFCLK_CTRL), rd(hsphy, PHY_PARAM_X0), rd(hsphy, PHY_PARAM_X1),
	    rd(hsphy, PHY_PARAM_X2));
	/* SMMU read-only look (2026-12-16): apps-smmu@15000000, qsmmu-v500, USB SID 0 (DT iommus <&apps_smmu 0 0>).
	 * SMR[i] @ 0x800+4i (bit31 valid, [29:16] mask, [14:0] SID), S2CR[i] @ 0xc00+4i ([17:16] type, [7:0] bank).
	 * Read only; this tells whether the USB stream translates (and whether our physical DMA could be remapped). */
	{
		vm_offset_t smmu = ml_io_map(0x15000000ULL, 0x100000u);

		if (smmu == 0) {
			say("usb: sm8250: 1: SMMU: map failed\n");
		} else {
			uint32_t cr0 = rd(smmu, 0x0u), idr0 = rd(smmu, 0x20u), idr1 = rd(smmu, 0x24u), idr2 = rd(smmu, 0x28u);
			uint32_t streams = idr0 & 0xffu, nvalid = 0, nmatch = 0;

			say("usb: sm8250: 1: SMMU CR0 %08x [CLIENTPD %u USFCFG %u] IDR0 %08x IDR1 %08x IDR2 %08x streams %u banks %u\n",
			    cr0, cr0 & 1u, (cr0 >> 10) & 1u, idr0, idr1, idr2, streams, idr1 & 0xffu);
			for (uint32_t i = 0; i < streams && i < 256u; i++) {
				uint32_t smr = rd(smmu, 0x800u + 4u * i);

				if (!(smr >> 31)) {
					continue;
				}
				nvalid++;
				{
					uint32_t mask = (smr >> 16) & 0x7fffu, sid = smr & 0x7fffu;

					if ((sid & ~mask) == 0u && nmatch < 8u) {
						uint32_t s2cr = rd(smmu, 0xc00u + 4u * i);

						say("usb: sm8250: 1: SMMU SMR[%u] %08x [id %#x mask %#x] S2CR %08x [type %u, bank %u]\n",
						    i, smr, sid, mask, s2cr, (s2cr >> 16) & 3u, s2cr & 0xffu);
						nmatch++;
					}
				}
			}
			say("usb: sm8250: 1: SMMU SID 0 matches (first 8) %u of %u valid SMRs\n", nmatch, nvalid);
			/* all valid SMRs (only ~7): SID / mask / S2CR type/bank, to see who else uses bank 5 */
			for (uint32_t i = 0; i < streams && i < 256u; i++) {
				uint32_t smr = rd(smmu, 0x800u + 4u * i);

				if (!(smr >> 31)) {
					continue;
				}
				{
					uint32_t s2cr = rd(smmu, 0xc00u + 4u * i);

					say("usb: sm8250: 1: SMMU valid[%u] SID %#x mask %#x S2CR %08x [type %u bank %u]\n",
					    i, smr & 0x7fffu, (smr >> 16) & 0x7fffu, s2cr, (s2cr >> 16) & 3u, s2cr & 0xffu);
				}
			}
			{
				uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
				uint32_t cb5 = (pages + 5u) * 4096u;

				say("usb: sm8250: 1: SMMU pages %u; CB5 SCTLR %08x CBAR %08x CBA2R %08x TTBR0 %08x\n", pages,
				    rd(smmu, cb5), rd(smmu, 0x1000u + 4u * 5u), rd(smmu, 0x1800u + 4u * 5u), rd(smmu, cb5 + 0x30u));
			}
		}
	}

	say("usb: sm8250: 1: look: GSNPSID %s, EUD %s, GDSC %s, HS PHY end-state %s\n",
	    id_ok ? "ok" : "BAD", eudval == 0 ? "off" : "ENABLED", (gdsc & GDSC_PWR_ON) ? "on" : "OFF",
	    hsphy_end_state() ? "matches" : "differs (or not initialised)");

	/* true = the core's registers answer: the caller may now read (and, after its own gates, write) them */
	return id_ok;
}

/* ---- step 2: the HS PHY, and optionally the GCC/GDSC bring-up ----------------------------------- */

static bool
hsphy_write(usb_glue_say_t say, uint32_t off, uint32_t mask, uint32_t val)
{
	uint32_t before = rd(hsphy, off), want, after;

	want = (before & ~mask) | (val & mask);
	wr(hsphy, off, want);
	after = rd(hsphy, off);
	if ((after & mask) != (val & mask)) {
		say("usb: sm8250: 2: PHY %#x mask %#x <= %#x: %08x -> %08x FAILED\n", off, mask, val & mask, before, after);
		return false;
	}
	say("usb: sm8250: 2: PHY %#x mask %#x <= %#x: %08x -> %08x ok\n", off, mask, val & mask, before, after);
	return true;
}

/* msm_hsphy_init() rows 4-18 of R3 §4.2, in the same order as phy-msm-snps-hs.c:359-472. The downstream
 * msm_usb_write_readback() returns void and only prints; here a mismatch stops the sequence with EIO. */
static int
hsphy_init(usb_glue_say_t say)
{
	unsigned i;

	/* row 4 */  if (!hsphy_write(say, PHY_CFG0, PHY_UTMI_CMN_CTRL_OVERRIDE_EN, PHY_UTMI_CMN_CTRL_OVERRIDE_EN)) return EIO;
	/* row 5 */  if (!hsphy_write(say, PHY_UTMI_CTRL5, PHY_POR, PHY_POR)) return EIO;
	/* row 6 */  if (!hsphy_write(say, PHY_COMMON0, PHY_FSEL_MASK, 0)) return EIO;
	/* row 7 */  if (!hsphy_write(say, PHY_COMMON1, PHY_PLLBTUNE, PHY_PLLBTUNE)) return EIO;
	/* row 8 */  if (!hsphy_write(say, PHY_REFCLK_CTRL, PHY_REFCLK_SEL_MASK, PHY_REFCLK_SEL_DEFAULT)) return EIO;
	/* row 9 */  if (!hsphy_write(say, PHY_COMMON1, PHY_VBUSVLDEXTSEL0, PHY_VBUSVLDEXTSEL0)) return EIO;
	/* row 10 */ if (!hsphy_write(say, PHY_CTRL1, PHY_VBUSVLDEXT0, PHY_VBUSVLDEXT0)) return EIO;
	/* row 11: param override (values 0xc5/0xe3/0x2c at 0x6c/0x70/0x74); each read back under its 8-bit mask */
	for (i = 0; i < sizeof(hsphy_param_override) / sizeof(hsphy_param_override[0]); i++) {
		if (!hsphy_write(say, hsphy_param_override[i].off, 0xffu, hsphy_param_override[i].val)) {
			return EIO;
		}
	}
	/* row 13 */ if (!hsphy_write(say, PHY_COMMON2, PHY_VREGBYPASS, PHY_VREGBYPASS)) return EIO;
	/* row 14 */ if (!hsphy_write(say, PHY_CTRL2, PHY_USB2_SUSPEND_N_SEL | PHY_USB2_SUSPEND_N,
	                           PHY_USB2_SUSPEND_N_SEL | PHY_USB2_SUSPEND_N)) return EIO;
	/* row 15 */ if (!hsphy_write(say, PHY_UTMI_CTRL0, PHY_SLEEPM, PHY_SLEEPM)) return EIO;
	/* row 16 */ if (!hsphy_write(say, PHY_UTMI_CTRL5, PHY_POR, 0)) return EIO;
	/* row 17 */ if (!hsphy_write(say, PHY_CTRL2, PHY_USB2_SUSPEND_N_SEL, 0)) return EIO;
	/* row 18 */ if (!hsphy_write(say, PHY_CFG0, PHY_UTMI_CMN_CTRL_OVERRIDE_EN, 0)) return EIO;
	return 0;
}

/* One GCC branch: enable bit0, wait for bit31 (CLK_OFF of clk_branch2_ops) to clear. Same idiom as
 * hakios.display.c:124-139 / hakios.adreno.c:650-661 on this SoC. */
static int
gcc_branch_on(usb_glue_say_t say, vm_offset_t page, uint32_t off, const char *name)
{
	uint32_t before = rd(page, off), after;
	int i;

	if ((before & GCC_CBCR_ENABLE) && !(before & GCC_CBCR_OFF)) {
		say("usb: sm8250: 2: GCC %s (%#x) already on: %08x\n", name, off, before);
		return 0;
	}
	wr(page, off, before | GCC_CBCR_ENABLE);
	after = rd(page, off);
	for (i = 0; i < 200 && (after & GCC_CBCR_OFF); i++) {   /* downstream waits 200 x 1 us */
		delay(1);
		after = rd(page, off);
	}
	if (!(after & GCC_CBCR_ENABLE) || (after & GCC_CBCR_OFF)) {
		say("usb: sm8250: 2: GCC %s (%#x) does not come on: %08x -> %08x\n", name, off, before, after);
		return EIO;
	}
	say("usb: sm8250: 2: GCC %s (%#x): %08x -> %08x on\n", name, off, before, after);
	return 0;
}

/* dwc3_msm_resume() order (dwc3-msm.c:2640-2690), only when usb_gadget_clk=1 asked for it:
 *   xo (TCXO) -> GDSC on -> USB30_PRIM_BCR assert 1100 us deassert -> sleep -> iface -> core -> utmi -> bus_aggr
 * The RCG source/divider programming (core 200 MHz, utmi 19.2 MHz, sleep 32 kHz) is NOT done here; those stay
 * as the boot left them. */
static int
sm8250_clock_on(usb_glue_say_t say)
{
	uint32_t before, v;
	int err = 0, e;

	e = gcc_branch_on(say, gcc_xo, GCC_CLK_SEC_CLKREF, "xo_clk (GCC_USB3_SEC_CLKREF_EN)");
	if (e != 0) {
		return e;
	}

	before = v = rd(gcc, GCC_GDSC_USB30_PRIM);
	if (!(v & GDSC_PWR_ON)) {
		if (v & GDSC_HW_CONTROL) {
			say("usb: sm8250: 2: GCC GDSC %08x is off under HW control: not touched\n", v);
			return EBUSY;
		}
		/* gdsc-regulator.c:205-370: clearing SW_COLLAPSE (bit0) asks the switch on; PWR_ON (bit31) says it is */
		wr(gcc, GCC_GDSC_USB30_PRIM, v & ~GDSC_SW_COLLAPSE);
		for (int i = 0; i < 500; i++) {
			v = rd(gcc, GCC_GDSC_USB30_PRIM);
			if (v & GDSC_PWR_ON) {
				break;
			}
			delay(1);
		}
		if (!(v & GDSC_PWR_ON)) {
			say("usb: sm8250: 2: GCC GDSC does not power on: %08x -> %08x\n", before, v);
			return ETIMEDOUT;
		}
		say("usb: sm8250: 2: GCC GDSC %08x -> %08x (PWR_ON)\n", before, v);
	} else {
		say("usb: sm8250: 2: GCC GDSC already on: %08x\n", v);
	}

	/* reset.c:31-56: assert = bit0 set, deassert = bit0 clear; dwc3-msm.c:2651-2658 waits 1000-1200 us */
	before = rd(gcc, GCC_USB30_PRIM_BCR);
	wr(gcc, GCC_USB30_PRIM_BCR, before | 1u);
	if (!(rd(gcc, GCC_USB30_PRIM_BCR) & 1u)) {
		say("usb: sm8250: 2: GCC USB30_PRIM_BCR will not assert: %08x\n", rd(gcc, GCC_USB30_PRIM_BCR));
		return EIO;
	}
	delay(1100);
	wr(gcc, GCC_USB30_PRIM_BCR, rd(gcc, GCC_USB30_PRIM_BCR) & ~1u);
	if (rd(gcc, GCC_USB30_PRIM_BCR) & 1u) {
		say("usb: sm8250: 2: GCC USB30_PRIM_BCR will not deassert: %08x\n", rd(gcc, GCC_USB30_PRIM_BCR));
		return EIO;
	}
	say("usb: sm8250: 2: GCC USB30_PRIM_BCR %08x: assert, 1100 us, deassert -> %08x\n", before, rd(gcc, GCC_USB30_PRIM_BCR));

	/* iface_clk (CFG_NOC) before core_clk: the FSM depends on it (dwc3-msm.c:2662-2666) */
	if ((e = gcc_branch_on(say, gcc, GCC_CLK_SLEEP, "sleep_clk")) != 0) err = e;
	if ((e = gcc_branch_on(say, gcc, GCC_CLK_CFG_NOC_IFACE, "iface_clk (CFG_NOC)")) != 0) err = e;
	if ((e = gcc_branch_on(say, gcc, GCC_CLK_CORE_MASTER, "core_clk (MASTER)")) != 0) err = e;
	if ((e = gcc_branch_on(say, gcc, GCC_CLK_MOCK_UTMI, "utmi_clk (MOCK_UTMI)")) != 0) err = e;
	if ((e = gcc_branch_on(say, gcc, GCC_CLK_AGGRE_BUS, "bus_aggr_clk (AGGRE)")) != 0) err = e;
	say("usb: sm8250: 2: GCC clocks: %s (rates left as boot set them)\n", err == 0 ? "all running" : "SOME NOT RUNNING");
	return err;
}

static int
sm8250_phy_on(usb_glue_say_t say, uint32_t flags)
{
	uint32_t ev, before;
	int e, rc;

	if (!map_all(say)) {
		return ENXIO;
	}

	/* msm_hsphy_init():354-357: with the EUD on the debugger owns the PHY; the downstream driver logs "eud is
	 * enabled" and returns 0 without touching it. Same here: nothing is written, and 0 is returned. */
	ev = rd(eud, 0);
	if (ev != 0) {
		say("usb: sm8250: 2: EUD_ENABLED (0x%08x): the PHY is left to EUD, as msm_hsphy_init() does\n", ev);
		return 0;
	}

	if (flags & USB_GLUE_CLK) {
		e = sm8250_clock_on(say);
		if (e != 0) {
			say("usb: sm8250: 2: the GCC power/clock bring-up failed (%d)\n", e);
			return e;
		}
	} else {
		say("usb: sm8250: 2: GCC/GDSC left as the boot set them (usb_gadget_clk=1 to open them here)\n");
	}
	if (flags & USB_GLUE_LDO) {
		say("usb: sm8250: 2: usb_gadget_ldo=1: no PM8150 L5/L12/L2 vote here; the boot's RPMh votes are kept\n");
	}

	/* msm_hsphy_reset():316-331 + reset.c:31-56: GCC_QUSB2PHY_PRIM_BCR bit0 = 1, 100-150 us, 0 */
	before = rd(gcc_phy, GCC_QUSB2PHY_PRIM_BCR);
	wr(gcc_phy, GCC_QUSB2PHY_PRIM_BCR, before | 1u);
	if (!(rd(gcc_phy, GCC_QUSB2PHY_PRIM_BCR) & 1u)) {
		say("usb: sm8250: 2: GCC QUSB2PHY_PRIM_BCR will not assert: %08x\n", rd(gcc_phy, GCC_QUSB2PHY_PRIM_BCR));
		return EIO;
	}
	delay(120);
	wr(gcc_phy, GCC_QUSB2PHY_PRIM_BCR, rd(gcc_phy, GCC_QUSB2PHY_PRIM_BCR) & ~1u);
	if (rd(gcc_phy, GCC_QUSB2PHY_PRIM_BCR) & 1u) {
		say("usb: sm8250: 2: GCC QUSB2PHY_PRIM_BCR will not deassert: %08x\n", rd(gcc_phy, GCC_QUSB2PHY_PRIM_BCR));
		return EIO;
	}
	say("usb: sm8250: 2: GCC QUSB2PHY_PRIM_BCR %08x: assert, 120 us, deassert -> %08x\n", before,
	    rd(gcc_phy, GCC_QUSB2PHY_PRIM_BCR));

	rc = hsphy_init(say);
	if (rc != 0) {
		say("usb: sm8250: 2: HS PHY init stopped at a write that did not read back (%d)\n", rc);
		return rc;
	}
	if (!hsphy_end_state()) {
		say("usb: sm8250: 2: HS PHY end-state DIFFERS from msm_hsphy_init()'s (see the PHY reads above)\n");
		return EIO;
	}
	say("usb: sm8250: 2: HS PHY end-state matches msm_hsphy_init()'s\n");
	return 0;
}

/* ---- link state for the log ---------------------------------------------------------------------- */

/* This femto PHY driver has no D+/D- line-state or VBUS-sense register to read (phy-msm-snps-hs.c:27-78): what it
 * exposes are the override bits it was driven with. Those, plus the DWC3's DSTS link state, are what is reported. */
static void
sm8250_phy_state(char *out, unsigned size)
{
	uint32_t c50, c58, c60, c3c, c64, c94, dsts;

	if (!mapped) {
		snprintf(out, size, "(sm8250: not mapped)");
		return;
	}
	c50 = rd(hsphy, PHY_UTMI_CTRL5);
	c58 = rd(hsphy, PHY_COMMON1);
	c60 = rd(hsphy, PHY_CTRL1);
	c3c = rd(hsphy, PHY_UTMI_CTRL0);
	c64 = rd(hsphy, PHY_CTRL2);
	c94 = rd(hsphy, PHY_CFG0);
	dsts = rd(dwc, DSTS);
	snprintf(out, size, "HS PHY: POR=%u VBUSext=%u/%u PLL=%u SLEEPM=%u SUSP=%u CMNOVR=%u; DSTS lnk=%u spd=%u halt=%u",
	    (c50 >> 1) & 1u, (c58 >> 4) & 1u, c60 & 1u, (c58 >> 5) & 1u, c3c & 1u, (c64 >> 2) & 1u, (c94 >> 1) & 1u,
	    (dsts >> 18) & 0xfu, dsts & 7u, (dsts >> 22) & 1u);
}

/* ---- the way back to the loader ------------------------------------------------------------------ */

/* The femto HS PHY has no isolation bit: reset (GCC_QUSB2PHY_PRIM_BCR bit0, left asserted) is the closest control.
 * VBUS valid is no longer forced (rows 9/10 of the init undone), the PHY is suspended (SUSPEND_N 0, SLEEPM 1).
 * Clocks/GDSC are deliberately left as they are: the loader's UEFI driver owns them again after us. */
static void
sm8250_phy_off(void)
{
	int limit = 99;

	if (!mapped) {
		return;
	}
	/*
	 * Test aid (usb=36..40): stop after this many writes of the normal
	 * sequence (3->1, 4->2, 5->3, 6->4, 7->5).  Default (-1) does all five.
	 */
	if (usb_quiesce_probe >= 3) {
		limit = usb_quiesce_probe - 2;
	}
	wr(hsphy, PHY_COMMON1, rd(hsphy, PHY_COMMON1) & ~PHY_VBUSVLDEXTSEL0);
	if (limit == 1) {
		return;
	}
	wr(hsphy, PHY_CTRL1, rd(hsphy, PHY_CTRL1) & ~PHY_VBUSVLDEXT0);
	if (limit == 2) {
		return;
	}
	wr(hsphy, PHY_CTRL2, rd(hsphy, PHY_CTRL2) & ~(PHY_USB2_SUSPEND_N_SEL | PHY_USB2_SUSPEND_N | PHY_USB2_AUTO_RESUME));
	if (limit == 3) {
		return;
	}
	wr(hsphy, PHY_UTMI_CTRL0, rd(hsphy, PHY_UTMI_CTRL0) | PHY_SLEEPM);
	if (limit == 4) {
		return;
	}
	wr(gcc_phy, GCC_QUSB2PHY_PRIM_BCR, rd(gcc_phy, GCC_QUSB2PHY_PRIM_BCR) | 1u);
}

static const struct redwood_usb_glue sm8250_glue = {
	.name = "sm8250",
	.dwc3_pa = DWC3_PA,
	.dwc3_size = DWC3_SIZE,
	.look = sm8250_look,
	.phy_on = sm8250_phy_on,
	.phy_state = sm8250_phy_state,
	.phy_off = sm8250_phy_off,
	/*
	 * R3 §8.3 step 3: clear U2_FREECLK_EXISTS (bit30), ENBLSLPM (bit8) and SUSPHY (bit6); PHYIF/USBTRDTIM are
	 * left as the boot set them (no phy-interface in lmi's DT; the Exynos 16-bit UTMI/PHYIF1 is not this PHY's).
	 * Note: hakios.usb.c sets bit6 for usb_gadget_susphy=1 just before applying this mask, so with bit6 in
	 * gusb2_clear=0x40000140 that bootarg cannot stick. The SM8250 conservative default is SUSPHY off.
	 */
	.gusb2_set = 0,
	.gusb2_clear = (1u << 30) | (1u << 8) | (1u << 6),
	/* GFLADJ: no snps,fladj in lmi's DT -> downstream does not touch it; mask 0 keeps hakios.usb.c away from it */
	.gfladj_mask = 0,
	.gfladj_value = 0,
	/* GUSB3PIPECTL: HS-only, do not force SUSPHY (bit17); 0 = the driver ORs nothing in (see report: clearing
	 * bit27 UX_EXIT_PX is not expressible through the current one-way gusb3_set field) */
	.gusb3_set = 0,
	/* GUCTL: REFCLKPER stays as the boot left it; only USBHSTINAUTORETRYEN (bit14, a host-mode bit) is ORed in */
	.keep_guctl = true,
};

const struct redwood_usb_glue *
redwood_usb_glue_sm8250(void)
{
	return &sm8250_glue;
}
