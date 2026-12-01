/* Bounded lite0/IMX686 live stream. Included by hakios.umi_camera_dma.c.
 * Supports both one-shot diagnostic boots (cam=12) and on-demand multi-session
 * iOS Camera.app streaming (cam=5). As in instantnoodlep fpd_stream, a WM DONE
 * retires a buffer; do not hand a WRITING buffer to a reader, or re-prime a
 * slot held across uiomove(). */
#define LMI_MIN_FRAME_LINES  0x15f0u  /* 5616 lines (30 fps; longest AE = 11232 ~15 fps) */
#define LMI_DEF_FRAME_LINES  0x15f0u
#define LMI_MAX_FRAME_LINES  0xfff0u
#define LMI_AE_MARGIN        64u
#define LMI_DEF_EXP_LINES    0x15b0u
#define LMI_GAIN_UNITY       32u
#define LMI_GAIN_MAX         512u
#define LMI_DEF_GAIN         128u     /* 4x initial gain */
#define LMI_LINE_NS          5935u    /* 1e9 / (120 * 0x057c) */
#define LMI_CLOSE_GRACE_MS   400u
#define LMI_IDLE_READ_MS     15000u

static LCK_GRP_DECLARE(lmi_preview_grp, "lmi-camera-stream");
static LCK_MTX_DECLARE(lmi_preview_lock, &lmi_preview_grp);
static struct {
	enum { LMI_FREE, LMI_WRITING, LMI_READY, LMI_READING } state;
	uint64_t sequence, timestamp;
	uint32_t sample_hash;
	uint32_t frame_lines, exp_lines, gain, focus;
} lmi_slots[3];
static bool lmi_ios_mode;
static bool lmi_stream_ended;
static bool lmi_streaming;
static bool lmi_broken;
static bool lmi_wanted;
static bool lmi_leaving;
static unsigned lmi_open_count;
static unsigned lmi_readers;
static uint64_t lmi_global_seq;
static uint64_t lmi_last_given;
static uint64_t lmi_idle_deadline;

static uint32_t lmi_cur_frame_lines = LMI_DEF_FRAME_LINES;
static uint32_t lmi_cur_exp_lines = LMI_DEF_EXP_LINES;
static uint32_t lmi_cur_gain = LMI_DEF_GAIN;
static uint32_t lmi_req_frame_lines = LMI_DEF_FRAME_LINES;
static uint32_t lmi_req_exp_lines = LMI_DEF_EXP_LINES;
static uint32_t lmi_req_gain = LMI_DEF_GAIN;
static uint32_t lmi_applied_frame_lines = LMI_DEF_FRAME_LINES;
static uint32_t lmi_applied_exp_lines = LMI_DEF_EXP_LINES;
static uint32_t lmi_applied_gain = LMI_DEF_GAIN;
static bool lmi_ae_pending;
static unsigned lmi_ae_countdown;

static bool lmi_af_supported;
static uint32_t lmi_cur_focus = HAKIOS_CAMERA_NO_FOCUS;
static uint32_t lmi_req_focus = 300u;
static uint32_t lmi_applied_focus = 300u;
static bool lmi_af_pending;
static unsigned lmi_af_countdown;

extern int lmi_imx686_set_ae(uint32_t frame_lines, uint32_t exp_lines, uint32_t gain_q32);
extern int lmi_imx686_set_focus(uint32_t pos);

static vm_offset_t
lmi_slot_addr(unsigned i)
{
	return ud.memory + 4096 + (vm_offset_t)i * ud.slot_pitch;
}

static void
lmi_prime_slot(unsigned i)
{
	vm_offset_t va = lmi_slot_addr(i);
	if (lmi_ios_mode) {
		/* Fast path for 30fps live preview: guard tail (65 KB) + 16 sentinel lines,
		 * clean touched lines, and invalidate payload without 3.8 MB memset/flush. */
		size_t img_bytes = (size_t)ud.stride * ud.height;
		for (unsigned s = 0; s < 16; ++s) {
			unsigned y = (s * ud.height) / 16u;
			vm_offset_t lp = va + (vm_offset_t)y * ud.stride;
			memset((void *)lp, 0xa5, 64);
			dcache(lp & ~(vm_offset_t)63u, 128);
		}
		memset((void *)(va + img_bytes), 0x5a, ud.slot_pitch - img_bytes);
		dcache(va + (img_bytes & ~(size_t)63u), ud.slot_pitch - (img_bytes & ~(size_t)63u));
		dcache_inv(va, img_bytes);
		return;
	}
	memset((void *)va, 0xa5, ud.stride * ud.height);
	/* Guard bytes are 0x5a (not zero-valued image data). */
	memset((void *)(va + ud.stride * ud.height), 0x5a, ud.slot_pitch - ud.stride * ud.height);
	dcache(va, ud.slot_pitch);
}

