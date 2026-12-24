/* SM8250 IFE-lite48x diagnostic capture. Board-local, never a default boot path.
 * A 320x240 CSID480 test pattern validates bus-v3 and the UMI IFE SIDs.
 * Sensor streaming and high-rate clocks remain outside this diagnostic.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <vm/vm_kern.h>
#include <vm/memory_types.h>
#include <machine/machine_routines.h>
#include <libkern/libkern.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <sys/hakios.camera.h>
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern uint64_t kvtophys(vm_offset_t);
extern uint64_t loader_recording[3];
extern lck_mtx_t hakios_smmu_lock;
extern void hakios_tl(const char *, ...) __printflike(1, 2);
int umi_camera_tpg(vm_offset_t, vm_offset_t);
/* The test generator's CSI2 receiver configuration: 0x00032103 four D-PHY lanes
 * (the stock value), 0x00000212 three D-PHY lanes, 0x01032103 four C-PHY trios,
 * 0x01002102 three C-PHY trios (the sensor's). */
#ifndef LMI_TPG_RX_CFG0
#define LMI_TPG_RX_CFG0	0x00032103u
#endif
void umi_camera_dma_quiesce(bool);

/* 1 = also run the register the test-generator start used, to find out whether it
 * is what forwards RDI0 to the IFE. */
/* 1 = also start the CSID test generator while the sensor streams. */
#ifndef LMI_TPG_ALSO
#define LMI_TPG_ALSO	0
#endif

/* 1 = re-arm the RDI resume in a loop while waiting for the frame. */
#ifndef LMI_RDI_RESUME_LOOP
#define LMI_RDI_RESUME_LOOP	0
#endif
/* 1 = also program the CAMNOC IFE linear write port. */
#ifndef LMI_CAMNOC_LINEAR
#define LMI_CAMNOC_LINEAR	1
#endif
/* 1 = also program the CAMNOC IFE-RDI read port. */
#ifndef LMI_CAMNOC_RD
#define LMI_CAMNOC_RD	1
#endif
/* RDI decode format (0xf = RAW10 passthrough) and plain-format bit. */
#ifndef LMI_RDI_DECODE
#define LMI_RDI_DECODE	0xfu
#endif
/* Extra RDI_CFG0 bits: bit29 = EARLY_EOF_EN, bit30 = PACKING_FORMAT,
 * bit9 = PLAIN_ALIGNMENT, bit8 = CGC_MODE. */
/* 1 = also arm RDI1/RDI2 with the same filter, to find which one the full
 * CSID's receiver actually feeds. */
#ifndef LMI_ALL_RDI
#define LMI_ALL_RDI	0
#endif
/* Data type the RDI0 filter accepts. 0x2b is RAW10 (the pixel stream); 0x12 is the
 * embedded-data long packet, which has the same 2890-byte payload and lets the
 * receive-to-output path be tested without involving the RAW decoder. */
#ifndef LMI_RDI_DT
#define LMI_RDI_DT	0x2bu
#endif
/* 1 = write the RDI overflow-recovery register the way the vendor driver does. */
#ifndef LMI_RDI_OVERFLOW_RECOVERY
#define LMI_RDI_OVERFLOW_RECOVERY	0
#endif
/* 1 = never set the RDI path enable bit, to test where the byte counter counts. */
#ifndef LMI_RDI_NEVER_ENABLE
#define LMI_RDI_NEVER_ENABLE	0
#endif
/* 1 = map the embedded-data DT (0x12) to RDI1 so it is not "unmapped". */
/* 1 = run the CSID receiver/RDI configuration after the IFE reset and bus init,
 * as both verified implementations do, instead of before them. */
#ifndef LMI_CSID_CONFIG_AFTER_IFE
#define LMI_CSID_CONFIG_AFTER_IFE	0
#endif
#ifndef LMI_EBD_TO_RDI1
#define LMI_EBD_TO_RDI1	1
#endif
#ifndef LMI_RDI_EXTRA_BITS
#define LMI_RDI_EXTRA_BITS	0u
#endif
#ifndef LMI_RDI_PLAIN
#define LMI_RDI_PLAIN	0u
#endif
/* Which RDI of the CSID the frame path uses (0..3): base 0x200 + 0x100*idx,
 * IRQ mask 0x34 + 0x10*idx. */
#ifndef LMI_RDI_INDEX
#define LMI_RDI_INDEX	0u
#endif
/* cam_ife_csid_core.c: CSID_RDI_CFG0(rdi) is at 0x200 per RDI on the lite CSID
 * and at 0x300 on the full one; the RDI-n IRQ registers follow the same split
 * (0x34 vs 0x44). Using the lite offset on the full CSID wrote the wrong block. */
#define LMI_RDI_BASE	((LMI_FULL_ISP ? 0x300u : 0x200u) + 0x100u * LMI_RDI_INDEX)
#define LMI_RDI_STRIDE	(LMI_FULL_ISP ? 0x100u : 0x100u)
#define LMI_RDI_MASK_OFF ((LMI_FULL_ISP ? 0x44u : 0x34u) + 0x10u * LMI_RDI_INDEX)
#define LMI_RDI_STATUS_OFF ((LMI_FULL_ISP ? 0x40u : 0x30u) + 0x10u * LMI_RDI_INDEX)
#define LMI_RDI_CLEAR_OFF ((LMI_FULL_ISP ? 0x48u : 0x38u) + 0x10u * LMI_RDI_INDEX)
/* The RDI's byte counter is at its block base + 0xe0 / 0xe4 (lite RDI0 = 0x2e0,
 * full RDI0 = 0x3e0), and the measured frame format at base + 0x70. */
#define LMI_RDI_BYTE_CNT_LO	(LMI_RDI_BASE + 0xe0u)
#define LMI_RDI_BYTE_CNT_HI	(LMI_RDI_BASE + 0xe4u)
#define LMI_RDI_FMT_MEASURE	(LMI_RDI_BASE + 0x78u)
/* IFE instance index for the CPAS force-clock register (lite0 = 2). */
#ifndef LMI_IFE_IDX
#define LMI_IFE_IDX	2u
#endif
/* 1 = pin the IFE clock on through the CPAS top, as the test-generator path does. */
#ifndef LMI_IFE_FORCE_CLK
#define LMI_IFE_FORCE_CLK	0
#endif
/* For an RDI write master on this bus version the driver does not use the
 * stream's own geometry: it forces width 0xffff, height 0 and stride 0xffff
 * (cam_vfe_bus_ver3.c, "is_lite" branch of the RDI format switch). */
#ifndef LMI_WM_STRIDE_OVR
#define LMI_WM_STRIDE_OVR	0u
#endif
/* IMAGE_CFG_1 / h_init: the write master's horizontal start in plain mode. */
#ifndef LMI_WM_H_INIT
#define LMI_WM_H_INIT	0u
#endif
/* 1 = the RDI decodes to plain 16-bit: stride 2 bytes a pixel. */
#ifndef LMI_PLAIN16
#define LMI_PLAIN16	0
#endif
/* 1 = use width*10/8 as the stride, matching the CSID's byte counter exactly. */
#ifndef LMI_STRIDE_EXACT
#define LMI_STRIDE_EXACT	0
#endif
/* With the RDI decoding RAW10 to plain 16-bit the write master's line is twice
 * as wide as the packed one. */
#ifndef LMI_STRIDE_SCALE
#define LMI_STRIDE_SCALE	1
#endif
/* WM_CFG: bit0 enable, bits[17:16] mode (1 = MIPI RAW, 0 = QCOM plain). The RDI's
 * decode format has to agree: 0xf PAYLOAD_ONLY pairs with MIPI RAW, 0x2
 * UNCOMPRESSED_10_BIT with plain. */
#ifndef LMI_WM_CFG_VAL
#define LMI_WM_CFG_VAL	0x00010001u
#endif
/* FRAME_INCR: the test generator path, which is the only one that ever wrote to
 * memory here, uses 0. */
#ifndef LMI_FRAME_INCR
#define LMI_FRAME_INCR	(ud.stride * ud.height)
#endif
/* The address the write master is pointed at. LMI_WM_PROBE_UNMAPPED points it at
 * an IOVA no context maps: a write transaction then has to fault, which tells us
 * whether the master issues any at all. */
#ifndef LMI_WM_PROBE_UNMAPPED
#define LMI_WM_PROBE_UNMAPPED	0
#endif
#if LMI_WM_PROBE_UNMAPPED
#define LMI_WM_ADDR	0x50000000u
#else
#define LMI_WM_ADDR	((uint32_t)(UD_IOVA + 4096))
#endif
/* 1 = give the test generator path the sensor path's C-PHY receiver config. */
#ifndef LMI_TPG_CPHY
#define LMI_TPG_CPHY	0
#endif
/* 0x600 with the test generator off but its frame-start/end packets kept. */
#ifndef LMI_TPG_CTRL_VAL
#define LMI_TPG_CTRL_VAL	6u
#endif
/* The camif-lite RDI enable. The test generator path never writes it at all and
 * its frames arrive; the sensor path has been setting it. */
#ifndef LMI_CAMIF_RDI_EN
#define LMI_CAMIF_RDI_EN	1u
#endif
/* 1 = open all four camif RDI inputs (find which one the CSID feeds). */
#ifndef LMI_CAMIF_ALL
#define LMI_CAMIF_ALL	0
#endif
/* 1 = dump the whole CSID block for a two-source diff. */
#ifndef LMI_FULL_CSID_DUMP
#define LMI_FULL_CSID_DUMP	1
#endif
/* 1 = put the camif-lite RDI block in the test generator's (only working) state. */
#ifndef LMI_CAMIF_MATCH_TPG
#define LMI_CAMIF_MATCH_TPG	1
#endif
/* 1 = program the camif-lite epoch line config (the frame boundary). */
#ifndef LMI_EPOCH_CFG
#define LMI_EPOCH_CFG	0
#endif
#ifndef LMI_EPOCH_LINE_CFG
#define LMI_EPOCH_LINE_CFG	((ud.height - 1) & 0x3fffu)
#endif
/* Bus IRQ mask: bit0 RUP of RDI0, bit4 its frame done, bit31/30 the bus error
 * bits (ccif violation / image size violation) so a silent failure shows up. */
#ifndef LMI_BUS_IRQ_MASK_VAL
#define LMI_BUS_IRQ_MASK_VAL	((1u << 4) | 1u | 0xc0000000u)
#endif
/* 1 = test whether the RDI byte counter depends on the RDI's enable bit. */
#ifndef LMI_RDI_OFF_TEST
#define LMI_RDI_OFF_TEST	0
#endif
/* 1 = sweep the plausible RAW data types through the RDI filter. */
#ifndef LMI_DT_SWEEP
#define LMI_DT_SWEEP	0
#endif
/* 1 = enable the RDI's HBI/VBI counter so 0x278 reports the measured frame. */
#ifndef LMI_CSID_MEASURE
#define LMI_CSID_MEASURE	1
#endif
/* 1 = enable the CSID's long-packet capture for the dt/vc we expect. */
#ifndef LMI_CSID_CAPTURE
#define LMI_CSID_CAPTURE	1
#endif
/* 1 = write the RX and RDI interrupt masks as the author's Kona build does. */
#ifndef LMI_CSID_IRQ_MASKS
#define LMI_CSID_IRQ_MASKS	1
#endif
/* 1 = do the path reset / IRQ mask / err recovery the Android driver does. */
#ifndef LMI_CSID_DRIVER_PARITY
#define LMI_CSID_DRIVER_PARITY	0
#endif
/* 1 = reset the IFE and clear its bus state as the author's Kona build does. */
#ifndef LMI_IFE_AUTHOR_RESET
#define LMI_IFE_AUTHOR_RESET	1
#endif
/* 1 = write the IFE top clock-gate overrides (cam_vfe_top_ver3_init_hw). */
#ifndef LMI_TOP_CGC
#define LMI_TOP_CGC	1
#endif
/* 1 = clear the sticky bus IRQ status before arming. */
#ifndef LMI_BUS_IRQ_CLEAR
#define LMI_BUS_IRQ_CLEAR	1
#endif
/* 1 = write the six RDI drop/subsample registers mainline camss always writes. */
#ifndef LMI_CSID_DROP_REGS
#define LMI_CSID_DROP_REGS	1
#endif
/* 1 = frame mode but with IMAGE_CFG_0 filled with the real height/width. */
#ifndef LMI_WM_EXPLICIT_SIZE
#define LMI_WM_EXPLICIT_SIZE	0
#endif
/* RDI0 frame-drop pattern/period. Android writes 0/1; the RDI IRQ status shows
 * FRAME_DROP_SOF/SOL/EOL/EOF set for the sensor stream, so try the other pair. */
#ifndef LMI_RDI_DROP_PATTERN
#define LMI_RDI_DROP_PATTERN	0u
#endif
#ifndef LMI_RDI_DROP_PERIOD
#define LMI_RDI_DROP_PERIOD	0u
#endif
/* 1 = arm all four write masters of the lite IFE. */
#ifndef LMI_LITE_ALL_WM
#define LMI_LITE_ALL_WM	0
#endif
/* 1 = enable the write master only after the register update. */
#ifndef LMI_WM_ENABLE_LAST
#define LMI_WM_ENABLE_LAST	0
#endif
/* camif-lite module config value to try (1 was enough for SOF/EOF, not data). */
#ifndef LMI_CAMIF_MODULE
#define LMI_CAMIF_MODULE	0u
#endif
/* 1 = reset the full IFE480 before configuring it (the write-master probe showed
 * the clients accept writes without a reset, so this can be disabled). */
#ifndef LMI_FULL_RESET
#define LMI_FULL_RESET	0
#endif
/* 1 = arm every full-IFE client with the buffer (find the wired client). */
#ifndef LMI_SHOOTOUT
#define LMI_SHOOTOUT	0
#endif
/* 1 = re-issue the IFE register update while waiting for the frame. */
#ifndef LMI_RUP_EACH_FRAME
#define LMI_RUP_EACH_FRAME	0
#endif
/* Write-master packer: 0 = PLAIN_128 (16-byte beats), 1 = byte granular. */
#ifndef LMI_PACKER
#define LMI_PACKER	0u
#endif
/* RX_CFG1: bit6 = MISR enable (Android sets it), bit0 = ECC correction. */
#ifndef LMI_RX_CFG1
#define LMI_RX_CFG1	0x01u
#endif
/* 1 = also write the RX/RDI interrupt masks and ERR_RECOVERY_CFG0, which the
 * test-generator path never touches. */
#ifndef LMI_CSID_EXTRA
#define LMI_CSID_EXTRA	0
#endif
/* 1 = reset the CSID before configuring it. The test-generator path that reaches
 * memory never resets it and runs on whatever the boot firmware left. */
/* CSI2 RX_CFG1: bit6 MISR, bit4 COMPLETE_STREAM_EN, bit0 ECC correction. */
#ifndef LMI_RX_CFG1_VAL
#define LMI_RX_CFG1_VAL	(1u << 6 | 1u)
#endif
/* 1 = pulse the CSI2 RX sub-block reset (0x110) before configuring the RDI. */
/* 1 = sweep the CSID's phy_sel field (0x100 bits[22:20]) while streaming. */
#ifndef LMI_PHY_SWEEP
#define LMI_PHY_SWEEP	0
#endif
#ifndef LMI_CSID_RX_RESET
#define LMI_CSID_RX_RESET	1
#endif
#ifndef LMI_CSID_RESET
#define LMI_CSID_RESET	1
#endif
/* Virtual channel the RDI0 path accepts; the module asks for 0. */
#ifndef LMI_RDI_VC
#define LMI_RDI_VC	0u
#endif

#ifndef LMI_CSID_TOP_EN
#define LMI_CSID_TOP_EN	0
#endif

/* 1 = reset the IFE-lite before configuring the write master. The test-generator
 * path that does reach memory never resets it; keep this off to reproduce that
 * state exactly and find out whether the reset is what stops the write master. */
