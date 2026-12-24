/*
 * The phone's sound, step 3: what the audio DSP's services are told so that the speakers play.
 * Every address and number below belongs to the POCO X5 Pro (redwood), and nothing here happens
 * unless boot-arg sound=N asks for it, with adsp=1 (hakios.adsp.c), which starts the DSP and
 * calls hakios_sound_dsp_up() once its audio services are up.
 *
 * Under Android the speakers' sound goes from the audio server through three of the DSP's
 * services: ASM, a stream the samples are written into; ADM, the matrix that routes a stream to
 * a device path ("COPP"); and AFE, the port at the SoC's interface. The two amplifiers
 * (hakios.speaker.c) sit on the primary TDM interface, which the DSP runs: Android's
 * PRI_TDM_RX_0, AFE port 0x9000 in group 0x9100 (with 0x9002, unused). The samples themselves
 * lie in memory of ours that the DSP reads through the application processors' SMMU, as
 * stream 0x1801 (Android: qcom,msm-audio-ion, iommus <&apps_smmu 0x1801 0>, its addresses from
 * 0x10000000, and the stream's low four bits in bits 32 to 35 of every address the DSP is given:
 * qcom,smmu-sid-mask 0xf, msm_audio_ion.c).
 *
 *   sound=1  the port: the TDM pins to the interface, the interface's bit clock, the group, the
 *            port, started; whether the bit clock and the frame sync then toggle at the pins is
 *            looked at; held for sound_secs (default 3), then everything stopped and put back
 *   sound=2  ... and a stream: our memory shown to the DSP through the SMMU, a device path
 *            (ADM) to the port, an ASM stream routed to it, and a test tone -- 1 kHz at -20 dBFS,
 *            both channels -- written into it for sound_secs (at most 3); the DSP's "written"
 *            events say whether it takes the samples at 48 kHz. The amplifiers stay off.
 *   sound=3  ... and the amplifiers, with the tone playing: set up as Android's driver sets them
 *            up, started once the clock runs, faded in to sound_below eighths of a dB under
 *            Android's own level (default 160: 20 dB under, the least it may be is 0), faded
 *            out and powered down at the end. Audible.
 *   sound=4  what iOS plays (/dev/hakios-audio, hakios.audio.c), until the run ends: the port
 *            and the stream as above, kept running (silence when iOS writes nothing); the
 *            amplifiers set up once and powered down, started and faded in (the driver's quick
 *            fade) whenever a write is not silence, stopped after three seconds of silence; their
 *            level is what is set on the plug-in's volume control (ioctl HAKIOS_AUDIO_SET_VOLUME):
 *            so far under sound_below, which stays the loudest, and at 0 they stay off. (iOS sets
 *            that control only once, to the top, and applies its volume to the samples itself --
 *            see userland/src/audio_plugin.c --; at its volume 0 it writes silence, and the
 *            amplifiers stay off for that too.) On their way the samples go through the speakers'
 *            guard (hakios.guard.c), in place of the DSP's speaker protection that Android has:
 *            sound_gain eighths of a dB of gain (default and most 96, 12 dB: iOS's own processing
 *            keeps its top that far under full scale), a high-pass filter, three averages of the
 *            power at the speakers and a peak limiter. sound_guard_as=N, for a test: the guard
 *            reckons the amplifiers N eighths of a dB under Android's level (louder than they are)
 *            and holds back as it would there -- with sound_below=720 (the amplifiers at -90 dB)
 *            what it does at the loudest can be seen in the log and the recording without a sound.
 *
 * The numbers are Android's own, from the phone's live device tree (qcom,msm-dai-tdm-pri-rx and
 * its port, the pins pri_tdm_*_active), its mixer paths (the speaker: PRI_TDM_RX_0 at 48 kHz,
 * two channels, S32_LE) and its kernel (Xiaomi's hakios-s-oss, techpack/audio: asoc/lahaina.c,
 * asoc/msm-dai-q6-v2.c, dsp/q6afe.c, dsp/q6adm.c, dsp/q6asm.c):
 *   - the bit clock: the interface's internal one (clock 0x200, "PRI_TDM_IBIT"), attribute 4
 *     ("invert, couple no", msm-dai-q6-v2.c's default; the tree names none), at 48000 x 32 bits x
 *     2 slots = 3.072 MHz -- the machine driver sets that rate itself (lahaina.c, which on redwood
 *     halves its four slots to two: "Using default tdm max slot: 4" in Android's log), not the
 *     tree's 1.536 MHz
 *   - the group: ports 0x9000 and 0x9002, two 32-bit slots, mask 3, 48 kHz
 *   - the port: two channels of 32 bits at 48 kHz, linear PCM; sync mode 0, sync source 1, data
 *     out 0, inverted sync 1, data delay 1; slot mapping: channels at byte offsets 0 and 4 (slot
 *     0, the amplifier at 0x35; slot 1, the one at 0x34), MSB-aligned
 *   - the pins: GPIO 97 (bit clock) and 100 (frame sync) function mi2s0, 8 mA, no pull, output
 *     high; 98 and 99 (data in and out) function mi2s0, 8 mA, no pull (pinctrl-yupik.c: function
 *     1 for all four)
 *   - the path: ADM's device open (version 5) for playback to port 0x9000 with no processing
 *     (topology 0x10312), two channels, 24 bits, 48 kHz; the stream: ASM session 1, stream 1,
 *     opened for writing linear PCM of 16 bits, no processing (0x10c68), routed to that path
 *
 * What is started is stopped, and what is written is put back, when the time is over -- or, if
 * the DSP is to be shut down earlier (the run's end), before that (hakios_sound_dsp_down()).
 * The amplifiers are powered down on a panic's way out (hakios_sound_quiesce()).
 *
 * Message layouts: the files above, and Linux's sound/soc/qcom/qdsp6/ (q6afe.c, q6adm.c,
 * q6asm.c); the SMMU: hakios.wifi.c, which does the same for the Wi-Fi's stream.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/hakios.audio.h>
extern void hakios_tl(const char *, ...) __printflike(1, 2);
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);

/* The SMMU's match registers and contexts are found free and taken by the Wi-Fi's start as well (hakios.wifi.c). */
extern lck_mtx_t hakios_smmu_lock;

static LCK_GRP_DECLARE(sound_lock_group, "hakios-sound");
static LCK_MTX_DECLARE(sound_lock, &sound_lock_group);  /* the path being set up or taken down */

static uint32_t level, seconds = 3, below = 240, pause_ms = 1000, gain = HAKIOS_GUARD_MAX_GAIN;
static uint32_t guard_as = UINT32_MAX;  /* boot-arg sound_guard_as=N: the guard reckons the amplifiers at most N under (a test) */
static char last_write[96] = "nothing written";

/* ---- what is said: to the loader's log as well, as it happens ---------------------------------------- */

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	return length;
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static uint64_t
now_us(void)
{
	uint64_t nanoseconds;

	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	return nanoseconds / 1000;
}

/* The time of day (UTC, as the host gave it: boot-arg epoch) and since the kernel began, for whoever listens. */
static void
say_when(const char *what)
{
	clock_sec_t secs;
	clock_usec_t usecs;
	uint64_t up = now_us();

	clock_get_calendar_microtime(&secs, &usecs);
	say("sound: %s at %02lu:%02lu:%02lu.%01u UTC (%llu.%01llu s after the kernel began)\n", what, (unsigned long)(secs / 3600 % 24),
	    (unsigned long)(secs / 60 % 60), (unsigned long)(secs % 60), (unsigned)(usecs / 100000), up / 1000000, up / 100000 % 10);
}

/* Time for the loader to note what has just been said, before something not yet seen to be harmless. */
static void
announce(const char *what)
{
	say("sound: %s\n", what);
	if (pause_ms) {
		sleep_ms(pause_ms);
	}
}

static uint32_t __attribute__((noinline))
rd(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}

static void __attribute__((noinline))
wr(vm_offset_t address, uint32_t value)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (value), "r" (address) : "memory");
}

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	value = rd(b->base + offset);
	say("sound: %s %s (%#x) = %#x\n", b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	say("sound: about to write %s %s at %#x: %#x\n", b->name, name, b->phys + offset, value);
	snprintf(last_write, sizeof(last_write), "wrote %#x to %s %s at %#x", value, b->name, name, b->phys + offset);
	wr(b->base + offset, value);
}

/* ---- the TDM pins ------------------------------------------------------------------------------------- */

/*
 * The WEST tile, where the MI2S pins live. sm8250's pin tables put 138/139/140/141 on WEST
 * (mi2s0_sck/data0/data1/ws) while 100/114/119/120 -- the amplifier's -- are NORTH; the two
 * tiles are different register blocks, and writing a WEST pin's number into NORTH's block is
 * what reset the phone twice. 0x0f100000 is WEST's base, 0x0f900000 is NORTH's.
 */
static struct block tlmm = { "pin controller (WEST tile)", 0x0f100000, 0x100000 };
#define GPIO_CFG(n)             (0x1000u * (n))         /* [1:0] pull, [5:2] function, [8:6] drive (mA / 2 - 1), [9] output */
#define GPIO_IO(n)              (0x1000u * (n) + 4)     /* bit 0 in, bit 1 out */
#define CFG_FUNC(n)             ((uint32_t)(n) << 2)       /* [5:2] the pin's function */
#define CFG_8MA                 (3u << 6)
#define CFG_OUTPUT              (1u << 9)

static const struct {
	unsigned pin;
	const char *name;
	uint32_t cfg, io;               /* Android's active state */
} tdm_pins[] = {
	/* lmi's TERT_MI2S: TLMM 133 sck, 135 ws, 134 sd0 (out), 137 sd1 (in), each 8 mA and
	 * bias-disable as the phone's own pinctrl says. The function number is mi2s2_*'s place in
	 * that pin's function table: 1 on gpio133/134/135, 3 on gpio137 (after sec_mi2s and audio_ref). */
	/* the tertiary MI2S (mi2s2): TLMM 133 sck, 135 ws, 134 sd0, 137 sd1 -- the pins the
	 * OnePlus 8 Pro's TFA9874s sit on, and the ones this phone's firmware already configures
	 * (cfg 0x2c4 = mi2s2, 8 mA, output, clock idle high). Function 1 on 133/134/135, 3 on 137. */
	{ 138, "gpio138 (bit clock)", CFG_FUNC(1) | CFG_8MA | CFG_OUTPUT, 2 },
	{ 141, "gpio141 (frame sync)", CFG_FUNC(1) | CFG_8MA | CFG_OUTPUT, 2 },
	{ 139, "gpio139 (data out)", CFG_FUNC(1) | CFG_8MA | CFG_OUTPUT, 0 },
	{ 140, "gpio140 (data in)", CFG_FUNC(1) | CFG_8MA, 0 },
};
#define TDM_PINS                (sizeof(tdm_pins) / sizeof(tdm_pins[0]))
static uint32_t found_cfg[TDM_PINS], found_io[TDM_PINS];
static bool pins_taken;
static bool started;          /* something of the sound path was really turned on */

