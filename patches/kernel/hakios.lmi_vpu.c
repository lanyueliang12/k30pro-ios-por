/*
 * Redmi K30 Pro (lmi / SM8250 kona) IRIS2 Hardware Video Decoder Driver (/dev/hakios-vpu)
 *
 * Implements:
 *   - Power & Clocks: RPMh MMCX vote, GCC video AHB/XO/AXI0 + AXI0 reset,
 *     VideoCC AHB/XO, VideoPLL0 (Lucid 720 MHz), mvs0_clk_src, mvs0c/mvs0 GDSCs
 *   - Dynamic locked Apps SMMU (0x15000000) SID 0x2100/mask 0x400, 3-level 39-bit S1 tables
 *     with 4 KiB map/unmap & TLBIASID+TLBSYNC invalidation
 *   - PIL PAS ID 9 firmware load from modem FAT16 (image/venus.mdt + .bXX) to 0x86e00000
 *   - IRIS2 HFI Gen1 (4XX) uncached 3 MiB command/message/debug rings + GIC SPI 174 (INTID 206)
 *   - Boot-time Stage P2/P3 verification probe (disable with boot-arg vpu=0)
 */

#include <sys/errno.h>
#include <sys/conf.h>
#include <sys/ioccom.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/types.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "hakios.lmi_vpu_hfi.h"
#include "hakios.lmi_vpu_uapi.h"
#include "hakios.lmi_vpu_selftest.h"

/* External XNU / HakiOS primitives */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern uint64_t kvtophys(vm_offset_t addr);
extern void delay(int usec);
extern void IOSleep(unsigned int milliseconds);
extern kern_return_t thread_terminate(thread_t thread);
extern void hakios_tl(const char *, ...) __printflike(1, 2);

extern int umi_rpmh_level(const char *resource, uint32_t level);
extern int umi_rpmh_camera_arc_lookup(const char *res, uint32_t level, uint32_t *addr, uint32_t *selector);
extern void umi_rpmh_camera_arc_dump(void);
extern lck_mtx_t hakios_smmu_lock;
extern uint64_t max_mem_actual;

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge,
    void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);

struct mdm_fat_file {
	uint32_t first_cluster;
	uint32_t size;
};
extern bool mdm_fat_mount(void);
extern bool mdm_fat_find(const char *want, struct mdm_fat_file *out);
extern bool mdm_fat_read(const struct mdm_fat_file *file, uint64_t offset, void *dst, uint64_t len);

#ifndef PCATCH
#define PCATCH          0x100
#endif

/* ============================================================================
 * Hardware MMIO / SCM / Clock / SMMU Constants
 * ============================================================================ */

#define GCC_VIDEO_PAGE          0x0010b000ULL
#define GCC_VIDEO_SIZE          0x00001000ULL
#define GCC_VIDEO_AHB_CBCR      0x004U
#define GCC_VIDEO_AXI0_CBCR     0x024U
#define GCC_VIDEO_AXI1_CBCR     0x028U
#define GCC_VIDEO_XO_CBCR       0x03cU
#define GCC_CBCR_ENABLE         (1U << 0)
#define GCC_CBCR_ARES           (1U << 2)
#define GCC_CBCR_CLK_OFF        (1U << 31)

#define VIDEO_CC_PLL0_BASE      0x042cU
#define PLL_MODE                0x00U
#define PLL_L_VAL               0x04U
#define PLL_CAL_L_VAL           0x08U
#define PLL_USER_CTL            0x0cU
#define PLL_USER_CTL_U          0x10U
#define PLL_USER_CTL_U1         0x14U
#define PLL_CONFIG_CTL          0x18U
#define PLL_CONFIG_CTL_U        0x1cU
#define PLL_CONFIG_CTL_U1       0x20U
#define PLL_OPMODE              0x38U
#define PLL_ALPHA_VAL           0x40U

#define VIDEO_CC_MVS0_CMD_RCGR  0x0b94U
#define VIDEO_CC_MVS0C_BCR      0x0bf4U
#define VIDEO_CC_MVS0C_GDSCR    0x0bf8U
#define VIDEO_CC_MVS0C_CBCR     0x0c34U
#define VIDEO_CC_MVS0C_DIV2     0x0c54U
#define VIDEO_CC_MVS0_BCR       0x0d14U
#define VIDEO_CC_MVS0_GDSCR     0x0d18U
#define VIDEO_CC_MVS0_CBCR      0x0d34U
#define VIDEO_CC_MVS0_DIV       0x0d54U
#define VIDEO_CC_IFACE_BCR      0x0e54U
#define VIDEO_CC_AHB_CBCR       0x0e58U
#define VIDEO_CC_XO_CBCR        0x0eecU

#define GDSC_SW_COLLAPSE        (1U << 0)
#define GDSC_PWR_ON             (1U << 31)
#define RCG_CMD_UPDATE          (1U << 0)

/* SCM / PAS ID 9 */
#define SCM_64                  (1ULL << 30)
#define SCM_SIP                 (2ULL << 24)
#define SCM_CALL(s, c)          (((uint64_t)(s) << 8) | (c))
#define SCM_PAS_INIT_IMAGE      SCM_CALL(2, 1)
#define SCM_PAS_MEM_SETUP       SCM_CALL(2, 2)
#define SCM_PAS_AUTH_AND_RESET  SCM_CALL(2, 5)
#define SCM_PAS_SHUTDOWN        SCM_CALL(2, 6)
#define SCM_ONE_VALUE           1ULL
#define SCM_THREE_VALUES        3ULL
#define SCM_VALUE_AND_BUFFER    (2ULL | (2ULL << 6))
#define SCM_INTERRUPTED         1ULL

/* Apps SMMU (0x15000000, 2 MiB window) */
#define SMMU_PHYS               0x15000000ULL
#define SMMU_SIZE               0x00200000ULL
#define SMMU_SCR0               0x000U
#define SMMU_IDR0               0x020U
#define SMMU_IDR1               0x024U
#define SMMU_SGFSR              0x048U
#define SMMU_SGFSYNR0           0x050U
#define SMMU_SMR(n)             (0x800U + 4U * (n))
#define SMMU_S2CR(n)            (0xc00U + 4U * (n))
#define SMMU_CBAR(n)            (4U * (n))
#define SMMU_CBA2R(n)           (0x800U + 4U * (n))
#define SMMU_CB_SCTLR           0x000U
#define SMMU_CB_TCR2            0x010U
#define SMMU_CB_TTBR0           0x020U
#define SMMU_CB_TTBR1           0x028U
#define SMMU_CB_TCR             0x030U
#define SMMU_CB_MAIR0           0x038U
#define SMMU_CB_MAIR1           0x03cU
#define SMMU_CB_FSR             0x058U
#define SMMU_CB_FAR             0x060U
#define SMMU_CB_FSYNR0          0x068U
#define SMMU_CB_TLBIASID        0x610U
#define SMMU_CB_TLBSYNC         0x7f0U
#define SMMU_CB_TLBSTATUS       0x7f4U

#define SMMU_SCTLR_ON           ((1U << 0) | (1U << 1) | (1U << 2) | (1U << 5) | (1U << 8) | (1U << 12))
#define SMMU_CBAR_STAGE_1       ((1U << 16) | (3U << 8) | (0xfU << 12))
#define SMMU_CBA2R_64_BIT       1U
#define SMMU_TCR_39_BITS        (25U | (1U << 8) | (1U << 10) | (3U << 12) | (1U << 23))
#define SMMU_TCR2_36_BIT        (1U | (1U << 4) | (7U << 15))
#define SMMU_MAIR0              0xf404ff44U /* idx0=0x44 NC, idx1=0xff WBWA */
#define SMMU_FSR_ALL            0xc00001feU

#define VPU_SMMU_MAX_TABLES     128U
#define VPU_PTE_ADDR_MASK       0x0000fffffffff000ULL
#define VPU_PTE_NC              (3ULL | (1ULL << 6) | (2ULL << 8) | (1ULL << 10) | (1ULL << 11))

#define VPU_IRQ_INTID           (32U + LMI_VPU_IRQ_SPI) /* 206 */

/* ============================================================================
 * Driver State
 * ============================================================================ */

static LCK_GRP_DECLARE(vpu_lck_grp, "hakios-lmi-vpu");
static LCK_MTX_DECLARE(vpu_lock, &vpu_lck_grp);

#define VPU_MAX_SESSIONS        4U
#define VPU_MAX_IN_BUFS         4U
#define VPU_MAX_OPB_BUFS        8U
#define VPU_MAX_DPB_BUFS        20U
#define VPU_MAX_FBD_QUEUE       32U
#define VPU_MAX_IOVA_RANGES     64U
#define VPU_IOVA_POOL_BASE      0x25c00000U
#define VPU_IOVA_POOL_END       0x80000000U

struct vpu_iova_range {
	uint32_t base;
	uint32_t size;
};

struct vpu_dma_buf {
	vm_offset_t kva;
	size_t      alloc_sz;
	uint32_t    iova;
	uint32_t    size;
};

struct vpu_fbd_entry {
	uint32_t opb_idx;
	uint32_t filled_len;
	uint32_t frame_w;
	uint32_t frame_h;
	uint32_t flags;
	uint32_t hw_err;
	uint32_t pic_type;
	uint64_t pts_us;
	uint64_t tag;
};

struct vpu_session {
	bool        active;
	uint32_t    sid;
	int         owner_pid;
	uint32_t    codec;
	uint32_t    width;
	uint32_t    height;
	uint32_t    flags;
	uint32_t    y_stride;
	uint32_t    y_scanlines;
	uint32_t    uv_stride;
	uint32_t    uv_scanlines;
	uint32_t    in_buf_size;
	uint32_t    out_buf_size;
	uint32_t    dpb_buf_size;
	uint32_t    in_count;
	uint32_t    opb_count;
	uint32_t    dpb_count;

	bool        started;
	bool        flushing;
	bool        closing;
	bool        eos_seen;
	bool        sess_err;
	uint32_t    last_hw_error;

	bool        got_init_done;
	bool        got_load_res_done;
	bool        got_start_done;
	bool        got_stop_done;
	bool        got_rel_res_done;
	bool        got_end_done;
	bool        got_flush_done;
	bool        got_buf_reqs;
	uint32_t    seq_chg_pending;
	uint32_t    seq_chg_w;
	uint32_t    seq_chg_h;
	uint32_t    seq_chg_dpb_min;

	struct hfi_buffer_requirements bufreq[10];

	struct vpu_dma_buf in_bufs[VPU_MAX_IN_BUFS];
	bool        in_hw_busy[VPU_MAX_IN_BUFS];
	uint64_t    tag_ring[64];
	uint32_t    tag_seq;
	uint32_t    in_cursor;

	struct vpu_dma_buf opb_bufs[VPU_MAX_OPB_BUFS];
	bool        opb_with_hw[VPU_MAX_OPB_BUFS];
	bool        opb_in_fbd[VPU_MAX_OPB_BUFS];

	struct vpu_dma_buf dpb_bufs[VPU_MAX_DPB_BUFS];
	bool        dpb_with_hw[VPU_MAX_DPB_BUFS];

	struct vpu_dma_buf scratch;
	struct vpu_dma_buf scratch1;
	struct vpu_dma_buf persist1;

	struct vpu_fbd_entry fbd_ring[VPU_MAX_FBD_QUEUE];
	uint32_t    fbd_head;
	uint32_t    fbd_tail;
	uint32_t    fbd_count;
};

struct vpu_smmu_state {
	bool        ready;
	vm_offset_t reg;
	uint32_t    page;
	uint32_t    pages;
	uint32_t    match;
	uint32_t    context;
	vm_offset_t tables_va;
	uint32_t    table_count;
	struct vpu_iova_range free_ranges[VPU_MAX_IOVA_RANGES];
	uint32_t    num_free;
};

static struct {
	bool                     clocks_up;
	bool                     fw_loaded;
	bool                     hfi_up;
	bool                     irq_attached;
	bool                     dev_made;
	bool                     sys_error;

	vm_offset_t              gcc;
	vm_offset_t              videocc;
	vm_offset_t              mmio;
	vm_offset_t              pil_va;

	struct vpu_smmu_state    smmu;

	/* Uncached 3 MiB HFI queue + 4 KiB SFR */
	vm_offset_t              q_cached_va;
	vm_offset_t              q_uncached_va;
	uint64_t                 q_phys;
	uint32_t                 q_iova;
	vm_offset_t              sfr_cached_va;
	vm_offset_t              sfr_uncached_va;
	uint64_t                 sfr_phys;
	uint32_t                 sfr_iova;
	struct lmi_hfi_queue_view qview[LMI_HFI_NUM_QUEUES];

	/* IRQ / message tracking */
	volatile uint32_t        irq_count;
	volatile uint32_t        last_intr_status;
	volatile bool            wdog_fired;
	uint32_t                 msg_wait_chan;
	uint32_t                 last_sys_init_err;
	uint32_t                 last_sys_init_props;
	uint32_t                 last_sess_init_err;
	uint32_t                 last_sess_end_err;
	bool                     got_sys_init_done;
	bool                     got_sess_init_done;
	bool                     got_sess_end_done;

	/* Sessions & telemetry */
	uint32_t                 next_sid;
	uint32_t                 smmu_faults;
	uint64_t                 frames_decoded;
	struct vpu_session       sessions[VPU_MAX_SESSIONS];
} vpu;

static inline uint32_t
rd32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile ("dsb ld" : : : "memory");
	return v;
}

static inline void
wr32(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile ("dsb st" : : : "memory");
	*(volatile uint32_t *)(base + off) = val;
}

static void
dcache_clean_inv_range(vm_offset_t va, size_t len)
{
	vm_offset_t start = va & ~63ULL;
	vm_offset_t end = (va + len + 63ULL) & ~63ULL;
	for (vm_offset_t p = start; p < end; p += 64ULL) {
		__asm__ volatile ("dc civac, %0" : : "r" (p) : "memory");
	}
	__asm__ volatile ("dsb sy" : : : "memory");
}

static bool
wait_bits32(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t want, uint32_t max_us)
{
	for (uint32_t us = 0; us <= max_us; us += 10) {
		if ((rd32(base, off) & mask) == want)
			return true;
		delay(10);
	}
	return (rd32(base, off) & mask) == want;
}

/* ============================================================================
 * Clocks, VideoPLL0 (Lucid 720 MHz), GDSCs, and AHB2AXI Resets
 * ============================================================================ */