#ifndef LMI_IFE_RESET
#define LMI_IFE_RESET	0
#endif

/* 1 = write the write-master block exactly as the test-generator path that does
 * reach memory writes it (same code base, same bus version). */
#ifndef LMI_WM_UMI
#define LMI_WM_UMI	0
#endif

/* Which write master carries the RDI, and whether it runs in line mode. On the
 * lite bus the RDI may be wired to WM1 even though the test generator used WM0. */
/* cam_vfe_bus_ver3.c get_wm_idx(): the write master that carries RDI n is
 * n on the lite bus and 23 + n on the full one. */
#ifndef LMI_WM_INDEX
#define LMI_WM_INDEX	(LMI_FULL_ISP ? 23 : 0)
#endif
#ifndef LMI_WM_LINE_MODE
#define LMI_WM_LINE_MODE	0
#endif
/* 1 = also write the CSID top holds after the sensor starts. */
#ifndef LMI_CSID_TOP_10
#define LMI_CSID_TOP_10	0
#endif
/* Which ISP pair the sensor path drives: 0 = csid-lite0/ife-lite0 (0x0acd9000,
 * write master at 0x1C00), 1 = csid0/ife0 (0x0acb4000, write master at 0xAC00).
 * The lmi device tree carries both; the register maps differ per Android's
 * vfe480_bus_hw_info / vfe48x_bus_hw_info. */
#ifndef LMI_FULL_ISP
#define LMI_FULL_ISP	0
#endif

#if LMI_FULL_ISP
#define LMI_WM_BASE	(0xac00u + 0x100u * LMI_WM_INDEX)
#define LMI_RUP_OFF	0x34u
#define LMI_DBG_OFF	0xdcu
static uint32_t
lmi_off(uint32_t lite)
{
	switch (lite) {
	case 0x1a08: return 0xaa08;
	case 0x1adc: return 0xaadc;
	case 0x1a18: return 0xaa18;
	case 0x1a20: return 0xaa20;
	case 0x1a28: return 0xaa28;
	case 0x1a2c: return 0xaa2c;
	case 0x1a30: return 0xaa30;
	case 0x1a68: return 0xaa68;
	case 0x1a70: return 0xaa70;
	case 0x1a34: return 0xaa34;
	case 0x1a38: return 0xaa38;
	case 0x1a3c: return 0xaa3c;
	case 0x1a40: return 0xaa40;
	case 0x1c68: return 0xac68;
	case 0x1c6c: return 0xac6c;
	case 0x1c70: return 0xac70;
	case 0x1c74: return 0xac74;
	default: return lite;
	}
}
#else
#define LMI_WM_BASE	(0x1c00u + 0x100u * LMI_WM_INDEX)
#define LMI_RUP_OFF	0x20u
#define LMI_DBG_OFF	0x74u
#define lmi_off(x)	(x)
#endif

#define UD_IOVA 0x40000000ull
/* Level 1 + one level 2 table + up to 48 level 3 tables (2 MB each = 96 MB of IOVA):
 * the 16MP wide mode's ring (4 x 20 MB) needs 40 of them. */
#define LMI_UD_TABLES_BYTES (8u * 4096u + 48u * 4096u)
#define LMI_RING_SLOTS 4
#define UD_SID 0x800u
#define UD_MASK 0x440u /* DT data writers 800/840, aliases c00/c40; no odd streams */
#define UD_FSR_FAULT 0xc00001feu
#define UD_WIDTH 320u
#define UD_HEIGHT 240u
#define UD_STRIDE 400u
#define UD_BYTES (UD_STRIDE*UD_HEIGHT)
static struct {
	vm_offset_t ife, csid, smmu, gr1, cb, memory, tables;
	vm_size_t size, slot_pitch; /* nonzero only for the IMX686 preview ring */
	unsigned smr, context, installed;
	unsigned slots[2];
	uint32_t old_smrs[2], old_s2crs[2];
	uint32_t old_smr, old_s2cr, old_cbar, old_cba2r, old_cb[9];
	bool mapped, running, context_changed;
	bool sensor_final_fault, retain_on_timeout;
	unsigned cfg_phy, cfg_lanes; uint32_t cfg_lane_cfg; bool cfg_cphy;
	uint32_t width, height, stride;	/* sensor path only */
	uint32_t camnoc_saved[5];	/* IFE RDI write-port priority defaults */
	bool camnoc_changed;
} ud;
static const unsigned ud_cbregs[9] = {0,0x10,0x20,0x24,0x28,0x2c,0x30,0x38,0x3c};
struct ud_header {
	char magic[8];
	uint32_t width,height,stride,format,bayer,frames,frame_bytes,source;
	char sensor[16];
	uint32_t last;
};
static uint32_t
dr(vm_offset_t p, unsigned o)
{
	uint32_t v=*(volatile uint32_t *)(p+o);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}
static void
dw(vm_offset_t p,unsigned o,uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(p+o)=v;
	__asm__ volatile("dsb osh" ::: "memory");
}
static void
dcache(vm_offset_t p,vm_size_t size)
{
	for(vm_offset_t end=p+size;p<end;p+=64)
		__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}
static void
dcache_inv(vm_offset_t p, vm_size_t size)
{
	for (vm_offset_t end = p + size; p < end; p += 64)
		__asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}
static bool
dsync(void)
{
	dw(ud.cb,0x610,ud.context); dw(ud.cb,0x7f0,1);
	for(unsigned us=0;us<1000;us++) {
		if(!(dr(ud.cb,0x7f4)&1))return true;
		delay(1);
	}
	return false;
}

static int
dmap(void)
{
	/* Only a free match and an unused, disabled, fault-free context qualify.
	 * The same mutex serializes the board's other SMMU clients.
	 */
	if(!ud.smmu)ud.smmu=ml_io_map(0x15000000,0x1000);
	if(!ud.smmu)return ENOMEM;
	uint32_t scr0=dr(ud.smmu,0),id0=dr(ud.smmu,0x20),id1=dr(ud.smmu,0x24);
	unsigned page=(id1>>31)?0x10000:0x1000, pages=2u<<((id1>>28)&7);
	unsigned matches=id0&255, contexts=id1&255;
	hakios_tl("UMI camera DMA: SMMU IDR0=%#x IDR1=%#x matches=%u contexts=%u\n",id0,id1,matches,contexts);
	if(!(id0&(1u<<27))||(scr0&(1u<<3))||!matches||matches>128||!contexts||contexts>128||contexts>pages||2ull*page*pages!=0x100000)return ENODEV;
	if(!ud.gr1)ud.gr1=ml_io_map(0x15000000+page,0x1000);
	if(!ud.gr1)return ENOMEM;
	bool used[128]={false};
	unsigned free_match=~0u, available=0;
	for(unsigned i=0;i<matches;i++) {
		uint32_t smr=dr(ud.smmu,0x800+4*i),s2cr=dr(ud.smmu,0xc00+4*i);
		if(smr&(1u<<31)) {
			if((s2cr&255)<128)used[s2cr&255]=true;
			if(!(((smr&0x7fff)^UD_SID)&~(((smr>>16)&0x7fff)|UD_MASK)))return EBUSY;
		} else if(available<2) {ud.slots[available++]=i;if(free_match==~0u)free_match=i;}
	}
	if(available<2)return EBUSY;
	unsigned cb;
	for(cb=0;cb<contexts;cb++) {
		if(used[cb])continue;
		vm_offset_t mapped=ml_io_map(0x15000000+(uint64_t)(pages+cb)*page,0x1000);
		if(!mapped)return ENOMEM;
		if(!(dr(mapped,0)&1)&&!(dr(mapped,0x58)&UD_FSR_FAULT)) {ud.cb=mapped;break;}
	}
	if(cb==contexts)return EBUSY;
	ud.context=cb;ud.smr=free_match;
	ud.old_smr=dr(ud.smmu,0x800+4*free_match);
	ud.old_s2cr=dr(ud.smmu,0xc00+4*free_match);
	for(unsigned i=0;i<2;i++) {
		ud.old_smrs[i]=dr(ud.smmu,0x800+4*ud.slots[i]);
		ud.old_s2crs[i]=dr(ud.smmu,0xc00+4*ud.slots[i]);
	}
	ud.old_cbar=dr(ud.gr1,4*cb);ud.old_cba2r=dr(ud.gr1,0x800+4*cb);
	for(unsigned i=0;i<9;i++)ud.old_cb[i]=dr(ud.cb,ud_cbregs[i]);
	hakios_tl("UMI camera DMA: selected CB%u at %#lx SMR%u old CBAR=%#x CBA2R=%#x SCTLR=%#x FSR=%#x\n",cb,(unsigned long)(0x15000000+(uint64_t)(pages+cb)*page),free_match,ud.old_cbar,ud.old_cba2r,ud.old_cb[0],dr(ud.cb,0x58));
	/* One level-3 table holds 512 entries, i.e. 2 MB of address space. A frame
	 * larger than that needs more of them; with a single table the tail of the
	 * buffer was never translated at all. */
	unsigned npages=(unsigned)((ud.size+4095)>>12);
	unsigned nl3=(npages+511)>>9;
	if(nl3>48)nl3=48;
	uint64_t *l1=(uint64_t *)ud.tables,*l2=(uint64_t *)(ud.tables+4096);
	l1[(UD_IOVA>>30)&511]=kvtophys((vm_offset_t)l2)|3;
	for(unsigned t=0;t<nl3;t++) {
		uint64_t *l3=(uint64_t *)(ud.tables+8192+t*4096);
		l2[((UD_IOVA>>21)&511)+t]=kvtophys((vm_offset_t)l3)|3;
		for(unsigned q=0;q<512;q++) {
			unsigned idx=t*512+q;
			l3[q]=idx<npages?
			    kvtophys(ud.memory+4096ull*idx)|3ull|(1ull<<6)|(2ull<<8)|(1ull<<10)|(1ull<<11):0;
		}
	}
	dcache(ud.tables,8192+nl3*4096);
	hakios_tl("UMI camera DMA: mapped %u pages (%u KB) over %u level-3 tables\n",
	    npages,npages*4,nl3);
	ud.context_changed=true;
	dw(ud.cb,0,0);dw(ud.gr1,0x800+4*cb,1);dw(ud.gr1,4*cb,1u<<16|3u<<8|15u<<12);
	dw(ud.cb,0x10,1u|1u<<4|7u<<15);dw(ud.cb,0x30,25u|1u<<8|1u<<10|3u<<12|1u<<23);
	uint64_t ttbr=kvtophys(ud.tables)|(uint64_t)cb<<48;
	dw(ud.cb,0x20,(uint32_t)ttbr);dw(ud.cb,0x24,(uint32_t)(ttbr>>32));
	dw(ud.cb,0x28,0);dw(ud.cb,0x2c,0);dw(ud.cb,0x38,0xf404ff44);dw(ud.cb,0x3c,0);
	/* Prove the translation configuration before enabling the context or
	 * exposing a DMA stream. A stale TTBR must never become our mapping.
	 */
	if((dr(ud.gr1,4*cb)&0x30000)!=(1u<<16)||!(dr(ud.gr1,0x800+4*cb)&1)||
	    (dr(ud.cb,0x10)&0x38017)!=(1u|1u<<4|7u<<15)||
	    dr(ud.cb,0x30)!=(25u|1u<<8|1u<<10|3u<<12|1u<<23)||
	    dr(ud.cb,0x20)!=(uint32_t)ttbr||dr(ud.cb,0x24)!=(uint32_t)(ttbr>>32)||
	    dr(ud.cb,0x28)||dr(ud.cb,0x2c)||dr(ud.cb,0x38)!=0xf404ff44||dr(ud.cb,0x3c)) {
		hakios_tl("UMI camera DMA: context translation registers did not read back; refusing DMA\n");
		return EIO;
	}
	if(!dsync())return ETIMEDOUT;
	dw(ud.cb,0,1u|1u<<1|1u<<2|1u<<5|1u<<8|1u<<12);
	hakios_tl("UMI camera DMA: CB%u enable readback SCTLR=%#x TCR=%#x TCR2=%#x TTBR=%#x:%08x FSR=%#x\n",cb,dr(ud.cb,0),dr(ud.cb,0x30),dr(ud.cb,0x10),dr(ud.cb,0x24),dr(ud.cb,0x20),dr(ud.cb,0x58));
	if(!(dr(ud.cb,0)&1))return EIO;
	/* Use only DT data writers 800/840 (and their bit10 aliases).
	 * The CPU configures this capture directly; it does not use the odd
	 * command streams. UMI accepted 800 but rejected the 801 SMR write.
	 */
	static const unsigned sids[2]={0x800,0x840};
	ud.mapped=true;
	for(unsigned i=0;i<2;i++) {
		unsigned slot=ud.slots[i];
		uint32_t wanted=1u<<31|0x400u<<16|sids[i], route=cb|(3u<<8);
		ud.installed=i+1; /* rollback includes a partially written slot */
		dw(ud.smmu,0xc00+4*slot,route); /* v500 non-shareable output */
		dw(ud.smmu,0x800+4*slot,wanted);
		uint32_t smr_back=dr(ud.smmu,0x800+4*slot),s2cr_back=dr(ud.smmu,0xc00+4*slot);
		hakios_tl("UMI camera DMA: route SMR%u requested %#x read %#x; S2CR requested %#x read %#x\n",slot,wanted,smr_back,route,s2cr_back);
		if(smr_back!=wanted||(s2cr_back&0x300ff)!=cb)return EIO;
	}
	hakios_tl("UMI camera DMA: context %u match %u, SID %#x mask %#x, %lu bytes\n",cb,free_match,UD_SID,UD_MASK,(unsigned long)ud.size);
	return 0;
}

void
umi_camera_dma_quiesce(bool panic)
{
	/* If the device did not acknowledge its stop/reset, keep the private target
	 * and its translation alive until the bounded diagnostic boot reboots. */
	if (ud.retain_on_timeout) return;
	if(ud.running) {
		dw(ud.csid,0x600,0); /* TPG first, then the receiver and writer. */
		dw(ud.csid,0x208,2);dw(ud.csid,0x200,dr(ud.csid,0x200)&~(1u<<31));
		dw(ud.ife,0x1c00,0);dw(ud.ife,0x20,1);delay(1000);
		dw(ud.ife,0x1a18,0);dw(ud.ife,0x1a20,1u<<4);dw(ud.ife,0x1a30,1);
		dw(ud.csid,0x100,0);ud.running=false;
	}
	if(!ud.context_changed)return;
	/* Panic has stopped the other CPUs; never block on their mutex. Only
	 * this client's match/context are changed, not global SMMU controls.
	 */
	if(!panic)lck_mtx_lock(&hakios_smmu_lock);
	uint32_t fault=dr(ud.cb,0x58)&UD_FSR_FAULT;
	if(fault)hakios_tl("UMI camera DMA: context fault %#x FAR=%#x:%08x syndrome=%#x\n",fault,dr(ud.cb,0x64),dr(ud.cb,0x60),dr(ud.cb,0x68));
	if(ud.mapped) {
		for(unsigned n=ud.installed;n;n--) {
			unsigned i=n-1;
			dw(ud.smmu,0x800+4*ud.slots[i],ud.old_smrs[i]);
			dw(ud.smmu,0xc00+4*ud.slots[i],ud.old_s2crs[i]);
		}
		ud.installed=0;ud.mapped=false;
	}
	dw(ud.cb,0,0);
	if(!dsync())hakios_tl("UMI camera DMA: cleanup TLB synchronization timed out\n");
	if(fault)dw(ud.cb,0x58,fault);
	for(unsigned i=1;i<9;i++)dw(ud.cb,ud_cbregs[i],ud.old_cb[i]);
	dw(ud.gr1,4*ud.context,ud.old_cbar);dw(ud.gr1,0x800+4*ud.context,ud.old_cba2r);
	dw(ud.cb,0,ud.old_cb[0]);ud.context_changed=false;
	if(!panic)lck_mtx_unlock(&hakios_smmu_lock);
}