static void
pins_on(void)
{
	for (unsigned i = 0; i < TDM_PINS; i++) {
		found_cfg[i] = get(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin));
		found_io[i] = get(&tlmm, tdm_pins[i].name, GPIO_IO(tdm_pins[i].pin));
	}
	pins_taken = true;
	started = true;
	for (unsigned i = 0; i < TDM_PINS; i++) {
		put(&tlmm, tdm_pins[i].name, GPIO_IO(tdm_pins[i].pin), tdm_pins[i].io);
		put(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin), tdm_pins[i].cfg);
	}
}

static void
pins_off(void)
{
	if (!pins_taken) {
		return;
	}
	for (unsigned i = 0; i < TDM_PINS; i++) {
		put(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin), found_cfg[i]);
		put(&tlmm, tdm_pins[i].name, GPIO_IO(tdm_pins[i].pin), found_io[i] & 2);
		get(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin));
	}
	pins_taken = false;
}

/* Whether a pin toggles: read many times as fast as it goes. */
static void
pin_activity(unsigned pin, const char *name, uint32_t *changes, uint32_t *ones)
{
	uint32_t last = rd(tlmm.base + GPIO_IO(pin)) & 1, reads = 20000;
	uint64_t began = now_us();

	*changes = *ones = 0;
	for (uint32_t i = 0; i < reads; i++) {
		uint32_t now = rd(tlmm.base + GPIO_IO(pin)) & 1;

		*changes += now != last;
		*ones += now;
		last = now;
	}
	say("sound: %s: %u changes and %u ones in %u reads (%llu us)\n", name, *changes, *ones, reads, now_us() - began);
}

/* ---- APR ------------------------------------------------------------------------------------------- */

#define APR_SVC_AFE             4
#define APR_SVC_ASM             7
#define APR_SVC_ADM             8
#define APR_BASIC_RSP_RESULT    0x000110e8u
#define APR_WAIT_MS             1000

static const char *
dsp_error(uint32_t status)
{
	static const char *const names[] = { "ok", "failed", "bad parameter", "unsupported", "version", "unexpected", "panic",
		                             "no resource", "bad handle", "already", "not ready", "pending", "busy", "aborted",
		                             "preempted", "continue", "immediate", "not implemented", "need more", "no memory",
		                             "not there" };

	return status < sizeof(names) / sizeof(names[0]) ? names[status] : "an error this does not know";
}

/*
 * One command, its answer waited for: true if the answer is the basic one with status 0, or the
 * opcode `wanted' (then in *answer).
 */
static bool
command(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint32_t length, uint32_t wanted,
    struct hakios_apr_answer *answer)
{
	struct hakios_apr_answer local;

	if (answer == NULL) {
		answer = &local;
	}
	snprintf(last_write, sizeof(last_write), "sent %s (opcode %#x)", what, opcode);
	if (!hakios_adsp_apr(service, port, 0, opcode, payload, length, APR_WAIT_MS, answer)) {
		say("sound: %s (opcode %#x to service %u, port %#x): NO ANSWER\n", what, opcode, service, port);
		return false;
	}
	if (answer->opcode == APR_BASIC_RSP_RESULT && answer->words[0] == opcode) {
		say("sound: %s: %s%s\n", what, answer->words[1] == 0 ? "done" : "REFUSED: ", answer->words[1] == 0 ? "" :
		    dsp_error(answer->words[1]));
		return answer->words[1] == 0 && wanted == 0;
	}
	if (wanted != 0 && answer->opcode == wanted) {
		return true;
	}
	say("sound: %s: an answer not expected: opcode %#x, %u bytes: %#x %#x\n", what, answer->opcode, answer->length,
	    answer->words[0], answer->words[1]);
	return false;
}

/* ---- AFE: the port ---------------------------------------------------------------------------------- */

#define AFE_PORT_CMD_DEVICE_START               0x000100e5u
#define AFE_PORT_CMD_DEVICE_STOP                0x000100e6u
#define AFE_PORT_CMD_SET_PARAM_V2               0x000100efu
#define AFE_SVC_CMD_SET_PARAM                   0x000100f3u
#define AFE_MODULE_AUDIO_DEV_INTERFACE          0x0001020cu
#define AFE_PARAM_ID_TDM_CONFIG                 0x0001029du
#define AFE_PARAM_ID_I2S_CONFIG                 0x0001020du
#define AFE_MODULE_TDM                          0x0001028au
#define AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG   0x00010297u
#define AFE_MODULE_GROUP_DEVICE                 0x00010254u
#define AFE_PARAM_ID_GROUP_DEVICE_ENABLE        0x00010256u
#define AFE_PARAM_ID_GROUP_DEVICE_TDM_CONFIG    0x0001029eu
#define AFE_MODULE_CLOCK_SET                    0x0001028fu
#define AFE_PARAM_ID_CLOCK_SET                  0x00010290u

/*
 * lmi: the speaker is on TERT_MI2S_RX, not on a TDM port.
 *
 * Android's own mixer paths settle it -- every playback path that ends at the speaker is
 * "TERT_MI2S_RX Audio Mixer MultiMediaN = 1" (mixer_paths.xml), and the phone's device tree puts
 * those four signals on TLMM 133/134/135/137 with function mi2s2_* (the numbers below come from
 * the sm8250 pin function tables). Behind them is an NXP TFA9874 on I2C bus 1 at 0x34, whose
 * container is /vendor/firmware/tfa98xx.cnt.
 *
 * (The SC7280 port this file came from has PRI_TDM_RX_0 -- 0x9000 -- on GPIO 97/100/98/99; a
 * TDM port's group, slot map and 32-bit slots mean nothing to an I2S port.)
 */
#define PORT_PRI_MI2S_RX        0x1000          /* PRIMARY_MI2S_RX: what lmi's mixer paths drive its TFA9874 on */
#define CLOCK_PRI_MI2S_IBIT     0x100           /* Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT */
#define CLOCK_COUPLE_NO         1
#define PORT_INVALID            0xffff
#define CLOCK_PRI_TDM_IBIT      0x200           /* (only the unused TDM path below names it) */
#define CLOCK_INVERT_COUPLE_NO  4
#define RATE                    48000
#define SLOTS                   2
#define SLOT_BITS               32
#define PORT_BITS               32              /* the mixer path's S32_LE */

struct afe_param {
	uint32_t module, param;
	uint16_t size, reserved;
} __attribute__((packed));

struct afe_clock_set {
	uint32_t version, id, hz;
	uint16_t attribute, root;
	uint32_t enable;
} __attribute__((packed));

struct afe_group_tdm {
	uint32_t version;
	uint16_t group, reserved;
	uint16_t ports[8];
	uint32_t channels, rate, bits;
	uint16_t slots, slot_bits;
	uint32_t slot_mask;
} __attribute__((packed));

struct afe_group_enable {
	uint16_t group, enable;
} __attribute__((packed));

struct afe_tdm {
	uint32_t version, channels, rate, bits;
	uint16_t data_format, sync_mode, sync_source, slots, data_out, invert_sync, data_delay, slot_bits;
	uint32_t slot_mask;
} __attribute__((packed));

struct afe_i2s {
	uint32_t version;
	uint16_t bits, channel_mode, stereo, ws_source;
	uint32_t rate;
	uint16_t data_format, reserved;
} __attribute__((packed));

struct afe_slot_mapping {
	uint32_t version;
	uint16_t channels, bits;
	uint32_t align;
	uint16_t offsets[8];
} __attribute__((packed));

/*
 * The service-level parameter's payload, exactly as Linux's q6afe.c builds it
 * (techpack/audio/dsp/q6afe.c, afe_svc_cmd_set_param_v1 + param_hdr_v3 of apr_audio-v2.h):
 *
 *   [payload_size: u32][module_id: u32][instance_id: u16][reserved: u16][param_id: u32]
 *   [param_size: u32][data...]
 *
 * The previous two attempts both put the module and the parameter in the wrong place: one after
 * twelve bytes of padding, one straight after the size word.
 */
struct afe_svc_param {
	uint32_t payload_size;          /* the 12 bytes below plus the data */
	uint32_t module_id;
	uint32_t param_id;
	uint32_t param_size;            /* the data alone */
} __attribute__((packed));

/* (q6afe.c's other form, with the instance id, kept for a run that wants to try it) */
struct afe_svc_param_v3 {
	uint32_t payload_size;
	uint32_t module_id;
	uint16_t instance_id;
	uint16_t reserved;
	uint32_t param_id;
	uint32_t param_size;
} __attribute__((packed));

/* A parameter for the AFE as a whole (its clocks, its groups): in the packet, not in shared memory. */
static bool
afe_service_param(const char *what, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	/* the layout the working OnePlus 8 Pro port uses: the size word, then the parameter header
	 * at offset 16, then the data -- the DSP on this SoC family accepts this one. */
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	uint32_t *head = (uint32_t *)packet;
	struct afe_param *h = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	head[0] = (uint32_t)sizeof(*h) + size;
	h->module = module;
	h->param = param;
	h->size = size;
	memcpy(packet + 16 + sizeof(*h), data, size);
	return command(what, APR_SVC_AFE, 0, AFE_SVC_CMD_SET_PARAM, packet, 16 + (uint32_t)sizeof(*h) + size, 0, NULL);
}

