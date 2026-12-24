/*
 * The shims lmi-touch.c expects.
 *
 * tools/lmi-touch.c (from Fsasdddd/lmi-uefi-touch-gpu, the published lmi port)
 * is written against a small kernel-side API that the hackios-lmi build calls
 * io_map / io_map_memory / delay / log_line / log_hex / boot_arg /
 * current_thread / terminate / touch_post / user_regs / thread_info.
 *
 * This port's kernel has the same capabilities under XNU's own names, so this
 * file maps one onto the other and lmi-touch.c compiles here unchanged.
 *
 * Two of those names collide with XNU itself -- `delay` is the platform delay
 * routine and `current_thread` is a macro over current_thread(). Rather than
 * shadow them (which the compiler rejects, and rightly), the shims are renamed
 * and lmi-touch.c's externs are pointed at the new names by defining them
 * before its declarations are seen. That keeps every line of the driver as
 * published.
 */

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/proc.h>
#include <sys/systm.h>

typedef unsigned int  u32;
typedef unsigned long long u64;

extern vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags);
extern kern_return_t thread_terminate(thread_t thread);
extern void *get_user_regs(thread_t thread);
extern kern_return_t thread_info(thread_t thread, thread_flavor_t flavor,
    thread_info_t info, mach_msg_type_number_t *count);

/*
 * Registers: cached, not write-combined, because the driver does read-modify-
 * write on the GPIO configuration words.
 */
u64
lmi_shim_io_map(u64 phys, u64 size)
{
	return (u64)ml_io_map((vm_offset_t)phys, (vm_size_t)size);
}

/*
 * Memory the boot loader left, not a device register block: the RPMh command
 * database at 0x80860000.
 *
 * This used ml_io_map_wcomb, which allocates out of the io submap -- the same
 * 64 MB the device drivers share. The database is a 128 KB window of plain
 * memory, and taking it from that submap both competes with the drivers and is
 * the wrong kind of mapping for it. ml_io_map_unmappable allocates from
 * kernel_map instead (the `unmappable` flag), which is what a 128 KB memory
 * window wants.
 *
 * This matters for touch: supply() reads ldoc1's RPMh address out of this
 * database to vote the 1.8 V rail on. If the mapping fails, supply() answers 0,
 * lmi_touch=6 silently degrades to mode 5, and no touch event is ever posted.
 */
u64
lmi_shim_io_map_memory(u64 phys, u64 size)
{
	return (u64)ml_io_map_unmappable((vm_offset_t)phys, (vm_size_t)size, 0);
}

/*
 * lmi_shim_delay(us, max_us). The driver's pause_us(n) calls delay(n, 1000), so
 * the second argument is a ceiling in microseconds, not a scale.
 *
 * delay_for_interval(interval, scale_factor) takes a count and a unit: the port
 * uses delay_for_interval(1000, NSEC_PER_MSEC) for one second, and
 * delay_for_interval(1, NSEC_PER_MSEC) for a millisecond. Passing the ceiling
 * divided by 1000000 as the unit -- which is what this did -- handed it 0 for
 * every pause_us() call the driver makes, and a zero scale factor is not a
 * short wait: it leaves the interval unitless, and the touch bring-up's timing
 * (5 ms for reset, 200 ms for the chip to come up, 20 ms between polls) is gone.
 *
 * NSEC_PER_USEC is the unit that matches the argument.
 */
void
lmi_shim_delay(u32 us, u32 max_us)
{
	(void)max_us;

	if (us == 0) {
		return;
	}
	delay_for_interval(us, NSEC_PER_USEC);
}

/* Straight into the loader's log, so the lines survive a kernel that stops. */
void
lmi_shim_log_line(const char *s)
{
	extern void hakios_tl(const char *, ...) __printflike(1, 2);

	hakios_tl("%s", s);
}

void
lmi_shim_log_hex(u64 n)
{
	extern void hakios_tl(const char *, ...) __printflike(1, 2);

	hakios_tl("%llx\n", n);
}

int
lmi_shim_boot_arg(const char *name, void *value, int size)
{
	return PE_parse_boot_argn(name, value, size);
}

void *
lmi_shim_current_thread(void)
{
	return (void *)current_thread();
}

int
lmi_shim_terminate(void *thread)
{
	return (int)thread_terminate((thread_t)thread);
}

/* This is the whole point: a sample becomes an event the injector can read. */
void
lmi_shim_touch_post(u32 type, u32 finger, u32 x, u32 y)
{
	hakios_touch_post(type, finger, x, y);
}

/*
 * The saved EL0 state of a thread, for the diagnostic dump lmi-touch.c can make
 * (LMI_USTATE_*). Only used when the driver is asked to sample user stacks.
 */
void *
lmi_shim_user_regs(void *thread)
{
	return get_user_regs((thread_t)thread);
}

/*
 * thread_info(thread, flavor, info, &count) with flavour 3 = THREAD_BASIC_INFO:
 * ten 32-bit words of run state and CPU time. lmi-touch.c reads words 0..3 as
 * user/system seconds and microseconds, word 6 as the run state.
 */
int
lmi_shim_thread_info(void *thread, int flavor, int *info, u32 *count)
{
	thread_basic_info_data_t basic;
	mach_msg_type_number_t got = THREAD_BASIC_INFO_COUNT;

	if (flavor != 3 || info == NULL || count == NULL || *count < 10) {
		return 22;                      /* EINVAL */
	}
	if (thread_info((thread_t)thread, THREAD_BASIC_INFO,
	    (thread_info_t)&basic, &got) != KERN_SUCCESS) {
		return 5;                       /* EIO */
	}

	info[0] = (int)basic.user_time.seconds;
	info[1] = (int)basic.user_time.microseconds;
	info[2] = (int)basic.system_time.seconds;
	info[3] = (int)basic.system_time.microseconds;
	info[4] = (int)basic.cpu_usage;
	info[5] = (int)basic.policy;
	info[6] = (int)basic.run_state;
	info[7] = (int)basic.flags;
	info[8] = (int)basic.suspend_count;
	info[9] = (int)basic.sleep_time;
	*count = 10;
	return 0;
}

int
lmi_shim_screen_off(void)
{
	extern volatile bool hakios_screen_off;
	return hakios_screen_off ? 1 : 0;
}

/*
 * Native TLMM GPIO39 interrupt wakeup (miui_lmi.dts: pinctrl@f000000
 * interrupts = <0x00 0xd0 0x04> -> GIC SPI 208 -> INTID 240, level-high).
 */
#define LMI_TLMM_SUMMARY_INTID  (32u + 208u)
#define LMI_INTR_CFG_DISABLED   ((3u << 5) | (1u << 4)) /* TARGET=KPSS(3), RAW_STATUS_EN, LEVEL_LOW */
#define LMI_INTR_CFG_ENABLED    (LMI_INTR_CFG_DISABLED | 1u)

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge,
    void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void hakios_tl(const char *, ...) __printflike(1, 2);

static volatile u32 *lmi_irq_pin;
static int lmi_irq_event;
static volatile bool lmi_irq_live;
static bool lmi_irq_attached, lmi_irq_given_up, lmi_irq_fallback_logged;
static uint32_t lmi_irq_pending, lmi_irq_still, lmi_irq_hits;
static uint64_t lmi_irq_spurious;

static void
lmi_touch_isr(__unused void *context, uint32_t intid)
{
	volatile u32 *pin = lmi_irq_pin;

	if (!lmi_irq_live || pin == NULL) {
		gic_v3_spi_mask(intid);
		return;
	}
	if ((pin[3] & 1u) != 0 || (pin[1] & 1u) == 0) {
		pin[2] = LMI_INTR_CFG_DISABLED;
		pin[3] &= ~1u;
		__asm__ volatile("dsb sy" ::: "memory");
		lmi_irq_still = 0;
		os_atomic_inc(&lmi_irq_hits, relaxed);
		os_atomic_store(&lmi_irq_pending, 1u, release);
		thread_wakeup((event_t)&lmi_irq_event);
	} else {
		lmi_irq_spurious++;
		if (++lmi_irq_still >= 8) {
			lmi_irq_live = false;
			lmi_irq_given_up = true;
			gic_v3_spi_mask(intid);
			thread_wakeup((event_t)&lmi_irq_event);
		}
	}
}

