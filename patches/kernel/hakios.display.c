/*
 * Where the panel's scan is, on the POCO X5 Pro (redwood): for iokit/Kernel/MiniIOMobileFramebuffer.cpp, which
 * puts every frame into the memory the panel is sent from and, without this, can only guess when the panel
 * reads it -- which is why the picture tore and why frames came at a pace of their own, beside the panel's.
 *
 * The panel is a DSI video panel, sent the framebuffer over and over by the display controller's timing engine
 * at the rate of its timing registers, which nobody touches after the firmware: 2432 lines a frame of which
 * 2400 are shown, 119.93 frames a second (seen: hakios.adreno.c, display_probe). The interface the panel hangs
 * on (INTF 1, dt: mdss_dsi0's mdp_intf_base) counts the frames and, within a frame, the line being sent; this
 * reads those two counters. To read them at all two bus clocks have to run, which the firmware leaves off: the
 * one of the display's clock controller (in GCC) and, in that controller, the one of the display block's
 * registers. They are turned on here, as Linux keeps them on and as display_probe did on this phone; that is all
 * that is ever written. The timing itself is only read.
 *
 * Boot-arg fb_scan=1 (on the phone; QEMU has no such block): on. Then the framebuffer driver
 *   - starts copying a frame into the panel's memory only where the scan lets the copy land whole in one
 *     refresh (hakios_display_window(): see MiniIOMobileFramebuffer.cpp, show), so that no refresh shows
 *     part of one frame and part of the next -- no tearing;
 *   - runs at the panel's own rate (120 Hz) and tells CoreAnimation that rate, and its refresh notifications
 *     come when the panel's frames begin, not on a clock of their own that drifts against them.
 *
 * Registers: Linux drivers/gpu/drm/msm/disp/dpu1/dpu_hw_intf.c (INTF), drivers/clk/qcom/dispcc-sc7280.c.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include <sys/hakios.display.h>
#include <sys/hakios.board.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
/* Preserve early clock/timing diagnostics in quiet boots and live loader logs. */
extern void hakios_tl(const char *, ...) __printflike(1, 2);
#define printf hakios_tl

#define GCC_PHYS                hakios_board_addr("gcc", 0x00100000UL)
#define GCC_DISP_AHB_CBCR       (umi ? 0x0b00c : 0x27004)
#define DISPCC_PHYS             hakios_board_addr("dispcc", 0x0af00000UL)    /* dt: clock-controller@af00000 */
#define DISPCC_MDSS_CORE_GDSCR  (umi ? 0x3000 : 0x1004)
#define DISPCC_MDSS_AHB_CBCR    (umi ? 0x2080 : 0x1050)
#define INTF1_PHYS              hakios_board_addr("intf", umi ? 0x0ae6b800UL : 0x0ae36000UL)
#define DSI0_PHYS               hakios_board_addr("dsi0", 0x0ae94000UL)
#define DSI_CTRL                0x0004
#define DSI_STATUS              0x0008
#define DSI_COMMAND_MODE_DMA_CTRL 0x003c
#define DSI_DMA_CMD_LENGTH      0x004c
#define DSI_TRIG_CTRL           0x0084
#define DSI_CMD_MODE_DMA_SW_TRIGGER 0x0090
#define DSI_INT_CTRL            0x0110
#define DSI_TEST_PATTERN_GEN_CTRL 0x015c
#define DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL 0x017c
#define DSI_TPG_DMA_FIFO_RESET  0x01ec
#define DSI_CTRL_ENABLE         (1u << 0)
#define DSI_CTRL_CMD_MODE_EN    (1u << 2)
#define DSI_STATUS_CMD_BUSY     ((1u << 1) | (1u << 2))
#define DSI_INT_CMD_DMA_DONE    (1u << 0)
#define DSI_INT_CMD_DMA_DONE_MASK (1u << 24)
#define UMI_BL_MIN_LEVEL        16u
#define UMI_BL_MAX_LEVEL        2047u
#define UMI_BL_DEFAULT_PERMILLE 600
#define CBCR_ENABLE             (1u << 0)
#define CBCR_OFF                (1u << 31)
#define GDSC_POWER_ON           (1u << 31)

#define INTF_TIMING_ENGINE_EN   0x000
#define INTF_HSYNC_CTL          0x008           /* clocks a line << 16 | of which the pulse */
#define INTF_VSYNC_PERIOD       0x00c           /* clocks a frame */
#define INTF_DISPLAY_V_START    0x01c
#define INTF_DISPLAY_V_END      0x024
#define INTF_FRAME_COUNT        0x0ac
#define INTF_LINE_COUNT         0x0b0

static vm_offset_t intf, gcc_map, dispcc_map, dsi0;
static struct hakios_display_scan scan;
static bool umi;
static bool command_mode;
static uint32_t te_initial, te_idle_start;

int hakios_display_command_mode(void) { return scan.ok && command_mode; }