/* A parameter of the port. */
static bool
afe_port_param(const char *what, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	*(uint16_t *)packet = PORT_PRI_MI2S_RX;
	*(uint16_t *)(packet + 2) = (uint16_t)(sizeof(*p) + size);
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, 0, AFE_PORT_CMD_SET_PARAM_V2, packet, 16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

static bool clock_on, group_on, port_on;

static bool
afe_clock(bool on)
{
	struct afe_clock_set clock = { 1, CLOCK_PRI_MI2S_IBIT, RATE * 32 * 2, CLOCK_COUPLE_NO, 0, on };

	return afe_service_param(on ? "the PRI_MI2S bit clock (0x100) at 3.072 MHz, on" : "the MI2S bit clock, off",
	           AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
}

/*
 * Level 1's whole job: the pins are muxed and the interface's bit clock is running, and nothing
 * is asked of the DSP's ports or streams. It is the step that proves the four MI2S lines without
 * risking the port/stream commands -- which on lmi have taken the machine down before the log
 * could be read.
 */
static bool
afe_clock_only(void)
{
	clock_on = afe_clock(true);
	return clock_on;
}

/*
 * The port without the service-wide clock request.
 *
 * The service list came back from the DSP: AFE is 4, ASM 7, ADM 8 -- the numbers this file
 * already uses -- so the fault is not the service. The clock request is the one message left
 * that differs from what the port start does, and AFE_PORT_CMD_DEVICE_START is documented to
 * bring the interface's clock up with the port. This asks for the port alone.
 */
/*
 * Every candidate clock id, in one run: a refused one is answered with a status, and the machine
 * stays up (proved by level 7), so the whole list can be walked and the answer to each printed.
 */
static void
afe_clock_scan(void)
{
	static const uint32_t ids[] = {
		0x100, 0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107,
		0x108, 0x109, 0x10a, 0x10b, 0x10c, 0x10d, 0x10e, 0x10f,
		0x110, 0x111, 0x112, 0x113, 0x114, 0x115, 0x200, 0x201,
	};

	for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		struct afe_clock_set clock = { 1, ids[i], RATE * 32 * 2, CLOCK_COUPLE_NO, 0, 1 };
		char what[64];
		bool ok;

		snprintf(what, sizeof(what), "clock id %#x at %u Hz", ids[i], (unsigned)(RATE * 32 * 2));
		ok = afe_service_param(what, AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
		hakios_tl("sound: clock scan: id %#x -> %s\n", ids[i], ok ? "ACCEPTED" : "refused");
		if (ok) {
			/* leave the one that worked running */
			hakios_tl("sound: clock scan: THE INTERFACE CLOCK IS %#x\n", ids[i]);
			clock_on = true;
			return;
		}
	}
	hakios_tl("sound: clock scan: none of the ids were accepted\n");
}

/*
 * The clock through the port's own parameter command. AFE_PORT_CMD_SET_PARAM_V2 is the message
 * this DSP answers (the I2S configuration above used it); the service-wide command is refused
 * whatever the clock id. The words are the same struct afe_clock_set.
 */
static void
afe_clock_scan_port(void)
{
	static const uint32_t ids[] = { 0x100, 0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107,
		0x108, 0x109, 0x10a, 0x10b, 0x10c, 0x10d, 0x10e, 0x10f };

	for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		struct afe_clock_set clock = { 1, ids[i], RATE * 32 * 2, CLOCK_COUPLE_NO, 0, 1 };
		char what[72];
		bool ok;

		snprintf(what, sizeof(what), "port clock id %#x", ids[i]);
		ok = afe_port_param(what, AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
		hakios_tl("sound: port-clock scan: id %#x -> %s\n", ids[i], ok ? "ACCEPTED" : "refused");
		if (ok) {
			hakios_tl("sound: port-clock scan: THE INTERFACE CLOCK IS %#x (port-level)\n", ids[i]);
			clock_on = true;
			return;
		}
	}
	hakios_tl("sound: port-clock scan: no id accepted through the port either\n");
}

/*
 * The I2S interface's own fields, walked in one run.
 *
 * The port accepts its configuration and the DSP accepts the clock (id 0x100), but no bit clock
 * reaches the pins. The three fields whose meanings were never checked against this DSP are
 * channel_mode, ws_src and data_format -- the SC7280 port carried 2/1/0 -- so all eight
 * combinations are tried here, and after each one the pin is watched for edges.
 */
/*
 * The interface's channel_mode, walked with the port already running.
 *
 * The vendor's msm_dai_q6_mi2s_hw_params writes one of 1, 7, 8, 9, 10, 11, 17 into the field at
 * +0x132 -- the one this port carries as a plain 2, taken from the SC7280 port. The port is
 * started once here and every candidate is then sent, which keeps each combination down to two
 * messages (the configuration and the clock) so a whole sweep fits in one run.
 */
static void
afe_i2s_field_scan(void)
{
	static const uint16_t modes[] = { 1, 2, 7, 8, 9, 10, 11, 17, 3, 4, 5, 6 };
	uint16_t start[2] = { PORT_PRI_MI2S_RX, 0 };
	struct afe_clock_set clk = { 1, CLOCK_PRI_MI2S_IBIT, RATE * 32 * 2, CLOCK_COUPLE_NO, 0, 1 };

	(void)afe_port_param("scan: a starting configuration", AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_I2S_CONFIG,
	    &(struct afe_i2s){ 1, 24, 1, 1, 1, RATE, 0, 0 }, sizeof(struct afe_i2s));
	(void)command("scan: port start", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0, NULL);

	for (unsigned m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
		struct afe_i2s i2s = { 1, 24, modes[m], 1, 1, RATE, 0, 0 };
		uint32_t edges = 0, ones = 0;

		(void)afe_port_param("scan: configuration", AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_I2S_CONFIG, &i2s,
		    sizeof(i2s));
		(void)afe_port_param("scan: clock", AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &clk, sizeof(clk));
		pin_activity(138, "scan bit clock", &edges, &ones);
		hakios_tl("sound: mode scan: channel_mode %u -> gpio133 %u edges%s\n", modes[m], edges,
		    edges > 100 ? "   <== THE CLOCK RUNS" : "");
		if (edges > 100) {
			hakios_tl("sound: mode scan: CHANNEL_MODE %u IS THE ONE\n", modes[m]);
			return;
		}
	}
	hakios_tl("sound: mode scan: none of the modes put a clock on the pin\n");
}

static bool
afe_on_no_clock(void)
{
	struct afe_i2s i2s = { 1, 24, 1, 1, 1, RATE, 0, 0 };   /* SD0 (gpio139), stereo, WS internal */
	uint16_t start[2] = { PORT_PRI_MI2S_RX, 0 };

	hakios_tl("sound: no-clock: setting the port's I2S configuration\n");
	if (!afe_port_param("the port's I2S configuration", AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_I2S_CONFIG, &i2s,
	    sizeof(i2s))) {
		hakios_tl("sound: no-clock: the configuration was refused\n");
		return false;
	}
	hakios_tl("sound: no-clock: starting the port, no clock request\n");
	port_on = command("the port 0x1000, started", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0,
	    NULL);
	hakios_tl("sound: no-clock: %s\n", port_on ? "the port is running" : "the port did not start");
	return port_on;
}

static bool
afe_on(void)
{
	/*
	 * The OnePlus 8 Pro port's own sequence, which drives the same amplifiers on the same SoC
	 * family and was heard by its owner: the interface's bit clock first (service-level, id
	 * 0x104, 3.072 MHz, couple-no), then the port's I2S configuration, then the port's start.
	 */
	struct afe_i2s i2s = { 1, 24, 1, 1, 1, RATE, 0, 0 };   /* 24-bit, SD0 (gpio139), stereo, WS internal */
	struct afe_clock_set clk = { 1, CLOCK_PRI_MI2S_IBIT, RATE * 32 * 2, CLOCK_COUPLE_NO, 0, 1 };
	uint16_t start[2] = { PORT_PRI_MI2S_RX, 0 };

	announce("the DSP is asked for the MI2S bit clock, the port and its start (AFE)");
	clock_on = afe_service_param("the MI2S bit clock (0x104) at 3.072 MHz, on", AFE_MODULE_CLOCK_SET,
	    AFE_PARAM_ID_CLOCK_SET, &clk, sizeof(clk));
	hakios_tl("sound: the clock (service-level, id %#x): %s\n", CLOCK_PRI_MI2S_IBIT, clock_on ? "ACCEPTED" : "refused");
	if (!clock_on) {
		return false;
	}
	if (!afe_port_param("the port 0x1000: I2S, 24-bit, data line 0 (SD0), the SoC the master", AFE_MODULE_AUDIO_DEV_INTERFACE,
	    AFE_PARAM_ID_I2S_CONFIG, &i2s, sizeof(i2s))) {
		return false;
	}
	port_on = command("the port 0x1004, started", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0, NULL);
	return port_on;
}

static void
afe_off(void)
{
	uint16_t stop[2] = { PORT_PRI_MI2S_RX, 0 };

	if (port_on) {
		command("the port 0x1000, stopped", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0, NULL);
		port_on = false;
	}
	clock_on = false;          /* (never asked for: see afe_on) */
}

/* ---- the DSP's view of our memory: stream 0x1801 of the SMMU ------------------------------------------- */

static struct block apps_smmu = { "apps smmu", 0x15000000, 0x2000 };
static struct block apps_smmu_second = { "apps smmu", 0, 0x1000 };              /* the second page: a word per context */
static struct block apps_smmu_context = { "apps smmu, the audio context", 0, 0x1000 };
#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR1           0x054
#define SMMU_SMR(n)             (0x800 + 4 * (n))       /* bit 31 valid, [30:16] mask, [14:0] stream */
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))       /* [17:16] 0 translate 1 bypass 2 fault, [7:0] context */
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CBA2R_64_BIT       1
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
#define PTE_ADDRESS             0x0000fffffffff000ull
#define AUDIO_PTE               (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)       /* as hakios.wifi.c's */

#define AUDIO_STREAM            0x1801
#define AUDIO_ADDRESSES         0x10000000ull   /* dt: qcom,iommu-dma-addr-pool of qcom,msm-audio-ion */
#define AUDIO_STREAM_BITS       (1ull << 32)    /* the stream's low bits (0x1801 & 0xf), where the DSP takes them from */

#define PERIODS                 8
#define PERIOD_FRAMES           960             /* 20 ms */
#define PERIOD_BYTES            (PERIOD_FRAMES * 4)
#define BUFFER_BYTES            (PERIODS * 4096)        /* a page each */
#define MIC_BYTES               (16 * 4096)             /* the microphones' (hakios.mic.c), behind the periods */
#define SHARED_BYTES            (BUFFER_BYTES + MIC_BYTES)
#define VOICE_MAILBOX_OFFSET    0x20000u                /* page 32..63 in the 2 MB L3 table (0x10020000..0x1003ffff) */
#define VOICE_MAILBOX_MAX_BYTES 0x40000u

static struct {
	bool found, on, passed;         /* passed: the boot chain lets the stream through untranslated */
	uint32_t page, pages, match, context, old_smr, old_s2cr, old_sctlr;
	vm_offset_t tables;             /* three of 4K: the root, one of the second level, one of the third */
} space;
static vm_offset_t buffer;              /* BUFFER_BYTES of ours, the periods (and MIC_BYTES behind them: the microphones') */
static uint64_t buffer_address;         /* as the DSP is to know it */
static uint64_t voice_mailbox_phys;
static uint32_t voice_mailbox_bytes;