/* One line of every register that the two data sources (CSID test pattern and the
 * sensor's CSI2 receiver) could differ in, so the two runs can be diffed. */
static void
umi_camera_dump_state(const char *tag)
{
	if (!ud.csid || !ud.ife) return;
	hakios_tl("UMI state %s: csid "
	    "10=%#x 24=%#x 30=%#x 100=%#x 104=%#x 160=%#x 200=%#x 204=%#x 208=%#x 20c=%#x 210=%#x 2b0=%#x 2e0=%#x\n",
	    tag,
	    dr(ud.csid, 0x10), dr(ud.csid, 0x24), dr(ud.csid, 0x30), dr(ud.csid, 0x100),
	    dr(ud.csid, 0x104), dr(ud.csid, 0x160), dr(ud.csid, 0x200), dr(ud.csid, 0x204),
	    dr(ud.csid, 0x208), dr(ud.csid, 0x20c), dr(ud.csid, 0x210),
	    dr(ud.csid, LMI_RDI_BASE + 0xb0), dr(ud.csid, LMI_RDI_BYTE_CNT_LO));
#if LMI_FULL_CSID_DUMP
	{
		/* Whole CSID, main block and the RDI0 window: the two data sources have
		 * to be diffed, not guessed at. */
		for (unsigned b = 0x000; b < 0x300; b += 0x10) {
			hakios_tl("UMI state %s: c %#04x: %#x %#x %#x %#x | %#x %#x %#x %#x | "
			    "%#x %#x %#x %#x | %#x %#x %#x %#x\n", tag, b,
			    dr(ud.csid, b), dr(ud.csid, b + 4), dr(ud.csid, b + 8), dr(ud.csid, b + 0xc),
			    dr(ud.csid, b + 0x10), dr(ud.csid, b + 0x14), dr(ud.csid, b + 0x18), dr(ud.csid, b + 0x1c),
			    dr(ud.csid, b + 0x20), dr(ud.csid, b + 0x24), dr(ud.csid, b + 0x28), dr(ud.csid, b + 0x2c),
			    dr(ud.csid, b + 0x30), dr(ud.csid, b + 0x34), dr(ud.csid, b + 0x38), dr(ud.csid, b + 0x3c));
		}
		for (unsigned b = 0x600; b < 0x660; b += 0x10) {
			hakios_tl("UMI state %s: t %#04x: %#x %#x %#x %#x\n", tag, b,
			    dr(ud.csid, b), dr(ud.csid, b + 4), dr(ud.csid, b + 8), dr(ud.csid, b + 0xc));
		}
	}
#endif
	{
		/* Every RDI0 register, to see what the previous boot left behind: the
		 * CSID's reset strobe 0x1e preserves the register block. */
		for (unsigned b = 0x200; b < 0x2e8; b += 0x10) {
			hakios_tl("UMI state %s: rdi %#x: %#x %#x %#x %#x | %#x %#x %#x %#x | "
			    "%#x %#x %#x %#x | %#x %#x %#x %#x\n", tag, b,
			    dr(ud.csid, b), dr(ud.csid, b + 4), dr(ud.csid, b + 8), dr(ud.csid, b + 0xc),
			    dr(ud.csid, b + 0x10), dr(ud.csid, b + 0x14), dr(ud.csid, b + 0x18), dr(ud.csid, b + 0x1c),
			    dr(ud.csid, b + 0x20), dr(ud.csid, b + 0x24), dr(ud.csid, b + 0x28), dr(ud.csid, b + 0x2c),
			    dr(ud.csid, b + 0x30), dr(ud.csid, b + 0x34), dr(ud.csid, b + 0x38), dr(ud.csid, b + 0x3c));
		}
	}
	hakios_tl("UMI state %s: rdi counters ping 2e0=%#x pong 2e4=%#x; sof ts %#x/%#x eof ts %#x/%#x; ctrl 208=%#x\n",
	    tag, dr(ud.csid, LMI_RDI_BYTE_CNT_LO), dr(ud.csid, LMI_RDI_BYTE_CNT_HI),
	    dr(ud.csid, LMI_RDI_BASE + 0x90), dr(ud.csid, LMI_RDI_BASE + 0x98),
	    dr(ud.csid, 0x2a0), dr(ud.csid, 0x2a8), dr(ud.csid, LMI_RDI_BASE + 8));
	/* 0x4/0x8/0xc are the 480-generation counterparts of the 680's
	 * CSID_TOP_IO_PATH_CFG0 (which carries OUTPUT_IFE_EN); neither vendor nor
	 * mainline ever touch them, so nobody has looked at them on this board. */
	hakios_tl("UMI state %s: csidtop 0=%#x 4=%#x 8=%#x c=%#x 10=%#x 14=%#x\n",
	    tag, dr(ud.csid, 0x00), dr(ud.csid, 0x04), dr(ud.csid, 0x08),
	    dr(ud.csid, 0x0c), dr(ud.csid, 0x10), dr(ud.csid, 0x14));
	hakios_tl("UMI state %s: csid last long pkt 128=%#x (dt %#x vc %#x) pkts=%#x ecc=%#x crc=%#x\n",
	    tag, dr(ud.csid, 0x128), dr(ud.csid, 0x128) & 0x3fu, (dr(ud.csid, 0x128) >> 6) & 0x3u,
	    dr(ud.csid, 0x160), dr(ud.csid, 0x164), dr(ud.csid, 0x168));
	hakios_tl("UMI state %s: rdi format 278=%#x (lines %u, pixels %u) status 250=%#x\n",
	    tag, dr(ud.csid, 0x278), (dr(ud.csid, 0x278) >> 16) & 0x3fffu, dr(ud.csid, 0x278) & 0xffffu,
	    dr(ud.csid, 0x250));
	hakios_tl("UMI state %s: ife "
	    "40=%#x 44=%#x 1a08=%#x 1a18=%#x 1a28=%#x 1a2c=%#x 1a68=%#x 1a70=%#x "
	    "1c00=%#x 1c04=%#x 1c08=%#x 1c0c=%#x 1c14=%#x 1c64=%#x\n",
	    tag,
	    dr(ud.ife, 0x40), dr(ud.ife, 0x44), dr(ud.ife, lmi_off(0x1a08)), dr(ud.ife, lmi_off(0x1a18)),
	    dr(ud.ife, lmi_off(0x1a28)), dr(ud.ife, lmi_off(0x1a2c)), dr(ud.ife, lmi_off(0x1a68)),
	    dr(ud.ife, lmi_off(0x1a70)),
	    dr(ud.ife, LMI_WM_BASE), dr(ud.ife, LMI_WM_BASE + 4), dr(ud.ife, LMI_WM_BASE + 8),
	    dr(ud.ife, LMI_WM_BASE + 0xc), dr(ud.ife, LMI_WM_BASE + 0x14), dr(ud.ife, LMI_WM_BASE + 0x64),
	    dr(ud.ife, LMI_WM_BASE + 0x68), dr(ud.ife, LMI_WM_BASE + 0x6c), dr(ud.ife, LMI_WM_BASE + 0x70));
	{
		/* Did anything land anywhere in the capture buffer? Sample one word per
		 * page across the whole payload. */
		uint64_t span = (uint64_t)ud.stride * ud.height;
		uint64_t first_off = ~0ull, hits = 0;

		for (uint64_t off = 0; off + 4 <= span; off += 4096) {
			uint32_t v = dr(ud.memory + 4096 + off, 0);

			if (v != 0xa5a5a5a5u) {
				if (first_off == ~0ull) first_off = off;
				hits++;
			}
		}
		hakios_tl("UMI state %s: payload scan %llu bytes: %llu pages not 0xa5, first at %#llx (%#x); addr74 now %#x\n",
		    tag, (unsigned long long)span, (unsigned long long)hits,
		    (unsigned long long)(first_off == ~0ull ? 0 : first_off),
		    first_off == ~0ull ? 0u : dr(ud.memory + 4096 + first_off, 0),
		    dr(ud.ife, LMI_WM_BASE + 0x74));
	}
	hakios_tl("UMI state %s: buffers %#x %#x %#x %#x | %#x %#x %#x %#x | smmu fsr=%#x far=%#x cb=%#x sgfsr=%#x\n",
	    tag,
	    dr(ud.memory, 0), dr(ud.memory, 4), dr(ud.memory, 8), dr(ud.memory, 0xc),
	    dr(ud.memory, 0x2000), dr(ud.memory, 0x2004), dr(ud.memory, 0x4000), dr(ud.memory, 0x4004),
	    dr(ud.cb, 0x58), dr(ud.cb, 0x60), dr(ud.cb, 0x68), dr(ud.smmu, 0x6c));
	{
		/* The whole camif-lite RDI block, to diff the working source against the
		 * one that never reaches memory. */
		for (unsigned base = 0x1200; base < 0x12a0; base += 0x10) {
			hakios_tl("UMI state %s: camif %#x: %#x %#x %#x %#x | %#x %#x %#x %#x | "
			    "%#x %#x %#x %#x | %#x %#x %#x %#x\n", tag, base,
			    dr(ud.ife, base), dr(ud.ife, base + 4), dr(ud.ife, base + 8), dr(ud.ife, base + 0xc),
			    dr(ud.ife, base + 0x10), dr(ud.ife, base + 0x14), dr(ud.ife, base + 0x18), dr(ud.ife, base + 0x1c),
			    dr(ud.ife, base + 0x20), dr(ud.ife, base + 0x24), dr(ud.ife, base + 0x28), dr(ud.ife, base + 0x2c),
			    dr(ud.ife, base + 0x30), dr(ud.ife, base + 0x34), dr(ud.ife, base + 0x38), dr(ud.ife, base + 0x3c));
		}
	}
	hakios_tl("UMI state %s: addr status 68=%#x 6c=%#x 70=%#x 74=%#x\n", tag,
	    dr(ud.ife, LMI_WM_BASE + 0x68), dr(ud.ife, LMI_WM_BASE + 0x6c),
	    dr(ud.ife, LMI_WM_BASE + 0x70), dr(ud.ife, LMI_WM_BASE + 0x74));
	hakios_tl("UMI state %s: wm tail 74=%#x 78=%#x 7c=%#x 80=%#x 84=%#x; camif 1260=%#x 1268=%#x 126c=%#x; "
	    "violation 1a64=%#x 1a68=%#x 1a70=%#x\n", tag,
	    dr(ud.ife, LMI_WM_BASE + 0x74), dr(ud.ife, LMI_WM_BASE + 0x78), dr(ud.ife, LMI_WM_BASE + 0x7c),
	    dr(ud.ife, LMI_WM_BASE + 0x80), dr(ud.ife, LMI_WM_BASE + 0x84),
	    dr(ud.ife, 0x1260), dr(ud.ife, 0x1268), dr(ud.ife, 0x126c),
	    dr(ud.ife, 0x1a64), dr(ud.ife, lmi_off(0x1a68)), dr(ud.ife, lmi_off(0x1a70)));
}


/* A whole-IFE dump so the working path (test generator) and the failing one
 * (the sensor's receiver) can be diffed byte for byte. */
static void
lmi_ife_full_dump(const char *tag)
{
	static const struct { uint16_t from, to; } spans[] = {
		{ 0x00, 0xa0 }, { 0x1200, 0x12a0 }, { 0x1a00, 0x1a80 }, { 0x1c00, 0x1c90 },
	};

	if (!ud.ife) return;
	for (unsigned r = 0; r < sizeof(spans) / sizeof(spans[0]); ++r) {
		for (unsigned o = spans[r].from; o < spans[r].to; o += 4) {
			hakios_tl("UMI ife %s: %#06x %#x\n", tag, o, dr(ud.ife, o));
		}
	}
}

static void lmi_camdev_make(void);
int umi_camera_sensor_release(void);
#include "lmi_imx686_preview.inc"

/* ---- /dev/hakios-camera: the one frame umi_camera_tpg() left in memory --------
 * iOS's media stack (libredwood-media.dylib, injected into mediaserverd) opens the
 * node and reads a struct hakios_camera_frame followed by the frame's bytes. */
static int
lmi_cam_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return lmi_preview_open();
}

static int
lmi_cam_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return lmi_preview_close();
}

static int
lmi_cam_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct ud_header *h = (struct ud_header *)ud.memory;
	struct hakios_camera_frame f;
	int error;

	if (ud.slot_pitch) return lmi_preview_read(uio);
	if (!ud.memory || !h->frames) return EAGAIN;
	memset(&f, 0, sizeof(f));
	memcpy(f.magic, HAKIOS_CAMERA_MAGIC, 8);
	f.header_bytes = sizeof(f);
	f.width = h->width; f.height = h->height; f.stride = h->stride;
	f.format = 1; f.bayer = h->bayer; f.black = 64;
	f.sequence = 1;
	f.time = mach_absolute_time();
	f.exposure_lines = 0; f.line_ns = 1;
	f.gain = 1; f.gain_unity = 1; f.gain_max = 0;
	f.frame_lines = h->height; f.frame_lines_min = h->height; f.frame_lines_max = h->height;
	f.margin = 0; f.sensor = 1; f.focus = HAKIOS_CAMERA_NO_FOCUS;
	if (uio_resid(uio) < (user_ssize_t)sizeof(f)) return EINVAL;
	if ((error = uiomove(&f, sizeof(f), uio)) != 0) return error;
	user_ssize_t remaining = uio_resid(uio);
	if (remaining == 0) return 0;
	size_t want = MIN((size_t)remaining, (size_t)h->frame_bytes);
	error = uiomove((void *)(ud.memory + 4096), want, uio);
	if (!error && remaining - uio_resid(uio) == h->frame_bytes) {
		/* Limit receipts independently for the media service and the diagnostic
		 * reader. Repeated reads of this retained frame have the same sequence. */
		static unsigned receipts[2];
		char name[32] = {0};
		proc_selfname(name, sizeof(name));
		unsigned slot = (strcmp(name, "mediaserverd") == 0);
		if (__atomic_fetch_add(&receipts[slot], 1u, __ATOMIC_RELAXED) < 3u)
			hakios_tl("lmi-id-v1 frame delivered proc=%s pid=%d seq=%llu header=%u pixels=%u stride=%u\n",
			    name, proc_pid(current_proc()), f.sequence, f.header_bytes, h->frame_bytes, f.stride);
	}
	return error;
}

static int
lmi_cam_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	return lmi_preview_write(uio);
}

static int
lmi_cam_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flags, __unused struct proc *p)
{
	if (ud.slot_pitch) return lmi_preview_ioctl(cmd, data);
	return ENOTTY;
}