static inline uint32_t
rd(vm_offset_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline void
wr(vm_offset_t base, uint32_t offset, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + offset) = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

/*
 * Whether the display block's registers can be read right now: its power switch on and the two bus clocks
 * running. On these SoCs a read of a block whose clock is off does not fail, it hangs the bus -- the whole
 * phone, the loader's core with it. The clock controllers themselves always answer (GCC; dispcc once GCC's
 * clock for it runs, which is checked first), so this is asked before every read of the scan's counters,
 * and once the answer is no, the scan is given up for good: frames go back to the driver's own clock.
 */
static int
regs_alive(void)
{
	uint32_t v = rd(gcc_map, GCC_DISP_AHB_CBCR & 0xfffu);
	if (v == UINT32_MAX || !(v & CBCR_ENABLE) || (v & CBCR_OFF)) return 0;
	v = rd(dispcc_map, DISPCC_MDSS_CORE_GDSCR);
	if (v == UINT32_MAX || !(v & GDSC_POWER_ON)) return 0;
	v = rd(dispcc_map, DISPCC_MDSS_AHB_CBCR);
	return v != UINT32_MAX && (v & CBCR_ENABLE) && !(v & CBCR_OFF);
}

/* one bus clock on (and left on); 1 if it runs */
static int
clock_on(vm_offset_t base, uint32_t cbcr, const char *name)
{
	uint32_t v = rd(base, cbcr);
	if (v == UINT32_MAX) return 0;

	if (!(v & CBCR_ENABLE) || (v & CBCR_OFF)) {
		wr(base, cbcr, v | CBCR_ENABLE);
		delay_for_interval(10, NSEC_PER_MSEC);
		v = rd(base, cbcr);
	}
	if (!(v & CBCR_ENABLE) || (v & CBCR_OFF)) {
		printf("display: the %s clock does not take (%#x): no scan to go by\n", name, v);
		return 0;
	}
	return 1;
}

uint32_t
hakios_display_line(uint32_t *frame)
{
	uint32_t f, line;

	if (intf == 0) {
		return 0;
	}
	if (!regs_alive()) {
		printf("display: the display block's clock or power went off: the scan is no longer read\n");
		intf = 0;
		scan.ok = 0;
		return 0;
	}
	if (command_mode) {
		uint32_t raw = rd(intf, 0x298) & 0xffff;
		if (frame != NULL) *frame = 0;
		line = raw >= te_initial ? raw - te_initial : 0;
		return line < scan.lines ? line : scan.lines - 1;
	}
	/* the two counters together: a frame that begins between the two reads is read again */
	for (unsigned retry = 0; retry < 8; retry++) {
		f = rd(intf, INTF_FRAME_COUNT);
		line = rd(intf, INTF_LINE_COUNT);
		if (rd(intf, INTF_FRAME_COUNT) == f) {
			if (frame != NULL) *frame = f;
			return line;
		}
	}
	/* A broken counter must not trap the presenter in an unbounded retry. */
	intf = 0;
	scan.ok = 0;
	if (frame != NULL) {
		*frame = f;
	}
	return line;
}

const struct hakios_display_scan *
hakios_display_scan(void)
{
	return scan.ok ? &scan : NULL;
}

/* The command-mode write pointer is the display DMA's progress through the
 * framebuffer. Copy only after it finishes, with room before the next TE.
 * Rendering/scaling must already be complete in a separate staging buffer.
 */
int
hakios_display_wait_copy(uint64_t copy_ns, uint64_t limit_ns)
{
	uint64_t start = mach_absolute_time(), elapsed;
	if (!hakios_display_command_mode()) return 0;
	uint64_t dma_active_ns = (uint64_t)te_idle_start * scan.line_ns;
	uint64_t budget = copy_ns + copy_ns / 5 + 200000;
	if (dma_active_ns > 4000000 && copy_ns < dma_active_ns / 2) {
		/* Top-to-bottom copy outruns MDP DMA (~14 ms) easily as long as we
		 * start at least 350 us before TE while DMA is already idle. */
		/* (2026-12-15 21:50, K30 tearing experiment) ... but the probe showed the 350 us
		 * admission is used to its last line (admit_max 2358 = 353 us before TE) and the
		 * copy takes 2-3.6 ms, so the copy always crosses TE and depends on the catch-up
		 * argument with almost no margin against a scheduling delay.  Ask for 750 us
		 * instead: the latest admission falls to line ~2300 (755 us), and a frame that
		 * cannot make it waits one refresh.  Single variable: this number only. */
		budget = 750000;
	}
	for (;;) {
		uint32_t before = hakios_display_line(NULL);
		if (!scan.ok) return 0;
		uint32_t written = rd(intf, 0x2b0) & 0xffff;
		uint32_t phase = hakios_display_line(NULL);
		if (!scan.ok) return 0;
		uint64_t used = (uint64_t)phase * scan.line_ns;
		/* A completed DMA stays idle until the next TE. Restricting admission
		 * to the first 128 lines of that idle interval made a frame arriving
		 * slightly later wait an entire refresh, even with ample copy time.
		 * Use the measured copy budget instead. Read phase around the DMA
		 * status so a TE wrap cannot pair an old completion with a new frame.
		 */
		if (phase >= before && phase >= te_idle_start && written >= scan.shown &&
		    used < scan.frame_ns && budget < scan.frame_ns - used) return 1;
		absolutetime_to_nanoseconds(mach_absolute_time() - start, &elapsed);
		if (elapsed >= limit_ns) return 0;
		/* A 50 us poll spins in XNU. Sleep through the known active interval
		 * instead of occupying a rendering core for several milliseconds.
		 * Recheck the registers after waking; only the final 200 us is polled.
		 */
		uint64_t ahead = 0, nap = 50000;
		if (phase < te_idle_start) {
			ahead = (uint64_t)(te_idle_start - phase) * scan.line_ns;
		} else if (used >= scan.frame_ns || budget >= scan.frame_ns - used) {
			ahead = (used < scan.frame_ns ? scan.frame_ns - used : 0) +
			    (uint64_t)te_idle_start * scan.line_ns;
		}
		if (ahead > 400000) nap = ahead - 200000;
		if (nap > limit_ns - elapsed) nap = limit_ns - elapsed;
		delay_for_interval((uint32_t)((nap + 999) / 1000), NSEC_PER_USEC);
	}
}

static uint32_t
umi_permille_to_level(int permille)
{
	if (permille <= 0) {
		return UMI_BL_MIN_LEVEL;
	}
	if (permille >= 1000) {
		return UMI_BL_MAX_LEVEL;
	}
	return UMI_BL_MIN_LEVEL + ((UMI_BL_MAX_LEVEL - UMI_BL_MIN_LEVEL) * (uint32_t)permille + 500u) / 1000u;
}

static void
umi_dsi_backlight_packet(uint32_t level, uint32_t *word0, uint32_t *word1)
{
	if (level > UMI_BL_MAX_LEVEL) {
		level = UMI_BL_MAX_LEVEL;
	}
	*word0 = 0xc0390003u;
	*word1 = 0xff000051u | (((level >> 8) & 0xffu) << 8) | ((level & 0xffu) << 16);
}

static volatile uint32_t display_active_state = 1;
static int panel_power_state = 1;
static int panel_power_told = 1;
static int panel_in_sleep = 0;

void
hakios_display_set_active(int on)
{
	os_atomic_store(&display_active_state, on ? 1u : 0u, release);
}

int
hakios_display_is_active(void)
{
	return (int)os_atomic_load(&display_active_state, acquire);
}

static int
umi_dsi_send_cmd(uint32_t word0, uint32_t word1, uint32_t cmd_len, int wait_scan)
{
	uint32_t old_dma_ctrl, old_trig;
	int done = 0;

	if (!umi || dsi0 == 0 || !regs_alive()) {
		return 0;
	}
	{
		static unsigned said;

		if (said < 4 && (rd(dsi0, DSI_CTRL) & (DSI_CTRL_ENABLE | DSI_CTRL_CMD_MODE_EN)) !=
		    (DSI_CTRL_ENABLE | DSI_CTRL_CMD_MODE_EN)) {
			said++;
			hakios_tl("display: DCS write refused: DSI_CTRL=%#x (want ENABLE|CMD_MODE=%#x), "
			    "DSI_STATUS=%#x video_mode=%d\n", rd(dsi0, DSI_CTRL),
			    (uint64_t)(DSI_CTRL_ENABLE | DSI_CTRL_CMD_MODE_EN), rd(dsi0, DSI_STATUS),
			    (int64_t)hakios_display_command_mode());
		}
	}
	if ((rd(dsi0, DSI_CTRL) & (DSI_CTRL_ENABLE | DSI_CTRL_CMD_MODE_EN)) !=
	    (DSI_CTRL_ENABLE | DSI_CTRL_CMD_MODE_EN)) {
		return 0;
	}
	if (wait_scan && hakios_display_command_mode() && panel_power_state) {
		(void)hakios_display_wait_copy(500000, 20000000);
	}
	/* A 60 Hz MDP command-mode DMA transfer takes ~14.3 ms; wait up to 25 ms for idle. */
	for (unsigned i = 0; i < 500; i++) {
		if (!regs_alive()) {
			return 0;
		}
		if ((rd(dsi0, DSI_STATUS) & DSI_STATUS_CMD_BUSY) == 0) {
			break;
		}
		if (i == 499) {
			return 0;
		}
		delay_for_interval(50, NSEC_PER_USEC);
	}
	old_dma_ctrl = rd(dsi0, DSI_COMMAND_MODE_DMA_CTRL);
	old_trig = rd(dsi0, DSI_TRIG_CTRL);
	wr(dsi0, DSI_INT_CTRL, (rd(dsi0, DSI_INT_CTRL) & ~DSI_INT_CMD_DMA_DONE_MASK) | DSI_INT_CMD_DMA_DONE);
	if ((old_trig & 0xfu) != 0x4u) {
		wr(dsi0, DSI_TRIG_CTRL, (old_trig & ~0xfu) | 0x4u);
	}
	wr(dsi0, DSI_TEST_PATTERN_GEN_CTRL, 0x00030006u);
	/* Qualcomm TPG DMA FIFO requires an even number of DWORDs even for 4-byte short commands. */
	wr(dsi0, DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL, word0);
	wr(dsi0, DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL, word1);
	wr(dsi0, DSI_COMMAND_MODE_DMA_CTRL, (old_dma_ctrl & ~0xc0000000u) | 0x14000000u);
	wr(dsi0, DSI_DMA_CMD_LENGTH, cmd_len);
	wr(dsi0, DSI_CMD_MODE_DMA_SW_TRIGGER, 1u);
	for (unsigned i = 0; i < 100; i++) {
		if (rd(dsi0, DSI_INT_CTRL) & DSI_INT_CMD_DMA_DONE) {
			wr(dsi0, DSI_INT_CTRL,
			    (rd(dsi0, DSI_INT_CTRL) & ~DSI_INT_CMD_DMA_DONE_MASK) | DSI_INT_CMD_DMA_DONE);
			done = 1;
			break;
		}
		delay_for_interval(50, NSEC_PER_USEC);
	}
	wr(dsi0, DSI_TEST_PATTERN_GEN_CTRL, 0u);
	wr(dsi0, DSI_TPG_DMA_FIFO_RESET, 1u);
	delay_for_interval(2, NSEC_PER_USEC);
	wr(dsi0, DSI_TPG_DMA_FIFO_RESET, 0u);
	wr(dsi0, DSI_COMMAND_MODE_DMA_CTRL, old_dma_ctrl);
	if ((old_trig & 0xfu) != 0x4u) {
		wr(dsi0, DSI_TRIG_CTRL, old_trig);
	}
	return done;
}

static int
umi_dsi_send_backlight(uint32_t level)
{
	uint32_t word0, word1;

	umi_dsi_backlight_packet(level, &word0, &word1);
	return umi_dsi_send_cmd(word0, word1, 8u, 1);
}

static LCK_GRP_DECLARE(brightness_lck_grp, "hakios-brightness");
static LCK_MTX_DECLARE(brightness_mtx, &brightness_lck_grp);
static int brightness_permille = UMI_BL_DEFAULT_PERMILLE;
static uint32_t brightness_last_level;
static int brightness_told;              /* the panel has actually been told brightness_last_level */
static unsigned brightness_logged;
static unsigned panel_power_logged;
#include "lmi_ambient.h"
static uint32_t lmi_manual_epoch;
void lmi_ambient_update(uint64_t now, uint32_t seq, int ml);
void lmi_ambient_update(uint64_t now, uint32_t seq, int ml)
{
    static struct lmi_ambient ctrl;
    static unsigned logged;
    lck_mtx_lock(&brightness_mtx);
    bool active = hakios_display_is_active() && panel_power_state && panel_power_told &&
        !panel_in_sleep && brightness_told;
    uint32_t target=lmi_next_level(&ctrl,now,active,brightness_last_level,lmi_manual_epoch,seq,ml);
    if (active && target != brightness_last_level) {
        int ok=umi_dsi_send_backlight(target);
        if (logged++<18) hakios_tl("lmi179: ambient ml=%d old=%u target=%u ok=%d\n",ml,brightness_last_level,target,ok);
        if (ok) {
            brightness_last_level=target;
            brightness_permille=(int)((target-UMI_BL_MIN_LEVEL)*1000u/(UMI_BL_MAX_LEVEL-UMI_BL_MIN_LEVEL));
        }
    }
    lck_mtx_unlock(&brightness_mtx);
}

int
hakios_display_panel_power(int on)
{
	uint32_t dispoff_en = 1, slpin_en = 1, slpout_ms = 120;
	int ok;

	on = on ? 1 : 0;
	if (PE_parse_boot_argn("panel_dispoff", &dispoff_en, sizeof(dispoff_en)) && dispoff_en == 0) {
		return 1;
	}
	(void)PE_parse_boot_argn("panel_slpin", &slpin_en, sizeof(slpin_en));
	(void)PE_parse_boot_argn("panel_slpout_ms", &slpout_ms, sizeof(slpout_ms));
	if (slpout_ms < 20) slpout_ms = 20;
	if (slpout_ms > 250) slpout_ms = 250;
	lck_mtx_lock(&brightness_mtx);
	if (on != panel_power_state || !panel_power_told) {
		if (!on) {
			int slp_ok = 1;
			ok = umi_dsi_send_cmd(0x80050028u, 0u, 4u, 0);
			if (ok) {
				panel_power_state = 0;
				panel_power_told = 1;
				if (slpin_en != 0 && !panel_in_sleep) {
					delay_for_interval(20, NSEC_PER_MSEC);
					slp_ok = umi_dsi_send_cmd(0x80050010u, 0u, 4u, 0);
					if (slp_ok) {
						panel_in_sleep = 1;
						delay_for_interval(120, NSEC_PER_MSEC);
					}
				}
			} else {
				panel_power_told = 0;
			}
			if (panel_power_logged < 16 || !ok || !slp_ok) {
				panel_power_logged++;
				hakios_tl("display: panel DCS 0x28 off (%s)%s\n",
				    ok ? "ok" : "skipped",
				    !ok || slpin_en == 0 ? "" : (slp_ok ? ", 0x10 sleep-in (ok)" : ", 0x10 sleep-in (skipped)"));
			}
		} else {
			int wake_ok = 1;
			if (panel_in_sleep) {
				wake_ok = umi_dsi_send_cmd(0x80050011u, 0u, 4u, 0);
				if (wake_ok) {
					panel_in_sleep = 0;
					delay_for_interval(slpout_ms, NSEC_PER_MSEC);
				}
			}
			ok = wake_ok ? umi_dsi_send_cmd(0x80050029u, 0u, 4u, 0) : 0;
			if (ok) {
				panel_power_state = 1;
				panel_power_told = 1;
				/* Ensure DBV 0x51 is re-sent after exiting Sleep In / Display Off. */
				brightness_told = 0;
				delay_for_interval(5, NSEC_PER_MSEC);
			} else {
				panel_power_told = 0;
			}
			if (panel_power_logged < 16 || !ok) {
				panel_power_logged++;
				hakios_tl("display: panel DCS 0x11 (%s) -> 0x29 on (%s)\n",
				    wake_ok ? "ok" : "skipped", ok ? "ok" : "skipped");
			}
		}
		lck_mtx_unlock(&brightness_mtx);
		return ok;
	}
	lck_mtx_unlock(&brightness_mtx);
	return panel_power_told;
}

SYSCTL_DECL(_kern_hakios);

/*
 * The brightness, for the backlight service iOS looks for (iokit/Kernel/hakios.backlight.cpp).
 *
 * A value in per mille, 0..1000, as the sysctl below takes: the panel's own scale (16..2047 in
 * the DCS command) is this function's business, not the caller's. Returns 1 when the panel was
 * told, 0 when the driver cannot reach it (no DSI, no clock, not in command mode) -- the caller
 * reports what it finds either way, so an unlit panel must not look like a success.
 */
int
hakios_display_brightness(int permille)
{
	uint32_t level;

	if (permille < 0) permille = 0;
	if (permille > 1000) permille = 1000;
	lck_mtx_lock(&brightness_mtx);
	lmi_manual_epoch++;
	brightness_permille = permille;
	level = umi_permille_to_level((uint32_t)permille);
	if (level != brightness_last_level) {
		int ok = umi_dsi_send_backlight(level);

		if (ok) {
			brightness_last_level = level;
		}
		if (brightness_logged < 8 || !ok) {
			brightness_logged++;
			hakios_tl("display: backlight %d permille -> DCS level %u (%s)\n",
			    permille, (int64_t)level, ok ? "ok" : "skipped");
		}
		lck_mtx_unlock(&brightness_mtx);
		return ok;
	}
	lck_mtx_unlock(&brightness_mtx);
	return 1;
}

int
hakios_display_brightness_get(void)
{
	return brightness_permille;
}

/*
 * The panel's own brightness, by the DCS level itself: what iOS sets.
 *
 * The per-mille function above is for a human at a sysctl; this one is for
 * AppleARMBacklight (iokit/Kernel/MiniIOMobileFramebuffer.cpp), which is given the
 * level CoreBrightness works in -- the same 0..0x7ff the panel's DCS 0x51 takes. Going
 * through per-mille and back would squeeze 2047 levels into 1000 and lose the bottom of
 * the slider, where a dark room lives.
 *
 * Returns 1 when the panel was told, 0 when the driver cannot reach it.
 */
int
hakios_display_brightness_dbv(uint32_t level)
{
	int ok;

	if (level > UMI_BL_MAX_LEVEL) {
		level = UMI_BL_MAX_LEVEL;
	}
	lck_mtx_lock(&brightness_mtx);
	lmi_manual_epoch++;
	/*
	 * "the same level as last time" is only an answer when last time worked.
	 *
	 * brightness_last_level used to be compared on its own, so a level that was
	 * asked for while the DSI block was still coming up was remembered as if it had
	 * been written: the next request for the same level returned 1 without touching
	 * the panel, and the level stayed whatever the boot loader had left.
	 */
	if (level != brightness_last_level || !brightness_told) {
		ok = umi_dsi_send_backlight(level);
		if (ok) {
			brightness_told = 1;
			brightness_last_level = level;
			/* (kept for the sysctl's benefit, so the two do not disagree) */
			brightness_permille = level <= UMI_BL_MIN_LEVEL ? 0 :
			    (int)(((level - UMI_BL_MIN_LEVEL) * 1000u) / (UMI_BL_MAX_LEVEL - UMI_BL_MIN_LEVEL));
		}
		if (brightness_logged < 8 || !ok) {
			brightness_logged++;
			hakios_tl("display: backlight DCS level %u (%s)\n", (int64_t)level, ok ? "ok" : "skipped");
		}
		lck_mtx_unlock(&brightness_mtx);
		return ok;
	}
	lck_mtx_unlock(&brightness_mtx);
	return brightness_told;
}

static int
sysctl_brightness(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = brightness_permille, error;
	uint32_t level;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value < 0) value = 0;
	if (value > 1000) value = 1000;
	lck_mtx_lock(&brightness_mtx);
	lmi_manual_epoch++;
	brightness_permille = value;
	level = umi_permille_to_level(value);
	if (level != brightness_last_level) {
		int ok = umi_dsi_send_backlight(level);
		if (ok) {
			brightness_last_level = level;
		}
		if (brightness_logged < 8 || !ok) {
			brightness_logged++;
			printf("display: UMI backlight %d permille -> DCS 0x51 level %u (%s)\n",
			    value, level, ok ? "ok" : "skipped");
		}
	}
	lck_mtx_unlock(&brightness_mtx);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_brightness, "I", "display brightness in permille (0..1000)");