static int
vpu_clock_enable(vm_offset_t base, uint32_t off, const char *name, bool wait_halt)
{
	uint32_t v = rd32(base, off);
	wr32(base, off, v | GCC_CBCR_ENABLE);
	if (wait_halt) {
		if (!wait_bits32(base, off, GCC_CBCR_CLK_OFF, 0, 2000)) {
			hakios_tl("vpu: clock %s stuck off (%#x)\n", name, rd32(base, off));
			return ETIMEDOUT;
		}
	} else {
		delay(20);
	}
	return 0;
}

static int
vpu_lucid_pll0_enable(vm_offset_t vcc)
{
	static const struct {
		uint32_t off, val;
	} cfg[] = {
		{ PLL_L_VAL,         0x25U },       /* 37.5 * 19.2 MHz = 720 MHz (videocc-kona.c) */
		{ PLL_CAL_L_VAL,     0x44U },
		{ PLL_ALPHA_VAL,     0x8000U },
		{ PLL_CONFIG_CTL,    0x20485699U },
		{ PLL_CONFIG_CTL_U,  0x00002261U },
		{ PLL_CONFIG_CTL_U1, 0x029A699CU },
		{ PLL_USER_CTL,      0x00000000U },
		{ PLL_USER_CTL_U,    0x00000805U },
		{ PLL_USER_CTL_U1,   0x00000000U },
	};
	vm_offset_t pll = vcc + VIDEO_CC_PLL0_BASE;

	if (rd32(pll, PLL_MODE) & 1U) {
		hakios_tl("vpu: video_pll0 already active (mode=%#x)\n", rd32(pll, PLL_MODE));
		return 0;
	}

	for (size_t i = 0; i < sizeof(cfg) / sizeof(cfg[0]); i++)
		wr32(pll, cfg[i].off, cfg[i].val);

	wr32(pll, PLL_MODE, rd32(pll, PLL_MODE) | (1U << 23)); /* latch/update bypass */
	wr32(pll, PLL_MODE, rd32(pll, PLL_MODE) & ~1U);        /* out disable */
	wr32(pll, PLL_OPMODE, 0U);                             /* standby */
	wr32(pll, PLL_MODE, rd32(pll, PLL_MODE) | (1U << 2));  /* out of reset */
	delay(5);
	wr32(pll, PLL_OPMODE, 1U);                             /* run */

	if (!wait_bits32(pll, PLL_MODE, 1U << 31, 1U << 31, 2000)) {
		hakios_tl("vpu: video_pll0 failed to lock (mode=%#x opmode=%#x)\n",
		    rd32(pll, PLL_MODE), rd32(pll, PLL_OPMODE));
		return ETIMEDOUT;
	}

	wr32(pll, PLL_USER_CTL, rd32(pll, PLL_USER_CTL) | 1U); /* enable main out */
	wr32(pll, PLL_MODE, rd32(pll, PLL_MODE) | 1U);         /* output ctrl enable */
	hakios_tl("vpu: video_pll0 locked 720 MHz (mode=%#x user=%#x)\n",
	    rd32(pll, PLL_MODE), rd32(pll, PLL_USER_CTL));
	return 0;
}

static int
vpu_gdsc_enable(vm_offset_t vcc, uint32_t off, const char *name)
{
	uint32_t v = rd32(vcc, off);
	if ((v & GDSC_PWR_ON) && !(v & GDSC_SW_COLLAPSE))
		return 0;
	wr32(vcc, off, v & ~GDSC_SW_COLLAPSE);
	if (!wait_bits32(vcc, off, GDSC_PWR_ON, GDSC_PWR_ON, 5000)) {
		hakios_tl("vpu: gdsc %s timeout (%#x)\n", name, rd32(vcc, off));
		return ETIMEDOUT;
	}
	return 0;
}

static int
vpu_power_clocks_on(void)
{
	int rc;

	if (vpu.clocks_up)
		return 0;

	if (!vpu.gcc)
		vpu.gcc = ml_io_map(GCC_VIDEO_PAGE, GCC_VIDEO_SIZE);
	if (!vpu.videocc)
		vpu.videocc = ml_io_map(LMI_VIDEOCC_BASE, LMI_VIDEOCC_SIZE);
	if (!vpu.mmio)
		vpu.mmio = ml_io_map(LMI_VPU_MMIO_BASE, LMI_VPU_MMIO_SIZE);
	if (!vpu.gcc || !vpu.videocc || !vpu.mmio) {
		hakios_tl("vpu: ml_io_map failed\n");
		return ENOMEM;
	}

	uint32_t mmcx_addr = 0, mmcx_sel = 0;
	int arc_rc = umi_rpmh_camera_arc_lookup("mmcx.lvl", 128U, &mmcx_addr, &mmcx_sel);
	rc = umi_rpmh_level("mmcx.lvl", (arc_rc == 0 && mmcx_sel > 0) ? mmcx_sel : 2U);
	if (rc != 0) {
		hakios_tl("vpu: mmcx vote failed (%d)\n", rc);
		return rc;
	}

	/* Enable GCC controller AHB and XO before touching VideoCC */
	if ((rc = vpu_clock_enable(vpu.gcc, GCC_VIDEO_AHB_CBCR, "gcc_video_ahb", true)) != 0 ||
	    (rc = vpu_clock_enable(vpu.gcc, GCC_VIDEO_XO_CBCR, "gcc_video_xo", false)) != 0)
		return rc;

	if ((rc = vpu_clock_enable(vpu.videocc, VIDEO_CC_AHB_CBCR, "video_cc_ahb", true)) != 0 ||
	    (rc = vpu_clock_enable(vpu.videocc, VIDEO_CC_XO_CBCR, "video_cc_xo", true)) != 0)
		return rc;

	if ((rc = vpu_lucid_pll0_enable(vpu.videocc)) != 0)
		return rc;

	/* Select VIDEO_PLL0_OUT_MAIN (src=1, div=1) on mvs0_clk_src */
	uint32_t cfg = rd32(vpu.videocc, VIDEO_CC_MVS0_CMD_RCGR + 4U);
	wr32(vpu.videocc, VIDEO_CC_MVS0_CMD_RCGR + 4U, (cfg & ~0x371fU) | (1U << 8) | 1U);
	wr32(vpu.videocc, VIDEO_CC_MVS0_CMD_RCGR, rd32(vpu.videocc, VIDEO_CC_MVS0_CMD_RCGR) | RCG_CMD_UPDATE);
	if (!wait_bits32(vpu.videocc, VIDEO_CC_MVS0_CMD_RCGR, RCG_CMD_UPDATE, 0, 1000)) {
		hakios_tl("vpu: mvs0_clk_src update timeout (%#x)\n", rd32(vpu.videocc, VIDEO_CC_MVS0_CMD_RCGR));
		return ETIMEDOUT;
	}

	/* Turn on mvs0c (iris-ctl) and mvs0 (vcodec) GDSCs */
	if ((rc = vpu_gdsc_enable(vpu.videocc, VIDEO_CC_MVS0C_GDSCR, "mvs0c")) != 0 ||
	    (rc = vpu_gdsc_enable(vpu.videocc, VIDEO_CC_MVS0_GDSCR, "mvs0")) != 0)
		return rc;

	/* Reset AHB2AXI bridges (lmi-live.dts: gcc 0x2b = AXI0_ARES, videocc 0x2 = MVS0C_ARES) */
	wr32(vpu.gcc, GCC_VIDEO_AXI0_CBCR, rd32(vpu.gcc, GCC_VIDEO_AXI0_CBCR) | GCC_CBCR_ARES);
	delay(200);
	wr32(vpu.gcc, GCC_VIDEO_AXI0_CBCR, rd32(vpu.gcc, GCC_VIDEO_AXI0_CBCR) & ~GCC_CBCR_ARES);

	wr32(vpu.videocc, VIDEO_CC_MVS0C_CBCR, rd32(vpu.videocc, VIDEO_CC_MVS0C_CBCR) | GCC_CBCR_ARES);
	delay(200);
	wr32(vpu.videocc, VIDEO_CC_MVS0C_CBCR, rd32(vpu.videocc, VIDEO_CC_MVS0C_CBCR) & ~GCC_CBCR_ARES);

	if ((rc = vpu_clock_enable(vpu.gcc, GCC_VIDEO_AXI0_CBCR, "gcc_video_axi0", true)) != 0 ||
	    (rc = vpu_clock_enable(vpu.videocc, VIDEO_CC_MVS0C_CBCR, "video_cc_mvs0c", true)) != 0 ||
	    (rc = vpu_clock_enable(vpu.videocc, VIDEO_CC_MVS0_CBCR, "video_cc_mvs0", false)) != 0)
		return rc;

	/* lmi-live.dts: qcom,reg-presets = <0xb0088 0x00> */
	wr32(vpu.mmio, IRIS2_WRAPPER_BASE + 0x088U, 0U);

	hakios_tl("vpu: power+clks ON (mvs0c_div2=%u mvs0_div=%u VERSION_INFO=%#x CPU_ST=%#x)\n",
	    rd32(vpu.videocc, VIDEO_CC_MVS0C_DIV2), rd32(vpu.videocc, VIDEO_CC_MVS0_DIV),
	    rd32(vpu.mmio, IRIS2_VERSION_INFO), rd32(vpu.mmio, IRIS2_WRAPPER_TZ_CPU_STATUS));

	vpu.clocks_up = true;
	return 0;
}

/* ============================================================================
 * Dynamic Locked Apps SMMU (SID 0x2100 / Mask 0x0400, Unmappable Map & Unmap)
 * ============================================================================ */

static uint64_t *
smmu_table(uint32_t idx)
{
	return (uint64_t *)(vpu.smmu.tables_va + 4096ULL * idx);
}

static uint64_t *
smmu_next_table_locked(uint64_t *entry, bool create)
{
	if (*entry & 1ULL) {
		uint64_t pa = *entry & VPU_PTE_ADDR_MASK;
		for (uint32_t i = 0; i < vpu.smmu.table_count; i++) {
			if (kvtophys((vm_offset_t)smmu_table(i)) == pa)
				return smmu_table(i);
		}
		return NULL;
	}
	if (!create || vpu.smmu.table_count >= VPU_SMMU_MAX_TABLES)
		return NULL;
	uint64_t *t = smmu_table(vpu.smmu.table_count++);
	*entry = kvtophys((vm_offset_t)t) | 3ULL;
	return t;
}

static int
vpu_smmu_tlb_flush_locked(void)
{
	uint32_t ctx_off = (vpu.smmu.pages + vpu.smmu.context) * vpu.smmu.page;
	dcache_clean_inv_range(vpu.smmu.tables_va, 4096ULL * vpu.smmu.table_count);
	if (!vpu.smmu.ready)
		return 0;
	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_TLBIASID, vpu.smmu.context);
	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_TLBSYNC, 1U);
	if (!wait_bits32(vpu.smmu.reg, ctx_off + SMMU_CB_TLBSTATUS, 1U, 0U, 5000)) {
		hakios_tl("vpu: SMMU TLBSYNC timeout\n");
		return ETIMEDOUT;
	}
	return 0;
}

static int
vpu_smmu_init(void)
{
	if (vpu.smmu.ready)
		return 0;

	if (kmem_alloc(kernel_map, &vpu.smmu.tables_va, 4096ULL * VPU_SMMU_MAX_TABLES,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS)
		return ENOMEM;
	vpu.smmu.table_count = 1; /* L1 root */

	vpu.smmu.reg = ml_io_map(SMMU_PHYS, SMMU_SIZE);
	if (!vpu.smmu.reg)
		return ENOMEM;

	lck_mtx_lock(&hakios_smmu_lock);

	uint32_t scr0 = rd32(vpu.smmu.reg, SMMU_SCR0);
	uint32_t idr0 = rd32(vpu.smmu.reg, SMMU_IDR0);
	uint32_t idr1 = rd32(vpu.smmu.reg, SMMU_IDR1);
	uint32_t smrs = idr0 & 0xffU;
	uint32_t cbs = idr1 & 0xffU;
	vpu.smmu.page = (idr1 >> 31) ? 0x10000U : 0x1000U;
	vpu.smmu.pages = 2U << ((idr1 >> 28) & 7U);

	bool cb_used[256] = { false };
	uint32_t free_smr = ~0U, free_cb = ~0U;
	for (uint32_t n = 0; n < smrs && SMMU_SMR(n) < 0xc00U; n++) {
		uint32_t smr = rd32(vpu.smmu.reg, SMMU_SMR(n));
		uint32_t s2cr = rd32(vpu.smmu.reg, SMMU_S2CR(n));
		if (smr & (1U << 31)) {
			if ((s2cr & 0xffU) < 256U)
				cb_used[s2cr & 0xffU] = true;
		} else if (free_smr == ~0U) {
			free_smr = n;
		}
	}
	for (uint32_t c = 0; c < cbs && c < 256U; c++) {
		if (!cb_used[c]) {
			free_cb = c;
			break;
		}
	}
	if (free_smr == ~0U || free_cb == ~0U) {
		lck_mtx_unlock(&hakios_smmu_lock);
		hakios_tl("vpu: no free apps_smmu slot (smr=%u cb=%u)\n", free_smr, free_cb);
		return ENOSPC;
	}

	vpu.smmu.match = free_smr;
	vpu.smmu.context = free_cb;

	uint32_t ctx_off = (vpu.smmu.pages + free_cb) * vpu.smmu.page;
	uint32_t second_off = vpu.smmu.page;
	uint64_t root = kvtophys(vpu.smmu.tables_va) | ((uint64_t)free_cb << 48);

	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_SCTLR, 0U);
	wr32(vpu.smmu.reg, second_off + SMMU_CBA2R(free_cb), SMMU_CBA2R_64_BIT);
	wr32(vpu.smmu.reg, second_off + SMMU_CBAR(free_cb), SMMU_CBAR_STAGE_1);
	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_TCR2, SMMU_TCR2_36_BIT);
	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_TTBR0, (uint32_t)root);
	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_TTBR0 + 4U, (uint32_t)(root >> 32));
	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_TTBR1, 0U);
	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_TTBR1 + 4U, 0U);
	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_MAIR0, SMMU_MAIR0);
	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_MAIR1, 0U);
	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_FSR, SMMU_FSR_ALL);

	vpu.smmu.ready = true;
	int tlb_rc = vpu_smmu_tlb_flush_locked();
	if (tlb_rc != 0) {
		vpu.smmu.ready = false;
		lck_mtx_unlock(&hakios_smmu_lock);
		return tlb_rc;
	}

	wr32(vpu.smmu.reg, ctx_off + SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	if (!(scr0 & 1U))
		wr32(vpu.smmu.reg, SMMU_SCR0, scr0 | 1U);

	uint32_t sees = (1U << 31) | ((LMI_VPU_SMMU_MASK & 0x7fffU) << 16) | (LMI_VPU_SMMU_SID & 0x7fffU);
	wr32(vpu.smmu.reg, SMMU_SMR(free_smr), 0U);
	wr32(vpu.smmu.reg, SMMU_S2CR(free_smr), free_cb);
	wr32(vpu.smmu.reg, SMMU_SMR(free_smr), sees);

	uint32_t rd_smr = rd32(vpu.smmu.reg, SMMU_SMR(free_smr));
	uint32_t rd_s2cr = rd32(vpu.smmu.reg, SMMU_S2CR(free_smr));
	lck_mtx_unlock(&hakios_smmu_lock);

	if (rd_smr != sees || (rd_s2cr & 0x300ffU) != free_cb) {
		hakios_tl("vpu: SMMU SMR/S2CR mismatch smr=%#x s2cr=%#x\n", rd_smr, rd_s2cr);
		return EIO;
	}

	vpu.smmu.free_ranges[0].base = VPU_IOVA_POOL_BASE;
	vpu.smmu.free_ranges[0].size = VPU_IOVA_POOL_END - VPU_IOVA_POOL_BASE;
	vpu.smmu.num_free = 1U;

	hakios_tl("vpu: SMMU bound SMR[%u]=%#x -> CB[%u] (sid=%#x mask=%#x)\n",
	    free_smr, rd_smr, free_cb, LMI_VPU_SMMU_SID, LMI_VPU_SMMU_MASK);
	return 0;
}