int
lmi_shim_irq_init(volatile u32 *gpio39_pin)
{
	kern_return_t kr;

	if (gpio39_pin == NULL) {
		return 0;
	}
	lmi_irq_pin = gpio39_pin;
	if (lmi_irq_attached) {
		return lmi_irq_live ? 1 : 0;
	}
	gpio39_pin[2] = LMI_INTR_CFG_DISABLED;
	gpio39_pin[3] &= ~1u;
	__asm__ volatile("dsb sy" ::: "memory");
	lmi_irq_still = 0;
	lmi_irq_live = true;
	kr = gic_v3_spi_attach(LMI_TLMM_SUMMARY_INTID, false, lmi_touch_isr, NULL);
	if (kr != KERN_SUCCESS) {
		lmi_irq_live = false;
		lmi_irq_given_up = true;
		hakios_tl("lmi-touch: gic_v3_spi_attach(%u) failed (%d); polling fallback\n",
		    LMI_TLMM_SUMMARY_INTID, kr);
		return 0;
	}
	lmi_irq_attached = true;
	hakios_tl("lmi-touch: native GPIO39 IRQ attached (TLMM GIC INTID %u, level-low)\n",
	    LMI_TLMM_SUMMARY_INTID);
	return 1;
}

int
lmi_shim_irq_wait(u32 timeout_us)
{
	volatile u32 *pin = lmi_irq_pin;
	uint64_t deadline;
	wait_result_t res;

	if (!lmi_irq_live || pin == NULL) {
		if (lmi_irq_given_up && !lmi_irq_fallback_logged) {
			lmi_irq_fallback_logged = true;
			hakios_tl("lmi-touch: spurious TLMM IRQ (%llu), using timed fallback\n",
			    (unsigned long long)lmi_irq_spurious);
		}
		lmi_shim_delay(timeout_us, 1000);
		return 0;
	}
	if ((pin[1] & 1u) == 0) {
		return 1;
	}
	if (timeout_us == 0) {
		return 0;
	}
	clock_interval_to_deadline(timeout_us, NSEC_PER_USEC, &deadline);
	os_atomic_store(&lmi_irq_pending, 0u, relaxed);
	res = assert_wait_deadline((event_t)&lmi_irq_event, THREAD_UNINT, deadline);
	if (res != THREAD_WAITING) {
		return 0;
	}
	pin[3] &= ~1u;
	pin[2] = LMI_INTR_CFG_ENABLED;
	__asm__ volatile("dsb sy" ::: "memory");
	if (os_atomic_load(&lmi_irq_pending, acquire) != 0 || (pin[1] & 1u) == 0 || !lmi_irq_live) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		pin[2] = LMI_INTR_CFG_DISABLED;
		__asm__ volatile("dsb sy" ::: "memory");
		return 1;
	}
	res = thread_block(THREAD_CONTINUE_NULL);
	pin[2] = LMI_INTR_CFG_DISABLED;
	__asm__ volatile("dsb sy" ::: "memory");
	if (res == THREAD_AWAKENED && lmi_irq_live) {
		uint32_t hits = os_atomic_load(&lmi_irq_hits, relaxed);
		if (hits <= 5) {
			hakios_tl("lmi-touch: native IRQ wake #%u (timeout_us=%u)\n",
			    hits, timeout_us);
		}
		return 1;
	}
	return 0;
}


/* ---- (k30 se13gpi, base=sysapp192) SM8250 QUPv3 SE13 (0xa94000) + GPI1 (0xa00000) HW I2C ----
 * Uses the exact GSI_ONLY mode vendor lmi-kernel 4.19 uses on a94000.i2c:
 *   - qcom,gpi-dma@a00000 (size 0x70000, ee_offset 0x6000, gpii_mask 0x3f, SID 0x56)
 *   - i2c@a94000 (seid=5, proto=3, tx_chan=0, rx_chan=1)
 *   - NEVER touches SE13+0x2000..0x2008 (TZ-protected on SM8250 lmi; hung USB in prior test).
 */
extern uint64_t kvtophys(vm_offset_t va);
extern lck_mtx_t hakios_smmu_lock;

#define SE13_PHYS               0x00a94000UL
#define SE13_SIZE               0x4000UL
#define SE13_GCC_PHYS           0x00100000UL
#define SE13_GCC_SIZE           0x60000UL
#define SE13_GCC_VOTE           (se_gcc + 0x52008)
#define SE13_VOTE_CORE_2X       (1u << 18)
#define SE13_VOTE_CORE          (1u << 19)
#define SE13_VOTE_M_AHB         (1u << 20)
#define SE13_VOTE_S_AHB         (1u << 21)
#define SE13_VOTE_SE5           (1u << 27)
#define SE13_M_AHB_CBCR         (se_gcc + 0x18004)
#define SE13_S_AHB_CBCR         (se_gcc + 0x18008)
#define SE13_SE5_CBCR           (se_gcc + 0x185fc)
#define SE13_SE5_CMD            (se_gcc + 0x18600)
#define SE13_SE5_CFG            (se_gcc + 0x18604)
#define SE13_SE5_DFSR           (se_gcc + 0x18614)
#define SE13_SE5_PERF_CFG(l)    (se_gcc + 0x1861c + 4u * (l))
#define SE13_SE5_PERF_M(l)      (se_gcc + 0x1865c + 4u * (l))
#define SE13_SE5_PERF_N(l)      (se_gcc + 0x1869c + 4u * (l))

#define SE_IF_DISABLE_RO        (se_base + 0x064)
#define SE_FW_REVISION_RO       (se_base + 0x068)
#define SE_DMA_MODE_EN          (se_base + 0x258)
#define SE_M_IRQ_EN             (se_base + 0x614)
#define SE_M_IRQ_CLEAR          (se_base + 0x618)
#define SE_S_IRQ_CLEAR          (se_base + 0x648)
#define SE_DMA_TX_IRQ_CLR       (se_base + 0xc44)
#define SE_DMA_RX_IRQ_CLR       (se_base + 0xd44)
#define SE_GSI_EVENT_EN         (se_base + 0xe18)
#define SE_IRQ_EN               (se_base + 0xe1c)
#define SE_HW_PARAM_0           (se_base + 0xe24)

/* Apps SMMU (0x15000000) for GPI1 stream 0x56 */
#define GPI_SMMU_PHYS           0x15000000UL
#define GPI_SMMU_SCR0           0x000
#define GPI_SMMU_IDR0           0x020
#define GPI_SMMU_IDR1           0x024
#define GPI_SMMU_SGFSR          0x048
#define GPI_SMMU_SGFSYNR0       0x050
#define GPI_SMMU_SGFSYNR1       0x054
#define GPI_SMMU_SMR(n)         (0x800 + 4u * (n))
#define GPI_SMMU_S2CR(n)        (0xc00 + 4u * (n))
#define GPI_SMMU_S2CR_BYPASS    (1u << 16)
#define GPI_SMMU_CBAR(n)        (4u * (n))
#define GPI_SMMU_CBA2R(n)       (0x800 + 4u * (n))
#define GPI_SMMU_CBAR_S1        ((1u << 16) | (3u << 8) | (0xfu << 12))
#define GPI_SMMU_CB_SCTLR       0x00
#define GPI_SMMU_CB_FSR         0x58
#define GPI_SMMU_FSR_ALL        0x1feu
#define GPI1_STREAM             0x56u   /* qcom,gpi-dma@a00000 (TRE/ERE ring DMA) */
#define QUP1_STREAM             0x43u   /* qcom,qupv3_1_geni_se@ac0000 (SE13 buffer DMA!) */

/* qcom,gpi-dma@a00000 */
#define GPI1_PHYS               0x00a00000UL
#define GPI1_SIZE               0x70000UL
#define GPI1_EE_OFFSET          0x6000UL
#define GPI1_SPI_BASE           (32u + 0x117u)  /* GPII 0..5 -> SPI 0x117..0x11c -> INTID 311..316 */
#define GPI_SEID_SE13           5u
#define GPI_PROTO_I2C           3u
#define SE_FT3518_ADDR          0x38u