static int
command_scan_start(void)
{
	uint32_t config = rd(intf, 0x288), refresh = rd(intf, 0x2b4);
	te_initial = rd(intf, 0x294) & 0xffff;
	/*
	 * 2340 or 2400 rows: the panel's own count, not one phone's.
	 *
	 * The guard used to accept only 2340, which is the umi panel (2340x1080). The
	 * lmi panel this kernel also serves is 2400x1080, and its TE initial line
	 * reads 0x960 = 2400 -- so the calibration refused this phone outright and the
	 * scan was never followed, leaving the framebuffer to copy frames with no
	 * regard for where the scan was (the tearing). Both counts are checked
	 * against the panel height the driver was told about where it has one.
	 */
	if (!umi || !(rd(intf, 0x284) & 1) || (config & 0x180000) != 0x180000 ||
	    refresh != 0x80000001 || (te_initial != 2340 && te_initial != 2400)) return 0;
	uint64_t start = mach_absolute_time(), previous_time = start, first_wrap = 0, last_wrap = 0;
	uint64_t line_time = 0, line_count = 0, elapsed;
	uint32_t previous = rd(intf, 0x298) & 0xffff, busy_last = 0;
	unsigned wraps = 0, busy_samples = 0, idle_samples = 0;
	while (wraps < 4) {
		delay_for_interval(50, NSEC_PER_USEC);
		uint32_t raw = rd(intf, 0x298) & 0xffff;
		uint32_t written = rd(intf, 0x2b0) & 0xffff;
		uint64_t now = mach_absolute_time(), interval;
		absolutetime_to_nanoseconds(now - start, &elapsed);
		if (elapsed > 150000000 || raw < te_initial) return 0;
		/* Do not pair the previous frame's read phase with a new DMA transfer. */
		if ((rd(intf, 0x298) & 0xffff) < raw) continue;
		if (raw < previous) {
			if (wraps++ == 0) first_wrap = now;
			last_wrap = now;
		} else if (raw > previous) {
			absolutetime_to_nanoseconds(now - previous_time, &interval);
			line_time += interval;
			line_count += raw - previous;
		}
		uint32_t phase = raw - te_initial;
		if (written > 0 && written < te_initial) {
			if (phase > busy_last) busy_last = phase;
			busy_samples++;
		} else if (written >= te_initial) idle_samples++;
		previous = raw;
		previous_time = now;
	}
	if (!line_count || !busy_samples || !idle_samples) return 0;
	absolutetime_to_nanoseconds(last_wrap - first_wrap, &elapsed);
	scan.frame_ns = elapsed / (wraps - 1);
	scan.line_ns = line_time / line_count;
	if (!scan.line_ns || scan.frame_ns < NSEC_PER_SEC / 120 ||
	    scan.frame_ns > NSEC_PER_SEC / 30) return 0;
	scan.lines = (uint32_t)(scan.frame_ns / scan.line_ns);
	scan.shown = te_initial;
	te_idle_start = busy_last + 32; /* margin after the last observed active DMA line */
	if (scan.lines < scan.shown || scan.lines > 8192 || te_idle_start >= scan.lines) return 0;
	scan.millihz = (uint32_t)(1000000000000ULL / scan.frame_ns);
	command_mode = true;
	scan.ok = 1;
	printf("display: UMI command TE: %u.%03u Hz, %u ns/line, %u phase lines; DMA idle after %u; staged presentation enabled\n",
	    scan.millihz / 1000, scan.millihz % 1000, (unsigned)scan.line_ns, scan.lines, te_idle_start);
	return 1;
}