static bool
space_find(void)
{
	bool used[256] = { false };
	uint32_t scr0 = get(&apps_smmu, "scr0", SMMU_SCR0), idr0 = get(&apps_smmu, "idr0", SMMU_IDR0);
	uint32_t idr1 = get(&apps_smmu, "idr1", SMMU_IDR1), matches = idr0 & 0xff, contexts = idr1 & 0xff;

	if (scr0 & 1u << 3) {
		say("sound: this SMMU numbers its streams with 16 bits, which nothing here is written for\n");
		return false;
	}
	space.page = idr1 >> 31 ? 0x10000 : 0x1000;
	space.pages = 2u << (idr1 >> 28 & 7);
	if (2 * space.pages * space.page != 0x100000) {
		say("sound: the SMMU says it has 2 x %u pages of %#x bytes, not a megabyte: its contexts are not looked for\n",
		    space.pages, space.page);
		return false;
	}
	space.match = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(apps_smmu.base + SMMU_SMR(n)), s2cr = rd(apps_smmu.base + SMMU_S2CR(n));
		uint32_t stream = smr & 0x7fff, mask = smr >> 16 & 0x7fff;

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if (((stream ^ AUDIO_STREAM) & ~mask) == 0) {
				say("sound: match register %u covers the audio stream already: stream %#x mask %#x, s2cr %#x\n", n,
				    stream, mask, s2cr);
				if ((s2cr >> 16 & 3) == 1) {
					space.passed = true;
					return true;
				}
				if (stream == AUDIO_STREAM && mask == 0 && (s2cr >> 16 & 3) == 0 && (s2cr & 0xff) < contexts) {
					uint32_t ctx = s2cr & 0xff;
					apps_smmu_second.phys = apps_smmu.phys + space.page;
					apps_smmu_context.phys = apps_smmu.phys + (space.pages + ctx) * space.page;
					if (apps_smmu_second.base == 0) {
						apps_smmu_second.base = ml_io_map(apps_smmu_second.phys, apps_smmu_second.size);
					}
					if (apps_smmu_context.base == 0) {
						apps_smmu_context.base = ml_io_map(apps_smmu_context.phys, apps_smmu_context.size);
					}
					if (apps_smmu_second.base != 0 && apps_smmu_context.base != 0 &&
					    rd(apps_smmu_second.base + SMMU_CBA2R(ctx)) == SMMU_CBA2R_64_BIT &&
					    rd(apps_smmu_second.base + SMMU_CBAR(ctx)) == SMMU_CBAR_STAGE_1 &&
					    rd(apps_smmu_context.base + SMMU_CB_TCR) == SMMU_TCR_39_BITS &&
					    rd(apps_smmu_context.base + SMMU_CB_MAIR0) == SMMU_MAIR0) {
						space.match = n;
						space.context = ctx;
						space.old_smr = 0;
						space.old_s2cr = 0x200ff;
						space.old_sctlr = rd(apps_smmu_context.base + SMMU_CB_SCTLR);
						space.found = true;
						say("sound: reclaiming stale match register %u / context %u from prior run\n", n, ctx);
						return true;
					}
				}
				say("sound: ... and does not let it through untranslated: it is somebody's, and is left alone\n");
				return false;
			}
		} else if (space.match == ~0u) {
			space.match = n;
			space.old_smr = smr;
			space.old_s2cr = s2cr;
		}
	}
	for (space.context = 0; space.context < contexts && used[space.context]; space.context++) {
	}
	if (space.match == ~0u || space.context >= contexts) {
		say("sound: the SMMU has no match register or no context left\n");
		return false;
	}
	apps_smmu_second.phys = apps_smmu.phys + space.page;
	apps_smmu_context.phys = apps_smmu.phys + (space.pages + space.context) * space.page;
	say("sound: the boot chain has set nothing up for stream %#x; free: match register %u (smr %#x, s2cr %#x) and context %u, at "
	    "%#x\n", AUDIO_STREAM, space.match, space.old_smr, space.old_s2cr, space.context, apps_smmu_context.phys);
	space.old_sctlr = get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR);
	if (space.old_sctlr & 1) {
		say("sound: CONTEXT %u IS SWITCHED ON although no stream is sent through it: it is somebody's, and is left alone\n",
		    space.context);
		return false;
	}
	space.found = true;
	return true;
}

static void
space_faults(void)
{
	uint32_t status, global;

	if (!space.on) {
		return;
	}
	status = rd(apps_smmu_context.base + SMMU_CB_FSR);
	global = rd(apps_smmu.base + SMMU_SGFSR);
	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		say("sound: the SMMU has refused the DSP nothing (context %u: fsr %#x; sgfsr 0)\n", space.context, status);
		return;
	}
	say("sound: THE SMMU HAS REFUSED A REQUEST: context %u: status %#x, address %#llx, syndrome %#x; the SMMU as a whole: status "
	    "%#x, stream %#x\n", space.context, status, (uint64_t)rd(apps_smmu_context.base + SMMU_CB_FAR + 4) << 32 |
	    rd(apps_smmu_context.base + SMMU_CB_FAR), rd(apps_smmu_context.base + SMMU_CB_FSYNR0), global,
	    rd(apps_smmu.base + SMMU_SGFSYNR1));
}

/* Our buffer behind the DSP's addresses from AUDIO_ADDRESSES on, through a context of ours. */
static bool
space_on(void)
{
	uint64_t *root, *second, *third, table_root;
	uint32_t smr = SMMU_SMR(space.match), s2cr = SMMU_S2CR(space.match), sees = 1u << 31 | AUDIO_STREAM;

	/*
	 * (the page tables are allocated once and reused: this runs at every first user of the DSP's buffers, and nothing frees
	 * the tables, so a new allocation each time would lose 12 KB of wired memory per recording or run)
	 */
	if (space.tables != 0) {
		bzero((void *)space.tables, 3 * 4096);
	} else if (kmem_alloc(kernel_map, &space.tables, 3 * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		space.tables = 0;
		return false;
	}
	root = (uint64_t *)space.tables;
	second = (uint64_t *)(space.tables + 4096);
	third = (uint64_t *)(space.tables + 8192);
	root[AUDIO_ADDRESSES >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	second[AUDIO_ADDRESSES >> 21 & 0x1ff] = kvtophys((vm_offset_t)third) | 3;
	for (unsigned page = 0; page < SHARED_BYTES / 4096; page++) {
		third[(AUDIO_ADDRESSES >> 12 & 0x1ff) + page] = kvtophys(buffer + 4096 * page) | AUDIO_PTE;
	}
	if (voice_mailbox_phys != 0 && voice_mailbox_bytes != 0) {
		for (uint32_t page = 0; page < voice_mailbox_bytes / 4096; page++) {
			third[((AUDIO_ADDRESSES + VOICE_MAILBOX_OFFSET) >> 12 & 0x1ff) + page] =
			    (voice_mailbox_phys + 4096ull * page) | AUDIO_PTE;
		}
	}
	for (vm_offset_t line = space.tables; line < space.tables + 3 * 4096; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	table_root = kvtophys(space.tables) | (uint64_t)space.context << 48;
	say("sound: THE SMMU IS ABOUT TO BE WRITTEN: context %u gets page tables of ours (root %#llx) for the %u KB of the periods and the microphones' "
	    "at %#llx, and match register %u sends stream %#x through it\n", space.context, table_root & PTE_ADDRESS,
	    SHARED_BYTES / 1024, AUDIO_ADDRESSES, space.match, AUDIO_STREAM);
	if (pause_ms) {
		sleep_ms(pause_ms);
	}
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, 0);
	put(&apps_smmu_second, "cba2r", SMMU_CBA2R(space.context), SMMU_CBA2R_64_BIT);
	put(&apps_smmu_second, "cbar", SMMU_CBAR(space.context), SMMU_CBAR_STAGE_1);
	put(&apps_smmu_context, "tcr2", SMMU_CB_TCR2, SMMU_TCR2);
	put(&apps_smmu_context, "tcr", SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0, (uint32_t)table_root);
	put(&apps_smmu_context, "ttbr0, high", SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32));
	put(&apps_smmu_context, "ttbr1, low", SMMU_CB_TTBR1, 0);
	put(&apps_smmu_context, "ttbr1, high", SMMU_CB_TTBR1 + 4, 0);
	put(&apps_smmu_context, "mair0", SMMU_CB_MAIR0, SMMU_MAIR0);
	put(&apps_smmu_context, "mair1", SMMU_CB_MAIR1, 0);
	put(&apps_smmu_context, "fsr", SMMU_CB_FSR, SMMU_FSR_ALL);
	put(&apps_smmu_context, "tlbiasid", SMMU_CB_TLBIASID, space.context);
	put(&apps_smmu_context, "tlbsync", SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; rd(apps_smmu_context.base + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			say("sound: the SMMU does not finish forgetting old translations\n");
			return false;
		}
		sleep_ms(1);
	}
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	space.on = true;
	put(&apps_smmu, "s2cr", s2cr, space.context);
	put(&apps_smmu, "smr", smr, sees);
	if (get(&apps_smmu, "smr", smr) != sees || (get(&apps_smmu, "s2cr", s2cr) & 0x300ff) != space.context ||
	    !(get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR) & 1) ||
	    get(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0) != (uint32_t)table_root) {
		say("sound: THE SMMU DID NOT TAKE WHAT WAS WRITTEN: stream %#x is not going through context %u\n", AUDIO_STREAM,
		    space.context);
		return false;
	}
	say("sound: THE AUDIO STREAM GOES THROUGH CONTEXT %u of the SMMU, with our page tables\n", space.context);
	return true;
}

static void
space_off(void)
{
	if (!space.on) {
		return;
	}
	space_faults();
	say("sound: the audio stream and context %u of the SMMU are put back as they were found\n", space.context);
	put(&apps_smmu, "smr", SMMU_SMR(space.match), space.old_smr);
	put(&apps_smmu, "s2cr", SMMU_S2CR(space.match), space.old_s2cr);
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, space.old_sctlr);
	get(&apps_smmu, "smr", SMMU_SMR(space.match));
	space.on = false;
}

/*
 * The DSP's view of our memory is one: the sound's periods and the microphones' buffers behind them
 * (hakios.mic.c), through the same stream and context. Whoever comes first sets it up, whoever
 * leaves last takes it down. user: 0 the sound, 1 the microphones. With hakios_smmu_lock held.
 */
static uint32_t space_users;