static const struct cdevsw lmi_camdev_cdevsw = {
	.d_open = lmi_cam_open, .d_close = lmi_cam_close, .d_read = lmi_cam_read, .d_write = lmi_cam_write,
	.d_ioctl = lmi_cam_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool lmi_camdev_made;

static void
lmi_camdev_make(void)
{
	if (lmi_camdev_made) return;
	int major = cdevsw_add(-1, &lmi_camdev_cdevsw);

	if (major < 0) { hakios_tl("UMI camera DMA: cdevsw_add failed\n"); return; }
	void *node = devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-camera");
	lmi_camdev_made = node != NULL;
	if (node) {
		/* The redwood-v23 mediaserverd adapter uses the legacy name. Both names
		 * must refer to the same cdev and the same validated frame. */
		int link_rc = devfs_make_link(node, "redwood-camera");
		hakios_tl("lmi-id-v1 devfs redwood-camera alias rc=%d major=%d\n", link_rc, major);
	}
	hakios_tl("UMI camera DMA: %s /dev/hakios-camera (major %d)\n",
	    lmi_camdev_made ? "made" : "could not make", major);
}

int
umi_camera_tpg(vm_offset_t ife,vm_offset_t csid)
{
	if(ud.memory)return EBUSY; /* one retained capture per diagnostic boot */
	ud.ife=ife;ud.csid=csid;ud.size=round_page(4096+UD_BYTES);
	if(kmem_alloc_contig(kernel_map,&ud.memory,ud.size,PAGE_MASK,0,0,KMA_KOBJECT|KMA_ZERO|KMA_DATA,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS)return ENOMEM;
	if(kmem_alloc(kernel_map,&ud.tables,LMI_UD_TABLES_BYTES,KMA_KOBJECT|KMA_ZERO|KMA_DATA,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS)return ENOMEM;
	struct ud_header *h=(struct ud_header *)ud.memory;
	memcpy(h->magic,"RWCAM001",8);h->width=UD_WIDTH;h->height=UD_HEIGHT;h->stride=UD_STRIDE;
	h->format=1;h->bayer=0;h->frame_bytes=UD_BYTES;h->source=0;strlcpy(h->sensor,"UMI CSID TPG",sizeof(h->sensor));
	memset((void *)(ud.memory+4096),0xa5,UD_BYTES);dcache(ud.memory,ud.size);
	lck_mtx_lock(&hakios_smmu_lock);int error=dmap();lck_mtx_unlock(&hakios_smmu_lock);
	if(error){umi_camera_dma_quiesce(false);return error;}
	/* CSID480 RAW10 RDI0, internal test generator; no PHY is selected. */
	ud.running=true;
	dw(csid,0x100,LMI_TPG_RX_CFG0);dw(csid,0x104,1u<<6|1u);
	dw(csid,0x200,0x2bu<<16|15u<<12|1u<<2|3u);dw(csid,0x204,2);
	static const unsigned rdi_regs[]={0x20c,0x210,0x214,0x218,0x224,0x228,0x22c,0x230};
	for(unsigned i=0;i<8;i++)dw(csid,rdi_regs[i],i&1?1:0);
	dw(csid,0x200,1u<<31|0x2bu<<16|15u<<12|1u<<2|3u);dw(csid,0x208,1);
#if LMI_CSID_MEASURE
	/* Same measurement as the sensor path, so the two can be compared: this is
	 * the only register the RDI fills from the frame it actually receives. */
	dw(csid, 0x270, dr(csid, 0x270) | 0xcu);
#endif
	/* VFE bus-v3 frame mode, RDI0 at 1c00, completion group bit4. */
	dw(ife,0x1a08,0x3ffffff);dw(ife,0x1a34,0);dw(ife,0x1adc,0);
	dw(ife,0x1c64,15);dw(ife,0x1c0c,0xffff);dw(ife,0x1c10,0);dw(ife,0x1c14,UD_STRIDE);dw(ife,0x1c18,0);
	dw(ife,0x1c08,0);dw(ife,0x1c30,0);dw(ife,0x1c34,1);dw(ife,0x1c38,0);dw(ife,0x1c3c,1);
	dw(ife,0x1a20,(1u<<4)|1u);dw(ife,0x1a30,1);dw(ife,0x1a18,(1u<<4)|1u);
	dw(ife,0x1c04,(uint32_t)(UD_IOVA+4096));dw(ife,0x1c00,0x10001);dw(ife,0x20,1);
	dw(csid,0x604,1u<<10);dw(csid,0x608,0x3ffu<<12|0x740);
	dw(csid,0x60c,0x12345678);dw(csid,0x610,UD_WIDTH<<16|UD_HEIGHT);
	dw(csid,0x614,0x2b);dw(csid,0x618,2u<<16|8);dw(csid,0x640,1u<<5);dw(csid,0x648,0);
	dw(csid,0x600,4u<<20|0x80u<<8|3u<<4|7u);
	bool done=false;
	for(unsigned ms=0;ms<2000;ms+=10){
		delay_for_interval(10,NSEC_PER_MSEC);
		if(dr(ife,0x1a28)&(1u<<4)){done=true;break;}
		if(dr(ud.cb,0x58)&UD_FSR_FAULT)break;
	}
	hakios_tl("UMI camera DMA: TPG done=%u IFE IRQ=%#x/%#x bus=%#x/%#x CSID RDI=%#x status=%#x size=%#x/%#x\n",done,dr(ife,0x40),dr(ife,0x44),dr(ife,0x1a28),dr(ife,0x1a2c),dr(csid,0x30),dr(csid,0x250),dr(ife,0x1a68),dr(ife,0x1a70));
	hakios_tl("UMI camera DMA: TPG WM0 ctl=%#x addr=%#x incr=%#x line=%#x frm=%#x cfg=%#x packer=%#x drop=%#x/%#x/%#x/%#x busen=%#x/%#x addr-status=%#x/%#x/%#x/%#x\n",
	    dr(ife,0x1c00),dr(ife,0x1c04),dr(ife,0x1c08),dr(ife,0x1c0c),dr(ife,0x1c10),dr(ife,0x1c14),dr(ife,0x1c18),
	    dr(ife,0x1c30),dr(ife,0x1c34),dr(ife,0x1c38),dr(ife,0x1c3c),dr(ife,0x1a18),dr(ife,0x1a20),
	    dr(ife,0x1c68),dr(ife,0x1c6c),dr(ife,0x1c70),dr(ife,0x1c74));
	hakios_tl("UMI camera DMA: TPG phys pa=%#llx payload pa=%#llx (iova %#llx)\n",
	    (unsigned long long)kvtophys(ud.memory), (unsigned long long)kvtophys(ud.memory + 4096),
	    (unsigned long long)(UD_IOVA + 4096));
	hakios_tl("UMI camera DMA: TPG CSID rx=%#x rdi0=%#x rdi1=%#x top=%#x pkt=%#x bytes=%#x/%#x rdirq=%#x rxirq=%#x\n",
	    dr(csid,0x100),dr(csid,0x200),dr(csid,0x208),dr(csid,0x10),dr(csid,0x160),
	    dr(csid,0x2e4),dr(csid,0x2e0),dr(csid,0x30),dr(csid,0x20));
	bool faulted=(dr(ud.cb,0x58)&UD_FSR_FAULT)!=0;
	hakios_tl("UMI camera DMA: SMMU global fault=%#x stream=%#x\n",dr(ud.smmu,0x48),dr(ud.smmu,0x54));
	/* Working-state snapshot, taken before anything is torn down: the dump below
	 * runs after quiesce and therefore cannot be compared with the sensor path. */
	lmi_ife_full_dump("tpgraw");
	umi_camera_dump_state("tpgraw");
	umi_camera_dma_quiesce(false);dcache(ud.memory,ud.size);
	const uint8_t *frame=(const uint8_t *)(ud.memory+4096);
	bool changed=false,varied=false;
	for(unsigned i=0;i<UD_BYTES;i++){changed|=frame[i]!=0xa5;varied|=frame[i]!=frame[0];}
	bool guards=!memcmp(h->magic,"RWCAM001",8)&&h->width==UD_WIDTH&&h->height==UD_HEIGHT&&h->stride==UD_STRIDE;
	for(unsigned i=4096+UD_BYTES;i<ud.size;i++)guards&=((const uint8_t *)ud.memory)[i]==0;
	h->frames=done&&changed&&varied&&guards&&!faulted?1:0;
	hakios_tl("UMI camera DMA: buffer guards=%u context fault=%u\n",guards,faulted);
	hakios_tl("UMI camera DMA: frame changed=%u varied=%u frames=%u first=%02x %02x %02x %02x\n",changed,varied,h->frames,frame[0],frame[1],frame[2],frame[3]);
	if (h->frames && !lmi_camdev_made) lmi_camdev_make();
	dcache(ud.memory,4096);
	{
		uint8_t *m = (uint8_t *)ud.memory;
		unsigned pages = 0, firstbad = 0;
		unsigned total = (unsigned)(ud.size / 4096);

		for (unsigned i = 0; i < ud.size; i += 4096) {
			bool bad = false;

			for (unsigned j = 0; j < 4096; j += 64)
				if (m[i + j] != 0xa5) { bad = true; break; }
			if (bad) { if (!pages) firstbad = i; pages++; }
		}
		hakios_tl("UMI SCANALL tpg: %u of %u pages written (%.1f%% of the frame), first at %u\n",
		    pages, total, 100.0 * (double)(pages * 4096) / (double)UD_BYTES, firstbad);
	}
	hakios_tl("UMI WMDBG tpg: 1c78=%#x 1c7c=%#x 1c80=%#x 1c84=%#x | "
	    "1c68=%#x 1c6c=%#x 1c70=%#x 1c74=%#x | 1c00=%#x 1c08=%#x 1c0c=%#x 1c14=%#x\n",
	    dr(ud.ife, 0x1c78), dr(ud.ife, 0x1c7c), dr(ud.ife, 0x1c80), dr(ud.ife, 0x1c84),
	    dr(ud.ife, 0x1c68), dr(ud.ife, 0x1c6c), dr(ud.ife, 0x1c70), dr(ud.ife, 0x1c74),
	    dr(ud.ife, 0x1c00), dr(ud.ife, 0x1c08), dr(ud.ife, 0x1c0c), dr(ud.ife, 0x1c14));
	hakios_tl("UMI CAMIFSTAT tpg: 1204=%#x 1404=%#x 1604=%#x 1804=%#x | "
	    "1260=%#x 126c=%#x 1a28=%#x\n",
	    dr(ud.ife, 0x1204), dr(ud.ife, 0x1404), dr(ud.ife, 0x1604), dr(ud.ife, 0x1804),
	    dr(ud.ife, 0x1260), dr(ud.ife, 0x126c), dr(ud.ife, lmi_off(0x1a28)));
	lmi_ife_full_dump("tpg");
	umi_camera_dump_state("tpg");
	loader_recording[0]=kvtophys(ud.memory);loader_recording[1]=ud.size;loader_recording[2]=ud.memory;
	return h->frames?0:EIO;
}
/* Sensor-fed path: the same buffer, SMMU context and IFE write master as the test
 * generator, but the CSID takes CSI0 from the board's C-PHY instead of its own
 * pattern. The caller brings the PHY up and starts the sensor after this returns,
 * then calls umi_camera_sensor_wait(). */
/* S8: CSID-lite reset, hardware pass then register pass. The Mi 10 port only
 * masked interrupts here; the RDI path needs the full reset before its config. */
static void
ud_csid_reset(vm_offset_t c)
{
	/* The author's Kona sequence (redmi-k40 hakios.camera.c:csid_reset): interrupts
	 * masked and cleared, the paths off, then the hardware reset and the registers'
	 * reset, each waited for in the top status. */
	dw(c, 0x24, 0);				/* CSI2 RX irq mask */
	dw(c, 0x34, 0);				/* RDI0 irq mask */
	dw(c, 0x78, 1);				/* top irq clear */
	dw(c, 0x28, 0x0fffffffu);		/* CSI2 RX irq clear */
	for (unsigned r = 0; r < 4; ++r) dw(c, 0x38 + 0x10 * r, 0x7fff);
	dw(c, 0x80, 1);				/* irq cmd */
	dw(c, 0x104, 0x80);			/* RX_CFG1 bit7 during reset */
	for (unsigned r = 0; r < 4; ++r) dw(c, 0x200 + 0x100 * r, 2);
	for (unsigned hw = 0; hw < 2; ++hw) {
		dw(c, 0x78, 1); dw(c, 0x80, 1);
		for (unsigned us = 0; us < 1000; ++us) { if (!(dr(c, 0x70) & 1u)) break; delay(1); }
		if (hw == 0) { dw(c, 0x74, 1); dw(c, 0x80, 1); }
		dw(c, 0x10, hw == 0 ? 0x1eu : 0x1u);
		dw(c, 0x74, 1); dw(c, 0x80, 1);
		bool done = false;
		for (unsigned us = 0; us < 100000; ++us) {
			if (dr(c, 0x70) & 1u) { done = true; break; }
			delay(1);
		}
		hakios_tl("UMI camera DMA: csid reset %s done=%u (top %#x)\n",
		    hw == 0 ? "hardware" : "registers", done ? 1u : 0u, dr(c, 0x70));
		dw(c, 0x78, 1); dw(c, 0x80, 1);
	}
	dw(c, 0x74, 0);
}

static void
lmi_csid_configure(vm_offset_t csid, unsigned width, unsigned height, unsigned stride,
    unsigned phy, unsigned lanes, uint32_t lane_cfg, bool cphy);

int lmi_cam_alloc_ring(unsigned width, unsigned height, unsigned stride);
void lmi_cam_register_dev(void);

int
lmi_cam_alloc_ring(unsigned width, unsigned height, unsigned stride)
{
	vm_size_t need_bytes = (vm_size_t)stride * height;
	/* Ensure each slot comfortably holds IMX686 (2312x1300), OV13B10 (2104x1560), and S5K3T2 (1280x720). */
	vm_size_t min_frame = 2640u * 1560u;
	vm_size_t need_pitch = round_page((need_bytes > min_frame ? need_bytes : min_frame) + 65536);
	if (width == 0 || height == 0 || stride < width) return EINVAL;
	if (ud.memory && ud.tables) {
		if (need_bytes + 65536 > ud.slot_pitch) return EINVAL;
		ud.width = width; ud.height = height; ud.stride = stride;
		struct ud_header *h = (struct ud_header *)ud.memory;
		h->width = width; h->height = height; h->stride = stride; h->frame_bytes = stride * height;
		return 0;
	}
	ud.width = width; ud.height = height; ud.stride = stride;
	ud.slot_pitch = need_pitch;
	ud.size = round_page(4096 + LMI_RING_SLOTS * ud.slot_pitch);
	/* the 16MP wide mode (4624x3472, stride 5792) needs ~4 x 20 MB; the old 24 MB cap was for 2312x1300 */
	if (ud.size > (128u << 20)) return EINVAL;
	hakios_tl("UMI camera DMA: ring %ux%u stride %u pitch %u total %u bytes\n",
	    width, height, stride, (unsigned)ud.slot_pitch, (unsigned)ud.size);
	if (kmem_alloc_contig(kernel_map, &ud.memory, ud.size, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) return ENOMEM;
	if (kmem_alloc(kernel_map, &ud.tables, LMI_UD_TABLES_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) return ENOMEM;
	struct ud_header *h = (struct ud_header *)ud.memory;
	memcpy(h->magic, "RWCAM001", 8);
	h->width = width; h->height = height; h->stride = stride;
	h->format = 1; h->bayer = 0; h->frame_bytes = stride * height; h->source = 1;
	strlcpy(h->sensor, "IMX686 C-PHY", sizeof(h->sensor));
	for (unsigned i = 0; i < LMI_RING_SLOTS; ++i) lmi_prime_slot(i);
	dcache(ud.memory, ud.size);
	return 0;
}

void
lmi_cam_register_dev(void)
{
	lmi_camdev_make();
}

static void
lmi_camnoc_restore(void)
{
	if (!ud.camnoc_changed || ud.retain_on_timeout) return;
	static const unsigned regs[] = {0x1430,0x1434,0x1438,0x1440,0x1448};
	vm_offset_t cn = ml_io_map(0x0ac42000UL, 0x2000);
	if (!cn) return;
	for (unsigned i = 0; i < 5; ++i) dw(cn, regs[i], ud.camnoc_saved[i]);
	ud.camnoc_changed = false;
}

int
umi_camera_sensor_start(vm_offset_t ife, vm_offset_t csid, unsigned width, unsigned height,
    unsigned stride, unsigned phy, unsigned lanes, uint32_t lane_cfg, bool cphy)
{
#if LMI_STRIDE_SCALE != 1
	stride = stride * LMI_STRIDE_SCALE / 2;
#endif
#if LMI_PLAIN16
	/* The RDI decodes RAW10 into plain 16-bit samples: two bytes a pixel, so a
	 * line is twice the packed width and the buffer has to hold that. */
	/* PLAIN16_10: the RDI hands over 16-bit samples, two bytes a pixel. */
	stride = width * 2;
	hakios_tl("UMI camera DMA: plain16 stride %u for %u pixels\n", stride, width);
#endif
#if LMI_STRIDE_EXACT
	/* The CSID's own byte counter reads 2890 bytes a line for 2312 pixels of
	 * RAW10, while an aligned stride is 2896: give the write master the number
	 * the source actually produces, so a frame is complete. */
	stride = width * 10 / 8;
	hakios_tl("UMI camera DMA: exact stride %u for %u pixels\n", stride, width);
#endif
	if (ud.retain_on_timeout) return ETIMEDOUT;
	if (ud.running) return EBUSY;
	int alloc_rc = lmi_cam_alloc_ring(width, height, stride);
	if (alloc_rc) return alloc_rc;
	ud.ife = ife; ud.csid = csid;
	ud.cfg_phy = phy; ud.cfg_lanes = lanes; ud.cfg_lane_cfg = lane_cfg; ud.cfg_cphy = cphy;
	ud.sensor_final_fault = false;
	memset((void *)ud.tables, 0, LMI_UD_TABLES_BYTES);
	for (unsigned i = 0; i < LMI_RING_SLOTS; ++i) lmi_prime_slot(i);
	dcache(ud.memory, ud.size);
	lck_mtx_lock(&hakios_smmu_lock); int error = dmap(); lck_mtx_unlock(&hakios_smmu_lock);
	if (error) { umi_camera_dma_quiesce(false); return error; }
	ud.running = true;
	/* R5: the CAMNOC IFE-RDI write port runs on power-on defaults; Android writes
	 * five priority registers before it lets the write master out. */
	{
		static const unsigned camnoc_off[5] = { 0x1430, 0x1434, 0x1438, 0x1440, 0x1448 };
		static const uint32_t camnoc_want[5] = {
			0x66665433u, 0x66666666u, 0x00001030u, 0xffffff00u, 0x0000000fu,
		};
		vm_offset_t cn = ml_io_map(0x0ac42000UL, 0x2000);

		if (cn) {
#if LMI_CAMNOC_LINEAR
			/* Android also programs the IFE *linear* write port (0xA30..0xA48). */
			dw(cn, 0xa30, 0x66665433u); dw(cn, 0xa34, 0x66666666u);
			dw(cn, 0xa38, 0x00001030u); dw(cn, 0xa40, 0xffffff00u);
			dw(cn, 0xa48, 0x0000000fu);
#if LMI_IFE_FORCE_CLK
			{
				/* cam_ife_csid_enable_ife_force_clock_on(): CPAS top 0x28+4*idx. */
				vm_offset_t cp = ml_io_map(0x0ac40000UL, 0x1000);

				if (cp) {
					uint32_t v = *(volatile uint32_t *)(cp + 0x28 + 4 * LMI_IFE_IDX);
					*(volatile uint32_t *)(cp + 0x28 + 4 * LMI_IFE_IDX) = v | 1u;
					hakios_tl("UMI camera DMA: cpas force clk %#x: %#x -> %#x\n",
					    0x28 + 4 * LMI_IFE_IDX, v,
					    *(volatile uint32_t *)(cp + 0x28 + 4 * LMI_IFE_IDX));
				}
			}
#endif
			hakios_tl("UMI camera DMA: camnoc linear a30=%#x a38=%#x\n",
			    *(volatile uint32_t *)(cn + 0xa30), *(volatile uint32_t *)(cn + 0xa38));
#endif
#if LMI_CAMNOC_RD
			/* Android also programs the IFE-RDI *read* port of the CAMNOC
			 * (0x1030..0x1048); the CSID-to-IFE path is the only user of it. */
			dw(cn, 0x1030, 0x0); dw(cn, 0x1034, 0x0); dw(cn, 0x1038, 0x3);
			dw(cn, 0x1040, 0x0); dw(cn, 0x1048, 0x0);
			hakios_tl("UMI camera DMA: camnoc rd 1030=%#x 1038=%#x\n",
			    *(volatile uint32_t *)(cn + 0x1030), *(volatile uint32_t *)(cn + 0x1038));
#endif
			for (unsigned i = 0; i < 5; ++i) {
				uint32_t got = *(volatile uint32_t *)(cn + camnoc_off[i]);

				ud.camnoc_saved[i] = got;
				if (got != camnoc_want[i]) {
					dw(cn, camnoc_off[i], camnoc_want[i]);
					ud.camnoc_changed = true;
				}
				hakios_tl("UMI camera DMA: camnoc %#x was %#x want %#x now %#x\n",
				    camnoc_off[i], got, camnoc_want[i],
				    *(volatile uint32_t *)(cn + camnoc_off[i]));
			}
		}
	}
	/* S8: CSID-lite reset before its configuration. */
#if LMI_CSID_RESET
	ud_csid_reset(csid);
#endif
#if !LMI_CSID_CONFIG_AFTER_IFE
	lmi_csid_configure(csid, width, height, stride, phy, lanes, lane_cfg, cphy);
#endif
	hakios_tl("UMI camera DMA: sensor path armed %ux%u stride %u rx=%#x rdi=%#x buffer=%#x\n",
	    width, height, stride, dr(csid, 0x100), dr(csid, 0x200), (uint32_t)(UD_IOVA + 4096));
	hakios_tl("UMI camera DMA: phys va=%#lx pa=%#llx payload pa=%#llx size=%lu\n",
	    (unsigned long)ud.memory, (unsigned long long)kvtophys(ud.memory),
	    (unsigned long long)kvtophys(ud.memory + 4096), (unsigned long)ud.size);
	for (unsigned i = 0; i < 16; ++i) {
		uint32_t smr = dr(ud.smmu, 0x800 + 4 * i), s2cr = dr(ud.smmu, 0xc00 + 4 * i);
		if (smr || s2cr) {
			hakios_tl("UMI camera DMA: SMR%u=%#x S2CR%u=%#x\n", i, smr, i, s2cr);
		}
	}
	hakios_tl("UMI camera DMA: SMMU SCR0=%#x SCR1=%#x SCR2=%#x\n",
	    dr(ud.smmu, 0x0), dr(ud.smmu, 0x4), dr(ud.smmu, 0x8));
	return 0;
}

/* The CSID's receiver and RDI0 configuration, kept separate so it can be run in
 * the reference order: CSID reset -> IFE reset/bus -> this -> IFE write master
 * -> CSIPHY -> stream-on. Both verified implementations order it that way and
 * need neither an RDI re-arm nor a separate status clear. */
static void
lmi_csid_configure(vm_offset_t csid, unsigned width, unsigned height, unsigned stride,
    unsigned phy, unsigned lanes, uint32_t lane_cfg, bool cphy)
{
	(void)width; (void)height;
	/* The test-generator block must be stopped for the RDI to take the CSI2 RX
	 * source; log what the boot firmware left and force it to 0. */
	hakios_tl("UMI camera DMA: inherited CSID 600=%#x 604=%#x 648=%#x\n",
	    dr(csid, 0x600), dr(csid, 0x604), dr(csid, 0x648));
	/* 0x600: bit0 = the test generator on, bit1/bit2 = its frame-start and
	 * frame-end packets. Zeroing the whole register, as this driver did, also
	 * turns those packet enables off; Android's receive path never writes it at
	 * all. Keep FS/FE, drop the generator. */
	dw(csid, 0x600, LMI_TPG_CTRL_VAL);
	/* S11: CSID RX from the C-PHY, then RDI0 for VC 0 / DT 0x2b. */
	/* cam_ife_csid_core.c enables the CSI2 receiver in init_hw, before the RDI
	 * path is configured; the RDI is resumed last. */
	dw(csid, 0x100, (lanes - 1) | lane_cfg << 4 | (uint32_t)cphy << 24 | (phy & 7u) << 20);
	dw(csid, 0x104, LMI_RX_CFG1_VAL);
#if LMI_CSID_RX_RESET
	/* 0x110 is the CSI2 RX sub-block's own reset strobe: 0x3FFF fires all
	 * fourteen, bit27 reads back done. It is the only way to clear the receive
	 * datapath without the top reset that would wipe 0x100/0x200 as well.
	 * Neither the vendor driver nor mainline ever writes it. */
	dw(csid, 0x110, 0x3fffu);
	bool rxrst = false;
	for (unsigned us = 0; us < 20000; ++us) {
		if (dr(csid, 0x110) & (1u << 27)) { rxrst = true; break; }
		delay(1);
	}
	dw(csid, 0x100, (lanes - 1) | lane_cfg << 4 | (uint32_t)cphy << 24 | (phy & 7u) << 20);
	dw(csid, 0x104, LMI_RX_CFG1_VAL);
	hakios_tl("UMI camera DMA: csi2 rx reset done=%u 110=%#x 100=%#x\n",
	    rxrst ? 1u : 0u, dr(csid, 0x110), dr(csid, 0x100));
#endif
	uint32_t cfg0 = LMI_RDI_VC << 22 | LMI_RDI_DT << 16 | 0u << 27 | (LMI_RDI_DECODE & 0xfu) << 12 | (LMI_RDI_PLAIN & 1u) << 10 | 1u << 2 | 3u | LMI_RDI_EXTRA_BITS;
	dw(csid, LMI_RDI_BASE, cfg0); dw(csid, LMI_RDI_BASE + 4, 2);
	dw(csid, LMI_RDI_BASE + 0xc, LMI_RDI_DROP_PATTERN); dw(csid, LMI_RDI_BASE + 0x10, LMI_RDI_DROP_PERIOD);
	dw(csid, LMI_RDI_BASE + 0x14, 0); dw(csid, LMI_RDI_BASE + 0x18, 1);
	dw(csid, LMI_RDI_BASE + 0x24, 0); dw(csid, LMI_RDI_BASE + 0x28, 1);
	dw(csid, LMI_RDI_BASE + 0x2c, 0); dw(csid, LMI_RDI_BASE + 0x30, 1);
	dw(csid, LMI_RDI_BASE + 8, 0);
#if LMI_EBD_TO_RDI1
	/* The stream carries embedded-data lines (DT 0x12, one 2890-byte packet per
	 * line). They currently have no destination, so RX error bit22
	 * (UNMAPPED_VC_DT) is continuously asserted. Give them RDI1 and see whether
	 * that releases RDI0. */
	{
		uint32_t eb = 0x200u + 0x100u;
		uint32_t ecfg = LMI_RDI_VC << 22 | 0x12u << 16 | 0xfu << 12 | 1u << 2 | 3u;

		dw(csid, eb, ecfg); dw(csid, eb + 4, 0);
		dw(csid, eb + 0xc, 0); dw(csid, eb + 0x10, 1);
		dw(csid, eb + 8, 0);
		dw(csid, eb, ecfg | (1u << 31));
		dw(csid, eb + 8, 1);
		hakios_tl("UMI camera DMA: EBD mapped to RDI1: cfg0=%#x ctrl=%#x mask=%#x\n",
		    dr(csid, eb), dr(csid, eb + 8), dr(csid, 0x44));
	}
#endif
#if LMI_RDI_NEVER_ENABLE
	/* Leave the RDI path disabled for the whole run: if the byte counter still
	 * reaches a full frame, it counts at the receiver rather than inside the
	 * RDI, and "the RDI received the frame" was never actually proven. */
	dw(csid, 0x200, cfg0);
	hakios_tl("UMI camera DMA: RDI held disabled, cfg0=%#x\n", dr(csid, 0x200));
#else
	dw(csid, 0x200, cfg0 | (1u << 31));
#endif
#if LMI_CSID_EXTRA
	dw(csid, 0x24, (1u << 27) | (1u << 26) | (1u << 15) | (1u << 16) | (1u << 17) |
	    (1u << 18) | (1u << 11) | (1u << 12) | (1u << 13) | (1u << 19) | (1u << 20) |
	    (1u << 21) | (1u << 23) | (1u << 24));
	dw(csid, 0x34, (1u << 1) | (1u << 2) | (1u << 15) | (1u << 17) | (1u << 12) | (1u << 9));
#endif
#if LMI_CSID_DROP_REGS
	/* mainline camss writes all six of these for every RDI path; their reset
	 * values are not guaranteed to be "drop nothing". */
	dw(csid, LMI_RDI_BASE + 0x14, 0); dw(csid, LMI_RDI_BASE + 0x18, 1);		/* IRQ subsample pattern/period */
	dw(csid, LMI_RDI_BASE + 0x24, 0); dw(csid, LMI_RDI_BASE + 0x28, 1);		/* RPP pixel drop pattern/period */
	dw(csid, LMI_RDI_BASE + 0x2c, 0); dw(csid, LMI_RDI_BASE + 0x30, 1);		/* RPP line drop pattern/period */
#endif
#if LMI_CSID_DRIVER_PARITY
	/* cam_ife_csid_path_reset(): pull the RDI sub-block out of reset. */
	dw(csid, LMI_RDI_MASK_OFF, dr(csid, LMI_RDI_MASK_OFF) | (1u << 1));
	dw(csid, LMI_RDI_BASE + 0x40, 0x7f);
	delay(1000);
	dw(csid, LMI_RDI_BASE + 0xb0, 0x9);			/* overflow_ctrl_en | 0x8 */
	dw(csid, LMI_RDI_MASK_OFF, 0x28006u);		/* RST_DONE | FIFO_OVF | CCIF | OVF_RECOVERY */
#endif
	dw(csid, LMI_RDI_BASE + 8, 0);
#if LMI_RDI_OVERFLOW_RECOVERY
	/* cam_ife_csid_core.c init_config_rdi_path(): err_recovery_cfg0 =
	 * overflow_ctrl_en (1) | 8, the "detect overflow" mode. The vendor writes it
	 * unconditionally in the RDI configuration; we never did. */
	dw(csid, LMI_RDI_BASE + 0xb0, 0x9);
	hakios_tl("UMI camera DMA: rdi err recovery cfg0 %#x = %#x\n",
	    LMI_RDI_BASE + 0xb0, dr(csid, LMI_RDI_BASE + 0xb0));
#endif
	dw(csid, LMI_RDI_BASE, cfg0 | 1u << 31);
	dw(csid, LMI_RDI_BASE + 8, 1);
#if LMI_ALL_RDI
	/* The full CSID has three RDI blocks. Fit the same 0x2b/VC0 filter to all of
	 * them and watch which counter moves: that tells us which RDI this
	 * receiver's payload is actually routed to. */
	for (unsigned r = 1; r < 3; ++r) {
		uint32_t b = (LMI_FULL_ISP ? 0x300u : 0x200u) + 0x100u * r;

		dw(csid, b, cfg0);
		dw(csid, b + 4, 2);
		dw(csid, b + 8, 0);
		dw(csid, b, cfg0 | (1u << 31));
		dw(csid, b + 8, 1);
	}
	hakios_tl("UMI camera DMA: all RDIs armed: %#x/%#x %#x/%#x %#x/%#x\n",
	    dr(csid, LMI_RDI_BASE), dr(csid, LMI_RDI_BASE + 8),
	    dr(csid, LMI_RDI_BASE + 0x100), dr(csid, LMI_RDI_BASE + 0x108),
	    dr(csid, LMI_RDI_BASE + 0x200), dr(csid, LMI_RDI_BASE + 0x208));
#endif
#if LMI_CSID_MEASURE
	/* cam_ife_csid_core.c: the HBI/VBI counter is what fills the measured frame
	 * format at 0x278 (lines [29:16], pixels [15:0]); it has to be enabled in
	 * format_measure_cfg0 (0x270) with measure_en_hbi_vbi_cnt_mask = 0xC. */
	dw(csid, LMI_RDI_BASE + 0x70, dr(csid, LMI_RDI_BASE + 0x70) | 0xcu);
	hakios_tl("UMI camera DMA: format measure cfg0 %#x = %#x\n",
	    LMI_RDI_BASE + 0x70, dr(csid, LMI_RDI_BASE + 0x70));
#endif
#if LMI_CSID_CAPTURE
	/* Long-packet capture filtered on dt 0x2b / vc 0: if this fills in, the
	 * sensor's stream really is RAW10 on VC0 and the RDI sees our packets. */
	dw(csid, 0x108, 1u | (0x2bu << 4) | (LMI_RDI_VC << 10));
	hakios_tl("UMI camera DMA: capture ctrl 108=%#x\n", dr(csid, 0x108));
#endif
#if LMI_CSID_IRQ_MASKS
	/* The author's masks: every RX event latched, the path's SOF/EOF/overflow/counts. */
	dw(csid, 0x24, (1u << 11) | (1u << 12) | (1u << 13) | (1u << 19) | (1u << 20) |
	    (1u << 23) | (1u << 24));		/* C-PHY EOT/SOT/PH_CRC, CRC, ECC, VC_DT, underflow, unbounded */
	dw(csid, LMI_RDI_MASK_OFF, (1u << 1) | (1u << 2) | (1u << 9) | (1u << 12) | (1u << 15) | (1u << 17));
#endif
	/* Android enables the RDI path first and the CSI2 receiver after it. */
#if LMI_CSID_EXTRA
	dw(csid, LMI_RDI_BASE + 0xb0, 0x9);
#endif
}

int
umi_camera_sensor_csid_config(void)
{
	if (!ud.csid) return ENXIO;
	lmi_csid_configure(ud.csid, ud.width, ud.height, ud.stride,
	    ud.cfg_phy, ud.cfg_lanes, ud.cfg_lane_cfg, ud.cfg_cphy);
	return 0;
}

/* Arms the IFE-lite write master. Split from the CSID setup so it can run while
 * the sensor's frame starts are already on the wire. */
int
umi_camera_sensor_ife_arm(void)
{
	vm_offset_t ife = ud.ife;

	if (!ife || !ud.mapped) return EINVAL;
	/* Write a marker into the target client first: if this does not hold, the
	 * block is not accepting writes in this configuration at all. */
	{
		uint32_t before = dr(ife, LMI_WM_BASE + 0x04);
		/* IMAGE_ADDR can enqueue a buffer. Use only the mapped payload address. */
		(void)before;
		hakios_tl("UMI camera DMA: client probe %#x: %#x -> %#x (cfg %#x)\n",
		    LMI_WM_BASE + 0x04, before, dr(ife, LMI_WM_BASE + 0x04), dr(ife, LMI_WM_BASE));
	}
#if LMI_SHOOTOUT
	/* Configure every write master of the full IFE480 with the same buffer and
	 * enable them all: whichever client the CSID's RDI is actually wired to will
	 * be the one that writes. */
	dw(ife, 0xaa08, 0x03ffffffu); dw(ife, 0xaadc, 0);
	for (unsigned n = 0; n < 26; ++n) {
		uint32_t m = 0xac00u + 0x100u * n;

		dw(ife, m + 0x64, 0xf);
		dw(ife, m + 0x0c, 0x0000ffffu);
		dw(ife, m + 0x10, 0);
		dw(ife, m + 0x14, ud.stride);
		dw(ife, m + 0x18, 0);
		dw(ife, m + 0x30, 0); dw(ife, m + 0x34, 1);
		dw(ife, m + 0x38, 0); dw(ife, m + 0x3c, 1);
		dw(ife, m + 0x04, (uint32_t)(UD_IOVA + 4096));
		dw(ife, m + 0x08, ud.stride * ud.height);
		dw(ife, m + 0x00, 0x00010001u);
	}
	dw(ife, 0xaa18, (1u << 4) | 1u);
	dw(ife, 0x34, 1);
	hakios_tl("UMI camera DMA: shootout armed 26 clients on ife0\n");
#endif
#if LMI_FULL_ISP && LMI_FULL_RESET
	/* Full IFE480: its top must be reset and its camif-RDI0 block (0x9A00)
	 * initialised; the lite block skips both. */
	dw(ife, 0x1c, 2);				/* global reset: HW and registers */
	for (unsigned us = 0; us < 100000 && !(dr(ife, 0x54) & (1u << 17)); ++us) delay(1);
	dw(ife, 0x48, 0xffffffffu); dw(ife, 0x4c, 0xffffffffu); dw(ife, 0x50, 0xffffffffu);
	dw(ife, 0x38, 1);
	dw(ife, 0x20, 0xffffffffu); dw(ife, 0x24, 1); dw(ife, 0x28, 1);
	hakios_tl("UMI camera DMA: full ife reset done=%u ver=%#x titan=%#x\n",
	    (dr(ife, 0x54) >> 17) & 1u, dr(ife, 0x00), dr(ife, 0x04));
	{
		/* Identify the client block: dump client 0 and the one we think is 23. */
		for (unsigned c = 0; c < 2; ++c) {
			unsigned base = c ? 0xc300 : 0xac00;
			hakios_tl("UMI camera DMA: full bus client %#x: %#x %#x %#x %#x %#x %#x %#x %#x\n",
			    base, dr(ife, base), dr(ife, base + 4), dr(ife, base + 8), dr(ife, base + 0xc),
			    dr(ife, base + 0x10), dr(ife, base + 0x14), dr(ife, base + 0x18), dr(ife, base + 0x1c));
		}
	}
	dw(ife, 0x9a60, 1);				/* camif-rdi0 module cfg */
	dw(ife, 0x2c, 0);				/* core_cfg_0 */
	dw(ife, 0x9a70, 0);				/* epoch irq cfg */
	dw(ife, 0x34, 1);				/* register update */
	dw(ife, 0xdc, 1);				/* top debug */
#endif
#if LMI_IFE_RESET
	/* S9: IFE-lite (titan 480, bus ver3) reset and init. */
	dw(ife, 0x28, 0x00020000u);
	dw(ife, 0x0c, 0x00000002u);
	for (unsigned us = 0; us < 100000 && !(dr(ife, 0x40) & (1u << 17)); us++) delay(1);
	dw(ife, 0x34, 0xffffffffu); dw(ife, 0x38, 0xffffffffu); dw(ife, 0x3c, 0xffffffffu);
	dw(ife, 0x24, 1);
	dw(ife, 0x28, 0); dw(ife, 0x2c, 0); dw(ife, 0x30, 0);
	dw(ife, 0x10, 0xffffffffu); dw(ife, 0x14, 1); dw(ife, 0x18, 1);
#endif
	hakios_tl("UMI camera DMA: inherited ife 1a34=%#x 1a38=%#x 1a3c=%#x 1a40=%#x 1c20=%#x 1c24=%#x 1c28=%#x 1c2c=%#x\n",
	    dr(ife, lmi_off(0x1a34)), dr(ife, lmi_off(0x1a38)), dr(ife, lmi_off(0x1a3c)), dr(ife, lmi_off(0x1a40)),
	    dr(ife, LMI_WM_BASE + 0x20), dr(ife, LMI_WM_BASE + 0x24),
	    dr(ife, LMI_WM_BASE + 0x28), dr(ife, LMI_WM_BASE + 0x2c));
	dw(ife, lmi_off(0x1a34), 0); dw(ife, lmi_off(0x1a38), 0); dw(ife, lmi_off(0x1a3c), 0); dw(ife, lmi_off(0x1a40), 0);
	dw(ife, LMI_WM_BASE + 0x20, 0); dw(ife, LMI_WM_BASE + 0x24, 0);
	dw(ife, LMI_WM_BASE + 0x28, 0); dw(ife, LMI_WM_BASE + 0x2c, 0);
#if LMI_IFE_AUTHOR_RESET
	/* The author's ife_config() preamble (redmi-k40 hakios.camera.c). */
	dw(ife, 0x34, (1u << 17));		/* IRQ_CLEAR0: reset done */
	dw(ife, 0x24, 1);			/* IRQ_CMD */
	for (unsigned us = 0; us < 1000; ++us) { if (!(dr(ife, 0x40) & (1u << 17))) break; delay(1); }
	dw(ife, 0x28, (1u << 17));		/* IRQ_MASK0: reset done */
	dw(ife, 0x0c, 2);			/* GLOBAL_RESET: hardware and registers */
	bool rdone = false;
	for (unsigned us = 0; us < 100000; ++us) {
		if (dr(ife, 0x40) & (1u << 17)) { rdone = true; break; }
		delay(1);
	}
	hakios_tl("UMI camera DMA: ife reset done=%u ver=%#x bus=%#x\n",
	    rdone ? 1u : 0u, dr(ife, 0x00), dr(ife, lmi_off(0x1a00)));
	dw(ife, 0x34, 0xffffffffu); dw(ife, 0x38, 0xffffffffu); dw(ife, 0x3c, 0xffffffffu);
	dw(ife, 0x24, 1);
	dw(ife, 0x28, 0);		/* the author unmasks again after the reset */
	dw(ife, 0x2c, 0);		/* core_cfg_0 */
	dw(ife, 0x30, 0);		/* core_cfg_1 */
	dw(ife, lmi_off(0x1a34), 0);		/* BUS_ADDR_SYNC */
#endif
#if LMI_TOP_CGC
	/* cam_vfe_top_ver3_init_hw(): IFE top clock gate overrides. The write master
	 * cannot move data while the top's AXI/AHB/NOC gates are closed. */
	dw(ife, 0x10, 0xffffffffu);
	dw(ife, 0x14, 1);
	dw(ife, 0x18, 1);
#endif
	dw(ife, lmi_off(0x1a08), 0x03ffffffu); dw(ife, lmi_off(0x1adc), 0);
#if LMI_BUS_IRQ_CLEAR
	/* The bus status registers are sticky: clear them before arming so that what
	 * we read afterwards belongs to this run. */
	dw(ife, lmi_off(0x1a20), 0xffffffffu);
	dw(ife, lmi_off(0x1a24), 0xffffffffu);
	dw(ife, lmi_off(0x1a30), 1);
	hakios_tl("UMI camera DMA: bus after clear %#x/%#x\n",
	    dr(ife, lmi_off(0x1a28)), dr(ife, lmi_off(0x1a2c)));
#endif
	hakios_tl("UMI camera DMA: after bus cgc, client %#x = %#x\n", LMI_WM_BASE + 4, dr(ife, LMI_WM_BASE + 4));
#if LMI_WM_UMI
	/* S10 exactly as the test-generator path writes it (same bus version). */
	dw(ife, 0x1a34, 0);
	dw(ife, LMI_WM_BASE + 0x64, 15); dw(ife, LMI_WM_BASE + 0x0c, 0xffff); dw(ife, LMI_WM_BASE + 0x10, 0);
	dw(ife, LMI_WM_BASE + 0x14, LMI_WM_STRIDE_OVR ? LMI_WM_STRIDE_OVR : ud.stride); dw(ife, LMI_WM_BASE + 0x18, 0);
	dw(ife, LMI_WM_BASE + 0x08, 0);
	dw(ife, LMI_WM_BASE + 0x30, 0); dw(ife, LMI_WM_BASE + 0x34, 1);
	dw(ife, LMI_WM_BASE + 0x38, 0); dw(ife, LMI_WM_BASE + 0x3c, 1);
	dw(ife, 0x1a20, 1u << 4); dw(ife, 0x1a30, 1); dw(ife, lmi_off(0x1a18), 1u << 4);
#if LMI_IFE_AUTHOR_RESET
	dw(ife, lmi_off(0x1a20), (1u << 0) | (1u << 4));	/* BUS_IRQ_CLEAR0: RUP0|DONE0 */
	dw(ife, lmi_off(0x1a30), 1);				/* BUS_IRQ_GLOBAL_CLEAR */
	dw(ife, lmi_off(0x1a18), (1u << 0) | (1u << 4));
#endif
	hakios_tl("UMI camera DMA: before addr, client %#x = %#x\n", LMI_WM_BASE + 4, dr(ife, LMI_WM_BASE + 4));
	dw(ife, LMI_WM_BASE + 0x04, LMI_WM_ADDR);
	hakios_tl("UMI camera DMA: after addr, client %#x = %#x\n", LMI_WM_BASE + 4, dr(ife, LMI_WM_BASE + 4));
	dw(ife, LMI_WM_BASE + 0x00, LMI_WM_LINE_MODE ? 0x00000001u : LMI_WM_CFG_VAL);
	dw(ife, 0x20, LMI_WM_LINE_MODE ? 1u : 1u);
#else
	/* S10 with the real frame geometry and the error bits masked. */
	dw(ife, LMI_WM_BASE + 0x64, 0xf);
#if LMI_WM_LINE_MODE
	/* Line mode compares each incoming line against this width: give it the
	 * sensor's real line size in bytes, not the frame-mode wildcard. */
	dw(ife, LMI_WM_BASE + 0x0c, (ud.height << 16) | ((ud.width * 10 / 8) & 0xfffeu));
#elif LMI_WM_EXPLICIT_SIZE || (LMI_STRIDE_SCALE != 1)
	/* Frame mode with the real geometry; with plain 16-bit samples a line is
	 * ud.stride bytes, not width*10/8. */
	dw(ife, LMI_WM_BASE + 0x0c, (ud.height << 16) | (ud.stride & 0xfffeu));
#else
	dw(ife, LMI_WM_BASE + 0x0c, 0x0000ffffu);
#endif
	dw(ife, LMI_WM_BASE + 0x18, LMI_PACKER);
	/* IMAGE_CFG_1 carries h_init, the horizontal offset of the first sample.
	 * The driver only writes it when the write master is NOT in frame mode
	 * (en_cfg bits [17:16] == 0), which is exactly the plain configuration. */
	dw(ife, LMI_WM_BASE + 0x10, LMI_WM_H_INIT);
	dw(ife, LMI_WM_BASE + 0x14, LMI_WM_STRIDE_OVR ? LMI_WM_STRIDE_OVR : ud.stride);
	dw(ife, LMI_WM_BASE + 0x30, 0); dw(ife, LMI_WM_BASE + 0x34, 1);
	dw(ife, LMI_WM_BASE + 0x38, 0); dw(ife, LMI_WM_BASE + 0x3c, 1);
#if LMI_IFE_AUTHOR_RESET
	dw(ife, lmi_off(0x1a20), (1u << 0) | (1u << 4));	/* BUS_IRQ_CLEAR0: RUP0|DONE0 */
	dw(ife, lmi_off(0x1a30), 1);				/* BUS_IRQ_GLOBAL_CLEAR */
	dw(ife, lmi_off(0x1a18), (1u << 0) | (1u << 4));
#endif
	hakios_tl("UMI camera DMA: before addr, client %#x = %#x\n", LMI_WM_BASE + 4, dr(ife, LMI_WM_BASE + 4));
	dw(ife, LMI_WM_BASE + 0x04, LMI_WM_ADDR);
	hakios_tl("UMI camera DMA: after addr, client %#x = %#x\n", LMI_WM_BASE + 4, dr(ife, LMI_WM_BASE + 4));
	dw(ife, LMI_WM_BASE + 0x08, LMI_FRAME_INCR);
	hakios_tl("UMI camera DMA: frame incr %u written, reads %#x\n", (unsigned)LMI_FRAME_INCR, dr(ife, LMI_WM_BASE + 0x08));
#if LMI_LITE_ALL_WM
	/* The lite bus has four write masters; configure all of them with the same
	 * buffer so whichever one the CSID's RDI is wired to will write. */
	for (unsigned n = 0; n < 4; ++n) {
		uint32_t m = 0x1c00u + 0x100u * n;

		dw(ife, m + 0x64, 0xf);
		dw(ife, m + 0x0c, 0x0000ffffu);
		dw(ife, m + 0x10, 0);
		dw(ife, m + 0x14, ud.stride);
		dw(ife, m + 0x18, 0);
		dw(ife, m + 0x30, 0); dw(ife, m + 0x34, 1);
		dw(ife, m + 0x38, 0); dw(ife, m + 0x3c, 1);
		dw(ife, m + 0x04, (uint32_t)(UD_IOVA + 4096));
		dw(ife, m + 0x08, ud.stride * ud.height);
		dw(ife, m + 0x00, 0x00010001u);
	}
	dw(ife, lmi_off(0x1a18), LMI_BUS_IRQ_MASK_VAL);
#if LMI_CAMIF_MATCH_TPG
	/* The one configuration that has ever moved bytes here is the test generator's,
	 * and its camif-lite RDI block reads 1200 version only, module 1260 = 0,
	 * period 1268 = 0, pattern 126c = 1, epoch 1270 = 0. Put the sensor path in
	 * exactly that state. */
#if LMI_CAMIF_ALL
	/* Which of the four camif RDI inputs the lite CSID's RDI0 really feeds is not
	 * documented: open all four, each with its own write master. */
	for (unsigned n = 0; n < 4; ++n) {
		uint32_t c = 0x1200u + 0x200u * n;

		dw(ife, c + 0x60, 1);		/* CAMIF_V10X_RDI_CFG_EN */
		dw(ife, c + 0x68, 0);		/* RDI_PERIOD_CFG  = 0 */
		dw(ife, c + 0x6c, 1);		/* RDI_PATTERN_CFG = keep every line */
		dw(ife, c + 0x70, 0);		/* epoch */
	}
	hakios_tl("UMI camera DMA: camif all four: %#x %#x %#x %#x status %#x %#x %#x %#x\n",
	    dr(ife, 0x1260), dr(ife, 0x1460), dr(ife, 0x1660), dr(ife, 0x1860),
	    dr(ife, 0x1204), dr(ife, 0x1404), dr(ife, 0x1604), dr(ife, 0x1804));
#else
	dw(ife, 0x1260, LMI_CAMIF_RDI_EN);	/* CAMIF_V10X_RDI_CFG_EN */
	dw(ife, 0x1268, 0);		/* RDI_PERIOD_CFG  = 0 */
	dw(ife, 0x126c, 1);		/* RDI_PATTERN_CFG = keep every line */
	dw(ife, 0x1270, 0);		/* epoch: Android writes 0 on lite */
#endif
	hakios_tl("UMI camera DMA: camif matched to the working state: 1260=%#x 1268=%#x 126c=%#x 1270=%#x\n",
	    dr(ife, 0x1260), dr(ife, 0x1268), dr(ife, 0x126c), dr(ife, 0x1270));
#endif
	dw(ife, LMI_RUP_OFF, 1);
	dw(ife, LMI_DBG_OFF, 1);
	hakios_tl("UMI camera DMA: all four lite write masters armed\n");
#endif
#if LMI_WM_ENABLE_LAST
	dw(ife, LMI_WM_BASE + 0x00, 0);
	dw(ife, lmi_off(0x1a18), LMI_BUS_IRQ_MASK_VAL);
#if LMI_EPOCH_CFG
	/* cam_vfe_camif_lite_ver3.c: the RDI-only context subscribes SOF/EOF on
	 * CAMIF_REG_STATUS1; the epoch line config is the frame boundary the write
	 * master's shadow latches on. lite skips it in the driver, we set it here. */
	dw(ife, 0x1270, LMI_EPOCH_LINE_CFG);
	dw(ife, 0x1274, 1);
	/* The camif-lite RDI has its own frame drop pair (0x1268 period / 0x126c
	 * pattern); read back as 0/1, which in the CSID's encoding means "drop". */
	dw(ife, 0x1268, 1);
	dw(ife, 0x126c, 0);
	hakios_tl("UMI camera DMA: epoch cfg 1270=%#x 1274=%#x\n",
	    dr(ife, 0x1270), dr(ife, 0x1274));
#endif
	dw(ife, LMI_RUP_OFF, 1);
	dw(ife, LMI_WM_BASE + 0x00, LMI_WM_LINE_MODE ? 0x00000001u : LMI_WM_CFG_VAL);
	dw(ife, LMI_RUP_OFF, 1);
#else
	dw(ife, LMI_WM_BASE + 0x00, LMI_WM_LINE_MODE ? 0x00000001u : LMI_WM_CFG_VAL);
	dw(ife, lmi_off(0x1a18), LMI_BUS_IRQ_MASK_VAL);
#if LMI_EPOCH_CFG
	/* cam_vfe_camif_lite_ver3.c: the RDI-only context subscribes SOF/EOF on
	 * CAMIF_REG_STATUS1; the epoch line config is the frame boundary the write
	 * master's shadow latches on. lite skips it in the driver, we set it here. */
	dw(ife, 0x1270, LMI_EPOCH_LINE_CFG);
	dw(ife, 0x1274, 1);
	/* The camif-lite RDI has its own frame drop pair (0x1268 period / 0x126c
	 * pattern); read back as 0/1, which in the CSID's encoding means "drop". */
	dw(ife, 0x1268, 1);
	dw(ife, 0x126c, 0);
	hakios_tl("UMI camera DMA: epoch cfg 1270=%#x 1274=%#x\n",
	    dr(ife, 0x1270), dr(ife, 0x1274));
#endif
	dw(ife, LMI_RUP_OFF, 1);
#endif
	dw(ife, LMI_DBG_OFF, 1);
	hakios_tl("UMI camera DMA: after rup, client %#x = %#x cfg=%#x\n",
	    LMI_WM_BASE + 4, dr(ife, LMI_WM_BASE + 4), dr(ife, LMI_WM_BASE));
	hakios_tl("UMI camera DMA: RUP after arm: bus0=%#x top0=%#x wm_cfg=%#x\n",
	    dr(ife, lmi_off(0x1a28)), dr(ife, 0x40), dr(ife, LMI_WM_BASE));
	/* The camif-lite module is only ever *closed* (0) by the driver's stop path;
	 * Android relies on the IFE reset to restore its default. Try enabling it. */
#if !LMI_FULL_ISP
	dw(ife, 0x1260, LMI_CAMIF_MODULE);
	hakios_tl("UMI camera DMA: camif-lite ver=%#x status=%#x module=%#x\n",
	    dr(ife, 0x1200), dr(ife, 0x1204), dr(ife, 0x1260));
#endif
#endif
	return 0;
}

/* The test-generator path configures the receiver, the camif and the write master
 * in one go and only then lets data flow. The sensor path enables the receiver
 * before the bus exists, so the first frames arrive at a write master that is
 * not there yet. Halting the path and resuming it after the bus is armed puts
 * the sensor path in the same order.
 */
int
umi_camera_sensor_rdi_rearm(void)
{
	uint32_t cfg0;

	if (!ud.csid || !ud.running) return ENXIO;
	cfg0 = dr(ud.csid, LMI_RDI_BASE);
	dw(ud.csid, LMI_RDI_BASE + 8, 0);			/* halt */
	dw(ud.csid, LMI_RDI_BASE, cfg0 & ~(1u << 31));		/* path off */
	dw(ud.csid, LMI_RDI_BASE + 0xc, 0);			/* drop nothing */
	dw(ud.csid, LMI_RDI_BASE + 0x10, 1);
	dw(ud.csid, LMI_RDI_BASE, cfg0 | (1u << 31));		/* path on */
	dw(ud.csid, LMI_RDI_BASE + 8, 1);			/* resume at frame boundary */
	hakios_tl("UMI camera DMA: rdi re-armed after the bus: cfg0 %#x ctrl %#x status %#x\n",
	    dr(ud.csid, LMI_RDI_BASE), dr(ud.csid, LMI_RDI_BASE + 8), dr(ud.csid, 0x30));
	return 0;
}

/* Both reference implementations (redmi-k40, instantnoodlep) clear the receiver's
 * and the RDI's sticky status right before the sensor is told to stream. Our path
 * left the frame-drop and RX event bits latched from the configuration writes. */
int
umi_camera_csid_clear(void)
{
	if (!ud.csid) return ENXIO;
	dw(ud.csid, 0x28, dr(ud.csid, 0x20));		/* RX  IRQ clear := RX  IRQ status */
	dw(ud.csid, LMI_RDI_CLEAR_OFF, dr(ud.csid, LMI_RDI_STATUS_OFF));		/* RDI IRQ clear := RDI IRQ status */
	dw(ud.csid, 0x80, 1);				/* IRQ command */
	hakios_tl("UMI camera DMA: csid cleared: rx 20=%#x rdi %#x=%#x\n",
	    dr(ud.csid, 0x20), LMI_RDI_STATUS_OFF, dr(ud.csid, LMI_RDI_STATUS_OFF));
	return 0;
}

/* A hardware reset acknowledgement, unlike DONE or an address readback,
 * is a bounded end to this one-shot writer. Do not recycle its translation
 * on a timeout. The caller still returns the phone via the RAM loader. */
int
umi_camera_sensor_release(void)
{
	if (ud.retain_on_timeout) return ETIMEDOUT;
	if (!ud.running) return 0;
	dw(ud.csid, LMI_RDI_BASE + 8, 2);
	dw(ud.csid, LMI_RDI_BASE, dr(ud.csid, LMI_RDI_BASE) & ~(1u << 31));
#if LMI_EBD_TO_RDI1
	dw(ud.csid, LMI_RDI_BASE + 0x108, 2);
	dw(ud.csid, LMI_RDI_BASE + 0x100, dr(ud.csid, LMI_RDI_BASE + 0x100) & ~(1u << 31));
#endif
	dw(ud.csid, 0x100, 0);
	dw(ud.ife, LMI_WM_BASE, 0);
	const unsigned ack = LMI_FULL_ISP ? 1u : (1u << 17);
	const unsigned mask = LMI_FULL_ISP ? 0x3c : 0x28, clear = LMI_FULL_ISP ? 0x48 : 0x34;
	const unsigned irqcmd = LMI_FULL_ISP ? 0x38 : 0x24, status = LMI_FULL_ISP ? 0x54 : 0x40;
	dw(ud.ife, LMI_RUP_OFF, LMI_FULL_ISP ? 2u : 1u);
	dw(ud.ife, clear, ack); dw(ud.ife, irqcmd, 1);
	unsigned us;
	for (us = 0; us < 1000 && (dr(ud.ife, status) & ack); ++us) delay(1);
	if (us == 1000) goto timedout;
	dw(ud.ife, mask, ack); dw(ud.ife, LMI_FULL_ISP ? 0x1c : 0x0c, LMI_FULL_ISP ? 1u : 2u);
	for (us = 0; us < 100000 && !(dr(ud.ife, status) & ack); ++us) delay(1);
	if (us == 100000) goto timedout;
	ud.sensor_final_fault = !!(dr(ud.cb, 0x58) & UD_FSR_FAULT);
	dw(ud.ife, clear, ack); dw(ud.ife, irqcmd, 1); dw(ud.ife, mask, 0);
	ud.running = false;
	umi_camera_dma_quiesce(false);
	lmi_camnoc_restore();
	hakios_tl("lmi-id-v1 writer reset acknowledged before DMA unmap\n");
	return 0;
timedout:
	ud.retain_on_timeout = true;
	hakios_tl("lmi-id-v1 writer stop unconfirmed: retaining private DMA mapping\n");
	return ETIMEDOUT;
}

int
umi_camera_sensor_wait(unsigned ms, int (*standby)(void))
{
	if (ud.slot_pitch) {
		int rc = lmi_preview_pump(ms, standby);
		lmi_camnoc_restore();
		/* Describe the newest complete frame in the log: a 16x16 grey thumbnail.
		 * Reading the slot here costs cache maintenance only; no bulk copy and no
		 * loader hand-over are involved. */
		if (!ud.retain_on_timeout) {
			int best = -1;
			lck_mtx_lock(&lmi_preview_lock);
			for (int i = 0; i < LMI_RING_SLOTS; i++)
				if (lmi_slots[i].sequence && (best < 0 || lmi_slots[i].sequence > lmi_slots[best].sequence)) best = i;
			if (best >= 0) {
				const uint8_t *p = (const uint8_t *)lmi_slot_addr(best);
				const unsigned lb = (ud.width * 10 + 7) / 8;
				dcache((vm_offset_t)p, (vm_size_t)ud.stride * ud.height);
				hakios_tl("lmi-id-v1 thumbnail seq=%llu slot=%d (16x16, high byte of RAW10)\n",
				    lmi_slots[best].sequence, best);
				for (unsigned gy = 0; gy < 16; ++gy) {
					char row[16 * 2 + 1];
					for (unsigned gx = 0; gx < 16; ++gx) {
						unsigned sum = 0, n = 0;
						for (unsigned sy = 0; sy < 4; ++sy) {
							unsigned y = gy * (ud.height / 16) + sy * (ud.height / 64);
							const uint8_t *line = p + (size_t)y * ud.stride;
							for (unsigned sx = 0; sx < 4; ++sx) {
								unsigned x = gx * (lb / 16) + sx * (lb / 64);
								if (x < lb) { sum += line[x]; n++; }
							}
						}
						unsigned v = n ? sum / n : 0;
						static const char hex[] = "0123456789abcdef";
						row[gx * 2] = hex[(v >> 4) & 15];
						row[gx * 2 + 1] = hex[v & 15];
					}
					row[32] = 0;
					hakios_tl("lmi-id-v1 thumb %02u %s\n", gy, row);
				}
			}
			lck_mtx_unlock(&lmi_preview_lock);
		}
		return rc;
	}
	bool done = false;
	uint32_t byte0 = 0, byte1 = 0, byte2 = 0, byte_max = 0;

#if LMI_TPG_ALSO
	/* With the sensor already streaming, start the CSID's own generator too. If the
	 * buffer then fills, the IFE and write master are fine and it is the RX-to-RDI
	 * data path that drops the sensor's frames. */
	dw(ud.csid, 0x604, 0xau | 1u << 10);
	dw(ud.csid, 0x608, 0x3ffu << 12 | 0x740);
	dw(ud.csid, 0x60c, 0x12345678);
	dw(ud.csid, 0x610, 2312u << 16 | 1300u);
	dw(ud.csid, 0x614, 0x2b);
	dw(ud.csid, 0x618, (3u - 1) << 16 | 0x8);
	dw(ud.csid, 0x640, 1u << 5);
	dw(ud.csid, 0x648, 0);
	dw(ud.csid, 0x600, 4u << 20 | 0x80u << 8 | 2u << 4 | 7u);
	hakios_tl("UMI camera DMA: TPG also started, top=%#x pkt=%#x\n", dr(ud.csid, 0x600), dr(ud.csid, 0x160));
#endif
#if LMI_PHY_SWEEP
	/* 0x100 bits[22:20] select which CSIPHY feeds this CSID. It has only ever
	 * been written as 0; sweep it while the sensor streams and watch how many
	 * packets each value brings in. */
	{
		uint32_t base100 = dr(ud.csid, 0x100) & ~(7u << 20);

		for (unsigned phy = 0; phy < 8; ++phy) {
			uint32_t before = dr(ud.csid, 0x160);

			dw(ud.csid, 0x100, base100 | (phy << 20));
			delay(150000);
			hakios_tl("UMI camera DMA: physel %u -> 100=%#x pkt+%u pkts=%#x bytes=%#x rdi=%#x\n",
			    phy, dr(ud.csid, 0x100), dr(ud.csid, 0x160) - before,
			    dr(ud.csid, 0x160), dr(ud.csid, LMI_RDI_BYTE_CNT_LO), dr(ud.csid, LMI_RDI_STATUS_OFF));
		}
		dw(ud.csid, 0x100, base100);
		delay(100000);
	}
#endif
	byte0 = dr(ud.csid, LMI_RDI_BYTE_CNT_LO);
#if LMI_RDI_RESUME_LOOP
	/* Force a resume at every attempt: if the RDI is waiting for a frame boundary
	 * it never sees, this is what would unstick it. */
	for (unsigned i = 0; i < 20; ++i) {
		dw(ud.csid, 0x208, 0);
		dw(ud.csid, 0x208, 1);
		delay(5000);
		if (dr(ud.csid, LMI_RDI_BYTE_CNT_LO)) break;
	}
#endif
#if LMI_RDI_OFF_TEST
	/* Is 0x2e0 really gated by the RDI's own enable bit? Read it armed, then clear
	 * bit31 and read it again: a counter that keeps running is not the RDI's. */
	{
		uint32_t a = dr(ud.csid, LMI_RDI_BYTE_CNT_LO);

		dw(ud.csid, LMI_RDI_BASE, dr(ud.csid, LMI_RDI_BASE) & ~(1u << 31));
		delay(300000);
		hakios_tl("UMI camera DMA: 2e0 armed=%#x, after clearing bit31=%#x (cfg0 now %#x)\n",
		    a, dr(ud.csid, LMI_RDI_BYTE_CNT_LO), dr(ud.csid, LMI_RDI_BASE));
		dw(ud.csid, LMI_RDI_BASE, dr(ud.csid, LMI_RDI_BASE) | 1u << 31);
		delay(100000);
		hakios_tl("UMI camera DMA: 2e0 re-armed=%#x\n", dr(ud.csid, LMI_RDI_BYTE_CNT_LO));
	}
#endif
#if LMI_DT_SWEEP
	/* The RDI filter is exact on DT/VC: sweep the plausible RAW data types and
	 * watch the RDI's measured frame format (0x278). A match shows up there. */
	{
		static const uint32_t dts[] = { 0x2bu, 0x2cu, 0x2au, 0x2eu, 0x30u };
		uint32_t base_cfg = (LMI_RDI_VC << 22) | 0xf << 12 | 1u << 2 | 3u;

		for (unsigned i = 0; i < sizeof(dts) / sizeof(dts[0]); ++i) {
			dw(ud.csid, LMI_RDI_BASE + 8, 0);
			dw(ud.csid, LMI_RDI_BASE, (base_cfg | dts[i] << 16) & ~(1u << 31));
			dw(ud.csid, LMI_RDI_BASE, base_cfg | dts[i] << 16 | 1u << 31);
			dw(ud.csid, LMI_RDI_BASE + 8, 1);
			delay(300000);		/* 300 ms of streaming */
			hakios_tl("UMI camera DMA: dt %#x -> 278=%#x (lines %u px %u) 2e0=%#x\n",
			    dts[i], dr(ud.csid, LMI_RDI_FMT_MEASURE), (dr(ud.csid, LMI_RDI_FMT_MEASURE) >> 16) & 0x3fffu,
			    dr(ud.csid, LMI_RDI_FMT_MEASURE) & 0xffffu, dr(ud.csid, LMI_RDI_BYTE_CNT_LO));
		}
	}
#endif
	for (unsigned t = 0; t < ms; t += 10) {
		delay_for_interval(10, NSEC_PER_MSEC);
#if LMI_RUP_EACH_FRAME
		/* Android re-issues the register update for every frame, at a frame
		 * boundary; a single one at arming may never be committed. */
		dw(ud.ife, LMI_RUP_OFF, 1);
#endif
		uint32_t b = dr(ud.csid, LMI_RDI_BYTE_CNT_LO);

		if (b > byte_max) byte_max = b;
		if (t == 190) byte1 = b;
		if (t == 990) byte2 = b;
		if ((dr(ud.ife, 0x1a28) & (1u << 4)) && b > 0) { done = true; break; }
		if (dr(ud.cb, 0x58) & UD_FSR_FAULT) break;
	}
	hakios_tl("UMI camera DMA: RDI0 bytes at 0/200/1000 ms = %u/%u/%u max=%u\n",
	    byte0, byte1, byte2, byte_max);
	uint32_t rx_irq = dr(ud.csid, 0x20), rdi_irq = dr(ud.csid, 0x30), rdi_status = dr(ud.csid, 0x250);
	uint32_t packets = dr(ud.csid, 0x160), ecc = dr(ud.csid, 0x164), crc = dr(ud.csid, 0x168);
	uint32_t bytes_hi = dr(ud.csid, LMI_RDI_BYTE_CNT_HI), bytes_lo = dr(ud.csid, LMI_RDI_BYTE_CNT_LO);
	bool fault = (dr(ud.cb, 0x58) & UD_FSR_FAULT) != 0;
	hakios_tl("UMI camera DMA: RDI measured frame %ux%u (278=%#x) rdi status %#x counter %#x\n",
	    (dr(ud.csid, LMI_RDI_FMT_MEASURE) >> 16) & 0x3fffu,
	    dr(ud.csid, LMI_RDI_FMT_MEASURE) & 0xffffu,
	    dr(ud.csid, LMI_RDI_FMT_MEASURE), dr(ud.csid, LMI_RDI_STATUS_OFF),
	    dr(ud.csid, LMI_RDI_BYTE_CNT_LO));
	hakios_tl("UMI camera DMA: sensor done=%u IFE IRQ=%#x/%#x bus=%#x/%#x CSID RXIRQ=%#x RDI=%#x/%#x pkt=%u ecc=%u crc=%u bytes=%u:%u wm=%#x/%#x\n",
	    done, dr(ud.ife, 0x40), dr(ud.ife, 0x44), dr(ud.ife, 0x1a28), dr(ud.ife, 0x1a2c), rx_irq, rdi_irq,
	    rdi_status, packets, ecc, crc, bytes_hi, bytes_lo, dr(ud.ife, 0x1a68), dr(ud.ife, 0x1a70));
	hakios_tl("UMI camera DMA: SMMU global fault=%#x stream=%#x\n", dr(ud.smmu, 0x48), dr(ud.smmu, 0x54));
	hakios_tl("UMI camera DMA: WM0 ctl=%#x addr=%#x incr=%#x line=%#x frm=%#x cfg=%#x drop=%#x/%#x/%#x/%#x busen=%#x/%#x irq=%#x/%#x\n",
	    dr(ud.ife, 0x1c00), dr(ud.ife, 0x1c04), dr(ud.ife, 0x1c08), dr(ud.ife, 0x1c0c), dr(ud.ife, 0x1c10),
	    dr(ud.ife, 0x1c14), dr(ud.ife, 0x1c30), dr(ud.ife, 0x1c34), dr(ud.ife, 0x1c38), dr(ud.ife, 0x1c3c),
	    dr(ud.ife, 0x1a18), dr(ud.ife, 0x1a20), dr(ud.ife, 0x40), dr(ud.ife, 0x44));
	hakios_tl("UMI camera DMA: CSID 100=%#x 104=%#x 200=%#x 204=%#x 208=%#x 24=%#x 34=%#x 2b0=%#x 10=%#x 70=%#x\n",
	    dr(ud.csid, 0x100), dr(ud.csid, 0x104), dr(ud.csid, 0x200), dr(ud.csid, 0x204),
	    dr(ud.csid, 0x208), dr(ud.csid, 0x24), dr(ud.csid, 0x34), dr(ud.csid, 0x2b0),
	    dr(ud.csid, 0x10), dr(ud.csid, 0x70));
	hakios_tl("UMI camera DMA: CSID cap unmap long0=%#x long1=%#x short0=%#x short1=%#x long0cap=%#x long1cap=%#x cphy=%#x ctrl=%#x\n",
	    dr(ud.csid, 0x120), dr(ud.csid, 0x124), dr(ud.csid, 0x128), dr(ud.csid, 0x12c),
	    dr(ud.csid, 0x130), dr(ud.csid, 0x134), dr(ud.csid, 0x13c), dr(ud.csid, 0x108));
	hakios_tl("UMI camera DMA: SMMU SMR%u=%#x S2CR%u=%#x SMR%u=%#x S2CR%u=%#x SCR0=%#x\n",
	    ud.slots[0], dr(ud.smmu, 0x800 + 4 * ud.slots[0]), ud.slots[0], dr(ud.smmu, 0xc00 + 4 * ud.slots[0]),
	    ud.slots[1], dr(ud.smmu, 0x800 + 4 * ud.slots[1]), ud.slots[1], dr(ud.smmu, 0xc00 + 4 * ud.slots[1]),
	    dr(ud.smmu, 0));
	hakios_tl("UMI camera DMA: bus raw 1a28=%#x 1a2c=%#x 1a64=%#x 1a68=%#x 1a70=%#x 1a18=%#x\n",
	    dr(ud.ife, lmi_off(0x1a28)), dr(ud.ife, lmi_off(0x1a2c)), dr(ud.ife, 0x1a64),
	    dr(ud.ife, lmi_off(0x1a68)), dr(ud.ife, lmi_off(0x1a70)), dr(ud.ife, lmi_off(0x1a18)));
	hakios_tl("UMI camera DMA: WM0 addr-status %#x/%#x/%#x/%#x overflow=%#x size-violation=%#x\n",
	    dr(ud.ife, 0x1c68), dr(ud.ife, 0x1c6c), dr(ud.ife, 0x1c70), dr(ud.ife, 0x1c74),
	    dr(ud.ife, 0x1a68), dr(ud.ife, 0x1a70));
	/* Keep CB and SMRs installed until the source is in standby and the writer
	 * has stopped.  A sticky DONE alone does not quiesce the DMA engine. */
	int stopped = standby ? standby() : EINVAL;
	int released = umi_camera_sensor_release();
	if (stopped || released) return stopped ? stopped : released;
	fault |= ud.sensor_final_fault;
	if (ud.camnoc_changed) {
		static const unsigned camnoc_off[5] = { 0x1430, 0x1434, 0x1438, 0x1440, 0x1448 };
		vm_offset_t cn = ml_io_map(0x0ac42000UL, 0x2000);

		if (cn) {
			for (unsigned i = 0; i < 5; ++i) {
				dw(cn, camnoc_off[i], ud.camnoc_saved[i]);
			}
		}
		ud.camnoc_changed = false;
	}
	dcache(ud.memory, ud.size);
	const uint8_t *frame = (const uint8_t *)(ud.memory + 4096);
	struct ud_header *h = (struct ud_header *)ud.memory;
	unsigned bytes = ud.stride * ud.height;
	bool changed = false, varied = false;
	for (unsigned i = 0; i < bytes; i++) { changed |= frame[i] != 0xa5; varied |= frame[i] != frame[0]; }
	bool guards = !memcmp(h->magic, "RWCAM001", 8) && h->width == ud.width &&
	    h->height == ud.height && h->stride == ud.stride;
	for (unsigned i = 4096 + bytes; guards && i < ud.size; i++)
		guards = ((const uint8_t *)ud.memory)[i] == 0;
	unsigned rows = 0, changed_bytes = 0, line_bytes = (ud.width * 10u + 7u) / 8u;
	if (line_bytes <= ud.stride) for (unsigned y = 0; y < ud.height; ++y) {
		const uint8_t *line = frame + y * ud.stride;
		unsigned n = 0;
		for (unsigned x = 0; x < line_bytes; ++x) n += line[x] != 0xa5;
		changed_bytes += n;
		rows += n != 0;
	}
	for (unsigned i = sizeof(*h); guards && i < 4096; ++i) guards = ((const uint8_t *)h)[i] == 0;
	h->frames = done && rows == ud.height && changed && varied && guards && !fault && !ecc && !crc ? 1 : 0;
	hakios_tl("lmi-id-v1 scene payload changed_bytes=%u rows=%u/%u guards=%u fault=%u valid=%u\n",
	    changed_bytes, rows, ud.height, guards, fault, h->frames);
	hakios_tl("UMI camera DMA: csid 250=%#x (bit0=halt) 240=%#x 34=%#x 2b0=%#x\n",
	    dr(ud.csid, 0x250), dr(ud.csid, 0x240), dr(ud.csid, 0x34), dr(ud.csid, 0x2b0));
	dw(ud.csid, LMI_RDI_CLEAR_OFF, dr(ud.csid, LMI_RDI_STATUS_OFF));	/* clear the sticky RDI status */
	delay(20000);
	hakios_tl("UMI camera DMA: csid after clear 30=%#x 250=%#x\n",
	    dr(ud.csid, 0x30), dr(ud.csid, 0x250));
	hakios_tl("UMI sensor stats: packets %#x ecc %#x crc %#x rdi_status %#x rdi_ctrl %#x cfg0 %#x | "
	    "bus 1a28=%#x 1a2c=%#x | wm addr %#x incr %#x cfg0 %#x stride %#x\n",
	    dr(ud.csid, 0x160), dr(ud.csid, 0x164), dr(ud.csid, 0x168), dr(ud.csid, 0x30),
	    dr(ud.csid, LMI_RDI_BASE + 8), dr(ud.csid, LMI_RDI_BASE),
	    dr(ud.ife, lmi_off(0x1a28)), dr(ud.ife, lmi_off(0x1a2c)),
	    dr(ud.ife, LMI_WM_BASE + 4), dr(ud.ife, LMI_WM_BASE + 8),
	    dr(ud.ife, LMI_WM_BASE), dr(ud.ife, LMI_WM_BASE + 0x14));
	{
		/* Scan the whole allocation, header included: if the write master used a
		 * different offset than the one we programmed, this finds it. */
		uint8_t *m = (uint8_t *)ud.memory;
		unsigned firstbad = 0, pages = 0;

		for (unsigned i = 0; i < ud.size; i += 4096) {
			bool bad = false;

			for (unsigned j = 0; j < 4096; j += 64) {
				if (m[i + j] != 0xa5) { bad = true; break; }
			}
			if (bad) { if (!pages) firstbad = i; pages++; }
		}
		hakios_tl("UMI SCANALL: %u of %u pages hold something, first at off %u; "
		    "magic %02x %02x %02x %02x %02x %02x %02x %02x; body0 %02x %02x %02x %02x\n",
		    pages, (unsigned)(ud.size / 4096), firstbad,
		    m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7],
		    m[4096], m[4097], m[4098], m[4099]);
	}
	hakios_tl("UMI WMDBG sensor: 1c78=%#x 1c7c=%#x 1c80=%#x 1c84=%#x | "
	    "1c68=%#x 1c6c=%#x 1c70=%#x 1c74=%#x | 1c00=%#x 1c08=%#x 1c0c=%#x 1c14=%#x\n",
	    dr(ud.ife, 0x1c78), dr(ud.ife, 0x1c7c), dr(ud.ife, 0x1c80), dr(ud.ife, 0x1c84),
	    dr(ud.ife, 0x1c68), dr(ud.ife, 0x1c6c), dr(ud.ife, 0x1c70), dr(ud.ife, 0x1c74),
	    dr(ud.ife, 0x1c00), dr(ud.ife, 0x1c08), dr(ud.ife, 0x1c0c), dr(ud.ife, 0x1c14));
	hakios_tl("UMI CAMIFSTAT sensor: 1204=%#x 1404=%#x 1604=%#x 1804=%#x | "
	    "1260=%#x 126c=%#x 1a28=%#x\n",
	    dr(ud.ife, 0x1204), dr(ud.ife, 0x1404), dr(ud.ife, 0x1604), dr(ud.ife, 0x1804),
	    dr(ud.ife, 0x1260), dr(ud.ife, 0x126c), dr(ud.ife, lmi_off(0x1a28)));
	lmi_ife_full_dump("sensor");
	umi_camera_dump_state("sensor");
	hakios_tl("UMI camera DMA: sensor buffer guards=%u context fault=%u changed=%u varied=%u frames=%u first=%02x %02x %02x %02x\n",
	    guards, fault, changed, varied, h->frames, frame[0], frame[1], frame[2], frame[3]);
	dcache(ud.memory, 4096);
	if (h->frames && !lmi_camdev_made) lmi_camdev_make();
	loader_recording[0] = kvtophys(ud.memory); loader_recording[1] = ud.size; loader_recording[2] = ud.memory;
	return h->frames ? 0 : EIO;
}