/*
 * Wait until the scan is in [first, last) of a frame (lines, 0 = the first line shown), at most `limit_ns`;
 * the wait is a sleep for most of the way and a short spin for the end. 1 when it got there.
 */
int
hakios_display_wait_lines(uint32_t first, uint32_t last, uint64_t limit_ns)
{
	uint64_t start = mach_absolute_time(), now, waited;

	if (!scan.ok || first >= last || last > scan.lines) {
		return 0;
	}
	for (;;) {
		uint32_t line = hakios_display_line(NULL);
		uint64_t ahead_ns;

		if (!scan.ok) return 0;

		if (line >= first && line < last) {
			return 1;
		}
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now - start, &waited);
		if (waited >= limit_ns) {
			return 0;
		}
		/* lines to go to `first`, as time: sleep all but the last 200 us of it */
		ahead_ns = (uint64_t)((first + scan.lines - line) % scan.lines) * scan.line_ns;
		if (ahead_ns > 400000) {
			uint64_t nap = ahead_ns - 200000;

			if (waited + nap > limit_ns) {
				nap = limit_ns - waited;
			}
			delay_for_interval((uint32_t)(nap / 1000), NSEC_PER_USEC);
		}
	}
}

/* nanoseconds until the next frame begins (its first line shown), from where the scan is now */
uint64_t
hakios_display_next_frame_ns(void)
{
	uint32_t line;

	if (!scan.ok) {
		return 0;
	}
	line = hakios_display_line(NULL);
	return (uint64_t)(scan.lines - line) * scan.line_ns;
}