static bool
shared_get(unsigned user)
{
	if (space_users == 0) {
		if (buffer == 0 && kmem_alloc(kernel_map, &buffer, SHARED_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			buffer = 0;
			say("sound: no memory for the DSP's buffers\n");
			return false;
		}
		if (!space.found && !space.passed && !space_find()) {
			return false;
		}
		if (!space.passed && !space.on && !space_on()) {
			return false;
		}
		buffer_address = space.passed ? (kvtophys(buffer) | AUDIO_STREAM_BITS) : (AUDIO_ADDRESSES | AUDIO_STREAM_BITS);
		if (space.passed) {
			for (unsigned page = 1; page < SHARED_BYTES / 4096; page++) {
				if (kvtophys(buffer + 4096 * page) != kvtophys(buffer) + 4096 * page) {
					say("sound: the DSP's buffers are not one piece of memory, and the stream is not translated\n");
					return false;
				}
			}
		}
	}
	space_users |= 1u << user;
	return true;
}

static void
shared_put(unsigned user)
{
	if (!(space_users & 1u << user)) {
		return;
	}
	space_users &= ~(1u << user);
	if (space_users == 0) {
		space_off();
	}
}

bool
hakios_audio_dsp_memory(uintptr_t *memory, uint64_t *dsp_address, uint32_t *bytes)
{
	bool ok;

	lck_mtx_lock(&hakios_smmu_lock);
	ok = shared_get(1);
	lck_mtx_unlock(&hakios_smmu_lock);
	if (ok) {
		*memory = buffer + BUFFER_BYTES;
		*dsp_address = buffer_address + BUFFER_BYTES;
		*bytes = MIC_BYTES;
	}
	return ok;
}

void
hakios_audio_dsp_memory_put(void)
{
	lck_mtx_lock(&hakios_smmu_lock);
	shared_put(1);
	lck_mtx_unlock(&hakios_smmu_lock);
}

static bool
sound_map_voice_mailbox(uint64_t phys, uint32_t bytes, uint64_t *iova_out)
{
	if (phys == 0 || (phys & 0xfff) != 0 || bytes == 0 || (bytes & 0xfff) != 0 ||
	    bytes > VOICE_MAILBOX_MAX_BYTES || iova_out == NULL) {
		return false;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	voice_mailbox_phys = phys;
	voice_mailbox_bytes = bytes;
	if (!space.passed && !space.on) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	if (space.passed) {
		lck_mtx_unlock(&hakios_smmu_lock);
		*iova_out = phys | AUDIO_STREAM_BITS;
		return true;
	}
	uint64_t *third = (uint64_t *)(space.tables + 8192);
	uint32_t base_idx = (uint32_t)((AUDIO_ADDRESSES + VOICE_MAILBOX_OFFSET) >> 12 & 0x1ff);
	for (uint32_t page = 0; page < bytes / 4096; page++) {
		third[base_idx + page] = (phys + 4096ull * page) | AUDIO_PTE;
		__asm__ volatile ("dc civac, %0" : : "r" (&third[base_idx + page]));
	}
	__asm__ volatile ("dsb sy");
	wr(apps_smmu_context.base + SMMU_CB_TLBIASID, space.context);
	wr(apps_smmu_context.base + SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; ms < 100 && (rd(apps_smmu_context.base + SMMU_CB_TLBSTATUS) & 1); ms++) {
		sleep_ms(1);
	}
	space_users |= 1u << 2;
	lck_mtx_unlock(&hakios_smmu_lock);
	*iova_out = (AUDIO_ADDRESSES + VOICE_MAILBOX_OFFSET) | AUDIO_STREAM_BITS;
	say("sound: mapped voice mailbox phys=%#llx bytes=%#x at adsp_iova=%#llx\n",
	    (unsigned long long)phys, bytes, (unsigned long long)*iova_out);
	return true;
}

/* ---- ADM and ASM: the path and the stream --------------------------------------------------------------- */

#define ADM_CMD_DEVICE_OPEN_V5                  0x00010326u
#define ADM_CMDRSP_DEVICE_OPEN_V5               0x00010329u
#define ADM_CMD_DEVICE_CLOSE_V5                 0x00010327u
#define ADM_CMD_MATRIX_MAP_ROUTINGS_V5          0x00010325u
#define ADM_PATH_PLAYBACK                       1
#define ADM_MATRIX_AUDIO_RX                     0
#define ADM_TOPOLOGY_NONE                       0x00010312u
#define ADM_BITS                                24

#define ASM_CMD_SHARED_MEM_MAP_REGIONS          0x00010d92u
#define ASM_CMDRSP_SHARED_MEM_MAP_REGIONS       0x00010d93u
#define ASM_CMD_SHARED_MEM_UNMAP_REGIONS        0x00010d94u
#define ASM_STREAM_CMD_OPEN_WRITE_V3            0x00010db3u
#define ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2        0x00010d98u
#define ASM_SESSION_CMD_RUN_V2                  0x00010daau
#define ASM_DATA_CMD_WRITE_V2                   0x00010dabu
#define ASM_DATA_EVENT_WRITE_DONE_V2            0x00010d99u
#define ASM_SESSION_EVENT_RX_UNDERFLOW          0x00010c17u
#define ASM_STREAM_CMD_CLOSE                    0x00010bcdu
#define ASM_TOPOLOGY_NONE                       0x00010c68u
#define ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2      0x00010da5u
#define ASM_SHMEM_4K_POOL                       3
#define SESSION                                 1
#define STREAM_PORT                             (SESSION << 8 | 1)
#define WRITE_TOKEN                             0x80000000u     /* | the period: what a write's "done" carries back */
#define PCM_CHANNEL_FL                          1
#define PCM_CHANNEL_FR                          2

static volatile bool stopping;          /* the run is ending: whatever plays stops */
static bool mapped, copp_open, stream_open;
static uint32_t map_handle, copp;
static volatile uint32_t returned;      /* the periods the DSP has said it is done with (a bit each) */
static volatile uint32_t written_done, underflows, write_errors;

/* The DSP's events: the "done" of every write, and underflows. On the link's thread. */
static bool
events(uint8_t service, __unused uint16_t port, uint32_t opcode, uint32_t token, const uint32_t *payload, uint32_t length)
{
	if (service != APR_SVC_ASM) {
		return false;
	}
	if (opcode == ASM_DATA_EVENT_WRITE_DONE_V2 && (token & WRITE_TOKEN)) {
		if (length >= 16 && payload[3] != 0) {
			OSIncrementAtomic((volatile SInt32 *)&write_errors);
		}
		OSIncrementAtomic((volatile SInt32 *)&written_done);
		OSBitOrAtomic(1u << (token & 31), &returned);
		return true;
	}
	if (opcode == APR_BASIC_RSP_RESULT && (token & WRITE_TOKEN)) {
		/* (a write the DSP refused outright: it answers it as a command) */
		OSIncrementAtomic((volatile SInt32 *)&write_errors);
		OSIncrementAtomic((volatile SInt32 *)&written_done);
		OSBitOrAtomic(1u << (token & 31), &returned);
		return true;
	}
	if (opcode == ASM_SESSION_EVENT_RX_UNDERFLOW) {
		OSIncrementAtomic((volatile SInt32 *)&underflows);
		return true;
	}
	return false;
}

static bool
stream_on(void)
{
	struct {
		uint16_t pool, regions;
		uint32_t property;
		uint32_t low, high, size;
	} __attribute__((packed)) map = { ASM_SHMEM_4K_POOL, 1, 0, (uint32_t)buffer_address, (uint32_t)(buffer_address >> 32),
		                          BUFFER_BYTES };
	struct {
		uint16_t flags, mode, endpoint1, endpoint2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} __attribute__((packed)) open = { 0, ADM_PATH_PLAYBACK, PORT_PRI_MI2S_RX, 0xffff, ADM_TOPOLOGY_NONE, 2, ADM_BITS, RATE,
		                           { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	struct {
		uint32_t matrix, sessions;
		uint16_t session, copps;
		uint16_t copp[2];
	} __attribute__((packed)) route = { ADM_MATRIX_AUDIO_RX, 1, SESSION, 1, { 0, 0 } };
	struct {
		uint32_t flags;
		uint16_t sink, bits;
		uint32_t topology, format;
	} __attribute__((packed)) write = { 0, 0, 16, ASM_TOPOLOGY_NONE, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 };
	struct {
		uint32_t size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} __attribute__((packed)) format = { 20, 2, 16, RATE, 1, 0, { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	uint32_t run[3] = { 0, 0, 0 };
	struct hakios_apr_answer answer;

	announce("the DSP is given our periods (ASM), a device path to the port (ADM) and a stream routed to it (ASM)");
	if (!command("our periods, mapped for the DSP", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_MAP_REGIONS, &map, sizeof(map),
	    ASM_CMDRSP_SHARED_MEM_MAP_REGIONS, &answer)) {
		return false;
	}
	mapped = true;
	map_handle = answer.words[0];
	say("sound: our %u KB at %#llx are the DSP's handle %#x\n", BUFFER_BYTES / 1024, buffer_address, map_handle);
	if (!command("a device path to the port: playback, no processing, 2 channels of 24 bits at 48 kHz", APR_SVC_ADM, PORT_PRI_MI2S_RX,
	    ADM_CMD_DEVICE_OPEN_V5, &open, sizeof(open), ADM_CMDRSP_DEVICE_OPEN_V5, &answer)) {
		return false;
	}
	if (answer.words[0] != 0) {
		say("sound: the device path: REFUSED: %s\n", dsp_error(answer.words[0]));
		return false;
	}
	copp_open = true;
	copp = answer.words[1] & 0xffff;        /* (the upper half is reserved) */
	route.copp[0] = (uint16_t)copp;
	say("sound: the device path is open: COPP %u\n", copp);
	if (!command("the stream, opened for writing: 16-bit linear PCM, no processing", APR_SVC_ASM, STREAM_PORT,
	    ASM_STREAM_CMD_OPEN_WRITE_V3, &write, sizeof(write), 0, NULL)) {
		return false;
	}
	stream_open = true;
	return command("session 1 routed to the device path", APR_SVC_ADM, 0, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &route, sizeof(route),
	           0, NULL) &&
	       command("the stream's format: 2 channels of 16 bits at 48 kHz, left and right", APR_SVC_ASM, STREAM_PORT,
	           ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2, &format, sizeof(format), 0, NULL) &&
	       command("the session, run", APR_SVC_ASM, STREAM_PORT, ASM_SESSION_CMD_RUN_V2, run, sizeof(run), 0, NULL);
}

static void
stream_off(void)
{
	uint32_t handle = map_handle;

	if (stream_open) {
		command("the stream, closed", APR_SVC_ASM, STREAM_PORT, ASM_STREAM_CMD_CLOSE, NULL, 0, 0, NULL);
		stream_open = false;
	}
	if (copp_open) {
		command("the device path, closed", APR_SVC_ADM, (uint16_t)copp, ADM_CMD_DEVICE_CLOSE_V5, NULL, 0, 0, NULL);
		copp_open = false;
	}
	if (mapped) {
		command("our periods, unmapped", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, &handle, sizeof(handle), 0, NULL);
		mapped = false;
	}
}

/* ---- the test tone ----------------------------------------------------------------------------------- */

/* 1 kHz at 48 kHz, -20 dBFS (a peak of 3277): one cycle */
static const int16_t tone[48] = {
	0, 428, 848, 1254, 1638, 1995, 2317, 2600, 2838, 3028, 3165, 3249,
	3277, 3249, 3165, 3028, 2838, 2600, 2317, 1995, 1638, 1254, 848, 428,
	0, -428, -848, -1254, -1638, -1995, -2317, -2600, -2838, -3028, -3165, -3249,
	-3277, -3249, -3165, -3028, -2838, -2600, -2317, -1995, -1638, -1254, -848, -428,
};
static uint32_t tone_at;

static void
period_fill(unsigned period, bool silent)
{
	int16_t *samples = (int16_t *)(buffer + 4096 * period);

	for (unsigned frame = 0; frame < PERIOD_FRAMES; frame++) {
		int16_t sample = silent ? 0 : tone[tone_at++ % 48];

		samples[2 * frame] = sample;
		samples[2 * frame + 1] = sample;
	}
	for (vm_offset_t line = (vm_offset_t)samples; line < (vm_offset_t)samples + PERIOD_BYTES; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));        /* the DSP reads memory, not our caches */
	}
	__asm__ volatile ("dsb sy");
}

static bool
period_write(unsigned period)
{
	uint32_t write[8] = { (uint32_t)(buffer_address + 4096 * period), (uint32_t)((buffer_address + 4096 * period) >> 32),
		              map_handle, PERIOD_BYTES, period, 0, 0, 0 };

	return hakios_adsp_apr(APR_SVC_ASM, STREAM_PORT, WRITE_TOKEN | period, ASM_DATA_CMD_WRITE_V2, write, sizeof(write), 0, NULL);
}

/*
 * The tone, written period after period as the DSP gives them back, for `ms'; then silence until
 * the DSP has given every period back. What came back and how fast is said.
 */
static bool
play(uint32_t ms, bool amplifiers)
{
	uint64_t began, last_look, ended;
	uint32_t sent = 0, done_before = written_done, healthy_looks = 0;
	bool ok = true, tone_over = false;

	returned = 0;
	tone_at = 0;
	for (unsigned p = 0; p < PERIODS; p++) {
		period_fill(p, false);
	}
	began = last_look = now_us();
	for (unsigned p = 0; p < PERIODS; p++) {
		if (!period_write(p)) {
			say("sound: the write of period %u could not be sent\n", p);
			return false;
		}
		sent++;
	}
	for (;;) {
		uint32_t back = returned;
		uint64_t now = now_us();

		if (back != 0) {
			OSBitAndAtomic(~back, &returned);
			for (unsigned p = 0; p < PERIODS; p++) {
				if (!(back & 1u << p) || tone_over) {
					continue;
				}
				period_fill(p, false);
				if (!period_write(p)) {
					say("sound: the write of period %u could not be sent\n", p);
					ok = false;
					tone_over = true;
					break;
				}
				sent++;
			}
		}
		if (!tone_over && (now - began >= ms * 1000ull || stopping)) {
			tone_over = true;
		}
		if (tone_over && written_done - done_before >= sent) {
			break;
		}
		if (now - began > ms * 1000ull + 2000000) {
			say("sound: THE DSP HAS NOT GIVEN EVERY PERIOD BACK 2 s after the end (%u of %u)\n", written_done - done_before,
			    sent);
			ok = false;
			break;
		}
		if (written_done == done_before && now - began > 1000000) {
			say("sound: THE DSP HAS GIVEN NO PERIOD BACK IN A SECOND\n");
			ok = false;
			break;
		}
		if (amplifiers && now - last_look >= 200000) {
			last_look = now;
			healthy_looks++;
			if (!hakios_speaker_healthy()) {
				ok = false;
				tone_over = true;
			}
		}
		sleep_ms(2);
	}
	ended = now_us();
	{
		uint32_t done = written_done - done_before;
		uint64_t frames = (uint64_t)done * PERIOD_FRAMES, us = ended - began;

		say("sound: %u periods written, %u given back (%u with an error), %u underflows, in %llu ms: the DSP took %llu frames a "
		    "second%s\n", sent, done, write_errors, underflows, us / 1000, us ? frames * 1000000 / us : 0,
		    amplifiers ? "" : " (the amplifiers off: nothing to hear)");
		if (amplifiers) {
			say("sound: the amplifiers' status looked at %u times while it played\n", healthy_looks);
		}
	}
	return ok;
}

/* ---- sound=4: what iOS plays ------------------------------------------------------------------------------ */

/*
 * /dev/hakios-audio's writer (the audio server's real-time thread, hakios.audio.c) puts frames
 * into a ring and does not wait; the feeder, a thread of ours, takes them from there into each
 * period the DSP gives back (and silence when there is nothing), so the stream never stops
 * while the run lasts. The amplifiers are only on while there is sound: the watcher starts them
 * (and fades them in to sound_below) when a write is not silence, and stops them after three
 * seconds of silence or no writes.
 */
#define RING_FRAMES             32768           /* 0.68 s; a power of two, the indices run on and wrap */
#define SILENCE                 8               /* samples no larger than this are silence (as hakios.audio.c's) */
#define QUIET_BEFORE_OFF_US     3000000ull

static int16_t ring[RING_FRAMES * 2];
static volatile uint32_t ring_head, ring_tail;  /* frames: written by the sink, taken by the feeder */
static volatile uint64_t last_sound_us;         /* when the latest write that was not silence came */
static volatile bool feeder_runs, watcher_runs;
static uint64_t fed_frames, silent_frames, ios_frames;
static volatile uint32_t ios_peak;              /* the largest sample since the amplifiers last started */

/* From the writer's thread, under hakios.audio.c's lock: never waits. */
static uint32_t
ios_sink(const int16_t *frames, uint32_t count)
{
	uint32_t head = ring_head, room = RING_FRAMES - (head - ring_tail), taken = count < room ? count : room;
	bool sound = false;

	for (uint32_t i = 0; i < taken; i++) {
		int16_t left = frames[2 * i], right = frames[2 * i + 1];
		uint32_t l = left < 0 ? (uint32_t)-(int32_t)left : (uint32_t)left, r = right < 0 ? (uint32_t)-(int32_t)right : (uint32_t)right;

		ring[2 * ((head + i) % RING_FRAMES)] = left;
		ring[2 * ((head + i) % RING_FRAMES) + 1] = right;
		sound |= l > SILENCE || r > SILENCE;
		if (l > ios_peak || r > ios_peak) {
			ios_peak = l > r ? l : r;
		}
	}
	OSMemoryBarrier();
	ring_head = head + taken;
	ios_frames += taken;
	if (sound) {
		last_sound_us = now_us();
	}
	return taken;
}

static uint32_t guard_periods;                  /* periods through the guard */
static volatile bool guard_on;                  /* the amplifiers are on: what the guard lets through is heard */

/* tenths of a dB as text: "-5.7" */
static const char *
db_text(char *text, int tenths)
{
	snprintf(text, 16, "%s%d.%d", tenths < 0 ? "-" : "", (tenths < 0 ? -tenths : tenths) / 10, (tenths < 0 ? -tenths : tenths) % 10);
	return text;
}

/* What the guard has done since it was last said (hakios.guard.c), as one line; nothing if `quiet'. */
static void
guard_say(const char *when, bool quiet)
{
	struct hakios_guard_report r;
	char t[6][16];

	hakios_guard_take_report(&r);
	if (r.blocks == 0 || quiet) {
		return;
	}
	/* (levels at the speakers: dB under a full-scale square wave at Android's level; gains in dB) */
	say("sound: the guard%s: peaks in %u, out %u (of 32768); gain now %s dB, least %s dB, held down by the 0.2 s/3 s/60 s "
	    "averages in %u/%u/%u of %u periods; peaks limited in %u frames (by %s dB at most); averages %s/%s/%s dB\n",
	    when, r.peak_in, r.peak_out, db_text(t[0], hakios_guard_decibels(r.gain * r.gain >> 30)),
	    db_text(t[1], hakios_guard_decibels(r.least_gain * r.least_gain >> 30)), r.rms_blocks, r.fast_blocks, r.slow_blocks,
	    r.blocks, r.limited_frames, db_text(t[2], hakios_guard_decibels((uint64_t)r.least_peak_gain * r.least_peak_gain >> 2)),
	    db_text(t[3], hakios_guard_decibels(r.rms)), db_text(t[4], hakios_guard_decibels(r.fast)),
	    db_text(t[5], hakios_guard_decibels(r.slow)));
}

/* A period from the ring, the rest of it silence. */
static void
period_fill_ios(unsigned period)
{
	int16_t *samples = (int16_t *)(buffer + 4096 * period);
	uint32_t tail = ring_tail, available = ring_head - tail, n = available < PERIOD_FRAMES ? available : PERIOD_FRAMES;

	OSMemoryBarrier();
	for (uint32_t i = 0; i < n; i++) {
		samples[2 * i] = ring[2 * ((tail + i) % RING_FRAMES)];
		samples[2 * i + 1] = ring[2 * ((tail + i) % RING_FRAMES) + 1];
	}
	bzero(samples + 2 * n, (PERIOD_FRAMES - n) * 4);
	OSMemoryBarrier();
	ring_tail = tail + n;
	fed_frames += n;
	silent_frames += PERIOD_FRAMES - n;
	/* the guard, on every period, silence too: its filter and its averages go on (hakios.guard.c) */
	hakios_guard_process(samples, PERIOD_FRAMES);
	if (n != 0 && hakios_audio_recording_fed()) {
		hakios_audio_record_fed(samples, n);
	}
	guard_periods++;
	for (vm_offset_t line = (vm_offset_t)samples; line < (vm_offset_t)samples + PERIOD_BYTES; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
}

static void
feeder_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t sent = 0, failed = 0;

	returned = 0;
	for (unsigned p = 0; p < PERIODS; p++) {
		period_fill_ios(p);
		sent += period_write(p);
	}
	while (!stopping) {
		uint32_t back = returned;
		static bool was_on;

		if (guard_on && !was_on) {
			guard_say("", true);    /* (what it did to the silence meanwhile is of no interest) */
			guard_periods = 0;
		} else if (was_on && !guard_on) {
			guard_say(" until the amplifiers stopped", false);
		} else if (guard_on && guard_periods >= 250) {
			guard_say(", 5 s", false);
			guard_periods = 0;
		}
		was_on = guard_on;
		if (back != 0) {
			OSBitAndAtomic(~back, &returned);
			for (unsigned p = 0; p < PERIODS; p++) {
				if (back & 1u << p) {
					period_fill_ios(p);
					if (period_write(p)) {
						sent++;
					} else {
						failed++;
					}
				}
			}
		}
		sleep_ms(2);
	}
	say("sound: the feeder stops: %u periods written (%u could not be sent), %u given back (%u with an error), %u underflows; "
	    "from iOS %llu frames came, %llu went to the DSP, %llu of silence filled in\n", sent, failed, written_done, write_errors,
	    underflows, ios_frames, fed_frames, silent_frames);
	feeder_runs = false;
	thread_terminate(current_thread());
}

/* The amplifiers' level as the guard is to reckon with it (sound_guard_as: louder than it is, for a test). */
static void
guard_level(uint32_t level_below)
{
	uint32_t as = level_below < guard_as ? level_below : guard_as;

	/* (HAKIOS_GUARD_SILENT means "the amplifiers are off": a level must never be taken for it, it would turn the power limits off) */
	hakios_guard_attenuation(as >= HAKIOS_GUARD_SILENT ? HAKIOS_GUARD_SILENT - 1 : as);
}

/*
 * sound_below and the volume iOS has set (`extra', eighths of a dB under it), added up: saturating, so that a
 * huge sound_below or `extra' cannot wrap the sum round to a small number, that is to a loud level.
 */
static uint32_t
below_with(uint32_t extra)
{
	uint64_t total = (uint64_t)below + extra;

	return total > HAKIOS_GUARD_SILENT - 1 ? HAKIOS_GUARD_SILENT - 1 : (uint32_t)total;
}

/*
 * The amplifiers are off. The guard goes on at their level all the same: what it lets through now reaches them
 * 160 ms later, behind the periods queued at the DSP, and if that is sound, they will have been started by then
 * (70 ms after it comes). While they are off nothing but silence comes, and the averages fall as a speaker cools.
 * Only when nothing can be heard at all -- iOS's volume at 0, the amplifiers given up on -- is the guard told so.
 */
static void
guard_off(bool unheard)
{
	guard_on = false;
	if (unheard) {
		hakios_guard_attenuation(HAKIOS_GUARD_SILENT);
	}
}

/*
 * The amplifiers on while there is sound, at the volume iOS has set (hakios_audio_volume(): how
 * far under the loudest, sound_below under Android's level), and off while iOS's volume is 0;
 * their status looked at every 200 ms while they are on. On the sound's thread.
 */
static void
watch(void)
{
	bool on = false, given_up = false, muted = false;
	uint64_t last_look = 0, last_monitor = 0;
	uint32_t starts = 0, changes = 0, generation = 0, extra = 0, monitor = 0, monitor_looks = 0;
	/* (k30 bili212-tfa) track call state transitions to apply/restore TFA9874 hardware volume. */
	bool was_voice_on = false;

	guard_level(below);                     /* (from the first sample on: see guard_off()) */

	while (!stopping) {
		uint64_t now = now_us(), sounded = last_sound_us;
		uint32_t extra_now, generation_now;
		bool muted_now;

		if (hakios_audio_volume(&extra_now, &muted_now, &generation_now) && generation_now != generation) {
			generation = generation_now;
			extra = extra_now;
			muted = muted_now;
			changes++;
			say("sound: iOS sets the volume: %s%u.%03u dB under the loudest, which is %u.%03u dB under Android's level%s\n",
			    muted ? "muted (0), " : "", extra / 8, extra % 8 * 125, below / 8, below % 8 * 125,
			    on ? (muted ? ": the amplifiers are stopped" : ": the amplifiers follow") : "");
			if (muted) {
				guard_off(true);
				if (on) {
					on = false;
				}
			} else if (!given_up) {
				guard_level(below_with(extra));
			}
		}
		bool voice_on = hakios_voice_is_active();
		bool engaged_now = false;
		if (!on && !given_up && !muted && (voice_on || (sounded != 0 && now - sounded < 100000))) {
			extern void hakios_tfa_engage(const char *);
			say_when(voice_on ? "voice call: TFA9874 path active" : "iOS plays: TFA9874 path active");
			starts++;
			ios_peak = 0;
			guard_level(below_with(extra));
			on = true;
			guard_on = true;
			last_look = now_us();
			last_monitor = 0;
			monitor_looks = 0;
			hakios_tfa_engage(voice_on ? "voice call" : "iOS plays");
			engaged_now = true;
			{
				uint32_t sck_c = 0, ws_c = 0, sd0_c = 0, sd0_o = 0;
				sleep_ms(30);
				pin_activity(138, "sck", &sck_c, &(uint32_t){0});
				pin_activity(141, "ws", &ws_c, &(uint32_t){0});
				pin_activity(139, "sd0", &sd0_c, &sd0_o);
				say("sound: pin edges while playing: gpio138(SCK)=%u gpio141(WS)=%u gpio139(SD0)=%u (ones %u)\n", sck_c, ws_c, sd0_c, sd0_o);
			}
			if (sounded != 0) {
				say("sound: the amplifiers are up %llu ms after the first write that was not silence; that write reaches "
				    "them %u ms after it was made, behind the periods queued at the DSP\n", (last_look - sounded) / 1000,
				    PERIODS * PERIOD_FRAMES / 48);
			} else {
				say("sound: the amplifiers are up for cellular voice call\n");
			}
		} else if (on && !voice_on && (sounded == 0 || now - sounded > QUIET_BEFORE_OFF_US)) {
			extern void hakios_tfa_report(const char *);
			say_when("three seconds of silence: the amplifiers are stopped");
			say("sound: what iOS wrote while they were on peaked at %u%% of full scale (%u)\n", ios_peak * 100 / 32768,
			    ios_peak);
			hakios_tfa_report("after 3s silence");
			guard_off(false);
			on = false;
		} else if (on && now - last_look >= 200000) {
			last_look = now;
			(void)monitor;
			(void)monitor_looks;
		}
		/* (k30 bili212-tfa) Apply saved call step on call start or right after engage (so AMPE=1
		 * never unmutes step 0); restore V1.16 default gain when the call ends for media playback. */
		if (voice_on && (!was_voice_on || engaged_now)) {
			(void)hakios_tfa_set_volume(hakios_voice_get_volume());
		} else if (!voice_on && was_voice_on) {
			say("sound: call ended -> restoring TFA9874 default volume (TDMSPKG=4)\n");
			if (hakios_voice_get_volume() == 0u) {
				(void)hakios_voice_set_volume(HAKIOS_VOICE_VOL_DEFAULT);
			}
			(void)hakios_tfa_restore_volume();
		}
		was_voice_on = voice_on;
		sleep_ms(5);
	}
	guard_off(true);
	say("sound: the watcher stops; the amplifiers were started %u times, iOS set the volume %u times%s\n", starts, changes,
	    given_up ? ", and the amplifiers were then given up on" : "");
	watcher_runs = false;
}

/* ---- the whole ---------------------------------------------------------------------------------------- */

static bool running, taken_down;

static void
take_down(void)
{
	stopping = true;
	if (level >= 4) {
		hakios_audio_set_sink("nothing", NULL);
	}
	for (unsigned ms = 0; ms < 3000 && (feeder_runs || watcher_runs); ms++) {
		sleep_ms(1);
	}
	lck_mtx_lock(&sound_lock);
	if (running && !taken_down && started) {
		taken_down = true;
		hakios_speaker_stop();
		stream_off();
		afe_off();
		pins_off();
		lck_mtx_lock(&hakios_smmu_lock);
		shared_put(2);
		shared_put(0);
		lck_mtx_unlock(&hakios_smmu_lock);
		hakios_adsp_apr_events(NULL);
		say("sound: everything of the sound's is stopped and put back\n");
	}
	lck_mtx_unlock(&sound_lock);
}

static void
sound_thread(__unused void *parameter, __unused wait_result_t result)
{
	const uint8_t *acf = NULL;
	uint64_t acf_size = 0;
	uint32_t changes, ones, sync_changes, sync_ones;
	bool ok = false;

	hakios_tl("sound: the sound thread is running (level %u)\n", level);
	lck_mtx_lock(&sound_lock);
	if (taken_down) {
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	if (level == 4) {
		say("sound: level 4: what iOS plays, through the port, a stream and the amplifiers, until the run ends\n");
	} else {
		say("sound: level %u: %s, for %u s\n", level, level == 1 ? "the MI2S pins and their bit clock, nothing else" : level == 2 ?
		    "the port and a stream with a test tone, the amplifiers off" :
		    "the port, a stream with a test tone, and the amplifiers", seconds);
	}
	if (level == 1) {
		/* ask the DSP which services it has and what numbers they answer to -- no AFE message,
		 * so this cannot fault: it is the question the sound path needs answered first */
		extern void hakios_adsp_dump_services(void);
		hakios_tl("sound: level 1 -- asking the DSP for its service list\n");
		hakios_adsp_dump_services();
		hakios_tl("sound: level 1 -- the list is above; nothing was sent to AFE\n");
		ok = true;
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	if (level == 6) {
		hakios_tl("sound: level 6 -- the port's configuration and its start, without the clock request\n");
		bool started_ok = afe_on_no_clock();
		hakios_tl("sound: level 6 -- result %s\n", started_ok ? "port running" : "not running");
		if (started_ok) {
			uint32_t t[4], z[4];
			for (unsigned i = 0; i < 4; i++) {
				z[i] = 0;
			}
			sleep_ms(50);
			pin_activity(133, "gpio133 (bit clock)", &t[0], &z[0]);
			pin_activity(135, "gpio135 (frame sync)", &t[1], &z[1]);
			hakios_tl("sound: level 6 -- pin edges: gpio133 %u, gpio135 %u (bit clock %s)\n", t[0], t[1],
			    t[0] > 100 ? "RUNNING" : "silent");
		}
		ok = started_ok;
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	if (level == 8) {
		hakios_tl("sound: level 8 -- the port first, then the clock ids\n");
		bool port = afe_on_no_clock();
		hakios_tl("sound: level 8 -- port: %s\n", port ? "running" : "not running");
		if (port) {
			afe_clock_scan();
			uint32_t edges = 0, ones = 0, fedges = 0, fones = 0;
			sleep_ms(50);
			pin_activity(133, "gpio133 (bit clock)", &edges, &ones);
			pin_activity(135, "gpio135 (frame sync)", &fedges, &fones);
			hakios_tl("sound: level 8 -- pin edges: gpio133 %u, gpio135 %u -> bit clock %s\n", edges, fedges,
			    edges > 100 ? "RUNNING" : "silent");
		}
		ok = port;
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	if (level == 7) {
		hakios_tl("sound: level 7 -- the clock request with the corrected service header\n");
		bool clk = afe_clock_only();
		hakios_tl("sound: level 7 -- the DSP's clock answer: %s\n", clk ? "ACCEPTED" : "refused or no answer");
		ok = clk;
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	if (level == 11) {
		hakios_tl("sound: level 11 -- walking the I2S interface fields\n");
		afe_i2s_field_scan();
		ok = true;
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	if (level == 9) {
		hakios_tl("sound: level 9 -- the port, then the clock through the port's own command\n");
		bool port = afe_on_no_clock();
		hakios_tl("sound: level 9 -- port: %s\n", port ? "running" : "not running");
		if (port) {
			afe_clock_scan_port();
			uint32_t edges = 0, ones = 0, fedges = 0, fones = 0;
			sleep_ms(50);
			pin_activity(133, "gpio133 (bit clock)", &edges, &ones);
			pin_activity(135, "gpio135 (frame sync)", &fedges, &fones);
			hakios_tl("sound: level 9 -- pin edges: gpio133 %u, gpio135 %u -> bit clock %s\n", edges, fedges,
			    edges > 100 ? "RUNNING" : "silent");
		}
		ok = port;
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	if (0) {                     /* (lmi: no Awinic amplifier, so no profile: see hakios.tfa.c) */
		acf = hakios_adsp_fw_file("aw882xx_acf.bin", &acf_size);
		if (acf == NULL) {
			say("sound: no /fw/aw882xx_acf.bin: put the phone's /vendor/etc/aw882xx_acf.bin into fw-audio/ and run SYSTEM=1 "
			    "userland/build.sh\n");
			goto out;
		}
	}
	if (level >= 2) {
		lck_mtx_lock(&hakios_smmu_lock);
		ok = shared_get(0);
		lck_mtx_unlock(&hakios_smmu_lock);
		if (!ok) {
			goto out;
		}
		hakios_voice_adsp_smmu_up();
		ok = false;
		hakios_adsp_apr_events(events);
	}
	if (level == 10) {
		/* the pins are already what Android leaves them (cfg 0x2c4 = mi2s0, 8 mA, output on,
		 * clock idle high), so this level leaves them alone and only asks the DSP for the bit
		 * clock -- the one thing the pins cannot do by themselves */
		hakios_tl("sound: level 1 -- pins left as the firmware left them; asking the DSP for the clock\n");
		bool clocked = afe_clock_only();
		hakios_tl("sound: level 1 -- the DSP's clock answer: %s\n", clocked ? "accepted" : "refused or no answer");
		sleep_ms(200);
		{
			uint32_t c1 = 0, c2 = 0;
			pin_activity(133, "the bit clock (gpio133)", &c1, &(uint32_t){0});
			hakios_tl("sound: level 1 -- %u edges on gpio138\n", c1);
			(void)c2;
		}
		ok = true;
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	announce("PRI_MI2S's pins (GPIO 138 sck, 141 ws, 139 sd0, 140 sd1) to the interface, as the phone's pinctrl has them");
	pins_on();
	if (level == 1) {
		/* control run: the sound thread starts, says so, and touches no hardware at all */
		hakios_tl("sound: level 1 -- control run: the thread is up and nothing is written\n");
		sleep_ms(seconds * 1000);
		ok = true;
		goto out;
	}
	if (level == 5) {
		hakios_tl("sound: level 5 -- the four PRI_MI2S pins are muxed; nothing is asked of the DSP\n");
		sleep_ms(20);
		pin_activity(138, "the bit clock (gpio138)", &changes, &ones);
		pin_activity(141, "the frame sync (gpio141)", &sync_changes, &sync_ones);
		say("sound: %s (%u edges on the bit clock, %u on the frame sync)\n",
		    changes > 100 && sync_changes > 4 ? "THE MI2S CLOCK AND FRAME SYNC RUN at the pins" :
		    "THE PINS DO NOT SHOW A RUNNING MI2S CLOCK", changes, sync_changes);
		sleep_ms(seconds * 1000);
		ok = true;
		goto out;
	}
	if (!afe_on()) {
		goto out;
	}
	/* the pins once more, now that the interface's clock is running: the mux is applied again in
	 * case the block only drives them after the clock exists */
	pins_on();
	sleep_ms(20);
	pin_activity(138, "the bit clock (gpio138)", &changes, &ones);
	pin_activity(141, "the frame sync (gpio141)", &sync_changes, &sync_ones);
	say("sound: %s (%u edges on the bit clock, %u on the frame sync)\n",
	    changes > 100 && sync_changes > 4 ? "THE MI2S CLOCK AND FRAME SYNC RUN at the pins" :
	    "THE PINS DO NOT SHOW A RUNNING MI2S CLOCK", changes, sync_changes);
	if (!stream_on()) {
		goto out;
	}
	if (level == 4) {
		thread_t feeder;

		/* lmi's amplifier is the TFA9874: re-engage & clear sticky clock flags now that ADSP 3.072 MHz BCK is running */
		{
			extern void hakios_tfa_engage(const char *);
			hakios_tfa_engage("port+clock running");
		}
		announce("the amplifier is the TFA9874, engaged with BCK running; iOS's sound goes to the port");
		hakios_adsp_fw_free(acf, acf_size);
		acf = NULL;
		feeder_runs = true;
		if (kernel_thread_start(feeder_thread, NULL, &feeder) != KERN_SUCCESS) {
			feeder_runs = false;
			say("sound: no thread for the feeder\n");
			goto out;
		}
		thread_deallocate(feeder);
		watcher_runs = true;
		hakios_audio_set_sink("the speakers (the audio DSP, hakios.sound.c)", ios_sink);
		say("sound: WHAT IOS PLAYS GOES TO THE SPEAKERS from here on, %u.%03u dB under Android's level, until the run ends\n",
		    below / 8, below % 8 * 125);
		say("sound: through the guard (hakios.guard.c): %u.%03u dB of gain first (sound_gain), then high-pass at 200 Hz; peaks "
		    "3 dB, the 0.2 s/3 s/60 s power 6/9/12 dB under full scale at Android's level\n", gain / 8, gain % 8 * 125);
		if (guard_as < below) {
			say("sound: sound_guard_as=%u: FOR A TEST the guard reckons the amplifiers %u.%03u dB under Android's level, louder "
			    "than they are, and holds back as much as it would there\n", guard_as, guard_as / 8, guard_as % 8 * 125);
		}
		lck_mtx_unlock(&sound_lock);
		watch();
		thread_terminate(current_thread());
	}
	/* (lmi's amplifier is the TFA9874, brought up at boot by tfa_probe: the Awinic profile and
	 * its volume control are not used here, so levels 3 and 4 play what the DSP sends as it is) */
	if (level >= 3 && 0) {
		/* the clock runs (the port is started, the stream as well): the amplifiers can lock to it */
		announce("the amplifiers, set up from Android's Music profile, then started at the lowest volume");
		if (!hakios_speaker_prepare(acf, acf_size) || !hakios_speaker_start()) {
			goto out;
		}
	}
	/* (the amplifiers are faded in before the tone begins: they fade in on silence, and the tone starts at that level) */
	if (0 && !hakios_speaker_volume(below, 50)) {
		goto out;
	}
	if (level >= 3) {
		say("sound: THE TONE PLAYS NOW for %u s: 1 kHz at -20 dBFS, both speakers, %u.%03u dB under Android's level\n",
		    seconds, below / 8, below % 8 * 125);
	}
	if (level == 4) {
		extern void hakios_tfa_report(const char *);
		hakios_tfa_report("the port is running, iOS is playing");
	}
	say_when("the tone begins");
	ok = play(seconds * 1000, level >= 3);
	say_when("the tone has ended");
	space_faults();
out:
	if (level == 1) {
		/* read-only: the four MI2S pins' configuration at both candidate bases, nothing written */
		static const unsigned pins4[4] = { 138, 141, 139, 140 };
		hakios_tl("sound: bisect -- reading the MI2S pins only\n");
		for (unsigned i = 0; i < 4; i++) {
			hakios_tl("sound:   pin %u WEST(%#x) cfg %#x io %#x\n", pins4[i], 0x0f100000u,
			    get(&tlmm, "west", GPIO_CFG(pins4[i])), get(&tlmm, "west", GPIO_IO(pins4[i])));
		}
		{
			struct block north = { "pin controller (NORTH)", 0x0f900000, 0x100000 };
			for (unsigned i = 0; i < 4; i++) {
				hakios_tl("sound:   pin %u NORTH(%#x) cfg %#x io %#x\n", pins4[i], 0x0f900000u,
				    get(&north, "north", GPIO_CFG(pins4[i])), get(&north, "north", GPIO_IO(pins4[i])));
			}
		}
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	if (acf != NULL) {
		hakios_adsp_fw_free(acf, acf_size);
	}
	lck_mtx_unlock(&sound_lock);
	take_down();
	say("sound: %s; last: %s\n", ok ? "LEVEL DONE" : "STOPPED SHORT", last_write);
	thread_terminate(current_thread());
}

void
hakios_sound_dsp_up(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("sound", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (level > 11) {
		level = 11;
	}
	PE_parse_boot_argn("sound_secs", &seconds, sizeof(seconds));
	PE_parse_boot_argn("sound_below", &below, sizeof(below));
	PE_parse_boot_argn("sound_pause", &pause_ms, sizeof(pause_ms));
	PE_parse_boot_argn("sound_guard_as", &guard_as, sizeof(guard_as));
	PE_parse_boot_argn("sound_gain", &gain, sizeof(gain));
	if (gain > HAKIOS_GUARD_MAX_GAIN) {
		gain = HAKIOS_GUARD_MAX_GAIN;
	}
	hakios_tl("sound: dsp_up: level=%u seconds=%u below=%u gain=%u -- parsed\n", level, seconds, below, gain);
	/* (bisect step 2 passed: the guard is harmless. Step 3 starts the thread and has it
	 * return at once, so a run that resets now puts the fault in the thread's own body.) */
	hakios_guard_configure(true, gain);
	hakios_tl("sound: dsp_up: the guard is configured\n");
	if (level == 2 && seconds > 3) {
		seconds = 3;            /* level 2's test tone: three seconds at most (level 3 keeps sound_secs) */
	}
	running = true;
	hakios_voice_register_adsp_mapper(sound_map_voice_mailbox);
	hakios_tl("sound: dsp_up: starting the sound thread\n");
	if (kernel_thread_start(sound_thread, NULL, &thread) != KERN_SUCCESS) {
		running = false;
		say("sound: no thread\n");
		return;
	}
	thread_deallocate(thread);
}

void
hakios_sound_dsp_down(void)
{
	if (running) {
		take_down();
	}
}

void
hakios_sound_dsp_faults(void)
{
	space_faults();
}

void
hakios_sound_quiesce(void)
{
	hakios_speaker_quiesce();
	if (space.on && apps_smmu.base != 0) {
		wr(apps_smmu.base + SMMU_SMR(space.match), space.old_smr);
		wr(apps_smmu.base + SMMU_S2CR(space.match), space.old_s2cr);
		if (apps_smmu_context.base != 0) {
			wr(apps_smmu_context.base + SMMU_CB_SCTLR, space.old_sctlr);
		}
		__asm__ volatile ("dsb sy");
		space.on = false;
	}
}