/* Offsets from msm_gpi_mmio.h (lmi-kernel 4.19) */
#define GPI_CH_CNTXT(n, k)      (0x20000u + 0x4000u * (n) + 0x80u * (k))
#define GPI_CH_QOS(n, k)        (0x2005cu + 0x4000u * (n) + 0x80u * (k))
#define GPI_CH_SCRATCH_0(n, k)  (0x20060u + 0x4000u * (n) + 0x80u * (k))
#define GPI_CH_SCRATCH_1(n, k)  (0x20064u + 0x4000u * (n) + 0x80u * (k))
#define GPI_CH_SCRATCH_2(n, k)  (0x20068u + 0x4000u * (n) + 0x80u * (k))
#define GPI_CH_SCRATCH_3(n, k)  (0x2006cu + 0x4000u * (n) + 0x80u * (k))
#define GPI_EV_CNTXT(n)         (0x21000u + 0x4000u * (n))
#define GPI_CH_DB(n, k)         (0x22000u + 0x4000u * (n) + 0x8u * (k))
#define GPI_EV_DB(n)            (0x22100u + 0x4000u * (n))
#define GPI_CH_CMD(n)           (0x23008u + 0x4000u * (n))
#define GPI_EV_CMD(n)           (0x23010u + 0x4000u * (n))
#define GPI_TYPE_IRQ(n)         (0x23080u + 0x4000u * (n))
#define GPI_TYPE_IRQ_MSK(n)     (0x23088u + 0x4000u * (n))
#define GPI_SRC_CH_IRQ(n)       (0x23090u + 0x4000u * (n))
#define GPI_SRC_EV_IRQ(n)       (0x23094u + 0x4000u * (n))
#define GPI_SRC_CH_IRQ_MSK(n)   (0x23098u + 0x4000u * (n))
#define GPI_SRC_EV_IRQ_MSK(n)   (0x2309cu + 0x4000u * (n))
#define GPI_SRC_CH_IRQ_CLR(n)   (0x230a0u + 0x4000u * (n))
#define GPI_SRC_EV_IRQ_CLR(n)   (0x230a4u + 0x4000u * (n))
#define GPI_SRC_IEOB_IRQ(n)     (0x230b0u + 0x4000u * (n))
#define GPI_SRC_IEOB_MSK(n)     (0x230b8u + 0x4000u * (n))
#define GPI_SRC_IEOB_CLR(n)     (0x230c0u + 0x4000u * (n))
#define GPI_GLOB_IRQ_STTS(n)    (0x23100u + 0x4000u * (n))
#define GPI_GLOB_IRQ_EN(n)      (0x23108u + 0x4000u * (n))
#define GPI_GLOB_IRQ_CLR(n)     (0x23110u + 0x4000u * (n))
#define GPI_GPII_IRQ_STTS(n)    (0x23118u + 0x4000u * (n))
#define GPI_GPII_IRQ_EN(n)      (0x23120u + 0x4000u * (n))
#define GPI_GPII_IRQ_CLR(n)     (0x23128u + 0x4000u * (n))
#define GPI_INTSET(n)           (0x23180u + 0x4000u * (n))
#define GPI_MSI_LSB(n)          (0x23188u + 0x4000u * (n))
#define GPI_MSI_MSB(n)          (0x2318cu + 0x4000u * (n))
#define GPI_ERROR_LOG(n)        (0x23200u + 0x4000u * (n))
#define GPI_ERROR_LOG_CLR(n)    (0x23210u + 0x4000u * (n))
#define GPI_SCRATCH_0(n)        (0x23400u + 0x4000u * (n))
#define GPI_SCRATCH_1(n)        (0x23404u + 0x4000u * (n))

#define GPI_CH_CMD_ALLOC        0u
#define GPI_CH_CMD_START        1u
#define GPI_CH_CMD_STOP         2u
#define GPI_CH_CMD_RESET        9u
#define GPI_CH_CMD_DEALLOC      10u
#define GPI_EV_CMD_ALLOC        0u
#define GPI_EV_CMD_RESET        9u
#define GPI_EV_CMD_DEALLOC      10u

#define GPI_TYPE_CH_CTRL        0x01u
#define GPI_TYPE_EV_CTRL        0x02u
#define GPI_TYPE_GLOB           0x04u
#define GPI_TYPE_IEOB           0x08u
#define GPI_TYPE_GENERAL        0x40u

#define GPI_TX_RING_ELEMS       64u
#define GPI_RX_RING_ELEMS       64u
#define GPI_EV_RING_ELEMS       256u
#define GPI_TRE_SIZE            16u
#define GPI_TX_RING_BYTES       (GPI_TX_RING_ELEMS * GPI_TRE_SIZE)   /* 1024 */
#define GPI_RX_RING_BYTES       (GPI_RX_RING_ELEMS * GPI_TRE_SIZE)   /* 1024 */
#define GPI_EV_RING_BYTES       (GPI_EV_RING_ELEMS * GPI_TRE_SIZE)   /* 4096 */
#define GPI_DMA_ALLOC_SIZE      16384UL

#define GPI_EV_XFER_COMPL       0x22u
#define GPI_EV_IMMED_DATA       0x30u
#define GPI_EV_QUP_NOTIF        0x31u
#define GPI_EV_STALE            0xffu
#define GPI_DM_I2C_CB_ERR       (((1u << 1) | (1u << 3) | (1u << 4)) << 5)
#define GPI_M_I2C_ERR_BITS      ((1u << 10) | (1u << 12) | (1u << 13))

struct gpi_tre {
	uint32_t d[4];
};

static vm_offset_t se_base;
static vm_offset_t se_gcc;
static vm_offset_t gpi_regs;
static vm_offset_t gpi_smmu;
static vm_offset_t gpi_smmu_second;
static uint32_t gpi_smmu_slots[2] = { ~0u, ~0u };
static uint32_t gpi_smmu_old_smr[2], gpi_smmu_old_s2cr[2];
static int gpi_smmu_n_mapped;

static vm_offset_t gpi_dma_va;
static uint64_t gpi_dma_pa;
static struct gpi_tre *gpi_tx_ring;
static struct gpi_tre *gpi_rx_ring;
static struct gpi_tre *gpi_ev_ring;
static uint64_t gpi_tx_ring_pa, gpi_rx_ring_pa, gpi_ev_ring_pa;
static unsigned char *gpi_tx_buf, *gpi_rx_buf;
static uint64_t gpi_tx_buf_pa, gpi_rx_buf_pa;
static uint32_t gpi_tx_wp, gpi_rx_wp, gpi_ev_rp, gpi_ev_wp;

static uint32_t gpii_id = ~0u;
static int gpi_cfg_sent;
static int se_hw_live;
static int se_irq_live;
static int se_irq_attached;
static uint32_t se_irq_event;
static uint32_t se_irq_hits;
static uint32_t se_irq_cmds;
static uint32_t se_tx_fails;
static uint32_t se_consec_err;
static uint32_t gpi_last_ev_type, gpi_last_ev_st, gpi_last_ev_code, gpi_last_err_log;
static int gpi_diag_log = 0;
static vm_offset_t gpi_smmu_cb_va;
static uint32_t se_saved_cfg[2];
static volatile u32 *se_gpio_sda, *se_gpio_scl;