/*
 * The display block's registers, mapped and their clocks on -- without the scan.
 *
 * Everything below this used to happen only on the way to reading the panel's scan
 * (hakios_display_scan_start), which is off unless fb_scan=1, and fb_scan=1 is off
 * because the staging path it selects does not reach the compositor yet. So in every
 * run that has a picture the display block was never mapped, and the brightness -- a
 * DCS write, which needs those registers and nothing about the scan -- could not
 * work: the two were gated on each other.
 *
 * They are separate things. The mappings and the two bus clocks are what any write
 * to the block needs; where the panel's scan is happens to be read through the same
 * block, but is not a reason to keep the block closed. This is called from both
 * paths, and does its work once.
 *
 * Reading a block whose clocks are off hangs the interconnect -- the whole phone,
 * the loader's own core included -- so the clocks are turned on here, as Linux keeps
 * them on, before anything is read.
 */
int
hakios_display_regs_start(void)
{
	DTEntry chosen;
	const void *board;
	unsigned board_size;
	vm_offset_t gcc, dispcc;

	if (gcc_map != 0 && dispcc_map != 0 && dsi0 != 0) {
		return 1;
	}
	/* (the two boards this kernel serves are both SM8250 Kona; "yupik" selects the other layout) */
	umi = !(SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "hakios-board", &board, &board_size) == kSuccess &&
	    board_size == 4 && memcmp(board, "yupi", 4) == 0);
	gcc = gcc_map = ml_io_map(GCC_PHYS + (GCC_DISP_AHB_CBCR & ~0xfffu), 0x1000);
	if (!gcc) return 0;
	if (!clock_on(gcc, GCC_DISP_AHB_CBCR & 0xfffu, "display clock controller's bus")) {
		return 0;
	}
	dispcc = dispcc_map = ml_io_map(DISPCC_PHYS, umi ? 0x4000 : 0x2000);
	if (!dispcc) return 0;
	if (!(rd(dispcc, DISPCC_MDSS_CORE_GDSCR) & GDSC_POWER_ON)) {
		hakios_tl("display: the display block has no power (the firmware did not leave the panel on?)\n");
		return 0;
	}
	if (!clock_on(dispcc, DISPCC_MDSS_AHB_CBCR, "display registers' bus")) {
		return 0;
	}
	if (umi) {
		dsi0 = ml_io_map(DSI0_PHYS, 0x1000);
		if (!dsi0) return 0;
	}
	hakios_tl("display: %s block ready: GCC AHB=%#x DISPCC AHB=%#x GDSC=%#x DSI0=%#lx\n",
	    umi ? "UMI/Kona" : "Yupik", rd(gcc, GCC_DISP_AHB_CBCR & 0xfffu),
	    rd(dispcc, DISPCC_MDSS_AHB_CBCR), rd(dispcc, DISPCC_MDSS_CORE_GDSCR),
	    (unsigned long)dsi0);
	return 1;
}