static bool
lmi_slot_intact(unsigned i, uint32_t *hash)
{
	const uint8_t *p = (const uint8_t *)lmi_slot_addr(i);
	unsigned linebytes = ud.width * 10 / 8;
	uint32_t sig = 2166136261u;
	if (lmi_ios_mode) {
		dcache_inv((vm_offset_t)p, ud.slot_pitch);
		const uint64_t *g = (const uint64_t *)(p + (size_t)ud.stride * ud.height);
		size_t gn = (ud.slot_pitch - (size_t)ud.stride * ud.height) / sizeof(uint64_t);
		for (size_t n = 0; n < gn; ++n) {
			if (g[n] != 0x5a5a5a5a5a5a5a5aULL) return false;
		}
		bool any_written = false;
		for (unsigned s = 0; s < 16; ++s) {
			unsigned y = (s * ud.height) / 16u;
			const uint8_t *line = p + (size_t)y * ud.stride;
			for (unsigned x = 0; x < 64; ++x) {
				if (line[x] != 0xa5) { any_written = true; break; }
			}
			for (unsigned x = 0; x < linebytes; x += 127) sig = (sig ^ line[x]) * 16777619u;
		}
		if (!any_written) return false;
		*hash = sig;
		return true;
	}
	dcache((vm_offset_t)p, ud.slot_pitch);
	for (unsigned n = ud.stride * ud.height; n < ud.slot_pitch; ++n)
		if (p[n] != 0x5a) return false;
	for (unsigned y = 0; y < ud.height; ++y) {
		const uint8_t *line = p + y * ud.stride;
		unsigned x = 0;
		while (x < linebytes && line[x] == 0xa5) ++x;
		if (x == linebytes) return false;
		for (x = 0; x < linebytes; x += 127) sig = (sig ^ line[x]) * 16777619u;
	}
	*hash = sig;
	return true;
}

void
lmi_ios_enable(void)
{
	lck_mtx_lock(&lmi_preview_lock);
	lmi_ios_mode = true;
	lck_mtx_unlock(&lmi_preview_lock);
}

void
lmi_ios_get_ae(uint32_t *fl, uint32_t *exp, uint32_t *gain)
{
	lck_mtx_lock(&lmi_preview_lock);
	lmi_cur_frame_lines = lmi_applied_frame_lines = lmi_req_frame_lines;
	lmi_cur_exp_lines = lmi_applied_exp_lines = lmi_req_exp_lines;
	lmi_cur_gain = lmi_applied_gain = lmi_req_gain;
	lmi_ae_pending = false;
	lmi_ae_countdown = 0;
	if (fl) *fl = lmi_cur_frame_lines;
	if (exp) *exp = lmi_cur_exp_lines;
	if (gain) *gain = lmi_cur_gain;
	lck_mtx_unlock(&lmi_preview_lock);
}

void
lmi_ios_set_af_state(bool supported, uint32_t pos)
{
	lck_mtx_lock(&lmi_preview_lock);
	lmi_af_supported = supported;
	if (supported) {
		lmi_cur_focus = lmi_req_focus = lmi_applied_focus = MIN(pos, 1023u);
	} else {
		lmi_cur_focus = HAKIOS_CAMERA_NO_FOCUS;
	}
	lmi_af_pending = false;
	lmi_af_countdown = 0;
	lck_mtx_unlock(&lmi_preview_lock);
}

bool
lmi_ios_wait_wanted(void)
{
	lck_mtx_lock(&lmi_preview_lock);
	while ((!lmi_wanted || lmi_broken) && !lmi_leaving) {
		(void)msleep(&lmi_wanted, &lmi_preview_lock, PZERO, "lmi-cam-idle", NULL);
	}
	bool go = !lmi_leaving;
	lck_mtx_unlock(&lmi_preview_lock);
	return go;
}

void
lmi_ios_note_session_end(bool fatal, bool backoff)
{
	lck_mtx_lock(&lmi_preview_lock);
	if (fatal) {
		lmi_broken = true;
		lmi_stream_ended = true;
		lmi_wanted = false;
	} else if (backoff) {
		if (lmi_open_count == 0) {
			lmi_wanted = false;
		}
	}
	wakeup(lmi_slots);
	lck_mtx_unlock(&lmi_preview_lock);
}