static inline uint32_t se_rd(vm_offset_t a) { return *(volatile uint32_t *)a; }
static inline void se_wr(vm_offset_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

static inline uint32_t
gpi_rd(uint32_t offs)
{
	/* gpii->regs == gpi_dev->ee_base == gpi_regs - GPI1_EE_OFFSET (gpi.c:2855,2951) */
	return *(volatile uint32_t *)(gpi_regs + (offs - GPI1_EE_OFFSET));
}

static inline void
gpi_wr(uint32_t offs, uint32_t v)
{
	*(volatile uint32_t *)(gpi_regs + (offs - GPI1_EE_OFFSET)) = v;
}

static inline uint32_t
gpi_ee_rd(uint32_t offs)
{
	return *(volatile uint32_t *)(gpi_regs + (offs - GPI1_EE_OFFSET));
}

static inline void
gpi_ee_wr(uint32_t offs, uint32_t v)
{
	*(volatile uint32_t *)(gpi_regs + (offs - GPI1_EE_OFFSET)) = v;
}

static inline uint64_t
gpi_ticks(void)
{
	uint64_t v;
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
	return v;
}

static void
gpi_civac(const void *ptr, size_t len)
{
	vm_offset_t p = ((vm_offset_t)ptr) & ~63UL;
	vm_offset_t end = (((vm_offset_t)ptr) + len + 63UL) & ~63UL;
	for (; p < end; p += 64UL) {
		__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t
se_rcg_rate(uint32_t cfg, uint32_t m, uint32_t not_nm)
{
	static const uint32_t parent[8] = { 19200000, 600000000, 0, 0, 0, 0, 300000000, 0 };
	uint64_t hz = parent[(cfg >> 8) & 7];
	uint32_t div = cfg & 0x1fu, mode = (cfg >> 12) & 3u;
	if (div) hz = hz * 2u / (div + 1u);
	if (mode) {
		uint32_t n = (~not_nm & 0xffffu) + (m & 0xffffu);
		if (n) hz = hz * (m & 0xffffu) / n;
	}
	return (uint32_t)hz;
}

static int
gpi_smmu_bypass_sid(uint32_t sid)
{
	uint32_t idr0, idr1, scr0, page, pages, contexts, free_slot = ~0u;
	uint32_t old_smr = 0, old_s2cr = 0;
	uint8_t used[128];

	if (gpi_smmu_n_mapped >= 2) return 0;
	if (!gpi_smmu) gpi_smmu = ml_io_map(GPI_SMMU_PHYS, 0x1000);
	if (!gpi_smmu) return 0;

	memset(used, 0, sizeof(used));
	lck_mtx_lock(&hakios_smmu_lock);
	idr0 = se_rd(gpi_smmu + GPI_SMMU_IDR0);
	idr1 = se_rd(gpi_smmu + GPI_SMMU_IDR1);
	scr0 = se_rd(gpi_smmu + GPI_SMMU_SCR0);
	page = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	pages = 1u << (((idr1 >> 28) & 7u) + 1u);
	contexts = idr1 & 0xffu;
	if (2u * pages * page != 0x100000u || contexts > 128u || (scr0 & (1u << 3))) {
		lck_mtx_unlock(&hakios_smmu_lock);
		hakios_tl("lmi-touch: GPI1 SMMU unexpected layout idr1=%#x scr0=%#x\n", idr1, scr0);
		return 0;
	}
	for (uint32_t n = 0; n < (idr0 & 0xffu) && GPI_SMMU_SMR(n) < 0xc00u; n++) {
		uint32_t smr = se_rd(gpi_smmu + GPI_SMMU_SMR(n));
		uint32_t s2cr = se_rd(gpi_smmu + GPI_SMMU_S2CR(n));
		if (smr >> 31) {
			uint32_t mask = (smr >> 16) & 0x7fffu;
			if ((((smr & 0x7fffu) ^ sid) & ~mask) == 0u) {
				uint32_t ty = (s2cr >> 16) & 3u;
				lck_mtx_unlock(&hakios_smmu_lock);
				hakios_tl("lmi-touch: GPI1 SMMU sid=%#x already mapped at slot=%u smr=%#x s2cr=%#x (type=%u)\n",
				    sid, n, smr, s2cr, ty);
				return 1;
			}
			used[s2cr & 0x7fu] = 1u;
		} else if (free_slot == ~0u) {
			free_slot = n;
			old_smr = smr;
			old_s2cr = s2cr;
		}
	}
	if (free_slot == ~0u) {
		lck_mtx_unlock(&hakios_smmu_lock);
		hakios_tl("lmi-touch: GPI1 SMMU no free SMR slot\n");
		return 0;
	}
	/* Try direct S2CR bypass first */
	se_wr(gpi_smmu + GPI_SMMU_S2CR(free_slot), GPI_SMMU_S2CR_BYPASS);
	se_wr(gpi_smmu + GPI_SMMU_SMR(free_slot), (1u << 31) | sid);
	__asm__ volatile("dsb sy" ::: "memory");
	if (se_rd(gpi_smmu + GPI_SMMU_SMR(free_slot)) == ((1u << 31) | sid) &&
	    ((se_rd(gpi_smmu + GPI_SMMU_S2CR(free_slot)) >> 16) & 3u) == 1u) {
		int idx = gpi_smmu_n_mapped++;
		gpi_smmu_slots[idx] = free_slot;
		gpi_smmu_old_smr[idx] = old_smr;
		gpi_smmu_old_s2cr[idx] = old_s2cr;
		lck_mtx_unlock(&hakios_smmu_lock);
		hakios_tl("lmi-touch: GPI1 SMMU sid=%#x BYPASS slot=%u scr0=%#x\n", sid, free_slot, scr0);
		return 1;
	}
	/* Fallback: Stage-1 inactive context bank (SCTLR=0 -> bypass) */
	if (!gpi_smmu_second) gpi_smmu_second = ml_io_map(GPI_SMMU_PHYS + page, 0x1000);
	if (gpi_smmu_second) {
		for (uint32_t cb = 0; cb < contexts; cb++) {
			if (used[cb]) continue;
			vm_offset_t cb_va = ml_io_map(GPI_SMMU_PHYS + (uint64_t)(pages + cb) * page, 0x1000);
			if (!cb_va) continue;
			if (!(se_rd(cb_va + GPI_SMMU_CB_SCTLR) & 1u) && !(se_rd(cb_va + GPI_SMMU_CB_FSR) & GPI_SMMU_FSR_ALL)) {
				se_wr(cb_va + GPI_SMMU_CB_SCTLR, 0u);
				se_wr(gpi_smmu_second + GPI_SMMU_CBA2R(cb), 1u);
				se_wr(gpi_smmu_second + GPI_SMMU_CBAR(cb), GPI_SMMU_CBAR_S1);
				se_wr(gpi_smmu + GPI_SMMU_S2CR(free_slot), cb);
				se_wr(gpi_smmu + GPI_SMMU_SMR(free_slot), (1u << 31) | sid);
				__asm__ volatile("dsb sy" ::: "memory");
				if (se_rd(gpi_smmu + GPI_SMMU_SMR(free_slot)) == ((1u << 31) | sid) &&
				    (se_rd(gpi_smmu + GPI_SMMU_S2CR(free_slot)) & 0x300ffu) == cb) {
					int idx = gpi_smmu_n_mapped++;
					gpi_smmu_slots[idx] = free_slot;
					gpi_smmu_old_smr[idx] = old_smr;
					gpi_smmu_old_s2cr[idx] = old_s2cr;
					gpi_smmu_cb_va = cb_va;
					lck_mtx_unlock(&hakios_smmu_lock);
					hakios_tl("lmi-touch: GPI1 SMMU sid=%#x S1-bypass cb=%u slot=%u scr0=%#x\n",
					    sid, cb, free_slot, scr0);
					return 1;
				}
			}
		}
	}
	se_wr(gpi_smmu + GPI_SMMU_SMR(free_slot), old_smr);
	se_wr(gpi_smmu + GPI_SMMU_S2CR(free_slot), old_s2cr);
	lck_mtx_unlock(&hakios_smmu_lock);
	hakios_tl("lmi-touch: GPI1 SMMU bypass failed sid=%#x\n", sid);
	return 0;
}

static void
gpi_smmu_unmap(void)
{
	if (!gpi_smmu || gpi_smmu_n_mapped <= 0) return;
	lck_mtx_lock(&hakios_smmu_lock);
	while (gpi_smmu_n_mapped > 0) {
		int idx = --gpi_smmu_n_mapped;
		if (gpi_smmu_slots[idx] != ~0u) {
			se_wr(gpi_smmu + GPI_SMMU_SMR(gpi_smmu_slots[idx]), gpi_smmu_old_smr[idx]);
			se_wr(gpi_smmu + GPI_SMMU_S2CR(gpi_smmu_slots[idx]), gpi_smmu_old_s2cr[idx]);
			gpi_smmu_slots[idx] = ~0u;
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	lck_mtx_unlock(&hakios_smmu_lock);
}

static void
gpi_isr(void *arg, uint32_t intid)
{
	uint32_t t;
	(void)arg; (void)intid;
	if (!gpi_regs || gpii_id == ~0u) return;
	t = gpi_rd(GPI_TYPE_IRQ(gpii_id));
	if (!t) return;
	/* Mask level-triggered GPII IRQ until thread drains ev_ring (prevents IRQ storm) */
	gpi_wr(GPI_TYPE_IRQ_MSK(gpii_id), 0u);
	__asm__ volatile("dsb sy" ::: "memory");
	os_atomic_inc(&se_irq_hits, relaxed);
	thread_wakeup((event_t)&se_irq_event);
}

static int
gpi_wait_state(int is_ev, uint32_t chid, uint32_t want_state, uint32_t timeout_us)
{
	uint64_t end_t;
	clock_interval_to_deadline(timeout_us, NSEC_PER_USEC, &end_t);
	for (;;) {
		uint32_t t = gpi_rd(GPI_TYPE_IRQ(gpii_id));
		if (t & GPI_TYPE_EV_CTRL) {
			uint32_t st = gpi_rd(GPI_SRC_EV_IRQ(gpii_id));
			if (st) gpi_wr(GPI_SRC_EV_IRQ_CLR(gpii_id), st);
		}
		if (t & GPI_TYPE_CH_CTRL) {
			uint32_t st = gpi_rd(GPI_SRC_CH_IRQ(gpii_id));
			if (st) gpi_wr(GPI_SRC_CH_IRQ_CLR(gpii_id), st);
		}
		if (t & GPI_TYPE_GLOB) {
			uint32_t gl = gpi_rd(GPI_GLOB_IRQ_STTS(gpii_id));
			gpi_last_err_log = gpi_rd(GPI_ERROR_LOG(gpii_id));
			if (gl) gpi_wr(GPI_GLOB_IRQ_CLR(gpii_id), gl);
			if (gpi_last_err_log) gpi_wr(GPI_ERROR_LOG_CLR(gpii_id), ~0u);
		}
		uint32_t cfg = is_ev ? gpi_ee_rd(GPI_EV_CNTXT(gpii_id)) : gpi_ee_rd(GPI_CH_CNTXT(gpii_id, chid));
		uint32_t st = (cfg >> 20) & 0xfu;
		if (st == want_state) return 1;
		if (mach_absolute_time() >= end_t) {
			hakios_tl("lmi-touch: GPI1 wait timeout is_ev=%d ch=%u want=%u got=%u type=%#x err=%#x\n",
			    is_ev, chid, want_state, st, t, gpi_last_err_log);
			return 0;
		}
		lmi_shim_delay(50, 1000);
	}
}

static void
gpi_push_tx_tre(const struct gpi_tre *t)
{
	gpi_tx_ring[gpi_tx_wp] = *t;
	gpi_tx_wp = (gpi_tx_wp + 1u) % GPI_TX_RING_ELEMS;
}

static void
gpi_push_rx_tre(const struct gpi_tre *t)
{
	gpi_rx_ring[gpi_rx_wp] = *t;
	gpi_rx_wp = (gpi_rx_wp + 1u) % GPI_RX_RING_ELEMS;
}

static int
gpi_wait_ev(int is_rx, uint32_t rx_len, uint32_t timeout_us)
{
	uint64_t end_t;
	int first_sleep = 1;
	int got_done = 0, err = 0;

	clock_interval_to_deadline(timeout_us, NSEC_PER_USEC, &end_t);
	for (;;) {
		uint32_t t = gpi_rd(GPI_TYPE_IRQ(gpii_id));
		if (t & GPI_TYPE_GLOB) {
			uint32_t gl = gpi_rd(GPI_GLOB_IRQ_STTS(gpii_id));
			gpi_last_err_log = gpi_rd(GPI_ERROR_LOG(gpii_id));
			if (gl) gpi_wr(GPI_GLOB_IRQ_CLR(gpii_id), gl);
			if (gpi_last_err_log) gpi_wr(GPI_ERROR_LOG_CLR(gpii_id), ~0u);
			err = 1;
		}
		uint32_t hw_rp_lo = gpi_ee_rd(GPI_EV_CNTXT(gpii_id) + 0x10u);
		uint32_t hw_idx = ((uint32_t)(hw_rp_lo - (uint32_t)gpi_ev_ring_pa) / GPI_TRE_SIZE) % GPI_EV_RING_ELEMS;
		while (gpi_ev_rp != hw_idx) {
			struct gpi_tre ev;
			gpi_civac(&gpi_ev_ring[gpi_ev_rp], sizeof(ev));
			ev = gpi_ev_ring[gpi_ev_rp];
			uint32_t ev_type = (ev.d[3] >> 16) & 0xffu;
			uint32_t ev_chid = (ev.d[3] >> 24) & 0xffu;
			uint32_t ev_st = ev.d[3] & 0xffffu;
			uint32_t ev_code = (ev.d[2] >> 24) & 0xffu;
			uint32_t ev_len = ev.d[2] & 0xffffffu;
			gpi_last_ev_type = ev_type;
			gpi_last_ev_st = ev_st;
			gpi_last_ev_code = ev_code;
			if (gpi_diag_log) {
				hakios_tl("lmi-touch: GPI1 EV[%u] is_rx=%d ch=%u type=%#x code=%#x st=%#x len=%u ptr=%08x%08x\n",
				    gpi_ev_rp, is_rx, ev_chid, ev_type, ev_code, ev_st, ev_len, ev.d[1], ev.d[0]);
			}
			if (ev_type == GPI_EV_XFER_COMPL) {
				if ((ev_st & GPI_DM_I2C_CB_ERR) || ev_code == 0x10u) err = 1;
				if (!is_rx || ev_chid == 1u || err) got_done = 1;
			} else if (ev_type == GPI_EV_QUP_NOTIF) {
				if (ev.d[0] & GPI_M_I2C_ERR_BITS) err = 1;
				got_done = 1;
			}
			gpi_ev_rp = (gpi_ev_rp + 1u) % GPI_EV_RING_ELEMS;
			gpi_ev_wp = (gpi_ev_wp + 1u) % GPI_EV_RING_ELEMS;
		}
		if (t & GPI_TYPE_IEOB) {
			gpi_wr(GPI_SRC_IEOB_CLR(gpii_id), 1u);
		}
		if (got_done || err) {
			gpi_ee_wr(GPI_EV_DB(gpii_id), (uint32_t)(gpi_ev_ring_pa + (uint64_t)gpi_ev_wp * GPI_TRE_SIZE));
			__asm__ volatile("dsb sy" ::: "memory");
			if (err) {
				se_consec_err++;
				return 0;
			}
			se_consec_err = 0;
			if (se_irq_live) {
				se_irq_cmds++;
				if (se_irq_cmds >= 6u && os_atomic_load(&se_irq_hits, relaxed) == 0u) {
					se_irq_live = 0;
					hakios_tl("lmi-touch: GPI1 GIC %u not firing; switching to timed poll\n",
					    GPI1_SPI_BASE + gpii_id);
				}
			}
			return 1;
		}
		if (mach_absolute_time() >= end_t) {
			se_consec_err++;
			return 0;
		}
		if (se_irq_live) {
			uint64_t wake;
			clock_interval_to_deadline(1500, NSEC_PER_USEC, &wake);
			if (wake > end_t) wake = end_t;
			if (assert_wait_deadline((event_t)&se_irq_event, THREAD_UNINT, wake) == THREAD_WAITING) {
				gpi_wr(GPI_TYPE_IRQ_MSK(gpii_id), 0x4fu);
				__asm__ volatile("dsb sy" ::: "memory");
				if (gpi_rd(GPI_TYPE_IRQ(gpii_id)) != 0u) {
					gpi_wr(GPI_TYPE_IRQ_MSK(gpii_id), 0u);
					__asm__ volatile("dsb sy" ::: "memory");
					clear_wait(current_thread(), THREAD_AWAKENED);
				} else {
					thread_block(THREAD_CONTINUE_NULL);
					gpi_wr(GPI_TYPE_IRQ_MSK(gpii_id), 0u);
					__asm__ volatile("dsb sy" ::: "memory");
				}
			}
		} else {
			if (is_rx && first_sleep && rx_len >= 48u) {
				first_sleep = 0;
				lmi_shim_delay(1200, 2000);
			} else if (is_rx && rx_len >= 16u) {
				lmi_shim_delay(80, 1000);
			} else {
				lmi_shim_delay(20, 1000);
			}
		}
	}
}

static int
gpi_i2c_xfer_msg(int is_rx, int stretch, const unsigned char *tx, unsigned char *rx, uint32_t len)
{
	struct gpi_tre t;
	uint32_t op = is_rx ? 2u : 1u;
	uint32_t flags = stretch ? (1u << 2) : 0u;

	if (len == 0 || len > 256u) return 0;
	if (!gpi_cfg_sent) {
		/* Exact vendor lmi-kernel 400 kHz entry: div=2, t_high=5, t_low=12, t_cycle=24, pack=3 */
		t.d[0] = (3u << 24) | (24u << 16) | (5u << 8) | 12u;
		t.d[1] = 0u;
		t.d[2] = 2u;
		t.d[3] = (0x2u << 20) | (0x2u << 16) | 1u; /* CONFIG0, CH=1 */
		gpi_push_tx_tre(&t);
		gpi_cfg_sent = 1;
	}
	if (is_rx) {
		memset(gpi_rx_buf, 0, (len + 63u) & ~63u);
		gpi_civac(gpi_rx_buf, len);
		/* RX DMA_W_BUFFER TRE on CH1 (ieot=1) */
		t.d[0] = (uint32_t)(gpi_rx_buf_pa & 0xffffffffULL);
		t.d[1] = (uint32_t)(gpi_rx_buf_pa >> 32);
		t.d[2] = len & 0xffffffu;
		t.d[3] = (0x1u << 20) | (0x0u << 16) | (1u << 9);
		gpi_push_rx_tre(&t);
		gpi_civac(gpi_rx_ring, GPI_RX_RING_BYTES);
		gpi_ee_wr(GPI_CH_DB(gpii_id, 1u), (uint32_t)(gpi_rx_ring_pa + (uint64_t)gpi_rx_wp * GPI_TRE_SIZE));

		/* GO TRE on CH0 (link_rx=1) */
		t.d[0] = (flags << 24) | (SE_FT3518_ADDR << 8) | op;
		t.d[1] = 0u;
		t.d[2] = len;
		t.d[3] = (0x2u << 20) | (0x0u << 16) | (1u << 11);
		gpi_push_tx_tre(&t);
		gpi_civac(gpi_tx_ring, GPI_TX_RING_BYTES);
		gpi_ee_wr(GPI_CH_DB(gpii_id, 0u), (uint32_t)(gpi_tx_ring_pa + (uint64_t)gpi_tx_wp * GPI_TRE_SIZE));
	} else {
		memcpy(gpi_tx_buf, tx, len);
		gpi_civac(gpi_tx_buf, len);
		/* GO TRE on CH0 (CH=1) */
		t.d[0] = (flags << 24) | (SE_FT3518_ADDR << 8) | op;
		t.d[1] = 0u;
		t.d[2] = 0u;
		t.d[3] = (0x2u << 20) | (0x0u << 16) | 1u;
		gpi_push_tx_tre(&t);
		/* TX DMA_W_BUFFER TRE on CH0 (ieot=1) */
		t.d[0] = (uint32_t)(gpi_tx_buf_pa & 0xffffffffULL);
		t.d[1] = (uint32_t)(gpi_tx_buf_pa >> 32);
		t.d[2] = len & 0xffffffu;
		t.d[3] = (0x1u << 20) | (0x0u << 16) | (1u << 9);
		gpi_push_tx_tre(&t);
		gpi_civac(gpi_tx_ring, GPI_TX_RING_BYTES);
		gpi_ee_wr(GPI_CH_DB(gpii_id, 0u), (uint32_t)(gpi_tx_ring_pa + (uint64_t)gpi_tx_wp * GPI_TRE_SIZE));
	}
	__asm__ volatile("dsb sy" ::: "memory");
	if (!gpi_wait_ev(is_rx, len, 10000u)) {
		return 0;
	}
	if (is_rx && rx) {
		gpi_civac(gpi_rx_buf, len);
		memcpy(rx, gpi_rx_buf, len);
	}
	return 1;
}

static void
gpi_dump_se_dbg(const char *tag)
{
	hakios_tl("lmi-touch: SE13DBG[%s] fdr=%#x oc=%#x cgc=%#x st=%#x mclk=%#x csel=%#x dma=%#x pack=%#x txL=%#x rxL=%#x scl=%#x\n",
	    tag, se_rd(se_base + 0x020u), se_rd(se_base + 0x024u), se_rd(se_base + 0x028u),
	    se_rd(se_base + 0x040u), se_rd(se_base + 0x048u), se_rd(se_base + 0x07cu),
	    se_rd(se_base + 0x258u), se_rd(se_base + 0x260u), se_rd(se_base + 0x26cu),
	    se_rd(se_base + 0x270u), se_rd(se_base + 0x278u));
	hakios_tl("lmi-touch: SE13DBG[%s] cmd=%#x mi=%#x mien=%#x merr=%#x fwerr=%#x ios=%#x txd=%#x rxd=%#x gsi=%#x ie=%#x dcfg=%#x\n",
	    tag, se_rd(se_base + 0x600u), se_rd(se_base + 0x610u), se_rd(se_base + 0x614u),
	    se_rd(se_base + 0x624u), se_rd(se_base + 0x628u), se_rd(se_base + 0x908u),
	    se_rd(se_base + 0xc40u), se_rd(se_base + 0xd40u), se_rd(se_base + 0xe18u),
	    se_rd(se_base + 0xe1cu), se_rd(se_base + 0xe30u));
	hakios_tl("lmi-touch: GPIDBG[%s] ty=%#x gl=%#x gi=%#x err=%#x ev_st=%#x c0_st=%#x c1_st=%#x c0_rp=%#x c0_wp=%#x\n",
	    tag, gpi_rd(GPI_TYPE_IRQ(gpii_id)), gpi_rd(GPI_GLOB_IRQ_STTS(gpii_id)),
	    gpi_rd(GPI_GPII_IRQ_STTS(gpii_id)), gpi_rd(GPI_ERROR_LOG(gpii_id)),
	    gpi_ee_rd(GPI_EV_CNTXT(gpii_id)), gpi_ee_rd(GPI_CH_CNTXT(gpii_id, 0u)),
	    gpi_ee_rd(GPI_CH_CNTXT(gpii_id, 1u)), gpi_ee_rd(GPI_CH_CNTXT(gpii_id, 0u) + 0x10u),
	    gpi_ee_rd(GPI_CH_CNTXT(gpii_id, 0u) + 0x18u));
}

static void
gpi_teardown(void)
{
	if (gpi_regs && gpii_id != ~0u) {
		for (uint32_t ch = 0u; ch < 2u; ch++) {
			gpi_ee_wr(GPI_CH_CMD(gpii_id), (GPI_CH_CMD_STOP << 24) | ch);
			lmi_shim_delay(500, 1000);
			gpi_ee_wr(GPI_CH_CMD(gpii_id), (GPI_CH_CMD_RESET << 24) | ch);
			lmi_shim_delay(500, 1000);
			gpi_ee_wr(GPI_CH_CMD(gpii_id), (GPI_CH_CMD_DEALLOC << 24) | ch);
			lmi_shim_delay(500, 1000);
		}
		gpi_ee_wr(GPI_EV_CMD(gpii_id), (GPI_EV_CMD_RESET << 24) | 0u);
		lmi_shim_delay(500, 1000);
		gpi_ee_wr(GPI_EV_CMD(gpii_id), (GPI_EV_CMD_DEALLOC << 24) | 0u);
		lmi_shim_delay(500, 1000);
	}
	gpi_smmu_unmap();
}

static void
se_restore_pins(void)
{
	if (se_gpio_sda && se_gpio_scl) {
		se_gpio_sda[0] = se_saved_cfg[0];
		se_gpio_scl[0] = se_saved_cfg[1];
		__asm__ volatile("dsb sy" ::: "memory");
	}
}

static void
gpi_maybe_fallback(void)
{
	if (se_hw_live && se_consec_err >= 20u) {
		hakios_tl("lmi-touch: GPI1 %u consec errs (ev=%#x st=%#x code=%#x err=%#x); reverting to bit-bang\n",
		    se_consec_err, gpi_last_ev_type, gpi_last_ev_st, gpi_last_ev_code, gpi_last_err_log);
		se_hw_live = 0;
		se_irq_live = 0;
		se_restore_pins();
	}
}

int
lmi_shim_i2c_read_reg(unsigned char reg, unsigned char *data, int count)
{
	if (!se_hw_live || count <= 0 || data == NULL) return -1;
	if (!gpi_i2c_xfer_msg(0, 1, &reg, NULL, 1u)) {
		se_tx_fails++;
		gpi_maybe_fallback();
		return 0;
	}
	if (!gpi_i2c_xfer_msg(1, 0, NULL, data, (uint32_t)count)) {
		se_tx_fails++;
		gpi_maybe_fallback();
		return 0;
	}
	return 1;
}

int
lmi_shim_i2c_write_reg(unsigned char reg, const unsigned char *data, int count)
{
	unsigned char buf[68];
	if (!se_hw_live || count < 0 || count > 64) return -1;
	buf[0] = reg;
	if (count > 0 && data != NULL) memcpy(buf + 1, data, (size_t)count);
	if (!gpi_i2c_xfer_msg(0, 0, buf, NULL, (uint32_t)(count + 1))) {
		se_tx_fails++;
		gpi_maybe_fallback();
		return 0;
	}
	return 1;
}

int
lmi_shim_i2c_init(volatile u32 *sda_pin, volatile u32 *scl_pin)
{
	uint32_t fw, proto, ro, hw0, dma_en, gsi_ev, dfsr, src_hz = 0;
	int enable = 1;
	unsigned char id1 = 0, id2 = 0, pkt[63];

	if (se_hw_live) return 1;
	if (!sda_pin || !scl_pin) return 0;
	(void)lmi_shim_boot_arg("se13_gpi", &enable, sizeof(enable));
	if (enable == 0) {
		hakios_tl("lmi-touch: SE13 GPI disabled by se13_gpi=0\n");
		return 0;
	}
	se_gpio_sda = sda_pin;
	se_gpio_scl = scl_pin;
	se_saved_cfg[0] = sda_pin[0];
	se_saved_cfg[1] = scl_pin[0];

	if (!se_gcc) se_gcc = ml_io_map(SE13_GCC_PHYS, SE13_GCC_SIZE);
	if (!se_base) se_base = ml_io_map(SE13_PHYS, SE13_SIZE);
	if (!gpi_regs) gpi_regs = ml_io_map(GPI1_PHYS, GPI1_SIZE);
	if (!se_gcc || !se_base || !gpi_regs) {
		hakios_tl("lmi-touch: SE13/GPI1 io_map failed; bit-bang fallback\n");
		return 0;
	}
	/* 1. Enable QUP1 wrapper + SE13 clocks (19.2 MHz) */
	se_wr(SE13_GCC_VOTE, se_rd(SE13_GCC_VOTE) | SE13_VOTE_CORE_2X | SE13_VOTE_CORE | SE13_VOTE_M_AHB | SE13_VOTE_S_AHB);
	dfsr = se_rd(SE13_SE5_DFSR) & 1u;
	if (dfsr) {
		for (uint32_t l = 0; l < 8u; l++) {
			uint32_t hz = se_rcg_rate(se_rd(SE13_SE5_PERF_CFG(l)), se_rd(SE13_SE5_PERF_M(l)), se_rd(SE13_SE5_PERF_N(l)));
			if (hz == 19200000u) { src_hz = hz; break; }
			if (hz >= 4000000u && (src_hz == 0 || hz < src_hz)) src_hz = hz;
		}
	}
	if (src_hz == 0) {
		se_wr(SE13_SE5_CFG, (se_rd(SE13_SE5_CFG) & ~0x371fu) | 1u);
		se_wr(SE13_SE5_CMD, se_rd(SE13_SE5_CMD) | 1u);
		for (int i = 0; i < 500 && (se_rd(SE13_SE5_CMD) & 1u); i++) lmi_shim_delay(10, 1000);
		src_hz = 19200000u;
	}
	se_wr(SE13_GCC_VOTE, se_rd(SE13_GCC_VOTE) | SE13_VOTE_SE5);
	for (int i = 0; i < 1000; i++) {
		if (!((se_rd(SE13_M_AHB_CBCR) | se_rd(SE13_S_AHB_CBCR) | se_rd(SE13_SE5_CBCR)) & (1u << 31))) break;
		lmi_shim_delay(10, 1000);
	}

	/* Read ONLY safe SE13 registers (NEVER 0x2000..0x2008!) */
	fw = se_rd(SE_FW_REVISION_RO);
	proto = (fw >> 8) & 0xffu;
	ro = se_rd(SE_IF_DISABLE_RO);
	hw0 = se_rd(SE_HW_PARAM_0);
	dma_en = se_rd(SE_DMA_MODE_EN);
	gsi_ev = se_rd(SE_GSI_EVENT_EN);
	hakios_tl("lmi-touch: SE13 fw=%#x proto=%u if_dis=%#x dma_en=%#x gsi_ev=%#x src=%u\n",
	    fw, proto, ro, dma_en, gsi_ev, src_hz);
	if (proto != GPI_PROTO_I2C) {
		hakios_tl("lmi-touch: SE13 proto != 3; bit-bang fallback\n");
		return 0;
	}

	/* 2. Bypass Apps SMMU for BOTH GPI1 (SID 0x56: TRE/ERE ring) AND QUP1 (SID 0x43: SE13 buffer DMA!) */
	if (!gpi_smmu_bypass_sid(GPI1_STREAM) || !gpi_smmu_bypass_sid(QUP1_STREAM)) {
		gpi_smmu_unmap();
		return 0;
	}

	/* 3. Find a free GPII in 0..5 (qcom,gpii-mask=0x3f) */
	gpii_id = ~0u;
	for (int n = 5; n >= 0; n--) {
		uint32_t ev_st = (gpi_ee_rd(GPI_EV_CNTXT((uint32_t)n)) >> 20) & 0xfu;
		uint32_t c0_st = (gpi_ee_rd(GPI_CH_CNTXT((uint32_t)n, 0u)) >> 20) & 0xfu;
		uint32_t c1_st = (gpi_ee_rd(GPI_CH_CNTXT((uint32_t)n, 1u)) >> 20) & 0xfu;
		if (ev_st == 0u && c0_st == 0u && c1_st == 0u && gpii_id == ~0u) {
			gpii_id = (uint32_t)n;
		}
	}
	if (gpii_id == ~0u) {
		hakios_tl("lmi-touch: GPI1 no free GPII in 0..5; bit-bang fallback\n");
		gpi_smmu_unmap();
		return 0;
	}

	/* 4. Allocate 16KB contiguous DMA memory (4KB aligned -> rings are power-of-2 aligned) */
	if (!gpi_dma_va) {
		kern_return_t kr = kmem_alloc_contig(kernel_map, &gpi_dma_va, GPI_DMA_ALLOC_SIZE,
		    PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
		if (kr != KERN_SUCCESS || !gpi_dma_va) {
			hakios_tl("lmi-touch: GPI1 kmem_alloc_contig failed kr=%d; bit-bang fallback\n", kr);
			gpi_smmu_unmap();
			return 0;
		}
	}
	memset((void *)gpi_dma_va, 0, GPI_DMA_ALLOC_SIZE);
	gpi_dma_pa = kvtophys(gpi_dma_va);
	gpi_tx_ring = (struct gpi_tre *)(gpi_dma_va + 0x0000UL);
	gpi_rx_ring = (struct gpi_tre *)(gpi_dma_va + 0x0400UL);
	gpi_ev_ring = (struct gpi_tre *)(gpi_dma_va + 0x1000UL);
	gpi_tx_buf  = (unsigned char *)(gpi_dma_va + 0x2000UL);
	gpi_rx_buf  = (unsigned char *)(gpi_dma_va + 0x2100UL);
	gpi_tx_ring_pa = gpi_dma_pa + 0x0000ULL;
	gpi_rx_ring_pa = gpi_dma_pa + 0x0400ULL;
	gpi_ev_ring_pa = gpi_dma_pa + 0x1000ULL;
	gpi_tx_buf_pa  = gpi_dma_pa + 0x2000ULL;
	gpi_rx_buf_pa  = gpi_dma_pa + 0x2100ULL;
	gpi_civac((const void *)gpi_dma_va, GPI_DMA_ALLOC_SIZE);

	/* 5. Put SE13 into GSI mode (skip if already dma_en=1 && gsi_ev=0xf) */
	if (dma_en != 1u || (gsi_ev & 0xfu) != 0xfu) {
		se_wr(SE_GSI_EVENT_EN, 0u);
		se_wr(SE_M_IRQ_CLEAR, 0xffffffffu);
		se_wr(SE_S_IRQ_CLEAR, 0xffffffffu);
		se_wr(SE_DMA_TX_IRQ_CLR, 0xffffffffu);
		se_wr(SE_DMA_RX_IRQ_CLR, 0xffffffffu);
		se_wr(SE_IRQ_EN, 0u);
		se_wr(SE_M_IRQ_EN, se_rd(SE_M_IRQ_EN) & ~((1u << 0) | (1u << 26) | (1u << 27) | (1u << 30)));
		se_wr(SE_DMA_MODE_EN, 1u);
		se_wr(SE_GSI_EVENT_EN, se_rd(SE_GSI_EVENT_EN) | 0xfu);
		__asm__ volatile("dsb sy" ::: "memory");
	}

	/* 6. Configure GPII IRQs, allocate EV ring + CH0(TX) + CH1(RX) + start */
	gpi_wr(GPI_TYPE_IRQ_MSK(gpii_id), 0x4fu);
	gpi_wr(GPI_SRC_IEOB_MSK(gpii_id), 1u);
	gpi_wr(GPI_SRC_CH_IRQ_MSK(gpii_id), 3u);
	gpi_wr(GPI_SRC_EV_IRQ_MSK(gpii_id), 1u);
	gpi_wr(GPI_GLOB_IRQ_EN(gpii_id), 1u);
	gpi_wr(GPI_GPII_IRQ_EN(gpii_id), 0xfu);
	gpi_wr(GPI_MSI_LSB(gpii_id), 0u);
	gpi_wr(GPI_MSI_MSB(gpii_id), 0u);
	gpi_wr(GPI_SCRATCH_0(gpii_id), 0u);
	gpi_wr(GPI_SCRATCH_1(gpii_id), 0u);
	gpi_wr(GPI_INTSET(gpii_id), 1u);
	gpi_wr(GPI_ERROR_LOG(gpii_id), 0u);
	__asm__ volatile("dsb sy" ::: "memory");

	/* Allocate EV0 */
	gpi_ee_wr(GPI_EV_CMD(gpii_id), (GPI_EV_CMD_ALLOC << 24) | 0u);
	if (!gpi_wait_state(1, 0u, 1u, 100000u)) goto fail;
	gpi_ee_wr(GPI_EV_CNTXT(gpii_id) + 0x00u, (GPI_TRE_SIZE << 24) | (1u << 16) | 2u); /* IRQ, GPI_EV */
	gpi_ee_wr(GPI_EV_CNTXT(gpii_id) + 0x04u, GPI_EV_RING_BYTES);
	gpi_ee_wr(GPI_EV_CNTXT(gpii_id) + 0x08u, (uint32_t)(gpi_ev_ring_pa & 0xffffffffULL));
	gpi_ee_wr(GPI_EV_CNTXT(gpii_id) + 0x0cu, (uint32_t)(gpi_ev_ring_pa >> 32));
	gpi_ee_wr(GPI_EV_DB(gpii_id) + 0x04u, (uint32_t)(gpi_ev_ring_pa >> 32));
	gpi_ee_wr(GPI_EV_CNTXT(gpii_id) + 0x20u, 0u);
	gpi_ee_wr(GPI_EV_CNTXT(gpii_id) + 0x28u, 0u);
	gpi_ee_wr(GPI_EV_CNTXT(gpii_id) + 0x2cu, 0u);
	gpi_ee_wr(GPI_EV_CNTXT(gpii_id) + 0x30u, 0u);
	gpi_ee_wr(GPI_EV_CNTXT(gpii_id) + 0x34u, 0u);
	gpi_ev_rp = 0u;
	gpi_ev_wp = GPI_EV_RING_ELEMS - 1u;
	__asm__ volatile("dsb sy" ::: "memory");
	gpi_ee_wr(GPI_EV_DB(gpii_id), (uint32_t)(gpi_ev_ring_pa + (uint64_t)gpi_ev_wp * GPI_TRE_SIZE));

	/* Allocate + program CH0 (TX=OUT=1) and CH1 (RX=IN=0) */
	for (uint32_t ch = 0u; ch < 2u; ch++) {
		uint32_t dir = (ch == 0u) ? 1u : 0u;
		uint32_t pair = (ch == 0u) ? 1u : 0u;
		uint32_t rlen = (ch == 0u) ? GPI_TX_RING_BYTES : GPI_RX_RING_BYTES;
		uint64_t rpa = (ch == 0u) ? gpi_tx_ring_pa : gpi_rx_ring_pa;
		gpi_ee_wr(GPI_CH_CMD(gpii_id), (GPI_CH_CMD_ALLOC << 24) | ch);
		if (!gpi_wait_state(0, ch, 1u, 100000u)) goto fail;
		gpi_ee_wr(GPI_CH_CNTXT(gpii_id, ch) + 0x00u, (GPI_TRE_SIZE << 24) | (0u << 14) | (dir << 3) | 2u);
		gpi_ee_wr(GPI_CH_CNTXT(gpii_id, ch) + 0x04u, rlen);
		gpi_ee_wr(GPI_CH_CNTXT(gpii_id, ch) + 0x08u, (uint32_t)(rpa & 0xffffffffULL));
		gpi_ee_wr(GPI_CH_CNTXT(gpii_id, ch) + 0x0cu, (uint32_t)(rpa >> 32));
		gpi_ee_wr(GPI_CH_DB(gpii_id, ch) + 0x04u, (uint32_t)(rpa >> 32));
		gpi_wr(GPI_CH_SCRATCH_0(gpii_id, ch), (pair << 16) | (GPI_PROTO_I2C << 4) | GPI_SEID_SE13);
		gpi_wr(GPI_CH_SCRATCH_1(gpii_id, ch), 0u);
		gpi_wr(GPI_CH_SCRATCH_2(gpii_id, ch), 0u);
		gpi_wr(GPI_CH_SCRATCH_3(gpii_id, ch), 0u);
		gpi_wr(GPI_CH_QOS(gpii_id, ch), 1u);
	}
	__asm__ volatile("dsb sy" ::: "memory");
	for (uint32_t ch = 0u; ch < 2u; ch++) {
		gpi_ee_wr(GPI_CH_CMD(gpii_id), (GPI_CH_CMD_START << 24) | ch);
		if (!gpi_wait_state(0, ch, 2u, 100000u)) goto fail;
	}
	gpi_tx_wp = gpi_rx_wp = 0u;
	gpi_cfg_sent = 0;

	/* 7. Switch GPIO36/37 to func 1 (qup13), bias-disable (DT), 2mA */
	{
		uint32_t c0 = (se_saved_cfg[0] & ~((15u << 2) | (1u << 9) | 3u)) | (1u << 2);
		uint32_t c1 = (se_saved_cfg[1] & ~((15u << 2) | (1u << 9) | 3u)) | (1u << 2);
		sda_pin[0] = c0;
		scl_pin[0] = c1;
		__asm__ volatile("dsb sy" ::: "memory");
	}
	lmi_shim_delay(200, 1000);
	se_irq_live = 0;
	se_consec_err = 0;
	se_hw_live = 1;
	gpi_diag_log = 0;

	/* 8. Probe chip ID 0xA3/0x9F = 0x5452 + one 63B read */
	int ok1 = lmi_shim_i2c_read_reg(0xa3, &id1, 1);
	int ok2 = ok1 ? lmi_shim_i2c_read_reg(0x9f, &id2, 1) : 0;
	if (!ok1 || !ok2 || id1 != 0x54 || id2 != 0x52) {
		hakios_tl("lmi-touch: GPI1 probe FAILED ok=%d/%d id=%02x%02x ev=%#x st=%#x code=%#x err=%#x; reverting\n",
		    ok1, ok2, id1, id2, gpi_last_ev_type, gpi_last_ev_st, gpi_last_ev_code, gpi_last_err_log);
		goto fail_pins;
	}
	uint64_t t0 = mach_absolute_time(), dt_ns = 0;
	int ok63 = lmi_shim_i2c_read_reg(0x00, pkt, 63);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dt_ns);
	uint64_t dt_us = dt_ns / 1000ULL;
	if (!ok63) {
		hakios_tl("lmi-touch: GPI1 63B probe FAILED ev=%#x st=%#x code=%#x err=%#x; reverting\n",
		    gpi_last_ev_type, gpi_last_ev_st, gpi_last_ev_code, gpi_last_err_log);
		goto fail_pins;
	}

	/* 9. Mask GPII IRQ until thread blocks, attach GIC SPI (1 IRQ per transfer) */
	gpi_wr(GPI_TYPE_IRQ_MSK(gpii_id), 0u);
	__asm__ volatile("dsb sy" ::: "memory");
	if (!se_irq_attached && gic_v3_spi_attach(GPI1_SPI_BASE + gpii_id, false, gpi_isr, NULL) == KERN_SUCCESS) {
		se_irq_attached = 1;
	}
	se_irq_cmds = 0;
	se_irq_live = se_irq_attached;
	hakios_tl("lmi-touch: SE13 GPI1 HW I2C ACTIVE! gpii=%u id=%02x%02x 63B_us=%llu irq=%d(INTID=%u) h=%02x%02x%02x\n",
	    gpii_id, id1, id2, (unsigned long long)dt_us, se_irq_live, GPI1_SPI_BASE + gpii_id, pkt[0], pkt[1], pkt[2]);
	return 1;

fail_pins:
	se_hw_live = 0;
	se_restore_pins();
fail:
	se_wr(se_base + 0x604u, 2u); /* abort any stuck SE13 cmd */
	lmi_shim_delay(500, 1000);
	gpi_teardown();
	hakios_tl("lmi-touch: GPI1 init failed (cleaned up); keeping bit-bang\n");
	return 0;
}