int
hakios_display_scan_start(void)
{
	uint32_t on = 0, hsync, period, v0, v1, f0, f1, l0, l1;
	uint64_t t0, t1, ns, gone;
	vm_offset_t gcc, dispcc;

	if (scan.ok) {
		return 1;
	}
	/*
	 * fb_scan=1 on the command line, as the comment above says.
	 *
	 * Turning this on by default brought the kernel down before launchd: the scan
	 * start maps the display block's clocks and reads its registers, and that is
	 * only sound after the panel is up the way the firmware leaves it. The loader
	 * that runs here does not pass fb_scan, so the framebuffer keeps copying each
	 * frame without regard for the scan -- which is the tearing still to be
	 * fixed, by making the loader carry the argument rather than by forcing this
	 * on.
	 */
	/*
	 * fb_scan=1 on the command line: off by default again.
	 *
	 * With the scan read, this driver goes into command mode and the compositor
	 * writes frames into the staging buffer instead of the panel's memory. That
	 * path is not finished here: in every run with it on, the window server never
	 * reached this driver's swapEnd (0 calls) and show() never ran, so the picture
	 * stayed on whatever the loader had left -- SpringBoard running underneath,
	 * the screen unchanged. Until that is answered, the scan stays off and frames
	 * go to the panel's memory directly, which is what the working runs do.
	 *
	 * The two things that had to be fixed for the scan to work at all are kept:
	 * the Kona register addresses below, and the panel's 2400 rows in
	 * command_scan_start(). fb_scan=1 turns the scan on for whoever finishes that
	 * path.
	 */
	if (PE_parse_boot_argn("fb_scan", &on, sizeof(on)) && on == 0) {
		return 0;
	}
	DTEntry chosen;
	const void *board;
	unsigned board_size;
	/*
	 * "lmi" counts with "umi": both are SM8250 Kona.
	 *
	 * The flag is used for the block's layout -- the INTF address, which is
	 * 0x0ae6b800 on Kona and 0x0ae36000 on Yupik, and the size of the display
	 * clock controller's register window. The loader that runs on this phone
	 * writes hakios-board="lmi" (the umi port's writes "umi"), and this test used
	 * to accept only the latter: on lmi the INTF map therefore took the Yupik
	 * address, which is not decoded on this SoC, and reading it with fb_scan=1
	 * brought the kernel down before launchd with nothing printed.
	 */
	/*
	 * Kona unless the board says otherwise.
	 *
	 * The flag chooses the INTF address (0x0ae6b800 on Kona, 0x0ae36000 on
	 * Yupik) and the display clock controller's register window (0x4000 or
	 * 0x2000). It used to be true only when hakios-board read "umi", and the
	 * loader that actually runs on this phone writes no such property at all --
	 * it has no hakios-* properties, so the lookup fails, the flag comes out
	 * false, and the scan start maps the Yupik address. Reading it there is a
	 * data abort, which is what "the kernel came down before launchd with nothing
	 * printed" was.
	 *
	 * Both boards this kernel serves are SM8250 Kona, so Kona is the right
	 * default; a property that says "yupik" (or anything else) still selects the
	 * other layout.
	 */
	if (!hakios_display_regs_start()) {
		return 0;
	}
	gcc = gcc_map;
	dispcc = dispcc_map;
	intf = ml_io_map(INTF1_PHYS, 0x1000);
	if (!intf) return 0;
	hakios_tl("display: %s scan registers at %#lx, engine=%#x\n",
	    umi ? "UMI/Kona" : "Yupik", (unsigned long)INTF1_PHYS,
	    rd(intf, INTF_TIMING_ENGINE_EN));
	if (!(rd(intf, INTF_TIMING_ENGINE_EN) & 1)) {
		hakios_tl("display: command mode: TE enable=%#x config=%#x height=%#x initial=%#x start=%#x auto=%#x\n",
		    rd(intf, 0x284), rd(intf, 0x288), rd(intf, 0x28c), rd(intf, 0x294), rd(intf, 0x2a0), rd(intf, 0x2b4));
		if (command_scan_start()) {
		/* sysapp157: read-only SM8250 DPU6 SSPP/CTL probe (ZERO writes!) for fb_flip=2 planning */
		static int dpu_probed;
		if (!dpu_probed) {
			static const uint32_t sspp_offs[8] = {
				0x05000, 0x07000, 0x09000, 0x0b000,
				0x25000, 0x27000, 0x29000, 0x2b000
			};
			static const char *sspp_names[8] = {
				"VIG0", "VIG1", "VIG2", "VIG3",
				"DMA0", "DMA1", "DMA2", "DMA3"
			};
			vm_offset_t mdp_ctl = ml_io_map(0x0ae02000UL, 0x1000);
			vm_offset_t mdp_vig = ml_io_map(0x0ae05000UL, 0x8000);
			vm_offset_t mdp_dma = ml_io_map(0x0ae25000UL, 0x8000);
			dpu_probed = 1;
			for (int ci = 0; mdp_ctl && ci < 6; ci++) {
				uint32_t co = (uint32_t)ci * 0x200u;
				uint32_t l0 = rd(mdp_ctl, co + 0x00);
				uint32_t l1 = rd(mdp_ctl, co + 0x04);
				uint32_t top = rd(mdp_ctl, co + 0x14);
				uint32_t fl = rd(mdp_ctl, co + 0x18);
				uint32_t fpa = rd(mdp_ctl, co + 0xf4);
				if (l0 || l1 || top || fpa) {
					hakios_tl("dpu-probe: CTL%d(+%#x) l0=%#x l1=%#x top=%#x flush=%#x fpa=%#x\n",
					    ci, 0x2000u + co, l0, l1, top, fl, fpa);
				}
			}
			for (int si = 0; si < 8; si++) {
				vm_offset_t base = (si < 4) ? mdp_vig : mdp_dma;
				uint32_t off = (si < 4) ? (sspp_offs[si] - 0x05000u) : (sspp_offs[si] - 0x25000u);
				if (!base) continue;
				uint32_t ssz = rd(base, off + 0x00);
				uint32_t isz = rd(base, off + 0x04);
				uint32_t osz = rd(base, off + 0x0c);
				uint32_t addr0 = rd(base, off + 0x14);
				uint32_t stride = rd(base, off + 0x24);
				uint32_t fmt = rd(base, off + 0x30);
				uint32_t op = rd(base, off + 0x38);
				if (ssz || osz || addr0) {
					hakios_tl("dpu-probe: %s(+%#x) addr0=%#x ssz=%#x isz=%#x osz=%#x stride=%#x fmt=%#x op=%#x\n",
					    sspp_names[si], sspp_offs[si], addr0, ssz, isz, osz, stride, fmt, op);
				}
			}
		}
		return 1;
	}
		hakios_tl("display: command TE calibration failed; scan sync deferred\n");
		intf = 0;
		return 0;
	}
	hsync = rd(intf, INTF_HSYNC_CTL) >> 16;
	period = rd(intf, INTF_VSYNC_PERIOD);
	v0 = rd(intf, INTF_DISPLAY_V_START);
	v1 = rd(intf, INTF_DISPLAY_V_END);
	if (hsync == 0 || period < hsync || v1 <= v0) {
		hakios_tl("display: the timing engine's registers make no sense (line %u, frame %u clocks): no scan to go by\n", hsync, period);
		intf = 0;
		return 0;
	}
	scan.lines = period / hsync;
	scan.shown = (v1 - v0 + 1) / hsync;
	/* the rate the panel is really sent at: the counters 100 ms apart */
	l0 = hakios_display_line(&f0);
	if (!intf) return 0;
	t0 = mach_absolute_time();
	delay_for_interval(100, NSEC_PER_MSEC);
	l1 = hakios_display_line(&f1);
	if (!intf) return 0;
	t1 = mach_absolute_time();
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	gone = (uint64_t)(f1 - f0) * scan.lines + l1 - l0;
	if (f1 == f0 || gone == 0 || ns == 0 || scan.lines < scan.shown || scan.shown == 0 ||
	    scan.lines > 65535 || scan.shown > 8192 || l0 >= scan.lines || l1 >= scan.lines) {
		hakios_tl("display: the scan counters do not move (frame %u -> %u, line %u -> %u): no scan to go by\n", f0, f1, l0, l1);
		intf = 0;
		return 0;
	}
	scan.line_ns = ns / gone;
	scan.frame_ns = scan.line_ns * scan.lines;
	if (scan.line_ns == 0 || scan.frame_ns < NSEC_PER_SEC / 240 ||
	    scan.frame_ns > NSEC_PER_SEC / 20) {
		hakios_tl("display: implausible scan period %llu ns; scan sync deferred\n", scan.frame_ns);
		intf = 0;
		return 0;
	}
	scan.millihz = (uint32_t)(1000000000000ULL / scan.frame_ns);
	scan.ok = 1;
	hakios_tl("display: the panel's scan: %u lines a frame (%u shown), %u.%03u frames a second, %llu ns a line; "
	    "frames follow it (fb_scan=1)\n", scan.lines, scan.shown, scan.millihz / 1000, scan.millihz % 1000, scan.line_ns);
	return 1;
}

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
#define HAKIOS_WCOMB 0x6u