static uint32_t
vpu_iova_alloc(uint32_t size)
{
	uint32_t need = (size + 0xfffU) & ~0xfffU;
	uint32_t iova = 0;

	lck_mtx_lock(&hakios_smmu_lock);
	for (uint32_t i = 0; i < vpu.smmu.num_free; i++) {
		if (vpu.smmu.free_ranges[i].size >= need) {
			iova = vpu.smmu.free_ranges[i].base;
			vpu.smmu.free_ranges[i].base += need;
			vpu.smmu.free_ranges[i].size -= need;
			if (vpu.smmu.free_ranges[i].size == 0) {
				for (uint32_t j = i; j + 1U < vpu.smmu.num_free; j++)
					vpu.smmu.free_ranges[j] = vpu.smmu.free_ranges[j + 1U];
				vpu.smmu.num_free--;
			}
			break;
		}
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	return iova;
}

static void
vpu_iova_free(uint32_t iova, uint32_t size)
{
	uint32_t sz = (size + 0xfffU) & ~0xfffU;
	if (!iova || !sz)
		return;

	lck_mtx_lock(&hakios_smmu_lock);
	uint32_t pos = 0;
	while (pos < vpu.smmu.num_free && vpu.smmu.free_ranges[pos].base < iova)
		pos++;
	/* Try merging with previous entry */
	if (pos > 0 && vpu.smmu.free_ranges[pos - 1U].base + vpu.smmu.free_ranges[pos - 1U].size == iova) {
		vpu.smmu.free_ranges[pos - 1U].size += sz;
		if (pos < vpu.smmu.num_free &&
		    vpu.smmu.free_ranges[pos - 1U].base + vpu.smmu.free_ranges[pos - 1U].size ==
		    vpu.smmu.free_ranges[pos].base) {
			vpu.smmu.free_ranges[pos - 1U].size += vpu.smmu.free_ranges[pos].size;
			for (uint32_t j = pos; j + 1U < vpu.smmu.num_free; j++)
				vpu.smmu.free_ranges[j] = vpu.smmu.free_ranges[j + 1U];
			vpu.smmu.num_free--;
		}
	} else if (pos < vpu.smmu.num_free && iova + sz == vpu.smmu.free_ranges[pos].base) {
		vpu.smmu.free_ranges[pos].base = iova;
		vpu.smmu.free_ranges[pos].size += sz;
	} else if (vpu.smmu.num_free < VPU_MAX_IOVA_RANGES) {
		for (uint32_t j = vpu.smmu.num_free; j > pos; j--)
			vpu.smmu.free_ranges[j] = vpu.smmu.free_ranges[j - 1U];
		vpu.smmu.free_ranges[pos].base = iova;
		vpu.smmu.free_ranges[pos].size = sz;
		vpu.smmu.num_free++;
	}
	lck_mtx_unlock(&hakios_smmu_lock);
}

static int
vpu_smmu_map_range(uint32_t iova, vm_offset_t va, uint32_t size)
{
	if ((iova & 0xfffU) || (size & 0xfffU) || va == 0)
		return EINVAL;

	lck_mtx_lock(&hakios_smmu_lock);
	int rc = 0;
	for (uint32_t off = 0; off < size; off += 4096U) {
		uint64_t at = (uint64_t)iova + off;
		uint64_t pa = kvtophys(va + off);
		if (pa == 0) {
			rc = EFAULT;
			break;
		}
		uint64_t *l2 = smmu_next_table_locked(&smmu_table(0)[(at >> 30) & 0x1ffU], true);
		uint64_t *l3 = l2 ? smmu_next_table_locked(&l2[(at >> 21) & 0x1ffU], true) : NULL;
		if (!l3) {
			rc = ENOMEM;
			break;
		}
		l3[(at >> 12) & 0x1ffU] = (pa & VPU_PTE_ADDR_MASK) | VPU_PTE_NC;
	}
	if (rc == 0)
		rc = vpu_smmu_tlb_flush_locked();
	lck_mtx_unlock(&hakios_smmu_lock);
	return rc;
}

static void
vpu_smmu_unmap_range(uint32_t iova, uint32_t size)
{
	if ((iova & 0xfffU) || (size & 0xfffU) || !vpu.smmu.ready)
		return;

	lck_mtx_lock(&hakios_smmu_lock);
	for (uint32_t off = 0; off < size; off += 4096U) {
		uint64_t at = (uint64_t)iova + off;
		uint64_t *l2 = smmu_next_table_locked(&smmu_table(0)[(at >> 30) & 0x1ffU], false);
		uint64_t *l3 = l2 ? smmu_next_table_locked(&l2[(at >> 21) & 0x1ffU], false) : NULL;
		if (l3)
			l3[(at >> 12) & 0x1ffU] = 0ULL;
	}
	(void)vpu_smmu_tlb_flush_locked();
	lck_mtx_unlock(&hakios_smmu_lock);
}

static int
vpu_dma_alloc(struct vpu_dma_buf *b, uint32_t size)
{
	if (!b || size == 0)
		return EINVAL;
	memset(b, 0, sizeof(*b));
	b->size = size;
	b->alloc_sz = round_page(size);
	if (b->alloc_sz == 0 || b->alloc_sz > 64U * 1024U * 1024U)
		return EINVAL;

	if (kmem_alloc(kernel_map, &b->kva, b->alloc_sz,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		b->kva = 0;
		return ENOMEM;
	}
	dcache_clean_inv_range(b->kva, b->alloc_sz);

	b->iova = vpu_iova_alloc((uint32_t)b->alloc_sz);
	if (b->iova == 0) {
		kmem_free(kernel_map, b->kva, b->alloc_sz);
		memset(b, 0, sizeof(*b));
		return ENOSPC;
	}
	int rc = vpu_smmu_map_range(b->iova, b->kva, (uint32_t)b->alloc_sz);
	if (rc != 0) {
		vpu_smmu_unmap_range(b->iova, (uint32_t)b->alloc_sz);
		vpu_iova_free(b->iova, (uint32_t)b->alloc_sz);
		kmem_free(kernel_map, b->kva, b->alloc_sz);
		memset(b, 0, sizeof(*b));
		return rc;
	}
	return 0;
}

static void
vpu_dma_free(struct vpu_dma_buf *b)
{
	if (!b)
		return;
	if (b->iova && b->alloc_sz) {
		vpu_smmu_unmap_range(b->iova, (uint32_t)b->alloc_sz);
		vpu_iova_free(b->iova, (uint32_t)b->alloc_sz);
	}
	if (b->kva && b->alloc_sz)
		kmem_free(kernel_map, b->kva, b->alloc_sz);
	memset(b, 0, sizeof(*b));
}

static bool
vpu_smmu_check_faults(const char *tag)
{
	if (!vpu.smmu.ready)
		return false;
	lck_mtx_lock(&hakios_smmu_lock);
	uint32_t ctx_off = (vpu.smmu.pages + vpu.smmu.context) * vpu.smmu.page;
	uint32_t fsr = rd32(vpu.smmu.reg, ctx_off + SMMU_CB_FSR);
	uint64_t far = rd32(vpu.smmu.reg, ctx_off + SMMU_CB_FAR) |
	    ((uint64_t)rd32(vpu.smmu.reg, ctx_off + SMMU_CB_FAR + 4U) << 32);
	uint32_t fsynr = rd32(vpu.smmu.reg, ctx_off + SMMU_CB_FSYNR0);
	uint32_t sgfsr = rd32(vpu.smmu.reg, SMMU_SGFSR);
	if ((fsr & SMMU_FSR_ALL) || sgfsr) {
		wr32(vpu.smmu.reg, ctx_off + SMMU_CB_FSR, fsr);
		vpu.smmu_faults++;
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	if ((fsr & SMMU_FSR_ALL) || sgfsr) {
		hakios_tl("vpu: SMMU FAULT (%s): fsr=%#x far=%#llx fsynr0=%#x sgfsr=%#x\n",
		    tag, fsr, far, fsynr, sgfsr);
		return true;
	}
	return false;
}

/* ============================================================================
 * TrustZone SCM & PIL PAS 9 Firmware Loader
 * ============================================================================ */

static int32_t
vpu_scm(const char *what, uint64_t fn, uint64_t arginfo,
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t *answer)
{
	uint64_t session = 0;
	fn |= SCM_64 | SCM_SIP;
	for (int i = 0; i < 1000000; i++) {
		register uint64_t x0 __asm__("x0") = (i == 0) ? fn : SCM_INTERRUPTED;
		register uint64_t x1 __asm__("x1") = arginfo;
		register uint64_t x2 __asm__("x2") = a0;
		register uint64_t x3 __asm__("x3") = a1;
		register uint64_t x4 __asm__("x4") = a2;
		register uint64_t x5 __asm__("x5") = 0;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;
		__asm__ volatile ("smc #0"
		    : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6), "+r" (x7)
		    : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		session = x6;
		if (x0 != SCM_INTERRUPTED) {
			if ((int32_t)x0 != 0 || x1 != 0)
				hakios_tl("vpu: SCM %s ret=%d ans=%#llx (yields=%d)\n", what, (int32_t)x0, x1, i);
			*answer = x1;
			return (int32_t)x0;
		}
	}
	hakios_tl("vpu: SCM %s stuck SCM_INTERRUPTED\n", what);
	return -1;
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static int
vpu_pas9_load_fw(void)
{
	if (vpu.fw_loaded)
		return 0;
	if (!mdm_fat_mount()) {
		hakios_tl("vpu: mdm_fat_mount failed\n");
		return ENOENT;
	}

	struct mdm_fat_file mdt_f;
	if (!mdm_fat_find("image/venus.mdt", &mdt_f) || mdt_f.size < 84 || mdt_f.size > 65536U) {
		hakios_tl("vpu: image/venus.mdt not found or bad size\n");
		return ENOENT;
	}

	/* Place MDT header in a page-aligned buffer for SCM_PAS_INIT_IMAGE */
	size_t hdr_alloc = round_page(mdt_f.size);
	vm_offset_t hdr_va = 0;
	if (kmem_alloc(kernel_map, &hdr_va, hdr_alloc, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS)
		return ENOMEM;

	int rc = EIO;
	if (!mdm_fat_read(&mdt_f, 0, (void *)hdr_va, mdt_f.size)) {
		hakios_tl("vpu: failed reading image/venus.mdt\n");
		goto out_free_hdr;
	}
	const uint8_t *hdr = (const uint8_t *)hdr_va;
	if (memcmp(hdr, "\177ELF\1", 5) != 0) {
		hakios_tl("vpu: venus.mdt bad ELF32 magic\n");
		rc = EFTYPE;
		goto out_free_hdr;
	}

	uint32_t phoff = le32(hdr + 28);
	uint16_t phentsz = le16(hdr + 42);
	uint16_t phnum = le16(hdr + 44);
	if (phentsz != 32U || phnum == 0 || phoff + (uint32_t)phnum * 32U > mdt_f.size) {
		hakios_tl("vpu: venus.mdt invalid phdrs\n");
		rc = EFTYPE;
		goto out_free_hdr;
	}

	uint32_t lowest = ~0U, highest = 0;
	for (uint32_t i = 0; i < phnum; i++) {
		const uint8_t *ph = hdr + phoff + i * 32U;
		uint32_t type = le32(ph + 0);
		uint32_t paddr = le32(ph + 12);
		uint32_t filesz = le32(ph + 16);
		uint32_t memsz = le32(ph + 20);
		uint32_t flags = le32(ph + 24);
		bool is_hash = (((flags >> 24) & 7U) == 2U);
		if (type != 1U || is_hash || memsz == 0)
			continue;
		if (filesz > memsz) {
			rc = EFTYPE;
			goto out_free_hdr;
		}
		if (paddr < lowest) lowest = paddr;
		if (paddr + memsz > highest) highest = paddr + memsz;
	}
	if (lowest == ~0U || highest <= lowest || (highest - lowest) > LMI_VPU_PIL_SIZE) {
		hakios_tl("vpu: venus.mdt PT_LOAD span %#x..%#x exceeds %#llx\n",
		    lowest, highest, LMI_VPU_PIL_SIZE);
		rc = ERANGE;
		goto out_free_hdr;
	}

	/* Shut down any pre-existing PAS 9 session safely (ignore error if cold) */
	uint64_t ans = ~0ULL;
	(void)vpu_scm("pas9 shutdown-pre", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, LMI_VPU_PAS_ID, 0, 0, &ans);

	dcache_clean_inv_range(hdr_va, hdr_alloc);
	if (vpu_scm("pas9 init_image", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER,
	    LMI_VPU_PAS_ID, kvtophys(hdr_va), 0, &ans) != 0 || ans != 0) {
		hakios_tl("vpu: PAS9 INIT_IMAGE failed (ans=%#llx)\n", ans);
		rc = EIO;
		goto out_free_hdr;
	}

	if (vpu_scm("pas9 mem_setup", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES,
	    LMI_VPU_PAS_ID, LMI_VPU_PIL_PHYS_BASE, LMI_VPU_PIL_SIZE, &ans) != 0 || ans != 0) {
		hakios_tl("vpu: PAS9 MEM_SETUP failed (ans=%#llx)\n", ans);
		rc = EIO;
		goto out_free_hdr;
	}

	if (!vpu.pil_va)
		vpu.pil_va = ml_io_map_unmappable(LMI_VPU_PIL_PHYS_BASE, LMI_VPU_PIL_SIZE, VM_WIMG_WCOMB);
	if (!vpu.pil_va) {
		rc = ENOMEM;
		goto out_free_hdr;
	}

	/* Zero PIL carveout cleanly, then copy all PT_LOAD bXX segments */
	volatile uint64_t *pil64 = (volatile uint64_t *)vpu.pil_va;
	for (uint32_t i = 0; i < (uint32_t)(LMI_VPU_PIL_SIZE / 8U); i++)
		pil64[i] = 0ULL;

	uint32_t loaded_segs = 0;
	uint64_t loaded_bytes = 0;
	for (uint32_t i = 0; i < phnum; i++) {
		const uint8_t *ph = hdr + phoff + i * 32U;
		uint32_t type = le32(ph + 0);
		uint32_t paddr = le32(ph + 12);
		uint32_t filesz = le32(ph + 16);
		uint32_t memsz = le32(ph + 20);
		uint32_t flags = le32(ph + 24);
		bool is_hash = (((flags >> 24) & 7U) == 2U);
		if (type != 1U || is_hash || memsz == 0)
			continue;

		uint32_t rel = paddr - lowest;
		volatile uint8_t *dst = (volatile uint8_t *)(vpu.pil_va + rel);
		if (filesz > 0) {
			char bpath[32];
			struct mdm_fat_file bf;
			snprintf(bpath, sizeof(bpath), "image/venus.b%02u", i);
			if (!mdm_fat_find(bpath, &bf) || bf.size != filesz) {
				hakios_tl("vpu: %s missing or size %u != %u\n", bpath, bf.size, filesz);
				rc = ENOENT;
				goto out_free_hdr;
			}
			vm_offset_t tmp = 0;
			size_t tmp_sz = round_page(filesz);
			if (kmem_alloc(kernel_map, &tmp, tmp_sz, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				rc = ENOMEM;
				goto out_free_hdr;
			}
			if (!mdm_fat_read(&bf, 0, (void *)tmp, filesz)) {
				kmem_free(kernel_map, tmp, tmp_sz);
				rc = EIO;
				goto out_free_hdr;
			}
			const uint8_t *src = (const uint8_t *)tmp;
			for (uint32_t k = 0; k < filesz; k++)
				dst[k] = src[k];
			kmem_free(kernel_map, tmp, tmp_sz);
			loaded_bytes += filesz;
		}
		loaded_segs++;
	}
	__asm__ volatile ("dsb sy" : : : "memory");

	if (vpu_scm("pas9 auth_and_reset", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE,
	    LMI_VPU_PAS_ID, 0, 0, &ans) != 0 || ans != 0) {
		hakios_tl("vpu: PAS9 AUTH_AND_RESET failed (ans=%#llx)\n", ans);
		rc = EIO;
		goto out_free_hdr;
	}

	hakios_tl("vpu: PAS9 loaded & authenticated (%u segs, %llu B, base=%#llx span=%#x)\n",
	    loaded_segs, loaded_bytes, LMI_VPU_PIL_PHYS_BASE, highest - lowest);
	vpu.fw_loaded = true;
	rc = 0;

out_free_hdr:
	kmem_free(kernel_map, hdr_va, hdr_alloc);
	return rc;
}

/* ============================================================================
 * Interrupt Handling, UC Queue Alloc, Boot Firmware & HFI Pump
 * ============================================================================ */

static void
vpu_isr(void *ctx __unused, uint32_t intid __unused)
{
	uint32_t intr_st = rd32(vpu.mmio, IRIS2_WRAPPER_INTR_STATUS);
	vpu.last_intr_status = intr_st;
	vpu.irq_count++;
	if (intr_st & IRIS2_WRAPPER_INTR_A2HWD)
		vpu.wdog_fired = true;
	wr32(vpu.mmio, IRIS2_A2HSOFTINTCLR, 1U);
	wakeup(&vpu.msg_wait_chan);
}

static struct vpu_session *
vpu_find_session(uint32_t sid)
{
	if (sid == 0)
		return NULL;
	for (uint32_t i = 0; i < VPU_MAX_SESSIONS; i++) {
		if (vpu.sessions[i].active && vpu.sessions[i].sid == sid)
			return &vpu.sessions[i];
	}
	return NULL;
}

static int
vpu_send_cmd(const void *pkt)
{
	bool rx_req = false;
	int rc = lmi_hfi_write_queue(&vpu.qview[LMI_HFI_CMDQ_IDX], pkt, &rx_req);
	if (rc != 0)
		return rc;
	if (rx_req)
		wr32(vpu.mmio, IRIS2_CPU_IC_SOFTINT, 1U);
	return 0;
}

static void
vpu_parse_buf_reqs(struct vpu_session *s, const uint8_t *data, uint32_t bytes)
{
	uint32_t n = bytes / (uint32_t)sizeof(struct hfi_buffer_requirements);
	const struct hfi_buffer_requirements *reqs = (const struct hfi_buffer_requirements *)data;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t bt = reqs[i].buffer_type;
		if (bt < 10U)
			s->bufreq[bt] = reqs[i];
		hakios_tl("vpu: sid=%u bufreq type=%u sz=%u min=%u actual=%u align=%u\n",
		    s->sid, bt, reqs[i].buffer_size, reqs[i].buffer_count_min,
		    reqs[i].buffer_count_actual, reqs[i].buffer_alignment);
	}
}

static void
vpu_push_fbd(struct vpu_session *s, uint32_t opb_idx,
    const struct hfi_msg_session_fbd_uncompressed_plane0_packet *m)
{
	if (s->fbd_count >= VPU_MAX_FBD_QUEUE) {
		hakios_tl("vpu: sid=%u fbd_ring full, dropping frame\n", s->sid);
		return;
	}
	struct vpu_fbd_entry *e = &s->fbd_ring[s->fbd_tail];
	e->opb_idx = opb_idx;
	e->filled_len = m->filled_len;
	e->frame_w = m->frame_width ? m->frame_width : s->width;
	e->frame_h = m->frame_height ? m->frame_height : s->height;
	e->flags = m->flags;
	e->hw_err = m->error_type;
	e->pic_type = m->picture_type;
	e->pts_us = ((uint64_t)m->time_stamp_hi << 32) | m->time_stamp_lo;
	e->tag = s->tag_ring[m->input_tag & 63U];
	s->fbd_tail = (s->fbd_tail + 1U) % VPU_MAX_FBD_QUEUE;
	s->fbd_count++;
	if (opb_idx < VPU_MAX_OPB_BUFS)
		s->opb_in_fbd[opb_idx] = true;
}

static void
vpu_handle_msg(const uint8_t *pkt, uint32_t sz)
{
	if (sz < 8U)
		return;
	const struct hfi_packet_header *hdr = (const struct hfi_packet_header *)pkt;
	switch (hdr->packet_type) {
	case HFI_MSG_SYS_INIT_DONE: {
		const struct hfi_msg_sys_init_done_packet *m = (const struct hfi_msg_sys_init_done_packet *)pkt;
		vpu.last_sys_init_err = m->error_type;
		vpu.last_sys_init_props = m->num_properties;
		vpu.got_sys_init_done = true;
		hakios_tl("vpu: HFI_MSG_SYS_INIT_DONE err=%#x num_props=%u sz=%u\n",
		    m->error_type, m->num_properties, sz);
		break;
	}
	case HFI_MSG_SYS_SESSION_INIT_DONE: {
		const struct hfi_msg_sys_session_init_done_packet *m =
		    (const struct hfi_msg_sys_session_init_done_packet *)pkt;
		vpu.last_sess_init_err = m->error_type;
		vpu.got_sess_init_done = true;
		struct vpu_session *s = vpu_find_session(m->sid);
		if (s) {
			s->got_init_done = true;
			s->last_hw_error = m->error_type;
			if (m->error_type != HFI_ERR_NONE)
				s->sess_err = true;
		}
		hakios_tl("vpu: HFI_MSG_SYS_SESSION_INIT_DONE sid=%u err=%#x props=%u\n",
		    m->sid, m->error_type, m->num_properties);
		break;
	}
	case HFI_MSG_SYS_SESSION_END_DONE: {
		const struct hfi_msg_sys_session_end_done_packet *m =
		    (const struct hfi_msg_sys_session_end_done_packet *)pkt;
		vpu.last_sess_end_err = m->error_type;
		vpu.got_sess_end_done = true;
		struct vpu_session *s = vpu_find_session(m->sid);
		if (s) {
			s->got_end_done = true;
			s->last_hw_error = m->error_type;
		}
		hakios_tl("vpu: HFI_MSG_SYS_SESSION_END_DONE sid=%u err=%#x\n", m->sid, m->error_type);
		break;
	}
	case HFI_MSG_SESSION_PROPERTY_INFO: {
		if (sz < 20U)
			break;
		const struct hfi_msg_session_property_info_packet *m =
		    (const struct hfi_msg_session_property_info_packet *)pkt;
		struct vpu_session *s = vpu_find_session(m->sid);
		if (s && m->num_properties > 0 && m->rg_property_data[0] == HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS) {
			vpu_parse_buf_reqs(s, (const uint8_t *)&m->rg_property_data[1], sz - 20U);
			s->got_buf_reqs = true;
		}
		break;
	}
	case HFI_MSG_SESSION_LOAD_RESOURCES_DONE: {
		const struct hfi_msg_session_done_packet *m = (const struct hfi_msg_session_done_packet *)pkt;
		struct vpu_session *s = vpu_find_session(m->sid);
		if (s) {
			s->got_load_res_done = true;
			s->last_hw_error = m->error_type;
			if (m->error_type != HFI_ERR_NONE)
				s->sess_err = true;
		}
		break;
	}
	case HFI_MSG_SESSION_START_DONE: {
		const struct hfi_msg_session_done_packet *m = (const struct hfi_msg_session_done_packet *)pkt;
		struct vpu_session *s = vpu_find_session(m->sid);
		if (s) {
			s->got_start_done = true;
			s->last_hw_error = m->error_type;
			if (m->error_type != HFI_ERR_NONE)
				s->sess_err = true;
		}
		break;
	}
	case HFI_MSG_SESSION_STOP_DONE: {
		const struct hfi_msg_session_done_packet *m = (const struct hfi_msg_session_done_packet *)pkt;
		struct vpu_session *s = vpu_find_session(m->sid);
		if (s)
			s->got_stop_done = true;
		break;
	}
	case HFI_MSG_SESSION_RELEASE_RESOURCES_DONE: {
		const struct hfi_msg_session_done_packet *m = (const struct hfi_msg_session_done_packet *)pkt;
		struct vpu_session *s = vpu_find_session(m->sid);
		if (s)
			s->got_rel_res_done = true;
		break;
	}
	case HFI_MSG_SESSION_FLUSH_DONE: {
		const struct hfi_msg_session_flush_done_packet *m =
		    (const struct hfi_msg_session_flush_done_packet *)pkt;
		struct vpu_session *s = vpu_find_session(m->sid);
		if (s)
			s->got_flush_done = true;
		break;
	}
	case HFI_MSG_SESSION_EMPTY_BUFFER_DONE: {
		const struct hfi_msg_session_empty_buffer_done_packet *m =
		    (const struct hfi_msg_session_empty_buffer_done_packet *)pkt;
		struct vpu_session *s = vpu_find_session(m->sid);
		if (s) {
			for (uint32_t i = 0; i < s->in_count; i++) {
				if (s->in_bufs[i].iova == m->packet_buffer)
					s->in_hw_busy[i] = false;
			}
			if (m->error_type != HFI_ERR_NONE)
				hakios_tl("vpu: sid=%u EBD err=%#x tag=%u\n", m->sid, m->error_type, m->input_tag);
		}
		break;
	}
	case HFI_MSG_SESSION_FILL_BUFFER_DONE: {
		if (sz < sizeof(struct hfi_msg_session_fbd_uncompressed_plane0_packet))
			break;
		const struct hfi_msg_session_fbd_uncompressed_plane0_packet *m =
		    (const struct hfi_msg_session_fbd_uncompressed_plane0_packet *)pkt;
		struct vpu_session *s = vpu_find_session(m->sid);
		if (!s)
			break;
		if (m->stream_id == 1U) {
			for (uint32_t i = 0; i < s->opb_count; i++) {
				if (s->opb_bufs[i].iova == m->packet_buffer) {
					s->opb_with_hw[i] = false;
					if (!s->closing && !s->flushing && s->seq_chg_pending == 0 && (m->flags & HFI_BUFFERFLAG_EOS))
						s->eos_seen = true;
					if (!s->flushing && (m->filled_len > 0 || (!s->closing && s->seq_chg_pending == 0 && (m->flags & HFI_BUFFERFLAG_EOS)))) {
						dcache_clean_inv_range(s->opb_bufs[i].kva, s->opb_bufs[i].alloc_sz);
						vpu_push_fbd(s, i, m);
					}
					break;
				}
			}
		} else {
			for (uint32_t i = 0; i < s->dpb_count; i++) {
				if (s->dpb_bufs[i].iova == m->packet_buffer) {
					s->dpb_with_hw[i] = false;
					break;
				}
			}
		}
		break;
	}
	case HFI_MSG_EVENT_NOTIFY: {
		const struct hfi_msg_event_notify_packet *e = (const struct hfi_msg_event_notify_packet *)pkt;
		struct vpu_session *s = vpu_find_session(e->sid);
		hakios_tl("vpu: EVENT_NOTIFY sid=%u id=%#x d1=%#x d2=%#x\n",
		    e->sid, e->event_id, e->event_data1, e->event_data2);
		if (e->event_id == HFI_EVENT_SYS_ERROR) {
			vpu.sys_error = true;
			if (vpu.sfr_uncached_va) {
				volatile struct hfi_sfr_struct *sfr =
				    (volatile struct hfi_sfr_struct *)vpu.sfr_uncached_va;
				char sfr_txt[256];
				uint32_t i = 0;
				for (; i + 1U < sizeof(sfr_txt) && i + 4U < LMI_HFI_SFR_SIZE; i++) {
					uint8_t ch = sfr->rg_data[i];
					if (ch == 0)
						break;
					sfr_txt[i] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : ' ';
				}
				sfr_txt[i] = '\0';
				hakios_tl("vpu: FW SFR: %s\n", sfr_txt);
			}
		} else if (s && e->event_id == HFI_EVENT_SESSION_ERROR) {
			s->sess_err = true;
			s->last_hw_error = e->event_data1;
		} else if (s && (e->event_id == HFI_EVENT_SESSION_SEQUENCE_CHANGED ||
		                 e->event_id == HFI_EVENT_DATA_SEQUENCE_CHANGED_SUFFICIENT ||
		                 e->event_id == HFI_EVENT_DATA_SEQUENCE_CHANGED_INSUFFICIENT)) {
			s->seq_chg_w = s->width;
			s->seq_chg_h = s->height;
			s->seq_chg_dpb_min = s->dpb_count;
			if (sz > 24U && e->event_data2 > 0U) {
				const uint8_t *dp = (const uint8_t *)e->rg_ext_event_data;
				uint32_t rem = sz - 24U;
				for (uint32_t k = 0; k < e->event_data2 && rem >= 4U; k++) {
					uint32_t ptype = *(const uint32_t *)dp;
					dp += 4U;
					rem -= 4U;
					uint32_t step = 0U;
					if (ptype == HFI_PROPERTY_PARAM_FRAME_SIZE && rem >= sizeof(struct hfi_frame_size)) {
						const struct hfi_frame_size *fs = (const struct hfi_frame_size *)dp;
						s->seq_chg_w = fs->width;
						s->seq_chg_h = fs->height;
						step = (uint32_t)sizeof(*fs);
					} else if (ptype == HFI_PROPERTY_PARAM_PROFILE_LEVEL_CURRENT && rem >= sizeof(struct hfi_profile_level)) {
						step = (uint32_t)sizeof(struct hfi_profile_level);
					} else if (ptype == HFI_PROPERTY_PARAM_VDEC_PIXEL_BITDEPTH && rem >= sizeof(struct hfi_bit_depth)) {
						step = (uint32_t)sizeof(struct hfi_bit_depth);
					} else if (ptype == HFI_PROPERTY_PARAM_VDEC_PIC_STRUCT && rem >= sizeof(uint32_t)) {
						step = (uint32_t)sizeof(uint32_t);
					} else if (ptype == HFI_PROPERTY_PARAM_VDEC_COLOUR_SPACE && rem >= sizeof(uint32_t)) {
						step = (uint32_t)sizeof(uint32_t);
					} else if (ptype == HFI_PROPERTY_CONFIG_VDEC_ENTROPY && rem >= sizeof(uint32_t)) {
						step = (uint32_t)sizeof(uint32_t);
					} else if (ptype == HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS && rem >= sizeof(struct hfi_buffer_requirements)) {
						const struct hfi_buffer_requirements *br = (const struct hfi_buffer_requirements *)dp;
						if (br->buffer_type < 10U)
							s->bufreq[br->buffer_type] = *br;
						hakios_tl("vpu: sid=%u SEQ bufreq type=%u sz=%u min=%u act=%u\n",
						    s->sid, br->buffer_type, br->buffer_size, br->buffer_count_min, br->buffer_count_actual);
						step = (uint32_t)sizeof(*br);
					} else if (ptype == HFI_INDEX_EXTRADATA_INPUT_CROP && rem >= 28U) {
						step = 28U;
					} else if (ptype == HFI_PROPERTY_PARAM_VDEC_DPB_COUNTS && rem >= sizeof(struct hfi_dpb_counts)) {
						const struct hfi_dpb_counts *dc = (const struct hfi_dpb_counts *)dp;
						s->seq_chg_dpb_min = dc->fw_min_cnt;
						step = (uint32_t)sizeof(*dc);
					} else {
						hakios_tl("vpu: sid=%u SEQ[%u] unknown ptype=%#x rem=%u\n", s->sid, k, ptype, rem);
						break;
					}
					dp += step;
					rem -= step;
				}
			}
			hakios_tl("vpu: sid=%u SEQ parsed w=%u h=%u dpb_min=%u\n",
			    s->sid, s->seq_chg_w, s->seq_chg_h, s->seq_chg_dpb_min);
			if (e->event_id == HFI_EVENT_DATA_SEQUENCE_CHANGED_INSUFFICIENT ||
			    e->event_data1 == HFI_EVENT_DATA_SEQUENCE_CHANGED_INSUFFICIENT) {
				s->seq_chg_pending = 2U;
			} else {
				s->seq_chg_pending = 1U;
			}
		}
		break;
	}
	case HFI_MSG_SYS_IDLE:
		break;
	default:
		hakios_tl("vpu: HFI MSG type=%#x sz=%u\n", hdr->packet_type, sz);
		break;
	}
}

static uint32_t
vpu_drain_msgs(void)
{
	static uint8_t rx_buf[LMI_HFI_VAR_HUGE_PKT_SIZE];
	uint32_t count = 0;
	for (;;) {
		bool tx_req = false;
		int n = lmi_hfi_read_queue(&vpu.qview[LMI_HFI_MSGQ_IDX], rx_buf, sizeof(rx_buf), &tx_req);
		if (n <= 0)
			break;
		count++;
		if (tx_req)
			wr32(vpu.mmio, IRIS2_CPU_IC_SOFTINT, 1U);
		vpu_handle_msg(rx_buf, (uint32_t)n);
	}
	/* Drain debug queue and print FW debug lines */
	for (;;) {
		bool tx_req = false;
		int n = lmi_hfi_read_queue(&vpu.qview[LMI_HFI_DBGQ_IDX], rx_buf, sizeof(rx_buf), &tx_req);
		if (n <= 0)
			break;
		if ((uint32_t)n >= sizeof(struct hfi_msg_sys_debug_packet)) {
			struct hfi_msg_sys_debug_packet *dp = (struct hfi_msg_sys_debug_packet *)rx_buf;
			if (dp->packet_type == HFI_MSG_SYS_DEBUG && dp->msg_size > 1U &&
			    dp->msg_size <= (uint32_t)n - offsetof(struct hfi_msg_sys_debug_packet, rg_msg_data)) {
				uint32_t len = dp->msg_size;
				if (len > 220U)
					len = 220U;
				dp->rg_msg_data[len - 1U] = '\0';
				const char *msg = (const char *)&dp->rg_msg_data[0];
				if (msg[0] == '\n' || msg[0] == '\r')
					msg++;
				hakios_tl("vpu: FW DBG: %s\n", msg);
			}
		}
	}
	return count;
}

static int
vpu_wait_flag(volatile bool *flag, struct vpu_session *s, uint32_t timeout_ms)
{
	uint32_t waited = 0;
	struct timespec ts = { 0, 10000000 }; /* 10 ms */

	for (;;) {
		vpu_drain_msgs();
		if (*flag)
			return 0;
		if (vpu.sys_error || (s && s->sess_err))
			return EIO;
		if (waited >= timeout_ms)
			return ETIMEDOUT;
		(void)msleep(&vpu.msg_wait_chan, &vpu_lock, PZERO, "hakios-vpu", &ts);
		waited += 10U;
	}
}

static int
vpu_boot_hfi_core(void)
{
	int rc;

	if (vpu.hfi_up)
		return 0;

	/* Allocate uncached contiguous 3 MiB HFI queue + 4 KiB SFR and map at 0x25800000 */
	size_t q_sz = round_page(LMI_HFI_QMEM_ALLOC_SIZE);
	if (kmem_alloc_contig(kernel_map, &vpu.q_cached_va, q_sz, 0, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS)
		return ENOMEM;
	vpu.q_phys = kvtophys(vpu.q_cached_va);
	dcache_clean_inv_range(vpu.q_cached_va, q_sz);
	vpu.q_uncached_va = ml_io_map_unmappable(vpu.q_phys, q_sz, VM_WIMG_WCOMB);
	if (!vpu.q_uncached_va)
		return ENOMEM;
	vpu.q_iova = LMI_VPU_IOVA_BASE;
	if ((rc = vpu_smmu_map_range(vpu.q_iova, vpu.q_cached_va, (uint32_t)q_sz)) != 0)
		return rc;

	size_t sfr_sz = round_page(LMI_HFI_SFR_SIZE);
	if (kmem_alloc_contig(kernel_map, &vpu.sfr_cached_va, sfr_sz, 0, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS)
		return ENOMEM;
	vpu.sfr_phys = kvtophys(vpu.sfr_cached_va);
	dcache_clean_inv_range(vpu.sfr_cached_va, sfr_sz);
	vpu.sfr_uncached_va = ml_io_map_unmappable(vpu.sfr_phys, sfr_sz, VM_WIMG_WCOMB);
	if (!vpu.sfr_uncached_va)
		return ENOMEM;
	vpu.sfr_iova = LMI_VPU_IOVA_BASE + LMI_HFI_QMEM_ALLOC_SIZE;
	if ((rc = vpu_smmu_map_range(vpu.sfr_iova, vpu.sfr_cached_va, (uint32_t)sfr_sz)) != 0)
		return rc;

	lmi_hfi_init_queues((void *)vpu.q_uncached_va, vpu.q_iova, vpu.qview);
	volatile struct hfi_sfr_struct *sfr = (volatile struct hfi_sfr_struct *)vpu.sfr_uncached_va;
	sfr->buf_size = LMI_HFI_SFR_SIZE;
	lmi_vpu_mb();

	/* Unmask A2H + A2HWD wrapper interrupts and attach GIC SPI 174 (INTID 206) */
	if (!vpu.irq_attached) {
		kern_return_t kr = gic_v3_spi_attach(VPU_IRQ_INTID, false, vpu_isr, NULL);
		if (kr != KERN_SUCCESS) {
			hakios_tl("vpu: gic_v3_spi_attach(%u) failed (%d)\n", VPU_IRQ_INTID, kr);
			return EIO;
		}
		gic_v3_spi_unmask(VPU_IRQ_INTID);
		vpu.irq_attached = true;
	}
	uint32_t imask = rd32(vpu.mmio, IRIS2_WRAPPER_INTR_MASK);
	wr32(vpu.mmio, IRIS2_WRAPPER_INTR_MASK, imask & ~(IRIS2_WRAPPER_INTR_A2H | IRIS2_WRAPPER_INTR_A2HWD));

	/* Program UC region / QTBL / SFR registers (hfi_iris2.c:__setup_ucregion_memory_map_iris2) */
	wr32(vpu.mmio, IRIS2_UC_REGION_ADDR, vpu.q_iova);
	wr32(vpu.mmio, IRIS2_UC_REGION_SIZE, LMI_HFI_SHARED_QSIZE);
	wr32(vpu.mmio, IRIS2_QTBL_ADDR, vpu.q_iova);
	wr32(vpu.mmio, IRIS2_QTBL_INFO, 1U);
	wr32(vpu.mmio, IRIS2_SFR_ADDR, vpu.sfr_iova);
	wr32(vpu.mmio, IRIS2_VCICMDARG0, (uint32_t)(vpu.q_uncached_va & 0xffffffffU));
	wr32(vpu.mmio, IRIS2_VCICMDARG1, (uint32_t)(vpu.q_uncached_va >> 32));

	/* Boot IRIS2 Xtensa firmware */
	wr32(vpu.mmio, IRIS2_CTRL_INIT, 1U);
	uint32_t ctrl_st = 0, tries = 0;
	for (; tries < 5000U; tries++) {
		ctrl_st = rd32(vpu.mmio, IRIS2_CTRL_STATUS);
		if (ctrl_st != 0)
			break;
		delay(80);
	}
	if (ctrl_st == 0 || (ctrl_st & IRIS2_CTRL_ERROR_STATUS_MASK) == IRIS2_CTRL_ERROR_UC_REGION) {
		hakios_tl("vpu: CTRL_INIT failed ctrl_st=%#x tries=%u\n", ctrl_st, tries);
		vpu_smmu_check_faults("ctrl_init");
		return ETIMEDOUT;
	}
	wr32(vpu.mmio, IRIS2_H2XSOFTINTEN, 1U);
	wr32(vpu.mmio, IRIS2_X2RPMH, 0U);
	hakios_tl("vpu: FW booted! CTRL_STATUS=%#x tries=%u\n", ctrl_st, tries);

	/* Send HFI_CMD_SYS_INIT */
	vpu.got_sys_init_done = false;
	struct hfi_cmd_sys_init_packet init_pkt;
	lmi_hfi_pkt_sys_init(&init_pkt);
	if ((rc = vpu_send_cmd(&init_pkt)) != 0) {
		hakios_tl("vpu: send SYS_INIT failed (%d)\n", rc);
		return rc;
	}

	/* Poll/wait up to 2000 ms for SYS_INIT_DONE */
	for (uint32_t ms = 0; ms < 2000U && !vpu.got_sys_init_done; ms += 10U) {
		vpu_drain_msgs();
		if (vpu.got_sys_init_done)
			break;
		IOSleep(10);
	}
	vpu_drain_msgs();
	if (!vpu.got_sys_init_done || vpu.last_sys_init_err != 0) {
		hakios_tl("vpu: SYS_INIT timeout/err (got=%u err=%#x irqs=%u wr=%u rd=%u)\n",
		    vpu.got_sys_init_done, vpu.last_sys_init_err, vpu.irq_count,
		    vpu.qview[LMI_HFI_MSGQ_IDX].hdr->qhdr_write_idx,
		    vpu.qview[LMI_HFI_MSGQ_IDX].hdr->qhdr_read_idx);
		vpu_smmu_check_faults("sys_init");
		return EIO;
	}

	uint8_t dbg_pkt[64];
	lmi_hfi_pkt_sys_debug_config(dbg_pkt,
	    HFI_DEBUG_MSG_ERROR | HFI_DEBUG_MSG_FATAL, HFI_DEBUG_MODE_QUEUE);
	(void)vpu_send_cmd(dbg_pkt);

	uint32_t hbb = (max_mem_actual > 0x180000000ULL) ? 16U : 15U;
	uint8_t ubwc_pkt[96];
	lmi_hfi_pkt_sys_ubwc_config(ubwc_pkt, hbb);
	(void)vpu_send_cmd(ubwc_pkt);
	IOSleep(10);
	vpu_drain_msgs();
	hakios_tl("vpu: SYS_UBWC_CONFIG max_mem=%#llx hbb=%u sys_err=%u\n",
	    max_mem_actual, hbb, vpu.sys_error);

	vpu.hfi_up = true;
	hakios_tl("vpu: HFI core READY (irqs=%u last_intr=%#x)\n", vpu.irq_count, vpu.last_intr_status);
	return 0;
}

/* ============================================================================
 * Session Management & H.264 Decode Pipeline (Stage P4)
 * ============================================================================ */

static int
vpu_ensure_hw_ready(void)
{
	uint32_t enable = 1;
	if (PE_parse_boot_argn("vpu", &enable, sizeof(enable)) && enable == 0)
		return ENODEV;
	if (vpu.sys_error)
		return EIO;
	int rc = vpu_power_clocks_on();
	if (rc == 0) rc = vpu_smmu_init();
	if (rc == 0) rc = vpu_pas9_load_fw();
	if (rc == 0) rc = vpu_boot_hfi_core();
	return rc;
}

static int
vpu_send_prop(uint32_t sid, uint32_t prop_id, const void *pdata, uint32_t pdata_sz)
{
	uint8_t buf[128];
	if (sizeof(struct hfi_cmd_session_set_property_packet) + pdata_sz > sizeof(buf))
		return EINVAL;
	lmi_hfi_pkt_session_set_property(buf, sid, prop_id, pdata, pdata_sz);
	return vpu_send_cmd(buf);
}

static int
vpu_set_buf_group(struct vpu_session *s, uint32_t btype, uint32_t bsize,
    uint32_t count, const struct vpu_dma_buf *bufs)
{
	uint8_t pkt[256];
	uint32_t addrs[VPU_MAX_DPB_BUFS];
	if (count == 0 || count > VPU_MAX_DPB_BUFS)
		return EINVAL;
	for (uint32_t i = 0; i < count; i++)
		addrs[i] = bufs[i].iova;
	lmi_hfi_pkt_session_set_buffers(pkt, s->sid, btype, bsize, count, addrs);
	return vpu_send_cmd(pkt);
}

static int
vpu_queue_ftbs(struct vpu_session *s)
{
	int rc = 0;
	for (uint32_t i = 0; i < s->dpb_count; i++) {
		if (!s->dpb_with_hw[i] && s->dpb_bufs[i].iova) {
			dcache_clean_inv_range(s->dpb_bufs[i].kva, s->dpb_bufs[i].alloc_sz);
			struct hfi_cmd_session_fill_buffer_packet ftb;
			lmi_hfi_pkt_session_ftb_stream(&ftb, s->sid, 0U, 0U,
			    s->dpb_bufs[i].size, 0x200U + i, s->dpb_bufs[i].iova);
			rc = vpu_send_cmd(&ftb);
			if (rc != 0)
				return rc;
			s->dpb_with_hw[i] = true;
		}
	}
	for (uint32_t i = 0; i < s->opb_count; i++) {
		if (!s->opb_with_hw[i] && !s->opb_in_fbd[i] && s->opb_bufs[i].iova) {
			dcache_clean_inv_range(s->opb_bufs[i].kva, s->opb_bufs[i].alloc_sz);
			struct hfi_cmd_session_fill_buffer_packet ftb;
			lmi_hfi_pkt_session_ftb_stream(&ftb, s->sid, 1U, 0U,
			    s->opb_bufs[i].size, 0x100U + i, s->opb_bufs[i].iova);
			rc = vpu_send_cmd(&ftb);
			if (rc != 0)
				return rc;
			s->opb_with_hw[i] = true;
		}
	}
	return 0;
}

static void
vpu_free_session_bufs(struct vpu_session *s)
{
	for (uint32_t i = 0; i < VPU_MAX_IN_BUFS; i++)
		vpu_dma_free(&s->in_bufs[i]);
	for (uint32_t i = 0; i < VPU_MAX_OPB_BUFS; i++)
		vpu_dma_free(&s->opb_bufs[i]);
	for (uint32_t i = 0; i < VPU_MAX_DPB_BUFS; i++)
		vpu_dma_free(&s->dpb_bufs[i]);
	vpu_dma_free(&s->scratch);
	vpu_dma_free(&s->scratch1);
	vpu_dma_free(&s->persist1);
}

static int
vpu_realloc_if_needed(struct vpu_session *s, uint32_t btype, struct vpu_dma_buf *buf,
    uint32_t need_sz, bool register_fw)
{
	if (need_sz == 0)
		return 0;
	if (buf->kva == 0 || buf->size < need_sz) {
		vpu_dma_free(buf);
		int rc = vpu_dma_alloc(buf, need_sz);
		if (rc != 0)
			return rc;
		if (register_fw) {
			rc = vpu_set_buf_group(s, btype, need_sz, 1U, buf);
			if (rc != 0)
				return rc;
		}
	}
	return 0;
}

static int
vpu_handle_seq_changed(struct vpu_session *s)
{
	uint32_t mode = s->seq_chg_pending;
	int rc = 0;
	if (mode == 2U) {
		/* Flush in-flight output buffers first before port reconfig */
		struct hfi_cmd_session_flush_packet fl;
		s->got_flush_done = false;
		lmi_hfi_pkt_session_flush(&fl, s->sid, HFI_FLUSH_OUTPUT);
		if ((rc = vpu_send_cmd(&fl)) != 0)
			return rc;
		(void)vpu_wait_flag(&s->got_flush_done, s, 500U);
		s->seq_chg_pending = 0;
		s->fbd_head = s->fbd_tail = s->fbd_count = 0;
		memset(s->opb_in_fbd, 0, sizeof(s->opb_in_fbd));

		uint32_t w = s->seq_chg_w ? s->seq_chg_w : s->width;
		uint32_t h = s->seq_chg_h ? s->seq_chg_h : s->height;
		s->width = w;
		s->height = h;
		s->y_stride = lmi_vpu_nv12_y_stride(w);
		s->y_scanlines = lmi_vpu_nv12_y_scanlines(h);
		s->uv_stride = lmi_vpu_nv12_uv_stride(w);
		s->uv_scanlines = lmi_vpu_nv12_uv_scanlines(h);

		uint32_t dpb_min = s->seq_chg_dpb_min ? s->seq_chg_dpb_min : 8U;
		if (dpb_min < 8U) dpb_min = 8U;
		if (dpb_min > VPU_MAX_DPB_BUFS) dpb_min = VPU_MAX_DPB_BUFS;

		uint32_t scr_sz = lmi_vpu_h264d_scratch_size(w, h);
		uint32_t scr1_sz = lmi_vpu_h264d_scratch1_size(w, h, dpb_min);
		uint32_t dpb_sz = lmi_vpu_nv12_ubwc_buf_size(w, h);
		uint32_t opb_sz = lmi_vpu_nv12_buf_size(w, h);

		if (s->bufreq[HFI_BUFFER_COMMON_INTERNAL_SCRATCH].buffer_size > scr_sz)
			scr_sz = s->bufreq[HFI_BUFFER_COMMON_INTERNAL_SCRATCH].buffer_size;
		if (s->bufreq[HFI_BUFFER_COMMON_INTERNAL_SCRATCH_1].buffer_size > scr1_sz)
			scr1_sz = s->bufreq[HFI_BUFFER_COMMON_INTERNAL_SCRATCH_1].buffer_size;
		if (s->bufreq[HFI_BUFFER_OUTPUT].buffer_size > dpb_sz)
			dpb_sz = s->bufreq[HFI_BUFFER_OUTPUT].buffer_size;
		if (s->bufreq[HFI_BUFFER_OUTPUT2].buffer_size > opb_sz)
			opb_sz = s->bufreq[HFI_BUFFER_OUTPUT2].buffer_size;

		if (dpb_sz > s->dpb_buf_size || dpb_min > s->dpb_count) {
			uint32_t new_sz = dpb_sz > s->dpb_buf_size ? dpb_sz : s->dpb_buf_size;
			uint32_t new_cnt = dpb_min > s->dpb_count ? dpb_min : s->dpb_count;
			for (uint32_t i = 0; i < s->dpb_count; i++) {
				vpu_dma_free(&s->dpb_bufs[i]);
				s->dpb_with_hw[i] = false;
			}
			for (uint32_t i = 0; i < new_cnt; i++) {
				rc = vpu_dma_alloc(&s->dpb_bufs[i], new_sz);
				if (rc != 0) return rc;
			}
			s->dpb_buf_size = new_sz;
			s->dpb_count = new_cnt;
		}
		if (opb_sz > s->out_buf_size) {
			for (uint32_t i = 0; i < s->opb_count; i++) {
				vpu_dma_free(&s->opb_bufs[i]);
				s->opb_with_hw[i] = false;
				s->opb_in_fbd[i] = false;
			}
			for (uint32_t i = 0; i < s->opb_count; i++) {
				rc = vpu_dma_alloc(&s->opb_bufs[i], opb_sz);
				if (rc != 0) return rc;
			}
			s->out_buf_size = opb_sz;
		}

		struct hfi_frame_size fs_in = { HFI_BUFFER_INPUT, w, h };
		struct hfi_frame_size fs_opb = { HFI_BUFFER_OUTPUT2, w, h };
		struct hfi_video_work_mode wm = {
			((w * h) < (1280U * 720U)) ? HFI_WORKMODE_1 : HFI_WORKMODE_2
		};
		struct hfi_buffer_count_actual bca_dpb = { HFI_BUFFER_OUTPUT, s->dpb_count, s->dpb_count };
		struct hfi_buffer_count_actual bca_opb = { HFI_BUFFER_OUTPUT2, s->opb_count, s->dpb_count };
		struct hfi_buffer_size_minimum bsm_dpb = { HFI_BUFFER_OUTPUT, s->dpb_buf_size };
		struct hfi_buffer_size_minimum bsm_opb = { HFI_BUFFER_OUTPUT2, s->out_buf_size };
		uint32_t order = (s->flags & VPU_OPEN_DECODE_ORDER) ? HFI_OUTPUT_ORDER_DECODE : HFI_OUTPUT_ORDER_DISPLAY;
		(void)vpu_send_prop(s->sid, HFI_PROPERTY_PARAM_FRAME_SIZE, &fs_in, sizeof(fs_in));
		(void)vpu_send_prop(s->sid, HFI_PROPERTY_PARAM_FRAME_SIZE, &fs_opb, sizeof(fs_opb));
		(void)vpu_send_prop(s->sid, HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER, &order, sizeof(order));
		(void)vpu_send_prop(s->sid, HFI_PROPERTY_PARAM_WORK_MODE, &wm, sizeof(wm));
		(void)vpu_send_prop(s->sid, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, &bca_dpb, sizeof(bca_dpb));
		(void)vpu_send_prop(s->sid, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, &bca_opb, sizeof(bca_opb));
		(void)vpu_send_prop(s->sid, HFI_PROPERTY_PARAM_BUFFER_SIZE_MINIMUM, &bsm_dpb, sizeof(bsm_dpb));
		(void)vpu_send_prop(s->sid, HFI_PROPERTY_PARAM_BUFFER_SIZE_MINIMUM, &bsm_opb, sizeof(bsm_opb));

		/* Firmware releases SCRATCH / SCRATCH_1 on port reconfig; re-register unconditionally */
		rc = vpu_realloc_if_needed(s, HFI_BUFFER_COMMON_INTERNAL_SCRATCH, &s->scratch, scr_sz, false);
		if (rc != 0) return rc;
		rc = vpu_set_buf_group(s, HFI_BUFFER_COMMON_INTERNAL_SCRATCH, scr_sz, 1U, &s->scratch);
		if (rc != 0) return rc;

		rc = vpu_realloc_if_needed(s, HFI_BUFFER_COMMON_INTERNAL_SCRATCH_1, &s->scratch1, scr1_sz, false);
		if (rc != 0) return rc;
		rc = vpu_set_buf_group(s, HFI_BUFFER_COMMON_INTERNAL_SCRATCH_1, scr1_sz, 1U, &s->scratch1);
		if (rc != 0) return rc;

		struct hfi_cmd_session_continue_packet cont;
		lmi_hfi_pkt_session_continue(&cont, s->sid);
		rc = vpu_send_cmd(&cont);
		if (rc != 0)
			return rc;
	} else {
		s->seq_chg_pending = 0;
		struct hfi_cmd_session_continue_packet cont;
		lmi_hfi_pkt_session_continue(&cont, s->sid);
		rc = vpu_send_cmd(&cont);
		if (rc != 0)
			return rc;
	}
	return vpu_queue_ftbs(s);
}

static int
vpu_sess_close_locked(struct vpu_session *s)
{
	if (!s || !s->active)
		return 0;
	s->closing = true;
	if (s->started) {
		struct hfi_cmd_session_stop_packet st;
		s->got_stop_done = false;
		lmi_hfi_pkt_session_stop(&st, s->sid);
		if (vpu_send_cmd(&st) == 0)
			(void)vpu_wait_flag(&s->got_stop_done, NULL, 500U);

		struct hfi_session_packet_header rel;
		s->got_rel_res_done = false;
		lmi_hfi_pkt_session_simple(&rel, HFI_CMD_SESSION_RELEASE_RESOURCES, s->sid);
		if (vpu_send_cmd(&rel) == 0)
			(void)vpu_wait_flag(&s->got_rel_res_done, NULL, 500U);
	}
	struct hfi_cmd_sys_session_end_packet se;
	s->got_end_done = false;
	lmi_hfi_pkt_session_end(&se, s->sid);
	if (vpu_send_cmd(&se) == 0)
		(void)vpu_wait_flag(&s->got_end_done, NULL, 500U);

	vpu_free_session_bufs(s);
	vpu_smmu_check_faults("sess_close");
	memset(s, 0, sizeof(*s));
	return 0;
}

static int
vpu_sess_open_locked(struct vpu_uapi_open *u, int owner_pid)
{
	if (u->codec != VPU_CODEC_H264 || u->width < 128U || u->height < 128U ||
	    u->width > 4096U || u->height > 4096U)
		return EINVAL;

	int rc = vpu_ensure_hw_ready();
	if (rc != 0)
		return rc;

	struct vpu_session *s = NULL;
	for (uint32_t i = 0; i < VPU_MAX_SESSIONS; i++) {
		if (!vpu.sessions[i].active) {
			s = &vpu.sessions[i];
			break;
		}
	}
	if (!s)
		return ENOSPC;

	memset(s, 0, sizeof(*s));
	s->active = true;
	if (++vpu.next_sid == 0)
		vpu.next_sid = 1U;
	s->sid = vpu.next_sid;
	s->owner_pid = owner_pid;
	s->codec = u->codec;
	s->width = u->width;
	s->height = u->height;
	s->flags = u->flags;
	s->y_stride = lmi_vpu_nv12_y_stride(u->width);
	s->y_scanlines = lmi_vpu_nv12_y_scanlines(u->height);
	s->uv_stride = lmi_vpu_nv12_uv_stride(u->width);
	s->uv_scanlines = lmi_vpu_nv12_uv_scanlines(u->height);

	struct hfi_cmd_sys_session_init_packet si;
	lmi_hfi_pkt_session_init(&si, s->sid, HFI_VIDEO_CODEC_H264);
	rc = vpu_send_cmd(&si);
	if (rc == 0) rc = vpu_wait_flag(&s->got_init_done, s, 1000U);
	if (rc != 0) goto fail;

	/* Configure split mode: OUTPUT = NV12_UBWC (DPB), OUTPUT2 = NV12 linear (OPB) */
	struct hfi_frame_size fs_in = { HFI_BUFFER_INPUT, u->width, u->height };
	struct hfi_frame_size fs_opb = { HFI_BUFFER_OUTPUT2, u->width, u->height };
	struct hfi_uncompressed_format_select fmt_dpb = { HFI_BUFFER_OUTPUT, HFI_COLOR_FORMAT_NV12_UBWC };
	struct hfi_uncompressed_format_select fmt_opb = { HFI_BUFFER_OUTPUT2, HFI_COLOR_FORMAT_NV12 };
	struct hfi_uncompressed_plane_actual_constraints_2 pconst_opb = {
		HFI_BUFFER_OUTPUT2, 2U,
		{
			{ 128U, 8192U, 32U, 512U },
			{ 128U, 8192U, 16U, 256U },
		},
	};
	struct hfi_multi_stream ms_opb = { HFI_BUFFER_OUTPUT2, 1U };
	struct hfi_multi_stream ms_dpb = { HFI_BUFFER_OUTPUT, 0U };
	uint32_t order = (u->flags & VPU_OPEN_DECODE_ORDER) ? HFI_OUTPUT_ORDER_DECODE : HFI_OUTPUT_ORDER_DISPLAY;
	struct hfi_video_work_mode work_mode = {
		((u->width * u->height) < (1280U * 720U)) ? HFI_WORKMODE_1 : HFI_WORKMODE_2
	};
	struct hfi_video_work_route work_route = { 4U };

	const struct {
		const char *tag;
		uint32_t    id;
		const void *data;
		uint32_t    sz;
	} props[] = {
		{ "fs_in",   HFI_PROPERTY_PARAM_FRAME_SIZE, &fs_in, (uint32_t)sizeof(fs_in) },
		{ "order",   HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER, &order, (uint32_t)sizeof(order) },
		{ "fmt_opb", HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT, &fmt_opb, (uint32_t)sizeof(fmt_opb) },
		{ "pconst",  HFI_PROPERTY_PARAM_UNCOMPRESSED_PLANE_ACTUAL_CONSTRAINTS_INFO, &pconst_opb, (uint32_t)sizeof(pconst_opb) },
		{ "fmt_dpb", HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT, &fmt_dpb, (uint32_t)sizeof(fmt_dpb) },
		{ "ms_opb",  HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM, &ms_opb, (uint32_t)sizeof(ms_opb) },
		{ "ms_dpb",  HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM, &ms_dpb, (uint32_t)sizeof(ms_dpb) },
		{ "fs_opb",  HFI_PROPERTY_PARAM_FRAME_SIZE, &fs_opb, (uint32_t)sizeof(fs_opb) },
		{ "wmode",   HFI_PROPERTY_PARAM_WORK_MODE, &work_mode, (uint32_t)sizeof(work_mode) },
		{ "wroute",  HFI_PROPERTY_PARAM_WORK_ROUTE, &work_route, (uint32_t)sizeof(work_route) },
	};
	for (uint32_t i = 0; i < (uint32_t)(sizeof(props) / sizeof(props[0])); i++) {
		rc = vpu_send_prop(s->sid, props[i].id, props[i].data, props[i].sz);
		if (rc != 0) {
			hakios_tl("vpu: sid=%u send_prop(%s) rc=%d\n", s->sid, props[i].tag, rc);
			goto fail;
		}
		IOSleep(10);
		vpu_drain_msgs();
		if (s->sess_err || vpu.sys_error) {
			hakios_tl("vpu: sid=%u prop(%s) hw_err=%#x\n", s->sid, props[i].tag, s->last_hw_error);
			rc = EIO;
			goto fail;
		}
	}

	s->in_buf_size = lmi_vpu_dec_input_size(u->width, u->height);
	s->in_count = VPU_MAX_IN_BUFS;
	s->out_buf_size = lmi_vpu_nv12_buf_size(u->width, u->height);
	s->opb_count = VPU_MAX_OPB_BUFS;
	s->dpb_buf_size = lmi_vpu_nv12_ubwc_buf_size(u->width, u->height);
	s->dpb_count = 8U;

	struct hfi_buffer_count_actual bca_in = { HFI_BUFFER_INPUT, s->in_count, s->in_count };
	struct hfi_buffer_count_actual bca_dpb = { HFI_BUFFER_OUTPUT, s->dpb_count, s->dpb_count };
	struct hfi_buffer_count_actual bca_opb = { HFI_BUFFER_OUTPUT2, s->opb_count, s->dpb_count };
	struct hfi_buffer_size_minimum bsm_dpb = { HFI_BUFFER_OUTPUT, s->dpb_buf_size };
	struct hfi_buffer_size_minimum bsm_opb = { HFI_BUFFER_OUTPUT2, s->out_buf_size };
	const struct {
		const char *tag;
		uint32_t    id;
		const void *data;
		uint32_t    sz;
	} bprops[] = {
		{ "bca_in",  HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, &bca_in, (uint32_t)sizeof(bca_in) },
		{ "bca_dpb", HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, &bca_dpb, (uint32_t)sizeof(bca_dpb) },
		{ "bca_opb", HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL, &bca_opb, (uint32_t)sizeof(bca_opb) },
		{ "bsm_dpb", HFI_PROPERTY_PARAM_BUFFER_SIZE_MINIMUM, &bsm_dpb, (uint32_t)sizeof(bsm_dpb) },
		{ "bsm_opb", HFI_PROPERTY_PARAM_BUFFER_SIZE_MINIMUM, &bsm_opb, (uint32_t)sizeof(bsm_opb) },
	};
	for (uint32_t i = 0; i < (uint32_t)(sizeof(bprops) / sizeof(bprops[0])); i++) {
		rc = vpu_send_prop(s->sid, bprops[i].id, bprops[i].data, bprops[i].sz);
		if (rc != 0) {
			hakios_tl("vpu: sid=%u send_prop(%s) rc=%d\n", s->sid, bprops[i].tag, rc);
			goto fail;
		}
		IOSleep(10);
		vpu_drain_msgs();
		if (s->sess_err || vpu.sys_error) {
			hakios_tl("vpu: sid=%u bprop(%s) hw_err=%#x\n", s->sid, bprops[i].tag, s->last_hw_error);
			rc = EIO;
			goto fail;
		}
	}

	/* Allocate and register internal + input + OPB + DPB buffers */
	uint32_t p1_sz = lmi_vpu_h264d_persist1_size();
	rc = vpu_realloc_if_needed(s, HFI_BUFFER_INTERNAL_PERSIST_1, &s->persist1, p1_sz, true);
	if (rc != 0) { hakios_tl("vpu: sid=%u p1 rc=%d\n", s->sid, rc); goto fail; }
	IOSleep(10); vpu_drain_msgs();
	if (s->sess_err || vpu.sys_error) { hakios_tl("vpu: sid=%u after p1 err\n", s->sid); rc = EIO; goto fail; }

	uint32_t scr_sz = lmi_vpu_h264d_scratch_size(u->width, u->height);
	rc = vpu_realloc_if_needed(s, HFI_BUFFER_COMMON_INTERNAL_SCRATCH, &s->scratch, scr_sz, true);
	if (rc != 0) { hakios_tl("vpu: sid=%u scr rc=%d\n", s->sid, rc); goto fail; }
	IOSleep(10); vpu_drain_msgs();
	if (s->sess_err || vpu.sys_error) { hakios_tl("vpu: sid=%u after scr err\n", s->sid); rc = EIO; goto fail; }

	uint32_t scr1_sz = lmi_vpu_h264d_scratch1_size(u->width, u->height, s->dpb_count);
	rc = vpu_realloc_if_needed(s, HFI_BUFFER_COMMON_INTERNAL_SCRATCH_1, &s->scratch1, scr1_sz, true);
	if (rc != 0) { hakios_tl("vpu: sid=%u scr1 rc=%d\n", s->sid, rc); goto fail; }
	IOSleep(10); vpu_drain_msgs();
	if (s->sess_err || vpu.sys_error) { hakios_tl("vpu: sid=%u after scr1 err (sz=%u iova=%#x)\n", s->sid, scr1_sz, s->scratch1.iova); rc = EIO; goto fail; }

	for (uint32_t i = 0; i < s->in_count; i++) {
		if ((rc = vpu_dma_alloc(&s->in_bufs[i], s->in_buf_size)) != 0) goto fail;
	}
	for (uint32_t i = 0; i < s->opb_count; i++) {
		if ((rc = vpu_dma_alloc(&s->opb_bufs[i], s->out_buf_size)) != 0) goto fail;
	}
	for (uint32_t i = 0; i < s->dpb_count; i++) {
		if ((rc = vpu_dma_alloc(&s->dpb_bufs[i], s->dpb_buf_size)) != 0) goto fail;
	}

	struct hfi_session_packet_header lr;
	s->got_load_res_done = false;
	lmi_hfi_pkt_session_simple(&lr, HFI_CMD_SESSION_LOAD_RESOURCES, s->sid);
	if ((rc = vpu_send_cmd(&lr)) != 0) goto fail;
	if ((rc = vpu_wait_flag(&s->got_load_res_done, s, 1000U)) != 0) {
		hakios_tl("vpu: sid=%u load_res rc=%d hw_err=%#x\n", s->sid, rc, s->last_hw_error);
		goto fail;
	}

	struct hfi_cmd_session_start_packet st;
	s->got_start_done = false;
	lmi_hfi_pkt_session_start(&st, s->sid);
	if ((rc = vpu_send_cmd(&st)) != 0) goto fail;
	if ((rc = vpu_wait_flag(&s->got_start_done, s, 1000U)) != 0) {
		hakios_tl("vpu: sid=%u start rc=%d hw_err=%#x\n", s->sid, rc, s->last_hw_error);
		goto fail;
	}
	s->started = true;

	if ((rc = vpu_queue_ftbs(s)) != 0) {
		hakios_tl("vpu: sid=%u ftb rc=%d\n", s->sid, rc);
		goto fail;
	}

	u->session_id = s->sid;
	u->y_stride = s->y_stride;
	u->y_scanlines = s->y_scanlines;
	u->uv_stride = s->uv_stride;
	u->uv_scanlines = s->uv_scanlines;
	u->out_buf_size = s->out_buf_size;
	u->out_buf_count = s->opb_count;
	return 0;

fail:
	(void)vpu_sess_close_locked(s);
	return rc;
}

static int
vpu_copy_plane_out(const uint8_t *src, uint32_t src_stride, uint32_t rows, uint32_t row_bytes,
    uint64_t dst_addr, uint32_t dst_stride, bool kernel_ptrs)
{
	if (!dst_addr || dst_stride < row_bytes || src_stride < row_bytes)
		return EINVAL;
	if (src_stride == row_bytes && dst_stride == row_bytes) {
		size_t total = (size_t)rows * row_bytes;
		if (kernel_ptrs) {
			memcpy((void *)(uintptr_t)dst_addr, src, total);
			return 0;
		}
		return copyout(src, (user_addr_t)dst_addr, total);
	}
	for (uint32_t r = 0; r < rows; r++) {
		const void *srow = src + (size_t)r * src_stride;
		if (kernel_ptrs) {
			memcpy((void *)(uintptr_t)(dst_addr + (uint64_t)r * dst_stride), srow, row_bytes);
		} else {
			int rc = copyout(srow, (user_addr_t)(dst_addr + (uint64_t)r * dst_stride), row_bytes);
			if (rc != 0)
				return rc;
		}
	}
	return 0;
}

static int
vpu_sess_decode_locked(struct vpu_uapi_decode *d, int owner_pid, bool kernel_ptrs)
{
	struct vpu_session *s = vpu_find_session(d->session_id);
	if (!s || (s->owner_pid != -1 && s->owner_pid != owner_pid))
		return EINVAL;
	if (!s->started || s->sess_err || vpu.sys_error)
		return EIO;

	d->out_flags = 0;
	d->hw_error = s->last_hw_error;
	d->frame_width = 0;
	d->frame_height = 0;
	d->y_stride_hw = s->y_stride;
	d->filled_len = 0;
	d->picture_type = 0;
	d->out_tag = 0;
	d->out_pts_us = 0;

	int rc = 0;
	uint32_t slot = 0;
	bool submitted_input = false;
	if (!(d->flags & VPU_DEC_FLAG_POLL)) {
		if (d->in_len > 0) {
			if (d->in_len > s->in_buf_size || !d->in_ptr)
				return (d->in_len > s->in_buf_size) ? EMSGSIZE : EINVAL;
			uint32_t waited = 0;
			for (;;) {
				vpu_drain_msgs();
				bool found = false;
				for (uint32_t k = 0; k < s->in_count; k++) {
					uint32_t idx = (s->in_cursor + k) % s->in_count;
					if (!s->in_hw_busy[idx]) {
						slot = idx;
						found = true;
						break;
					}
				}
				if (found)
					break;
				if (waited >= 2000U)
					return EBUSY;
				struct timespec ts = { 0, 1000000 };
				(void)msleep(&vpu.msg_wait_chan, &vpu_lock, PZERO, "hakios-vpu", &ts);
				waited += 1U;
			}
			s->in_cursor = (slot + 1U) % s->in_count;
			if (kernel_ptrs)
				memcpy((void *)s->in_bufs[slot].kva, (const void *)(uintptr_t)d->in_ptr, d->in_len);
			else if ((rc = copyin((user_addr_t)d->in_ptr, (void *)s->in_bufs[slot].kva, d->in_len)) != 0)
				return rc;
			dcache_clean_inv_range(s->in_bufs[slot].kva, round_page(d->in_len));
			s->in_hw_busy[slot] = true;
			uint32_t seq_tag = s->tag_seq++;
			s->tag_ring[seq_tag & 63U] = d->in_tag;

			uint32_t etb_flags = HFI_BUFFERFLAG_ENDOFFRAME;
			if (d->flags & VPU_DEC_FLAG_DRAIN)
				etb_flags |= HFI_BUFFERFLAG_EOS;
			struct hfi_cmd_session_empty_buffer_compressed_packet etb;
			lmi_hfi_pkt_session_etb(&etb, s->sid, d->pts_us, etb_flags, 0U,
			    s->in_bufs[slot].size, d->in_len, seq_tag, s->in_bufs[slot].iova);
			if ((rc = vpu_send_cmd(&etb)) != 0)
				return rc;
			submitted_input = true;
		} else if (d->flags & VPU_DEC_FLAG_DRAIN) {
			struct hfi_cmd_session_empty_buffer_compressed_packet etb;
			lmi_hfi_pkt_session_etb(&etb, s->sid, 0ULL, HFI_BUFFERFLAG_EOS, 0U, 0U, 0U, 0U, 0U);
			if ((rc = vpu_send_cmd(&etb)) != 0)
				return rc;
		}
	}

	uint32_t waited = 0;
	uint32_t ebd_grace_ms = 0;
	bool ebd_done = !submitted_input;
	uint32_t max_wait = (d->flags & VPU_DEC_FLAG_DRAIN) ? 2000U :
	    ((d->flags & VPU_DEC_FLAG_POLL) ? 1U : 1000U);

	for (;;) {
		vpu_drain_msgs();
		if (s->seq_chg_pending != 0) {
			if ((rc = vpu_handle_seq_changed(s)) != 0)
				return rc;
		} else {
			(void)vpu_queue_ftbs(s);
		}
		if (s->sess_err || vpu.sys_error) {
			d->hw_error = s->last_hw_error;
			return EIO;
		}
		if (submitted_input && !s->in_hw_busy[slot])
			ebd_done = true;

		if (s->fbd_count > 0 || s->eos_seen)
			break;
		/* If caller didn't request drain/poll, don't hang waiting if decoder buffers for B-frame reorder;
		 * in decode-order mode wait long enough for HW decode (~4-6ms) so callers get 1:1 sync output. */
		if (ebd_done && !(d->flags & (VPU_DEC_FLAG_DRAIN | VPU_DEC_FLAG_POLL))) {
			uint32_t grace_lim = (s->flags & VPU_OPEN_DECODE_ORDER) ? 25U : 2U;
			if (ebd_grace_ms >= grace_lim)
				break;
		}
		if (waited >= max_wait) {
			if (d->flags & VPU_DEC_FLAG_POLL)
				return 0;
			return ETIMEDOUT;
		}
		struct timespec ts = { 0, 1000000 };
		(void)msleep(&vpu.msg_wait_chan, &vpu_lock, PZERO, "hakios-vpu", &ts);
		waited += 1U;
		if (ebd_done)
			ebd_grace_ms += 1U;
	}

	if (s->fbd_count > 0) {
		struct vpu_fbd_entry ent = s->fbd_ring[s->fbd_head];
		s->fbd_head = (s->fbd_head + 1U) % VPU_MAX_FBD_QUEUE;
		s->fbd_count--;

		d->hw_error = ent.hw_err;
		d->out_tag = ent.tag;
		d->out_pts_us = ent.pts_us;
		d->frame_width = ent.frame_w;
		d->frame_height = ent.frame_h;
		d->filled_len = ent.filled_len;
		d->picture_type = ent.pic_type;

		if (ent.filled_len > 0 && d->out_y_ptr && d->out_uv_ptr) {
			uint32_t cp_w = (d->out_width && d->out_width < ent.frame_w) ? d->out_width : ent.frame_w;
			uint32_t cp_h = (d->out_height && d->out_height < ent.frame_h) ? d->out_height : ent.frame_h;
			const uint8_t *base = (const uint8_t *)s->opb_bufs[ent.opb_idx].kva;
			const uint8_t *uv_src = base + (size_t)s->y_stride * s->y_scanlines;

			rc = vpu_copy_plane_out(base, s->y_stride, cp_h, cp_w,
			    d->out_y_ptr, d->out_y_stride, kernel_ptrs);
			if (rc == 0) {
				rc = vpu_copy_plane_out(uv_src, s->uv_stride, (cp_h + 1U) >> 1,
				    cp_w & ~1U, d->out_uv_ptr, d->out_uv_stride, kernel_ptrs);
			}
			if (rc == 0) {
				d->out_flags |= VPU_DEC_OUT_FRAME;
				vpu.frames_decoded++;
			}
		}
		if ((ent.flags & HFI_BUFFERFLAG_DATACORRUPT) || ent.hw_err != 0)
			d->out_flags |= VPU_DEC_OUT_CORRUPT;
		if (ent.flags & HFI_BUFFERFLAG_EOS)
			d->out_flags |= VPU_DEC_OUT_EOS;
		if (s->fbd_count > 0)
			d->out_flags |= VPU_DEC_OUT_MORE;

		if (ent.opb_idx < VPU_MAX_OPB_BUFS)
			s->opb_in_fbd[ent.opb_idx] = false;
		(void)vpu_queue_ftbs(s);
	}
	if (s->eos_seen && s->fbd_count == 0)
		d->out_flags |= VPU_DEC_OUT_EOS;
	return rc;
}

static int
vpu_sess_flush_locked(uint32_t sid, int owner_pid)
{
	struct vpu_session *s = vpu_find_session(sid);
	if (!s || (s->owner_pid != -1 && s->owner_pid != owner_pid))
		return EINVAL;
	s->flushing = true;
	s->got_flush_done = false;
	struct hfi_cmd_session_flush_packet fl;
	lmi_hfi_pkt_session_flush(&fl, s->sid, HFI_FLUSH_ALL);
	int rc = vpu_send_cmd(&fl);
	if (rc == 0)
		rc = vpu_wait_flag(&s->got_flush_done, s, 1000U);
	s->flushing = false;
	s->fbd_head = s->fbd_tail = s->fbd_count = 0;
	memset(s->opb_in_fbd, 0, sizeof(s->opb_in_fbd));
	s->eos_seen = false;
	(void)vpu_queue_ftbs(s);
	return rc;
}

/* ============================================================================
 * Char Device /dev/hakios-vpu
 * ============================================================================ */

static int
vpu_dev_open(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused)
{
	return 0;
}

static int
vpu_dev_close(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p)
{
	if (!p)
		return 0;
	int pid = proc_pid(p);
	lck_mtx_lock(&vpu_lock);
	for (uint32_t i = 0; i < VPU_MAX_SESSIONS; i++) {
		if (vpu.sessions[i].active && vpu.sessions[i].owner_pid == pid)
			(void)vpu_sess_close_locked(&vpu.sessions[i]);
	}
	lck_mtx_unlock(&vpu_lock);
	return 0;
}

static int
vpu_dev_ioctl(dev_t dev __unused, u_long cmd, caddr_t data, int fflag __unused, struct proc *p)
{
	int pid = p ? proc_pid(p) : -1;
	int rc = 0;

	lck_mtx_lock(&vpu_lock);
	switch (cmd) {
	case VPU_IOC_GET_CAPS: {
		struct vpu_uapi_caps *c = (struct vpu_uapi_caps *)data;
		(void)vpu_ensure_hw_ready();
		memset(c, 0, sizeof(*c));
		c->magic = LMI_VPU_UAPI_MAGIC;
		c->version = LMI_VPU_UAPI_VERSION;
		c->codecs = VPU_CODEC_H264;
		c->flags = VPU_CAP_DEV_PRESENT |
		    (vpu.fw_loaded ? VPU_CAP_FW_READY : 0U) |
		    (vpu.hfi_up ? VPU_CAP_HFI_READY : 0U);
		c->max_width = 4096U;
		c->max_height = 4096U;
		c->irq_count = vpu.irq_count;
		c->smmu_faults = vpu.smmu_faults;
		c->frames_decoded = vpu.frames_decoded;
		break;
	}
	case VPU_IOC_OPEN_SESSION:
		rc = vpu_sess_open_locked((struct vpu_uapi_open *)data, pid);
		break;
	case VPU_IOC_DECODE:
		rc = vpu_sess_decode_locked((struct vpu_uapi_decode *)data, pid, false);
		break;
	case VPU_IOC_FLUSH: {
		struct vpu_uapi_flush *f = (struct vpu_uapi_flush *)data;
		rc = vpu_sess_flush_locked(f->session_id, pid);
		break;
	}
	case VPU_IOC_CLOSE_SESSION: {
		uint32_t sid = *(uint32_t *)data;
		struct vpu_session *s = vpu_find_session(sid);
		if (!s || (s->owner_pid != -1 && s->owner_pid != pid))
			rc = EINVAL;
		else
			rc = vpu_sess_close_locked(s);
		break;
	}
	default:
		rc = ENOTTY;
		break;
	}
	lck_mtx_unlock(&vpu_lock);
	return rc;
}

static const struct cdevsw vpu_cdevsw = {
	.d_open = vpu_dev_open,
	.d_close = vpu_dev_close,
	.d_read = eno_rdwrt,
	.d_write = eno_rdwrt,
	.d_ioctl = vpu_dev_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0
};

/* ============================================================================
 * Stage P4 Self-Test & Boot Bringup Thread
 * ============================================================================ */

static int
vpu_run_p4_selftest_locked(void)
{
	vm_offset_t work_va = 0;
	/* Layout inside work_va: bitstream[131072] | tmp[131072] | out_y[122880] | out_uv[65536] */
	size_t work_sz = round_page(131072U + 131072U + 122880U + 65536U);
	if (kmem_alloc(kernel_map, &work_va, work_sz,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS)
		return ENOMEM;

	uint8_t *bs = (uint8_t *)work_va;
	uint8_t *tmp = bs + 131072U;
	uint8_t *out_y = tmp + 131072U;
	uint8_t *out_uv = out_y + 122880U;

	struct vpu_uapi_open op;
	memset(&op, 0, sizeof(op));
	op.codec = VPU_CODEC_H264;
	op.width = VPU_TEST_W;
	op.height = VPU_TEST_H;

	int rc = vpu_sess_open_locked(&op, -1);
	if (rc != 0) {
		hakios_tl("vpu: P4 open failed rc=%d\n", rc);
		kmem_free(kernel_map, work_va, work_sz);
		return rc;
	}
	hakios_tl("vpu: P4 open sid=%u y_str=%u y_scl=%u out_sz=%u cnt=%u\n",
	    op.session_id, op.y_stride, op.y_scanlines, op.out_buf_size, op.out_buf_count);

	uint32_t decoded = 0;
	uint32_t mismatches = 0;
	for (uint32_t f = 0; f < 4U; f++) {
		struct vpu_uapi_decode dec;
		memset(&dec, 0, sizeof(dec));
		dec.session_id = op.session_id;
		dec.out_y_ptr = (uint64_t)(uintptr_t)out_y;
		dec.out_uv_ptr = (uint64_t)(uintptr_t)out_uv;
		dec.out_y_stride = op.y_stride;
		dec.out_uv_stride = op.uv_stride;

		if (f < 2U) {
			uint32_t len = vpu_gen_test_frame(bs, 131072U, tmp, 131072U, f, f * 3U, f == 0U ? 1U : 0U);
			dec.in_ptr = (uint64_t)(uintptr_t)bs;
			dec.in_len = len;
			dec.in_tag = 100U + f;
			dec.pts_us = (uint64_t)f * 33333ULL;
			if (f == 1U)
				dec.flags = VPU_DEC_FLAG_DRAIN;
		} else {
			dec.flags = VPU_DEC_FLAG_POLL;
		}

		rc = vpu_sess_decode_locked(&dec, -1, true);
		if (rc != 0) {
			hakios_tl("vpu: P4 step=%u decode err=%d hw_err=%#x\n", f, rc, dec.hw_error);
			break;
		}
		if (dec.out_flags & VPU_DEC_OUT_FRAME) {
			uint32_t mm = vpu_verify_nv12_frame(out_y, op.y_stride, out_uv, op.uv_stride, decoded * 3U);
			mismatches += mm;
			hakios_tl("vpu: P4 frame[%u] %ux%u y_str=%u filled=%u tag=%llu pts=%llu mm=%u\n",
			    decoded, dec.frame_width, dec.frame_height, dec.y_stride_hw,
			    dec.filled_len, dec.out_tag, dec.out_pts_us, mm);
			decoded++;
		}
		if ((dec.out_flags & VPU_DEC_OUT_EOS) && decoded >= 2U && !(dec.out_flags & VPU_DEC_OUT_MORE))
			break;
	}

	uint32_t close_sid = op.session_id;
	struct vpu_session *s = vpu_find_session(close_sid);
	if (s)
		(void)vpu_sess_close_locked(s);

	kmem_free(kernel_map, work_va, work_sz);

	if (decoded != 2U || mismatches != 0 || vpu.smmu_faults != 0) {
		hakios_tl("vpu: P4 FAIL decoded=%u mismatches=%u faults=%u\n",
		    decoded, mismatches, vpu.smmu_faults);
		return EIO;
	}
	hakios_tl("vpu: P4 PASS! decoded=%u mismatches=0 faults=0 irqs=%u\n",
	    decoded, vpu.irq_count);
	return 0;
}

static void
vpu_bringup_thread(void *arg __unused, wait_result_t wres __unused)
{
	uint32_t enable = 1, selftest = 1;
	if (PE_parse_boot_argn("vpu", &enable, sizeof(enable)) && enable == 0) {
		hakios_tl("vpu: disabled by vpu=0\n");
		(void)thread_terminate(current_thread());
		return;
	}
	(void)PE_parse_boot_argn("vpu_selftest", &selftest, sizeof(selftest));

	IOSleep(16000);
	hakios_tl("vpu: === Stage P4 hardware & decode bringup starting ===\n");

	lck_mtx_lock(&vpu_lock);
	int rc = vpu_ensure_hw_ready();
	if (rc == 0 && selftest != 0)
		rc = vpu_run_p4_selftest_locked();
	else if (rc != 0)
		hakios_tl("vpu: bringup failed rc=%d\n", rc);
	lck_mtx_unlock(&vpu_lock);

	hakios_tl("vpu: === Stage P4 done (rc=%d) ===\n", rc);
	(void)thread_terminate(current_thread());
}

void hakios_lmi_vpu_init(void);

void
hakios_lmi_vpu_init(void)
{
	int major = cdevsw_add(-1, &vpu_cdevsw);
	vpu.dev_made = (major >= 0 &&
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-vpu") != NULL);

	thread_t th = THREAD_NULL;
	(void)kernel_thread_start(vpu_bringup_thread, NULL, &th);
	if (th != THREAD_NULL)
		thread_deallocate(th);
}
