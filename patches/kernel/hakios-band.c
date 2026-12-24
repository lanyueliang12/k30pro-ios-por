/*
 * Show how far the touch bring-up got, with colour instead of text.
 *
 * The panel is the only output when the kernel is in iOS, and the text path to it
 * (printf -> out() -> dbg_putc -> fbcon) can itself fail or be scrolled away long
 * before anybody looks. A band of solid colour is different: one store into the
 * framebuffer, no font, no console state, no scrolling, and it survives whatever
 * the window server does afterwards because it is written straight to the
 * scanout buffer.
 *
 * This is the technique docs/DEBUGGING.md describes for a phone with no serial
 * port: put a bar on the screen at each stage, reboot, count the bars. One bar of
 * one colour is also much easier to photograph than a line of text behind a
 * desktop -- moire eats adjacent thin rows, not a 90-pixel solid block.
 *
 * Every bar is drawn from lmi-touch.c only when lmi_touch=6 is in the boot-args,
 * so nothing here runs in a normal boot.
 */

#include <console/video_console.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <sys/sysctl.h>

SYSCTL_DECL(_kern_hakios);

/* On-screen FPS/CPU/GPU HUD toggle: default OFF, controllable live via kern.hakios.hud_on. */
extern int hakios_battery_power_mw(int *out_mv, int *out_ma, int *out_charging);
static int hakios_hud_on = 0;

static int
hakios_hud_on_sysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	int val = __atomic_load_n(&hakios_hud_on, __ATOMIC_RELAXED) ? 1 : 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);

	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	val = val ? 1 : 0;
	__atomic_store_n(&hakios_hud_on, val, __ATOMIC_RELAXED);
	int pmv = 0, pma = 0, pchg = 0, pmw = hakios_battery_power_mw(&pmv, &pma, &pchg);
	printf("hud: kern.hakios.hud_on -> %d (mv=%d ma=%d mw=%d chg=%d)\n", val, pmv, pma, pmw, pchg);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, hud_on,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, hakios_hud_on_sysctl, "I", "on-screen FPS/CPU/GPU HUD (0=off, 1=on)");

typedef unsigned int  u32;
typedef unsigned long long u64;

#define BAND_HEIGHT     90
#define BAND_TOP        1000
#define BAND_STEP       95

/* one colour per stage; the driver passes the stage number */
static const u32 band_colours[] = {
	0x00ff0000,     /* 0: thread entered            pure red      */
	0x0000a000,     /* 1: mode and CNTFRQ passed    dark green    */
	0x000000ff,     /* 2: all five GPIOs mapped     pure blue     */
	0x00a0a000,     /* 3: power/reset done          olive         */
	0x00ff00ff,     /* 4: supply() confirmed        magenta       */
	0x0000ffff,     /* 5: chip answered 0x5452      cyan          */
	0x00ffffc0,     /* 6: first sample posted       pale yellow   */
	0x00404040,     /* 7: driver finished           dark grey (visible on black) */

	/*
	 * The userland side. The kernel cannot see inside backboardd, but it can see
	 * everything that matters: whether anything opened the touch device, whether
	 * anything read a sample from it, and whether the injection table was
	 * accepted. Those three separate "the driver works but nobody is listening"
	 * from "the touch never reached userland at all".
	 */
	0x00ff8000,     /* 8: /dev/hakios-touch opened   orange  */
	0x008000ff,     /* 9: a sample was read out     purple  */
	0x00804000,     /* 10: kern.exec_inject took it brown   */
	0x00008000,     /* 11: the injected library ran green   */

	/*
	 * The GPU, whose bring-up is a long sequence of steps. A bar at each of the
	 * ones that can fail on their own says how far it got, which is the same
	 * technique that found the touch device's name.
	 */
	0x00c0c0c0,     /* 12: adreno_init ran at all           light grey */
	0x0000c0ff,     /* 13: firmware found (a650 set)        sky blue  */
	0x00ff00a0,     /* 14: GMU booted                       spring   */
	0x00800080,     /* 15: the 3D core ring made            purple   */
	0x00ffc000,     /* 16: GPU copy path live               amber    */
	0x004040ff,     /* 17: frame copied by GPU              indigo   */
};