vm_offset_t
hakios_display_panel_map(vm_offset_t phys, vm_size_t size)
{
	return ml_io_map_unmappable(phys, size, HAKIOS_WCOMB);
}

/*
 * (k30 sysapp161) fb_flip=2: the panel's frame buffer exists in three identical blocks inside the display's reserved memory.
 * The engine reads the frame buffer through VIG0 (SSPP 0) of CTL0; its source address register is double buffered: writing
 * the new block's physical address and then CTL_FLUSH bit 0 (VIG0) makes it take effect at the start of the next frame and
 * the bit clears itself when taken (the same mechanism the Redmi K40 SM8250 port uses). No CPU copy of the frame.
 */
#define K30_VIG0_PHYS       0x0ae05000UL
#define K30_CTL0_PHYS       0x0ae02000UL
#define K30_SSPP_SRC0_ADDR  0x14u
#define K30_CTL_FLUSH       0x18u
#define K30_CTL_FLUSH_VIG0  0x1u
static vm_offset_t k30_vig0, k30_ctl0;

/* Whether the registers look like a command-mode frame on VIG0: returns the source address the engine reads now, or 0. */
uint32_t
hakios_display_flip_probe(void)
{
	uint32_t src, ssz, stride, fmt, l0, top, auto_cfg;

	if (!scan.ok || !command_mode || intf == 0) return 0;
	if (k30_vig0 == 0) {
		k30_vig0 = ml_io_map(K30_VIG0_PHYS, 0x1000);
		k30_ctl0 = ml_io_map(K30_CTL0_PHYS, 0x1000);
	}
	if (k30_vig0 == 0 || k30_ctl0 == 0) return 0;
	src = rd(k30_vig0, K30_SSPP_SRC0_ADDR);
	ssz = rd(k30_vig0, 0x00);
	stride = rd(k30_vig0, 0x24);
	fmt = rd(k30_vig0, 0x30);
	l0 = rd(k30_ctl0, 0x00);
	top = rd(k30_ctl0, 0x14);
	auto_cfg = rd(intf, 0x2b4);
	if (src == 0 || (rd(intf, 0x284) & 1) == 0 || (auto_cfg & 0x80000000u) == 0 || (top & 0x20000u) == 0 ||
	    (rd(k30_ctl0, K30_CTL_FLUSH) & K30_CTL_FLUSH_VIG0) != 0 || (l0 & 7u) == 0 || stride == 0)
		return 0;
	/* SSPP_SRC_SIZE holds the size itself (sysapp157 probe: 0x09600438 = 2400x1080), not size-1 */
	if ((ssz & 0xffffu) != 1080 || (ssz >> 16) != 2400) return 0;
	(void)fmt;
	return src;
}