void
lmi_ios_request_quiesce(void)
{
	if ((__builtin_arm_rsr64("DAIF") & 0xc0) != 0) {
		__atomic_store_n(&lmi_leaving, true, __ATOMIC_RELEASE);
		return;
	}
	lck_mtx_lock(&lmi_preview_lock);
	lmi_leaving = true;
	wakeup(&lmi_wanted);
	wakeup(lmi_slots);
	lck_mtx_unlock(&lmi_preview_lock);
}

static int
lmi_preview_open(void)
{
	lck_mtx_lock(&lmi_preview_lock);
	if (!lmi_ios_mode) {
		lck_mtx_unlock(&lmi_preview_lock);
		return 0;
	}
	lmi_open_count++;
	if (lmi_open_count == 1) {
		lmi_last_given = 0;
		lmi_cur_frame_lines = lmi_req_frame_lines = lmi_applied_frame_lines = LMI_DEF_FRAME_LINES;
		lmi_cur_exp_lines = lmi_req_exp_lines = lmi_applied_exp_lines = LMI_DEF_EXP_LINES;
		lmi_cur_gain = lmi_req_gain = lmi_applied_gain = LMI_DEF_GAIN;
		lmi_ae_pending = false;
		lmi_ae_countdown = 0;
		lmi_af_pending = false;
		lmi_af_countdown = 0;
	}
	clock_interval_to_deadline(LMI_IDLE_READ_MS, NSEC_PER_MSEC, &lmi_idle_deadline);
	lmi_wanted = !lmi_broken && !lmi_leaving;
	wakeup(&lmi_wanted);
	unsigned cnt = lmi_open_count;
	bool broken = lmi_broken;
	lck_mtx_unlock(&lmi_preview_lock);
	static unsigned opens;
	unsigned n = __atomic_add_fetch(&opens, 1, __ATOMIC_RELAXED);
	if (n <= 12) hakios_tl("lmi-cam: open #%u count=%u broken=%u\n", n, cnt, broken);
	return 0;
}

static int
lmi_preview_close(void)
{
	lck_mtx_lock(&lmi_preview_lock);
	if (!lmi_ios_mode) {
		lck_mtx_unlock(&lmi_preview_lock);
		return 0;
	}
	if (lmi_open_count > 0) lmi_open_count--;
	unsigned cnt = lmi_open_count;
	wakeup(&lmi_wanted);
	wakeup(lmi_slots);
	lck_mtx_unlock(&lmi_preview_lock);
	static unsigned closes;
	unsigned n = __atomic_add_fetch(&closes, 1, __ATOMIC_RELAXED);
	if (n <= 12) hakios_tl("lmi-cam: close #%u count=%u\n", n, cnt);
	return 0;
}

static int
lmi_preview_write(struct uio *uio)
{
	struct hakios_camera_command c;
	if (!lmi_ios_mode) return 0;
	if (uio_resid(uio) < (user_ssize_t)sizeof(c)) return EINVAL;
	int error = uiomove(&c, sizeof(c), uio);
	if (error) return error;
	uint8_t discard[256];
	size_t rem = MIN((size_t)c.bytes, (size_t)uio_resid(uio));
	while (rem > 0) {
		size_t chunk = MIN(rem, sizeof(discard));
		if ((error = uiomove(discard, chunk, uio)) != 0) return error;
		rem -= chunk;
	}
	if (c.command == HAKIOS_CAMERA_EXPOSURE) {
		lck_mtx_lock(&lmi_preview_lock);
		uint32_t fl = c.c ? c.c : LMI_MIN_FRAME_LINES;
		if (fl < LMI_MIN_FRAME_LINES) fl = LMI_MIN_FRAME_LINES;
		if (fl > LMI_MAX_FRAME_LINES) fl = LMI_MAX_FRAME_LINES;
		uint32_t exp = c.a ? c.a : 1u;
		if (exp + LMI_AE_MARGIN > fl) {
			if (exp + LMI_AE_MARGIN <= LMI_MAX_FRAME_LINES) fl = exp + LMI_AE_MARGIN;
			else exp = fl - LMI_AE_MARGIN;
		}
		uint32_t g = c.b ? c.b : LMI_GAIN_UNITY;
		if (g < LMI_GAIN_UNITY) g = LMI_GAIN_UNITY;
		if (g > LMI_GAIN_MAX) g = LMI_GAIN_MAX;
		lmi_req_frame_lines = fl;
		lmi_req_exp_lines = exp;
		lmi_req_gain = g;
		lmi_ae_pending = true;
		lck_mtx_unlock(&lmi_preview_lock);
	} else if (c.command == HAKIOS_CAMERA_FOCUS) {
		lck_mtx_lock(&lmi_preview_lock);
		if (lmi_af_supported) {
			lmi_req_focus = MIN(c.a, 1023u);
			lmi_af_pending = true;
		}
		lck_mtx_unlock(&lmi_preview_lock);
	}
	return 0;
}