/*
 * Write one horizontal band into the scanout buffer.
 *
 * No cache tricks: the framebuffer is normal memory the display engine reads,
 * and this port maps it cacheable, so the stores are flushed with a barrier.
 */
static void
band_fill(u32 *fb, u32 stride_px, u32 width_px, u32 top, u32 height, u32 colour)
{
	for (u32 y = 0; y < height; y++) {
		u32 *row = fb + (u64)(top + y) * stride_px;

		for (u32 x = 0; x < width_px; x++) {
			row[x] = colour;
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/*
 * Draw the bar for this stage. The framebuffer comes from the boot video
 * information the loader filled in, which is the same source
 * initialize_screen() uses; when there is none this returns quietly.
 */
/*
 * A progress bar across the top: its length is the highest stage reached.
 *
 * Colour alone is not enough to read from a photograph -- grey and white, pale
 * yellow and white, olive and yellow all look alike on a phone screen under a
 * desk lamp. Length is not: one look at what fraction of the width is filled
 * says the number without any colour judgement at all.
 */
/*
 * Show a small number as that many separate blocks, on the left.
 *
 * Used for the touch report's contact count: the driver polls the header and
 * looks at its low nibble, and "nothing ever arrives" and "the number is ff,
 * which the driver rejects" look identical from outside. Counting blocks is the
 * only way to tell them apart without a log.
 */
void
hakios_blocks(u32 count, u32 row)
{
	static u32 *bfb;
	static u32 bstride, bwidth;
	u32 block_w, x, i;

	if (bfb == NULL) {
		extern struct vc_info vinfo;

		if (vinfo.v_baseaddr == 0 || vinfo.v_rowbytes < vinfo.v_width * 4 ||
		    vinfo.v_height < 2000) {
			return;
		}
		bfb = (u32 *)vinfo.v_baseaddr;
		bstride = vinfo.v_rowbytes / 4;
		bwidth = vinfo.v_width;
	}
	if (count > 15) {
		count = 15;
	}
	block_w = bwidth / 32;
	/* the strip: always 16 slots so the count can be read by how many are lit */
	for (i = 0; i < 16; i++) {
		u32 colour = i < count ? 0x00ffffff : 0x00202020;

		for (u32 y = 0; y < 60; y++) {
			u32 *p = bfb + (u64)(row + y) * bstride + i * block_w;

			for (x = 0; x < block_w - 4; x++) {
				p[x] = colour;
			}
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

void
hakios_progress(u32 stage)
{
	static u32 *pfb;
	static u32 pstride, pwidth;
	u32 filled;

	if (pfb == NULL) {
		extern struct vc_info vinfo;

		if (vinfo.v_baseaddr == 0 || vinfo.v_rowbytes < vinfo.v_width * 4 ||
		    vinfo.v_height < 300) {
			return;
		}
		pfb = (u32 *)vinfo.v_baseaddr;
		pstride = vinfo.v_rowbytes / 4;
		pwidth = vinfo.v_width;
	}
	if (stage > 11) {
		stage = 11;
	}
	filled = (pwidth * (stage + 1)) / 12;
	band_fill(pfb, pstride, pwidth, 40, 160, 0x00000000);   /* clear the row */
	band_fill(pfb, pstride, filled, 40, 160, 0x00ffff00);   /* filled part    */
	band_fill(pfb, pstride, 8, 40, 160, 0x00ff0000);        /* a red tick at the end */
}

/*
 * A bar whose length is the value: lit = width * value / full, on its own row.
 *
 * The blocks next to this one have to be counted, and count == 15 draws the same
 * picture as "there was no data to show", which is how a run's reading was lost.
 * A bar's length survives a photograph, a reflection and a blur.
 */
void
hakios_bar(u32 value, u32 full, u32 row)
{
	static u32 *fb;
	static u32 stride_px, width_px;
	u32 lit;

	if (fb == NULL) {
		extern struct vc_info vinfo;

		if (vinfo.v_baseaddr == 0 || vinfo.v_rowbytes < vinfo.v_width * 4 || vinfo.v_height < 2300) {
			return;
		}
		fb = (u32 *)vinfo.v_baseaddr;
		stride_px = vinfo.v_rowbytes / 4;
		width_px = vinfo.v_width;
	}
	if (full == 0) {
		full = 1;
	}
	if (value > full) {
		value = full;
	}
	lit = (width_px - 40) * value / full;

	for (u32 y = 0; y < 44; y++) {
		u32 *p = fb + (u64)(row + y) * stride_px + 20;

		for (u32 x = 0; x < width_px - 40; x++) {
			p[x] = 0x00202020;              /* the track */
		}
		for (u32 x = 0; x < lit; x++) {
			p[x] = 0x0000ff00;              /* green: not to be confused with the blocks */
		}
	}
	/* a white tick every tenth of the full scale, so the length reads to 10% by eye too */
	for (u32 k = 1; k < 10; k++) {
		u32 x0 = (width_px - 40) * k / 10;

		for (u32 y = 0; y < 44; y++) {
			u32 *p = fb + (u64)(row + y) * stride_px + 20 + x0;

			p[0] = 0x00ffffff;
			p[1] = 0x00ffffff;
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

void
hakios_band(u32 stage)
{
	static u32 *fb;
	static u32 stride_px, width_px;
	PE_Video video;

	if (stage >= sizeof(band_colours) / sizeof(band_colours[0])) {
		return;
	}
	if (fb == NULL) {
		/*
		 * The video console has already mapped the framebuffer by the time this
		 * runs, and it keeps the geometry in its own vinfo. Reusing that is the
		 * only safe way to reach the panel from a driver: a second mapping of the
		 * same memory would be a second cache view of it.
		 */
		extern struct vc_info vinfo;

		if (vinfo.v_baseaddr == 0 || vinfo.v_rowbytes < vinfo.v_width * 4 ||
		    vinfo.v_height < BAND_TOP + BAND_HEIGHT) {
			return;
		}
		fb = (u32 *)vinfo.v_baseaddr;
		stride_px = vinfo.v_rowbytes / 4;
		width_px = vinfo.v_width;
	}
	(void)video;

	band_fill(fb, stride_px, width_px,
	    BAND_TOP + stage * BAND_STEP, BAND_HEIGHT, band_colours[stage]);

	/* and the length of the bar at the top follows the same number */
	hakios_progress(stage);
}

/* ---- the performance HUD: boot-arg hud=1 ---------------------------------------------
 *
 * Drawn into the frame the display driver is about to show (MiniIOMobileFramebuffer.cpp, presenter()),
 * top left: the presented frame rate, the CPU's speed, share of busy time and hottest sensor, and the
 * GPU's speed, busy share and its own sensors. A 5x7 bitmap font (no console, no library): the frame
 * is the only place a window server's output can be overlaid without the window server knowing.
 */
extern uint32_t hakios_cpu_mhz_now(void);
extern uint32_t hakios_cpu_busy_pct(void);
extern int hakios_thermal_hottest_tenths(void);
extern void hakios_gpu_now(uint32_t *mhz, uint64_t *busy_ticks);
extern int hakios_gpu_temp_tenths(void);
extern int hakios_battery_power_mw(int *out_mv, int *out_ma, int *out_charging);

static const char hud_chars[] = " 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ.-:%/";
#define HUD_GLYPHS (sizeof(hud_chars) - 1)
static const unsigned char hud_font[HUD_GLYPHS][7] = {
	{ 0x00,0x00,0x00,0x00,0x00,0x00,0x00 }, /* space */
	{ 0x0e,0x11,0x13,0x15,0x19,0x11,0x0e }, /* 0 */
	{ 0x04,0x0c,0x04,0x04,0x04,0x04,0x0e }, /* 1 */
	{ 0x0e,0x11,0x01,0x02,0x04,0x08,0x1f }, /* 2 */
	{ 0x1f,0x02,0x04,0x02,0x01,0x11,0x0e }, /* 3 */
	{ 0x02,0x06,0x0a,0x12,0x1f,0x02,0x02 }, /* 4 */
	{ 0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e }, /* 5 */
	{ 0x06,0x08,0x10,0x1e,0x11,0x11,0x0e }, /* 6 */
	{ 0x1f,0x01,0x02,0x04,0x08,0x08,0x08 }, /* 7 */
	{ 0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e }, /* 8 */
	{ 0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c }, /* 9 */
	{ 0x0e,0x11,0x11,0x1f,0x11,0x11,0x11 }, /* A */
	{ 0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e }, /* B */
	{ 0x0e,0x11,0x10,0x10,0x10,0x11,0x0e }, /* C */
	{ 0x1c,0x12,0x11,0x11,0x11,0x12,0x1c }, /* D */
	{ 0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f }, /* E */
	{ 0x1f,0x10,0x10,0x1e,0x10,0x10,0x10 }, /* F */
	{ 0x0e,0x11,0x10,0x17,0x11,0x11,0x0f }, /* G */
	{ 0x11,0x11,0x11,0x1f,0x11,0x11,0x11 }, /* H */
	{ 0x0e,0x04,0x04,0x04,0x04,0x04,0x0e }, /* I */
	{ 0x07,0x02,0x02,0x02,0x02,0x12,0x0c }, /* J */
	{ 0x11,0x12,0x14,0x18,0x14,0x12,0x11 }, /* K */
	{ 0x10,0x10,0x10,0x10,0x10,0x10,0x1f }, /* L */
	{ 0x11,0x1b,0x15,0x15,0x11,0x11,0x11 }, /* M */
	{ 0x11,0x11,0x19,0x15,0x13,0x11,0x11 }, /* N */
	{ 0x0e,0x11,0x11,0x11,0x11,0x11,0x0e }, /* O */
	{ 0x1e,0x11,0x11,0x1e,0x10,0x10,0x10 }, /* P */
	{ 0x0e,0x11,0x11,0x11,0x15,0x12,0x0d }, /* Q */
	{ 0x1e,0x11,0x11,0x1e,0x14,0x12,0x11 }, /* R */
	{ 0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e }, /* S */
	{ 0x1f,0x04,0x04,0x04,0x04,0x04,0x04 }, /* T */
	{ 0x11,0x11,0x11,0x11,0x11,0x11,0x0e }, /* U */
	{ 0x11,0x11,0x11,0x11,0x11,0x0a,0x04 }, /* V */
	{ 0x11,0x11,0x11,0x15,0x15,0x1b,0x11 }, /* W */
	{ 0x11,0x11,0x0a,0x04,0x0a,0x11,0x11 }, /* X */
	{ 0x11,0x11,0x0a,0x04,0x04,0x04,0x04 }, /* Y */
	{ 0x1f,0x01,0x02,0x04,0x08,0x10,0x1f }, /* Z */
	{ 0x00,0x00,0x00,0x00,0x00,0x06,0x06 }, /* . */
	{ 0x00,0x00,0x00,0x1f,0x00,0x00,0x00 }, /* - */
	{ 0x00,0x06,0x06,0x00,0x06,0x06,0x00 }, /* : */
	{ 0x18,0x19,0x02,0x04,0x08,0x13,0x03 }, /* % */
	{ 0x01,0x01,0x02,0x04,0x08,0x10,0x10 }, /* / */
};

static const unsigned char *
hud_glyph(char c)
{
	for (unsigned i = 0; i < HUD_GLYPHS; i++) {
		if (hud_chars[i] == c) {
			return hud_font[i];
		}
	}
	return 0;
}

static void
hud_text(uint32_t *fb, uint32_t stride, uint32_t x, uint32_t y, const char *s, uint32_t colour, uint32_t scale)
{
	for (; *s != 0; s++, x += 6 * scale) {
		const unsigned char *g = hud_glyph(*s);

		if (g == 0) {
			continue;
		}
		for (unsigned row = 0; row < 7; row++) {
			for (unsigned col = 0; col < 5; col++) {
				if (g[row] & (0x10u >> col)) {
					for (unsigned dy = 0; dy < scale; dy++) {
						uint32_t *p = fb + (u64)(y + row * scale + dy) * stride + x + col * scale;

						for (unsigned dx = 0; dx < scale; dx++) {
							p[dx] = colour;
						}
					}
				}
			}
		}
	}
}

void
hakios_hud_draw(uint32_t *fb, uint32_t stride, uint32_t width, uint32_t height)
{
	static uint64_t last_t, frames, last_busy, last_app_submits;
	extern volatile uint64_t hakios_app_submits;
	static uint32_t fps, cpu_mhz, cpu_pct, gpu_mhz, gpu_pct, cpu_tdeg, gpu_tdeg;
	static int pwr_mw, pwr_mv, pwr_ma, pwr_chg;
	const uint32_t scale = 3, line_h = 9 * 3, pad = 8;
	char l1[32], l2[40], l3[40], l4[40];

	if (!__atomic_load_n(&hakios_hud_on, __ATOMIC_RELAXED)) {
		last_t = 0;
		frames = 0;
		return;
	}
	if (fb == 0 || width < 400 || height < 200) {
		return;
	}
	frames++;
	uint64_t now = mach_absolute_time(), dt_ns = 0;

	if (last_t != 0) {
		absolutetime_to_nanoseconds(now - last_t, &dt_ns);
	}
	if (last_t == 0) {
		last_t = now;
		last_app_submits = hakios_app_submits;
		return;
	}
	if (dt_ns >= 1000000000ull) {
		uint64_t busy = 0, cur_app = hakios_app_submits;

		/* (k30) real software frames: the GPU submissions of the apps (not the window server's repeats) */
		fps = (uint32_t)((cur_app - last_app_submits) * 1000000000ull / dt_ns);
		last_app_submits = cur_app;
		frames = 0;
		last_t = now;
		hakios_gpu_now(&gpu_mhz, &busy);
		if (last_busy != 0 && busy > last_busy) {
			uint64_t busy_ns = (busy - last_busy) * 10000ull / 192ull;

			gpu_pct = (uint32_t)(busy_ns * 100ull / dt_ns);
			if (gpu_pct > 100) {
				gpu_pct = 100;
			}
		} else {
			gpu_pct = 0;
		}
		last_busy = busy;
		cpu_mhz = hakios_cpu_mhz_now();
		cpu_pct = hakios_cpu_busy_pct();
		cpu_tdeg = (uint32_t)(hakios_thermal_hottest_tenths() / 10);
		gpu_tdeg = (uint32_t)(hakios_gpu_temp_tenths() / 10);
		pwr_mw = hakios_battery_power_mw(&pwr_mv, &pwr_ma, &pwr_chg);
	}
	snprintf(l1, sizeof(l1), "FPS %u", fps);
	snprintf(l2, sizeof(l2), "CPU %uM %u%% %uC", cpu_mhz, cpu_pct, cpu_tdeg);
	snprintf(l3, sizeof(l3), "GPU %uM %u%% %uC", gpu_mhz, gpu_pct, gpu_tdeg);
	if (pwr_mv > 0) {
		int amw = pwr_mw < 0 ? -pwr_mw : pwr_mw;
		snprintf(l4, sizeof(l4), "%s %d.%02dW", pwr_chg ? "CHG" : "PWR", amw / 1000, (amw % 1000) / 10);
	} else {
		snprintf(l4, sizeof(l4), "PWR --");
	}
	{
		uint32_t band_w = width < 24 * 6 * scale + 2 * pad ? width : 24 * 6 * scale + 2 * pad;
		uint32_t band_h = 4 * line_h + pad;

		for (uint32_t y = 0; y < band_h; y++) {
			uint32_t *row = fb + (u64)y * stride;

			for (uint32_t x = 0; x < band_w; x++) {
				row[x] = (row[x] >> 1) & 0x7f7f7f7fu;
			}
		}
		hud_text(fb, stride, pad, pad, l1, 0x00ffffffu, scale);
		hud_text(fb, stride, pad, pad + line_h, l2, 0x00ffffffu, scale);
		hud_text(fb, stride, pad, pad + 2 * line_h, l3, 0x00ffffffu, scale);
		hud_text(fb, stride, pad, pad + 3 * line_h, l4, pwr_chg ? 0x0055ff88u : 0x00ffd455u, scale);
		__asm__ volatile("dsb sy" ::: "memory");
	}
}