/* Write the engine's source address to `phys` and ask the frame after next to use it; the flush bit is polled clear
 * (taken by the frame start). 1 = taken, 0 = timed out (caller falls back). */
int
hakios_display_flip_to(uint32_t phys, uint64_t timeout_ns)
{
	uint64_t start, elapsed;
	uint32_t v;

	if (k30_vig0 == 0 || k30_ctl0 == 0) return 0;
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)(k30_vig0 + K30_SSPP_SRC0_ADDR) = phys;
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)(k30_ctl0 + K30_CTL_FLUSH) = K30_CTL_FLUSH_VIG0;
	__asm__ volatile("dsb sy" ::: "memory");
	start = mach_absolute_time();
	for (;;) {
		v = *(volatile uint32_t *)(k30_ctl0 + K30_CTL_FLUSH);
		if ((v & K30_CTL_FLUSH_VIG0) == 0) return 1;
		absolutetime_to_nanoseconds(mach_absolute_time() - start, &elapsed);
		if (elapsed >= timeout_ns) return 0;
		delay_for_interval(elapsed < 2000000 ? 50 : 500, NSEC_PER_USEC);
	}
}

/* The address the engine reads now and the flush bit, for diagnostics. */
void
hakios_display_flip_state(uint32_t * addr, uint32_t * flush)
{
	if (addr != NULL) *addr = (k30_vig0 != 0) ? rd(k30_vig0, K30_SSPP_SRC0_ADDR) : 0;
	if (flush != NULL) *flush = (k30_ctl0 != 0) ? (rd(k30_ctl0, K30_CTL_FLUSH) & K30_CTL_FLUSH_VIG0) : 0xffffffffu;
}