static int
lmi_preview_read(struct uio *uio)
{
	struct hakios_camera_frame f = {0};
	if (uio_resid(uio) < (user_ssize_t)sizeof(f)) return EINVAL;
	const bool head_only = uio_resid(uio) == sizeof(f);
	int chosen = -1;
	lck_mtx_lock(&lmi_preview_lock);
	if (lmi_ios_mode) {
		clock_interval_to_deadline(LMI_IDLE_READ_MS, NSEC_PER_MSEC, &lmi_idle_deadline);
		if (!lmi_wanted && !lmi_broken && !lmi_leaving) {
			lmi_wanted = true;
			wakeup(&lmi_wanted);
		}
	}
	for (unsigned tries = 0; tries < 10; ++tries) {
		for (int i = 0; i < 3; ++i) {
			if (lmi_slots[i].state == LMI_READY && (head_only || lmi_slots[i].sequence > lmi_last_given) &&
			    (chosen < 0 || lmi_slots[i].sequence > lmi_slots[chosen].sequence)) chosen = i;
		}
		if (chosen >= 0 || (lmi_ios_mode ? (lmi_broken || lmi_leaving) : lmi_stream_ended)) break;
		struct timespec ts = {0, 100 * NSEC_PER_MSEC};
		int e = msleep(lmi_slots, &lmi_preview_lock, PZERO | PCATCH, "lmi-frame", &ts);
		if (e && e != EWOULDBLOCK) { lck_mtx_unlock(&lmi_preview_lock); return e; }
	}
	if (chosen < 0) {
		int e = (lmi_ios_mode ? (lmi_broken || lmi_leaving) : lmi_stream_ended) ? EIO : EAGAIN;
		lck_mtx_unlock(&lmi_preview_lock); return e;
	}
	lmi_slots[chosen].state = LMI_READING;
	lmi_readers++;
	f.sequence = lmi_slots[chosen].sequence;
	f.time = lmi_slots[chosen].timestamp;
	uint32_t hash = lmi_slots[chosen].sample_hash;
	uint32_t s_fl = lmi_slots[chosen].frame_lines;
	uint32_t s_exp = lmi_slots[chosen].exp_lines;
	uint32_t s_gain = lmi_slots[chosen].gain;
	uint32_t s_focus = lmi_slots[chosen].focus;
	bool ios = lmi_ios_mode;
	if (!head_only) lmi_last_given = f.sequence;
	lck_mtx_unlock(&lmi_preview_lock);
	memcpy(f.magic, HAKIOS_CAMERA_MAGIC, 8);
	f.header_bytes = sizeof(f); f.width = ud.width; f.height = ud.height; f.stride = ud.stride;
	f.format = 1; f.bayer = 0; f.black = 64; f.sensor = 1;
	if (ios) {
		f.frame_lines = s_fl;
		f.frame_lines_min = LMI_MIN_FRAME_LINES;
		f.frame_lines_max = LMI_MAX_FRAME_LINES;
		f.exposure_lines = s_exp;
		f.margin = LMI_AE_MARGIN;
		f.line_ns = LMI_LINE_NS;
		f.gain = s_gain;
		f.gain_unity = LMI_GAIN_UNITY;
		f.gain_max = LMI_GAIN_MAX;
		f.focus = s_focus;
	} else {
		f.frame_lines = f.frame_lines_min = f.frame_lines_max = 0x57c;
		f.exposure_lines = 0x53c; f.margin = 64; f.line_ns = 1000000000u / (120u * 0x57c);
		f.gain = f.gain_unity = f.gain_max = 1;
		f.focus = HAKIOS_CAMERA_NO_FOCUS;
	}
	int error = uiomove(&f, sizeof(f), uio);
	if (!error && !head_only) {
		const size_t bytes = (size_t)ud.stride * ud.height;
		const size_t n = MIN(bytes, (size_t)uio_resid(uio));
		error = uiomove((void *)lmi_slot_addr(chosen), n, uio);
		if (!error && n == bytes) {
			static unsigned receipts;
			unsigned count = __atomic_add_fetch(&receipts, 1, __ATOMIC_RELAXED);
			if (count <= 6 || count % 300 == 0) {
				char name[32] = {0}; proc_selfname(name, sizeof(name));
				hakios_tl("lmi-id-v1 preview read proc=%s seq=%llu slot=%d hash=%08x exp=%u/%u g=%u af=%#x\n",
				    name, f.sequence, chosen, hash, f.exposure_lines, f.frame_lines, f.gain, f.focus);
			}
		}
	}
	lck_mtx_lock(&lmi_preview_lock);
	lmi_slots[chosen].state = LMI_READY;
	if (lmi_readers > 0 && --lmi_readers == 0) wakeup(&lmi_readers);
	wakeup(lmi_slots);
	lck_mtx_unlock(&lmi_preview_lock);
	return error;
}

static int
lmi_preview_pump(unsigned ms, int (*standby)(void))
{
	uint64_t deadline = 0, sess_seq = 0, last_sof = 0, close_deadline = 0;
	bool was_closed = false;
	int err = 0, cur = 0;
	const char *stop_reason = "done";

	lck_mtx_lock(&lmi_preview_lock);
	bool ios = lmi_ios_mode;
	for (int i = 0; i < 3; ++i) {
		lmi_slots[i].state = LMI_FREE;
		lmi_slots[i].sequence = 0;
	}
	lmi_slots[0].state = LMI_WRITING;
	lmi_streaming = true;
	lck_mtx_unlock(&lmi_preview_lock);

	if (!ios) {
		clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	}

	for (;;) {
		uint64_t now = mach_absolute_time();
		if (!ios) {
			if (now >= deadline) break;
		} else {
			bool stop = false;
			lck_mtx_lock(&lmi_preview_lock);
			if (lmi_leaving || lmi_broken) {
				stop = true; stop_reason = lmi_leaving ? "quiesce" : "broken";
			} else if (lmi_open_count == 0) {
				if (!was_closed) {
					was_closed = true;
					clock_interval_to_deadline(LMI_CLOSE_GRACE_MS, NSEC_PER_MSEC, &close_deadline);
				} else if (now >= close_deadline) {
					stop = true; stop_reason = "closed"; lmi_wanted = false;
				}
			} else {
				was_closed = false;
				if (now >= lmi_idle_deadline) {
					stop = true; stop_reason = "idle-read"; lmi_wanted = false;
				}
			}
			lck_mtx_unlock(&lmi_preview_lock);
			if (stop) break;
		}

		uint32_t irq = dr(ud.ife, 0x1a28);
		if ((dr(ud.cb, 0x58) & UD_FSR_FAULT) || (irq & 0xc0000000u) || dr(ud.csid, 0x164) || dr(ud.csid, 0x168)) {
			err = EIO; stop_reason = "hw-fault"; break;
		}
		if (!(irq & (1u << 4))) { delay_for_interval(ios ? 2 : 1, NSEC_PER_MSEC); continue; }
		uint64_t completed = mach_absolute_time();
		uint64_t sof = (uint64_t)dr(ud.csid, 0x294) << 32 | dr(ud.csid, 0x290);
		dw(ud.ife, 0x1a20, irq); dw(ud.ife, 0x1a30, 1);

		int next = -1;
		bool do_ae = false, do_af = false;
		uint32_t req_fl = 0, req_exp = 0, req_gain = 0, req_focus = 0;
		uint32_t cap_fl = 0, cap_exp = 0, cap_gain = 0, cap_focus = HAKIOS_CAMERA_NO_FOCUS;
		lck_mtx_lock(&lmi_preview_lock);
		for (int i = 0; i < 3; ++i) {
			if (i == cur || lmi_slots[i].state == LMI_READING) continue;
			if (next < 0 || lmi_slots[i].sequence < lmi_slots[next].sequence) next = i;
		}
		if (next >= 0) lmi_slots[next].state = LMI_WRITING;
		cap_fl = lmi_cur_frame_lines;
		cap_exp = lmi_cur_exp_lines;
		cap_gain = lmi_cur_gain;
		cap_focus = lmi_af_supported ? lmi_cur_focus : HAKIOS_CAMERA_NO_FOCUS;
		if (ios && lmi_ae_pending) {
			do_ae = true;
			req_fl = lmi_req_frame_lines;
			req_exp = lmi_req_exp_lines;
			req_gain = lmi_req_gain;
			lmi_ae_pending = false;
		}
		if (ios && lmi_af_pending && lmi_af_supported) {
			do_af = true;
			req_focus = lmi_req_focus;
			lmi_af_pending = false;
		}
		lck_mtx_unlock(&lmi_preview_lock);
		if (next < 0) continue;

		lmi_prime_slot(next);
		dw(ud.ife, 0x1c04, (uint32_t)(UD_IOVA + 4096 + next * ud.slot_pitch)); dw(ud.ife, 0x20, 1);
		if (do_ae && lmi_imx686_set_ae(req_fl, req_exp, req_gain) == 0) {
			lck_mtx_lock(&lmi_preview_lock);
			lmi_applied_frame_lines = req_fl;
			lmi_applied_exp_lines = req_exp;
			lmi_applied_gain = req_gain;
			lmi_ae_countdown = 1;
			lck_mtx_unlock(&lmi_preview_lock);
		}
		if (do_af && lmi_imx686_set_focus(req_focus) == 0) {
			lck_mtx_lock(&lmi_preview_lock);
			lmi_applied_focus = req_focus;
			lmi_af_countdown = 1;
			lck_mtx_unlock(&lmi_preview_lock);
		}

		uint32_t hash = 0;
		if (!lmi_slot_intact(cur, &hash)) {
			hakios_tl("lmi-id-v1 preview invalid buffer at slot=%d completed=%llu\n", cur, sess_seq);
			err = EIO; stop_reason = "guard"; break;
		}
		if (sof && sof != last_sof) {
			lck_mtx_lock(&lmi_preview_lock);
			uint64_t gseq = ++lmi_global_seq;
			++sess_seq;
			lmi_slots[cur].sequence = gseq;
			lmi_slots[cur].timestamp = completed;
			lmi_slots[cur].sample_hash = hash;
			lmi_slots[cur].frame_lines = cap_fl;
			lmi_slots[cur].exp_lines = cap_exp;
			lmi_slots[cur].gain = cap_gain;
			lmi_slots[cur].focus = cap_focus;
			lmi_slots[cur].state = LMI_READY;
			if (lmi_ae_countdown > 0 && --lmi_ae_countdown == 0) {
				lmi_cur_frame_lines = lmi_applied_frame_lines;
				lmi_cur_exp_lines = lmi_applied_exp_lines;
				lmi_cur_gain = lmi_applied_gain;
			}
			if (lmi_af_countdown > 0 && --lmi_af_countdown == 0) {
				lmi_cur_focus = lmi_applied_focus;
			}
			wakeup(lmi_slots);
			lck_mtx_unlock(&lmi_preview_lock);
			if (sess_seq == 1) lmi_camdev_make();
			if (sess_seq <= 4 || sess_seq % 300 == 0) {
				hakios_tl("lmi-id-v1 preview capture seq=%llu (sess=%llu) sof=%llu slot=%d hash=%08x\n",
				    gseq, sess_seq, sof, cur, hash);
			}
			last_sof = sof;
		} else {
			lck_mtx_lock(&lmi_preview_lock);
			lmi_slots[cur].state = LMI_FREE;
			lck_mtx_unlock(&lmi_preview_lock);
		}
		cur = next;
	}

	int stopped = standby(), released = umi_camera_sensor_release();
	lck_mtx_lock(&lmi_preview_lock);
	lmi_streaming = false;
	if (!ios) {
		lmi_stream_ended = true;
	} else {
		while (lmi_readers > 0) {
			(void)msleep(&lmi_readers, &lmi_preview_lock, PZERO, "lmi-drain", NULL);
		}
		for (int i = 0; i < 3; ++i) {
			lmi_slots[i].state = LMI_FREE;
			lmi_slots[i].sequence = 0;
		}
	}
	wakeup(lmi_slots);
	lck_mtx_unlock(&lmi_preview_lock);
	hakios_tl("lmi-id-v1 preview stopped reason=%s captures=%llu err=%d standby=%d release=%d fault=%u\n",
	    stop_reason, sess_seq, err, stopped, released, ud.sensor_final_fault);
	if (ios) {
		return err ? err : stopped ? stopped : released ? released : (ud.sensor_final_fault ? EIO : 0);
	}
	return err ? err : stopped ? stopped : released ? released : (!ud.sensor_final_fault && sess_seq >= 3 ? 0 : EIO);
}
