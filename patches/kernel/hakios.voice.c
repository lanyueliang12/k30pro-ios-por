/*
 * drivers/audio/hakios.voice.c: ADSP CVD (MVM / CVS / CVP) & voice_mhi framework for cellular voice calls (lmi).
 *
 * Hardware & firmware baseline (verified against lmi-live.dts + audio_q6.ko):
 *   - Handset / speakerphone mic: WCD938x tx-macro@3220000 (gpio32 reset, SWR TX_CDC_DMA_TX_3 = 0xB037, mic=4).
 *   - Speaker / earpiece path: TFA9874 over TERT_MI2S / PRI_TDM_RX_0 (sound=4).
 *   - Modem <-> ADSP voice MHI mailbox: qcom,voice-mhi-audio (0x20000-byte contiguous DMA pool).
 *   - ADSP APR CVD services: MVM (APR svc 9), CVS (APR svc 10), CVP (APR svc 11).
 *   - Default boot-arg voice_audio=0 leaves ADSP untouched (non-intrusive to sound=4/mic=4); voice_audio=1
 *     arms /dev/hakios-voice + mailbox allocation + CVD session transitions on hakios_voice_on().
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/ioccom.h>
#include <sys/kauth.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <vm/vm_kern.h>
#include <sys/hakios.audio.h>

/* (the loader claims the voice mailbox below 4 GB when it can; see voice_ensure_mailbox) */
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);

extern uint64_t kvtophys(vm_offset_t va);
extern void hakios_tl(const char *, ...) __printflike(1, 2);
extern kern_return_t thread_terminate(thread_t thread);
SYSCTL_DECL(_kern_hakios);

/* ADSP APR Voice Services (matches audio_q6.ko aprv2 voice_apr_register) */
#define APR_SVC_AFE                     4u   /* (the port probe asks the AFE which ports exist) */
#define APR_SVC_MVM                     9u
#define APR_SVC_CVS                     10u
#define APR_SVC_CVP                     11u

/* Qualcomm CVD opcodes verified in audio_q6.ko */
#define VSS_IMVM_CMD_CREATE_PASSIVE_SESSION             0x000110ffu
#define VSS_IMVM_CMD_DESTROY_SESSION                    0x0001003cu
#define VSS_IMVM_CMD_ATTACH_VOCPROC                     0x0001123eu
#define VSS_IMVM_CMD_DETACH_VOCPROC                     0x0001123fu
#define VSS_IMVM_CMD_ATTACH_STREAM                      0x0001123cu
#define VSS_IMVM_CMD_DETACH_STREAM                      0x0001123du
#define VSS_IMVM_CMD_SET_CAL_DUAL_CONTROL               0x00011327u
#define VSS_IMVM_CMD_SET_CAL_NETWORK                    0x0001137au
#define VSS_IMVM_CMD_SET_CAL_MEDIA_TYPE                 0x0001137bu
#define VSS_IMVM_CMD_SET_TIMING_OFFSETS                 0x000111e0u
#define VSS_IVOLUME_CMD_SET_STEP                        0x000112c2u
#define VSS_IMVM_CMD_START_VOICE                        0x00011190u
#define VSS_IMVM_CMD_STOP_VOICE                         0x00011192u
#define VSS_IMVM_CMD_SET_MAILBOX_MEMORY_CONFIG          0x0001333bu

#define VSS_ISTREAM_CMD_CREATE_PASSIVE_SESSION          0x00011140u
#define VSS_ISTREAM_CMD_SET_MEDIA_TYPE                  0x00011186u
#define VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V3 0x00013169u
#define VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V2 0x000112bfu
#define VSS_IVOCPROC_CMD_TOPOLOGY_COMMIT                0x00013198u
#define VSS_IVOCPROC_CMD_ENABLE                         0x000100c6u
#define VSS_ICOMMON_CMD_SET_PARAM_V2                    0x0001133du
#define VSS_ICOMMON_CMD_SET_PARAM_V3                    0x00013245u
#define VSS_ITTY_CMD_SET_TTY_MODE                       0x00011196u

#define VSS_MODULE_CVD_GENERIC                          0x0001316eu
#define VSS_PARAM_VOCPROC_DEV_CHANNEL_INFO_TX           0x0001328eu
#define VSS_PARAM_VOCPROC_DEV_CHANNEL_INFO_RX           0x0001328fu
#define VSS_PARAM_VOCPROC_DEV_CHANNEL_INFO_EC_REF       0x00013290u
#define VSS_PARAM_VOCPROC_MEDIA_FORMAT_TX               0x00013253u
#define VSS_PARAM_VOCPROC_MEDIA_FORMAT_RX               0x00013254u
#define VSS_PARAM_VOCPROC_MEDIA_FORMAT_EC_REF           0x00013255u

#define VSS_IVOCPROC_TOPOLOGY_ID_NONE                   0x00010f70u
#define VSS_IVOCPROC_VOCPROC_MODE_EC_INT_MIXING         0x00010f7cu
#define VSS_ICOMMON_CAL_NETWORK_ID_NONE                 0x0001135eu
#define VSS_MEDIA_ID_NONE                               0x00010f71u

#define VSS_APR_BASIC_RSP_RESULT                        0x000110e8u
#define APR_IBASIC_RSP_RESULT                           0x000100beu

#define LMI_VOICE_MAILBOX_BYTES         0x20000u
/*
 * (2026-12-10) The voice call's own AFE port. lmi's Android drives a call on TERT_MI2S, not on the primary
 * one: /vendor/etc/mixer_paths.xml, path "voicemmode1-call speaker", sets
 *     TERT_MI2S_RX_Voice Mixer VoiceMMode1 = 1
 *     VoiceMMode1_Tx Mixer TX_CDC_DMA_TX_3_MMode1 = 1
 *     VOC_EXT_EC MUX = TERT_MI2S_TX
 * while the primary port carries music ("deep-buffer-playback handset": RX_CDC_DMA_RX_0 Audio Mixer
 * MultiMedia1). This file said 0x1000 (PRIMARY_MI2S_RX) and the structure's own comment said 0x1004, so a
 * call's CVP was told to put the far end on the port music plays through; the modem then ends the call
 * with "Internal Codec Failure" (cause 333) -- the sound never reaches the path it expects.
 * boot-arg voice_rx_port=N still overrides, so the two can be compared on the phone.
 */
/*
 * (2026-12-11) 0x1000, the port hakios.sound.c actually starts.
 *
 * This said 0x1004 (TERT_MI2S_RX) because lmi's Android mixer_paths.xml routes a voice call there
 * ("TERT_MI2S_RX_Voice Mixer VoiceMMode1 = 1"). But this kernel's sound driver starts PRIMARY_MI2S_RX
 * (0x1000) and nothing else -- hakios.sound.c has no 0x1004 anywhere -- and the DSP will not put a
 * vocproc's output on an AFE port nobody started. The symptom is exact: the I2S clocks run
 * ("gpio138(SCK)=11176 gpio141(WS)=488") while the data line stays zero ("gpio139(SD0)=0 (ones 0)",
 * "the guard, 5 s: peaks in 0, out 0", "what iOS wrote while they were on peaked at 0% of full
 * scale"), and the amplifiers shut down after three seconds of silence.
 */
#define LMI_AFE_PORT_MI2S_RX            0x1000u /* PRIMARY_MI2S_RX: the port hakios.sound.c starts */
#define LMI_AFE_PORT_MI2S_RX_TERT       0x1004u /* TERT_MI2S_RX: what lmi's Android mixer_paths uses */
#define LMI_AFE_PORT_TX_CDC_DMA_TX_3    0xb037u /* WCD938x handset mic path */
/* (ALSA's SNDRV_PCM_FORMAT numbers: what a vocproc's channel info and media format take) */
#define VOICE_FMT_S16_LE                2u
#define VOICE_FMT_S24_LE                6u

#define HAKIOS_VOICE_GET_STATE          _IOR('v', 1, struct lmi_voice_audio_state)
#define HAKIOS_VOICE_SET_ACTIVE         _IOW('v', 2, uint32_t)

struct lmi_voice_audio_state {
	uint32_t        version;        /* 1 */
	uint32_t        size;           /* sizeof(this) */
	uint32_t        enabled;        /* voice_audio=1 boot-arg */
	uint32_t        dsp_ready;      /* 1 once hakios_voice_dsp_up() ran */
	uint32_t        call_active;    /* 1 while a call is connected/active */
	uint32_t        cvd_active;     /* 1 while MVM/CVS/CVP path is up */
	uint32_t        sample_rate;    /* 8000 (CS) or 16000 (WB/VoLTE) */
	uint32_t        tx_afe_port;    /* 0xb037 */
	uint32_t        rx_afe_port;    /* 0x1004 */
	uint32_t        mvm_handle;
	uint32_t        cvs_handle;
	uint32_t        cvp_handle;
	uint64_t        mailbox_phys;   /* physical address of 0x20000 voice_mhi pool */
	uint32_t        mailbox_size;
	uint32_t        last_err;
};

static struct lmi_voice_audio_state voice_audio_state = {
	.version = 1,
	.size = sizeof(struct lmi_voice_audio_state),
	.sample_rate = 8000,
	.tx_afe_port = LMI_AFE_PORT_TX_CDC_DMA_TX_3,
	.rx_afe_port = LMI_AFE_PORT_MI2S_RX,
};
/* (boot-arg voice_rx_port=N: which port a call's far end comes out of -- see LMI_AFE_PORT_MI2S_RX) */
static uint32_t voice_rx_port_arg;

static uint32_t
voice_rx_port(void)
{
	if (voice_rx_port_arg == 0 &&
	    PE_parse_boot_argn("voice_rx_port", &voice_rx_port_arg, sizeof(voice_rx_port_arg)) && voice_rx_port_arg != 0) {
		hakios_tl("voice: the call's RX port from the boot arguments: %#x\n", voice_rx_port_arg);
	}
	return voice_rx_port_arg != 0 ? voice_rx_port_arg : LMI_AFE_PORT_MI2S_RX;
}
SYSCTL_OPAQUE(_kern_hakios, OID_AUTO, voice_audio_state, CTLFLAG_RD | CTLFLAG_LOCKED,
    &voice_audio_state, sizeof(voice_audio_state), "S,lmi_voice_audio_state",
    "ADSP CVD (MVM/CVS/CVP) and voice_mhi audio routing state");

static LCK_GRP_DECLARE(voice_lock_group, "hakios-voice");
static LCK_MTX_DECLARE(voice_lock, &voice_lock_group);
static vm_offset_t voice_mailbox_va;
/* Retain the local session index alongside the handles through teardown. */
static uint16_t voice_session_src_port;
static bool voice_worker_running;
static bool voice_want_active;
static uint32_t voice_want_rate = 8000;
static hakios_voice_mapper_t voice_adsp_mapper;
static hakios_voice_mapper_t voice_mdm_mapper;
static bool voice_adsp_smmu_ready;
static bool voice_mdm_ready;
static bool voice_mailbox_configured;
static uint64_t voice_mailbox_adsp_iova;
static uint64_t voice_mailbox_mdm_iova;

static void
voice_ensure_mailbox(void)
{
	static const uint32_t aligns[] = { 0x400000u, 0x100000u, LMI_VOICE_MAILBOX_BYTES, 0 };
	vm_offset_t va = 0;
	kern_return_t kr = KERN_FAILURE;

	if (voice_mailbox_va != 0) {
		return;
	}
	/*
	 * (2026-12-11) The block the boot loader claimed below 4 GB, when it claimed one (voice_mbox_pa=; see
	 * loader.c: the kernel's own window starts at 4 GB, so nothing it allocates lies where the modem's voice
	 * needs it). Mapped straight, not allocated: the loader already proved the memory is free by claiming it.
	 */
	{
		uint64_t pa = 0;

		uint32_t low_on = 0;

		/*
		 * (2026-12-11) Off unless asked for. Mapping the loader's low block straight and touching it
		 * panicked the kernel once ("Unaligned kernel data abort") -- the way ml_io_map_unmappable hands
		 * that memory back is not what a shared DMA buffer needs, so voice_low_mbox=1 is the switch and
		 * the default stays the allocation that works.
		 */
		if (PE_parse_boot_argn("voice_low_mbox", &low_on, sizeof(low_on)) && low_on != 0) {
			(void)PE_parse_boot_argn("voice_mbox_pa", &pa, sizeof(pa));
		}
		if (pa != 0 && pa < 0x100000000ull) {
			vm_offset_t mapped = ml_io_map_unmappable((vm_offset_t)pa, LMI_VOICE_MAILBOX_BYTES, 0);

			if (mapped != 0) {
				/*
				 * (2026-12-11) Nothing is written to it here. ml_io_map_unmappable hands back Device
				 * memory, and Device memory refuses unaligned access and the cache maintenance this file
				 * does for an allocated buffer: the first attempt memset() it and walked it with
				 * "dc civac", and the kernel died with "Unaligned kernel data abort". For a mailbox the
				 * modem and the DSP write, an uncached mapping is what is wanted anyway -- the loader has
				 * already zeroed the block it claimed.
				 */
				voice_mailbox_va = mapped;
				voice_audio_state.mailbox_phys = pa;
				voice_audio_state.mailbox_size = LMI_VOICE_MAILBOX_BYTES;
				hakios_tl("voice: the mailbox is the loader's low block at phys %#llx (below 4 GB)\n",
				    (unsigned long long)pa);
				return;
			}
			hakios_tl("voice: the loader's low block %#llx would not map; falling back to an allocation\n",
			    (unsigned long long)pa);
		}
	}
	/*
	 * (2026-12-11) The mailbox has to be BELOW 4 GB. The OnePlus 8 port records the failure that awaits
	 * above it: "below 4 GB, as the device tree's mailbox_region (alloc-ranges 0..0xffffffff, no-map):
	 * above it the modem's voice got as far as VSS_IMEMORY_CMD_MAP_PHYSICAL and the DSP stopped". Every
	 * run here has landed above it -- 0x10dc00000, 0x110000000 -- so the below-4-GB pass has never won,
	 * and the unrestricted one has. Each ceiling is tried and each answer said, so that what the kernel
	 * can give is a fact in the log rather than a guess.
	 */
	{
		static const uint32_t ceilings[] = { 0x100000000ull /* 4 GB */, 0xc0000000ull, 0x90000000ull, 0 };
		static const char *const names[] = { "below 4 GB", "below 3 GB", "below 2.25 GB", "unrestricted" };

		for (unsigned c = 0; c < sizeof(ceilings) / sizeof(ceilings[0]) && va == 0; c++) {
			ppnum_t max_p = ceilings[c] != 0 ? (ppnum_t)((ceilings[c] >> PAGE_SHIFT) - 1) : 0;

			for (unsigned i = 0; i < sizeof(aligns) / sizeof(aligns[0]) && va == 0; i++) {
				ppnum_t align_mask = aligns[i] != 0 ? (ppnum_t)((aligns[i] >> PAGE_SHIFT) - 1) : 0;

				kr = kmem_alloc_contig(kernel_map, &va, LMI_VOICE_MAILBOX_BYTES,
				    PAGE_MASK, max_p, align_mask,
				    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
				if (kr != KERN_SUCCESS) {
					va = 0;
				}
			}
			hakios_tl("voice: mailbox %s: %s (kr=%d)\n", names[c],
			    va != 0 ? "allocated" : "no memory", kr);
		}
	}
	if (kr == KERN_SUCCESS && va != 0) {
		memset((void *)va, 0, LMI_VOICE_MAILBOX_BYTES);
		for (vm_offset_t line = va; line < va + LMI_VOICE_MAILBOX_BYTES; line += 64) {
			__asm__ volatile ("dc civac, %0" : : "r" (line));
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		voice_mailbox_va = va;
		voice_audio_state.mailbox_phys = (uint64_t)kvtophys(va);
		voice_audio_state.mailbox_size = LMI_VOICE_MAILBOX_BYTES;
		hakios_tl("voice: allocated voice_mhi mailbox 0x%x bytes at phys %#llx\n",
		    LMI_VOICE_MAILBOX_BYTES, (unsigned long long)voice_audio_state.mailbox_phys);
	} else {
		voice_audio_state.last_err = (uint32_t)kr;
		hakios_tl("voice: kmem_alloc_contig failed (%d)\n", kr);
	}
}

static bool
voice_apr_send_ports(uint8_t svc, uint16_t from_port, uint16_t to_port, uint32_t opcode,
    const void *payload, uint32_t len, struct hakios_apr_answer *ans)
{
	struct hakios_apr_answer local;
	struct hakios_apr_answer *dst = ans != NULL ? ans : &local;

	memset(dst, 0, sizeof(*dst));
	if (!hakios_adsp_apr_ports(svc, from_port, to_port, 0, opcode, payload, len, 500, dst)) {
		voice_audio_state.last_err = ETIMEDOUT;
		return false;
	}
	if (dst->opcode == VSS_APR_BASIC_RSP_RESULT && dst->length >= 8 && dst->words[1] != 0) {
		voice_audio_state.last_err = dst->words[1];
		return false;
	}
	if (dst->opcode == APR_IBASIC_RSP_RESULT && dst->length >= 4 && dst->words[0] != 0) {
		voice_audio_state.last_err = dst->words[0];
		return false;
	}
	return true;
}

static bool
voice_apr_send(uint8_t svc, uint16_t port, uint32_t opcode, const void *payload, uint32_t len, struct hakios_apr_answer *ans)
{
	return voice_apr_send_ports(svc, port, port, opcode, payload, len, ans);
}

extern bool hakios_adsp_ssctl_event(const char *subsys, uint32_t event) __attribute__((weak));

/*
 * (2026-12-10) Which AFE ports this DSP has, asked by starting each and listening: a port it does not have is
 * refused, one it has is started (and stopped again). lmi's Android puts a call's far end on
 * RX_CDC_DMA_RX_0 ("voicemmode1-call handset" in /vendor/etc/mixer_paths.xml), while TERT_MI2S_RX (0x1004),
 * which this driver was using, is that file's "voicemmode1-call speaker": the loudspeaker's port. The port
 * number of RX_CDC_DMA_RX_0 is not written down anywhere here -- 0xb000, 0xb021, 0xb023 and 0xb025 all
 * appear in lmi's audio_platform.ko near the routing tables -- so it is asked for instead of guessed.
 * boot-arg voice_port_probe=1; the answers are one line each in the log.
 */
static struct {
	uint16_t port;
	bool accepted;
} voice_probe_results[20];
static uint32_t voice_probe_count;

static void
voice_probe_dump(void)
{
	for (uint32_t i = 0; i < voice_probe_count; i++) {
		hakios_tl("voice: probe port %#x: %s\n", voice_probe_results[i].port,
		    voice_probe_results[i].accepted ? "ACCEPTED" : "refused");
	}
}

static void voice_port_probe(void);
static void voice_probe_dump(void);

void
hakios_voice_probe_now(void)
{
	static uint32_t probe_arg;
	static bool read_done, ran;

	if (!read_done) {
		read_done = true;
		(void)PE_parse_boot_argn("voice_port_probe", &probe_arg, sizeof(probe_arg));
	}
	if (probe_arg == 0 || ran) {
		return;
	}
	ran = true;
	voice_port_probe();
	voice_probe_dump();
}

static void
voice_port_probe(void)
{
	static const uint16_t candidates[] = {
		0xb000u, 0xb001u, 0xb002u, 0xb003u, 0xb005u,      /* RX_CODEC_DMA_RX_0..5, the usual numbering */
		0xb020u, 0xb021u, 0xb022u, 0xb023u, 0xb025u,      /* the ones lmi's own table holds */
		0xb030u, 0xb031u, 0xb032u, 0xb033u,               /* WSA_CODEC_DMA_RX_0..3, the speaker DACs */
		0x1004u, 0x1000u,                                 /* TERT_MI2S_RX / PRIMARY_MI2S_RX, for reference */
	};

	for (unsigned i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		uint16_t start[2] = { candidates[i], 0u };
		struct hakios_apr_answer ans;
		bool ok = voice_apr_send_ports(APR_SVC_AFE, 0u, 0u, 0x000100e5u /* AFE_PORT_CMD_DEVICE_START */,
		    start, sizeof(start), &ans);

		if (voice_probe_count < sizeof(voice_probe_results) / sizeof(voice_probe_results[0])) {
			voice_probe_results[voice_probe_count].port = candidates[i];
			voice_probe_results[voice_probe_count].accepted = ok;
			voice_probe_count++;
		}
		hakios_tl("voice: port %#x: start %s (rsp=%#x w0=%#x w1=%#x)\n", candidates[i],
		    ok ? "accepted" : "refused", ans.opcode, ans.words[0], ans.words[1]);
		if (ok) {
			uint16_t stop[2] = { candidates[i], 0u };

			(void)voice_apr_send_ports(APR_SVC_AFE, 0u, 0u, 0x000100e6u /* AFE_PORT_CMD_DEVICE_STOP */,
			    stop, sizeof(stop), NULL);
		}
	}
	hakios_tl("voice: the port probe is done\n");
}

static void voice_configure_mailbox_force(bool force);

static void
voice_configure_mailbox(void)
{
	voice_configure_mailbox_force(false);
}

/*
 * (2026-12-10) Told again before every call. The OnePlus 8's port (hk_mic.c) says the mailbox's addresses
 * are handed to MVM "before each call"; here they were handed over once, when the modem came up, and the
 * one-shot flag then kept every later attempt out. The modem's window into our memory is rebuilt whenever
 * its SMMU context is (a run's log shows mdm=0x20c58000 and then mdm=0x214ac000 for the same mailbox), so an
 * address MVM kept from the first time can be one that no longer translates -- and the failure it produces
 * is the one a call ends with here: "Internal Codec Failure" (cause 333).
 */
static void
voice_configure_mailbox_force(bool force)
{
	hakios_voice_mapper_t adsp_map, mdm_map;
	uint64_t adsp_iova, mdm_iova, phys;
	uint32_t sz;
	bool en, dsp, mdm, configured;

	lck_mtx_lock(&voice_lock);
	en = voice_audio_state.enabled != 0;
	dsp = voice_audio_state.dsp_ready != 0;
	mdm = voice_mdm_ready;
	adsp_map = voice_adsp_mapper;
	mdm_map = voice_mdm_mapper;
	configured = voice_mailbox_configured;
	adsp_iova = voice_mailbox_adsp_iova;
	mdm_iova = voice_mailbox_mdm_iova;
	lck_mtx_unlock(&voice_lock);

	if (!en || !dsp || !mdm || (configured && !force) || adsp_map == NULL || mdm_map == NULL) {
		return;
	}
	if (hakios_adsp_ssctl_event != NULL) {
		(void)hakios_adsp_ssctl_event("esoc0", 1u); /* SSCTL_SSR_EVENT_AFTER_POWERUP */
		(void)hakios_adsp_ssctl_event("modem", 1u);
	}
	voice_ensure_mailbox();
	phys = voice_audio_state.mailbox_phys;
	sz = voice_audio_state.mailbox_size;
	if (phys == 0 || sz == 0) {
		return;
	}
	if (adsp_iova == 0) {
		if (!adsp_map(phys, sz, &adsp_iova) || adsp_iova == 0) {
			return;
		}
		lck_mtx_lock(&voice_lock);
		voice_mailbox_adsp_iova = adsp_iova;
		lck_mtx_unlock(&voice_lock);
	}
	if (mdm_iova == 0) {
		if (!mdm_map(phys, sz, &mdm_iova) || mdm_iova == 0) {
			return;
		}
		lck_mtx_lock(&voice_lock);
		voice_mailbox_mdm_iova = mdm_iova;
		lck_mtx_unlock(&voice_lock);
	}

	/* Exact 20-byte audio_q6.ko voice_mhi_set_mailbox_memory_config payload */
	struct __attribute__((packed)) {
		uint64_t adsp_mem_addr;
		uint64_t mdm_mem_addr;
		uint32_t mem_size;
	} mcfg = {
		.adsp_mem_addr = adsp_iova,
		.mdm_mem_addr = mdm_iova,
		.mem_size = sz,
	};
	struct hakios_apr_answer ans;
	bool ok = voice_apr_send_ports(APR_SVC_MVM, 0x0103u, 0u, VSS_IMVM_CMD_SET_MAILBOX_MEMORY_CONFIG,
	    &mcfg, sizeof(mcfg), &ans);

	hakios_tl("voice: MVM SET_MAILBOX_MEMORY_CONFIG adsp=%#llx mdm=%#llx sz=%#x ok=%d rsp=%#x from=%#x w0=%#x w1=%#x err=%#x\n",
	    (unsigned long long)adsp_iova, (unsigned long long)mdm_iova, sz, ok ? 1 : 0,
	    ans.opcode, ans.from_port, ans.words[0], ans.words[1], ok ? 0u : voice_audio_state.last_err);
	if (ok) {
		lck_mtx_lock(&voice_lock);
		voice_mailbox_configured = true;
		voice_audio_state.last_err = 0;
		lck_mtx_unlock(&voice_lock);
	}
}

static bool
voice_send_cvp_channel_info(uint16_t cvp_h, const char *tag, uint32_t param_id,
    uint32_t channels, uint32_t bits_per_sample)
{
	struct __attribute__((packed)) {
		uint32_t mem_handle;
		uint64_t mem_address;
		uint32_t mem_size;
		uint32_t module_id;
		uint32_t param_id;
		uint16_t param_size;
		uint16_t reserved;
		uint32_t num_channels;
		uint32_t bits_per_sample;
		uint8_t  channel_mapping[32];
	} pkt;
	struct hakios_apr_answer ans;
	bool ok;

	memset(&pkt, 0, sizeof(pkt));
	pkt.mem_size = 0x34u; /* 12-byte param_v2 header + 40-byte payload */
	pkt.module_id = VSS_MODULE_CVD_GENERIC;
	pkt.param_id = param_id;
	pkt.param_size = 0x28u;
	pkt.num_channels = channels;
	pkt.bits_per_sample = bits_per_sample;
	if (channels == 2u) {
		pkt.channel_mapping[0] = 1u;
		pkt.channel_mapping[1] = 2u;
	} else {
		pkt.channel_mapping[0] = 3u;
	}

	ok = voice_apr_send_ports(APR_SVC_CVP, voice_session_src_port, cvp_h, VSS_ICOMMON_CMD_SET_PARAM_V2,
	    &pkt, sizeof(pkt), &ans);
	hakios_tl("voice: CVP CH_INFO(%s ch=%u bits=%u) ok=%d rsp=%#x w0=%#x w1=%#x\n",
	    tag, channels, bits_per_sample, ok ? 1 : 0, ans.opcode, ans.words[0], ans.words[1]);
	return ok;
}

/* In-band VSS endpoint descriptor shared by SET_PARAM_V2 and V3. */
struct voice_endpoint_format {
	uint32_t port_id;
	uint16_t num_channels;
	uint16_t bits_per_sample;
	uint32_t sample_rate;
	uint8_t channel_mapping[32];
} __attribute__((packed));
_Static_assert(sizeof(struct voice_endpoint_format) == 44, "CVP endpoint size");
_Static_assert(__builtin_offsetof(struct voice_endpoint_format, sample_rate) == 8, "CVP endpoint rate");

static bool
voice_send_cvp_media_fmt(uint16_t cvp_h, const char *tag, uint32_t param_id,
    uint16_t afe_port, uint32_t sample_rate, uint16_t channels, uint16_t bits_per_sample)
{
	struct __attribute__((packed)) {
		uint32_t mem_handle;
		uint64_t mem_address;
		uint32_t mem_size;
		uint32_t module_id;
		uint32_t param_id;
		uint16_t param_size;
		uint16_t reserved;
		struct voice_endpoint_format media;
	} pkt_v2;
	struct hakios_apr_answer ans;
	bool ok;

	memset(&pkt_v2, 0, sizeof(pkt_v2));
	pkt_v2.mem_size = sizeof(pkt_v2) - 16u;
	pkt_v2.module_id = VSS_MODULE_CVD_GENERIC;
	pkt_v2.param_id = param_id;
	pkt_v2.param_size = sizeof(pkt_v2.media);
	pkt_v2.media.port_id = afe_port;
	pkt_v2.media.sample_rate = sample_rate;
	pkt_v2.media.num_channels = channels;
	pkt_v2.media.bits_per_sample = bits_per_sample;
	if (channels == 2u) {
		pkt_v2.media.channel_mapping[0] = 1u;
		pkt_v2.media.channel_mapping[1] = 2u;
	} else {
		pkt_v2.media.channel_mapping[0] = 3u;
	}

	ok = voice_apr_send_ports(APR_SVC_CVP, voice_session_src_port, cvp_h, VSS_ICOMMON_CMD_SET_PARAM_V2,
	    &pkt_v2, sizeof(pkt_v2), &ans);
	if (!ok && (ans.words[1] == 2u || ans.words[1] == 3u)) {
		struct __attribute__((packed)) {
			uint32_t mem_handle;
			uint64_t mem_address;
			uint32_t mem_size;
			uint32_t module_id;
			uint32_t instance_id;
			uint32_t param_id;
			uint32_t param_size;
			struct voice_endpoint_format media;
		} pkt_v3;

		memset(&pkt_v3, 0, sizeof(pkt_v3));
		pkt_v3.mem_size = sizeof(pkt_v3) - 16u;
		pkt_v3.module_id = VSS_MODULE_CVD_GENERIC;
		pkt_v3.param_id = param_id;
		pkt_v3.param_size = sizeof(pkt_v3.media);
		pkt_v3.media = pkt_v2.media;
		ok = voice_apr_send_ports(APR_SVC_CVP, voice_session_src_port, cvp_h, VSS_ICOMMON_CMD_SET_PARAM_V3,
		    &pkt_v3, sizeof(pkt_v3), &ans);
		hakios_tl("voice: CVP MEDIA_FMT_V3(%s port=%#x sr=%u ch=%u bits=%u) ok=%d rsp=%#x w0=%#x w1=%#x\n",
		    tag, pkt_v2.media.port_id, pkt_v2.media.sample_rate, channels, bits_per_sample, ok ? 1 : 0, ans.opcode, ans.words[0], ans.words[1]);
		return ok;
	}
	hakios_tl("voice: CVP MEDIA_FMT(%s port=%#x sr=%u ch=%u bits=%u) ok=%d rsp=%#x w0=%#x w1=%#x\n",
	    tag, pkt_v2.media.port_id, pkt_v2.media.sample_rate, channels, bits_per_sample, ok ? 1 : 0, ans.opcode, ans.words[0], ans.words[1]);
	return ok;
}

static void
voice_bring_up_cvd(uint32_t sample_rate)
{
	struct hakios_apr_answer ans;
	static const struct {
		char name[20];
		uint16_t src_port;
	} sessions[] = {
		{ "11C05000", 6u },
		{ "default modem voice", 0u },
		{ "10DC1000", 3u },
		{ "default volte voice", 2u },
	};
	unsigned first = 0, limit = sizeof(sessions) / sizeof(sessions[0]);
	unsigned selected;
	uint32_t name_arg = 0;
	if (PE_parse_boot_argn("voice_name", &name_arg, sizeof(name_arg)) && name_arg >= 1 && name_arg <= limit) {
		first = name_arg - 1;
		limit = first + 1;
	}
	bool ok;
	uint16_t mvm_h = 0, cvs_h = 0, cvp_h = 0;

	{
		static uint32_t probe_arg;
		static bool probe_read, probed;

		if (!probe_read) {
			probe_read = true;
			(void)PE_parse_boot_argn("voice_port_probe", &probe_arg, sizeof(probe_arg));
		}
		if (probe_arg != 0 && !probed) {
			probed = true;
			voice_port_probe();            /* (see voice_port_probe(): which AFE ports this DSP has) */
		}
		voice_probe_dump();
	}
	/* (before each call: see voice_configure_mailbox_force) */
	voice_configure_mailbox_force(true);

	/*
	 * Wait briefly for hakios.mic (0xb037 TX_CDC_DMA_TX_3) to complete
	 * AFE_PORT_CMD_DEVICE_START before CVP ENABLE asks ADSP to bind both AFE ports.
	 */
	for (unsigned waited = 0; waited < 2500u && !hakios_mic_port_is_on(); waited += 20u) {
		delay_for_interval(20u, NSEC_PER_MSEC);
	}
	hakios_tl("voice: AFE ports ready check (rx=%#x tx=%#x tx_on=%d)\n",
	    voice_rx_port(), voice_audio_state.tx_afe_port,
	    hakios_mic_port_is_on() ? 1 : 0);

	for (selected = first; selected < limit; selected++) {
		ok = voice_apr_send_ports(APR_SVC_MVM, sessions[selected].src_port, 0u, VSS_IMVM_CMD_CREATE_PASSIVE_SESSION,
		    sessions[selected].name, sizeof(sessions[selected].name), &ans);
		hakios_tl("voice: MVM CREATE_PASSIVE_SESSION(\"%s\") src=%#x ok=%d rsp=%#x from=%#x w0=%#x w1=%#x err=%#x\n",
		    sessions[selected].name, sessions[selected].src_port, ok ? 1 : 0, ans.opcode, ans.from_port,
		    ans.words[0], ans.words[1], ok ? 0u : voice_audio_state.last_err);
		if (ok) break;
	}
	if (selected == limit) return;
	voice_session_src_port = sessions[selected].src_port;
	mvm_h = ans.from_port ? ans.from_port : 1u;
	voice_audio_state.mvm_handle = mvm_h;

	ok = voice_apr_send_ports(APR_SVC_CVS, voice_session_src_port, 0u, VSS_ISTREAM_CMD_CREATE_PASSIVE_SESSION,
	    sessions[selected].name, sizeof(sessions[selected].name), &ans);
	hakios_tl("voice: CVS CREATE_PASSIVE_SESSION(\"%s\") ok=%d rsp=%#x from=%#x w0=%#x w1=%#x err=%#x\n",
	    sessions[selected].name, ok ? 1 : 0, ans.opcode, ans.from_port, ans.words[0], ans.words[1],
	    ok ? 0u : voice_audio_state.last_err);
	if (ok) {
		cvs_h = ans.from_port ? ans.from_port : 1u;
		voice_audio_state.cvs_handle = cvs_h;

		/*
		 * (2026-12-11) No MVM ATTACH_STREAM here. A passive session already carries its
		 * stream: the DSP's own VS answers 0x1123c with rc 9 (ADSP_EALREADY) and drops its
		 * voice state machine into RESET, after which vs_voc_action_pktexg_event_enable()
		 * returns early ("Event based packet exchange is not enabled") and the modem and the
		 * DSP never exchange a frame. Android sends ATTACH_STREAM only for a VoIP session
		 * (q6voice.c:1226 under is_voip_session), and the OnePlus 8 port that has sound on
		 * VoLTE never sends it at all (hk_mic.c:2120-2136).
		 */
		hakios_tl("voice: no ATTACH_STREAM for a passive session (mvm=%#x, cvs=%#x)\n", mvm_h, cvs_h);
	}

	{
		uint8_t dual = 1;
		ok = voice_apr_send_ports(APR_SVC_MVM, voice_session_src_port, mvm_h, VSS_IMVM_CMD_SET_CAL_DUAL_CONTROL,
		    &dual, sizeof(dual), &ans);
		hakios_tl("voice: MVM SET_CAL_DUAL_CONTROL ok=%d rsp=%#x w0=%#x w1=%#x\n",
		    ok ? 1 : 0, ans.opcode, ans.words[0], ans.words[1]);
	}

	{
		struct __attribute__((packed)) {
			uint16_t mode;
			uint16_t tx_port_id;
			uint32_t tx_topology_id;
			uint16_t rx_port_id;
			uint32_t rx_topology_id;
			uint32_t profile_id;
			uint32_t vocproc_mode;
			uint16_t mute_mode;
			uint8_t  reserved[20];
		} cvp_cfg = {
			.mode = 2u,
			.tx_port_id = (uint16_t)voice_audio_state.tx_afe_port,
			.tx_topology_id = VSS_IVOCPROC_TOPOLOGY_ID_NONE,
			.rx_port_id = (uint16_t)voice_rx_port(),
			.rx_topology_id = 0x00010f77u, /* VSS_IVOCPROC_TOPOLOGY_ID_RX_DEFAULT */
			.profile_id = VSS_ICOMMON_CAL_NETWORK_ID_NONE,
			.vocproc_mode = VSS_IVOCPROC_VOCPROC_MODE_EC_INT_MIXING,
			.mute_mode = 0xffffu,
		};

		ok = voice_apr_send_ports(APR_SVC_CVP, voice_session_src_port, 0u, VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V3,
		    &cvp_cfg, sizeof(cvp_cfg), &ans);
		if (!ok) {
			ok = voice_apr_send_ports(APR_SVC_CVP, voice_session_src_port, 0u, VSS_IVOCPROC_CMD_CREATE_FULL_CONTROL_SESSION_V2,
			    &cvp_cfg, sizeof(cvp_cfg), &ans);
		}
		hakios_tl("voice: CVP CREATE(tx=%#x rx=%#x) ok=%d rsp=%#x from=%#x w0=%#x w1=%#x err=%#x\n",
		    cvp_cfg.tx_port_id, cvp_cfg.rx_port_id, ok ? 1 : 0, ans.opcode, ans.from_port,
		    ans.words[0], ans.words[1], ok ? 0u : voice_audio_state.last_err);
		if (ok) {
			/*
			 * (2026-12-10) The bit field here is ALSA's FORMAT number, not a bit count, and the counts and
			 * formats are the OnePlus 8 port's -- the same SoC, and the one place a call's sound is known to
			 * work on iOS here (hk_mic.c: "as Android on this phone, kprobes on apr_send_pkt on a real call,
			 * 2026-11-02: one channel to the speakers, centre, in ALSA's format numbers (6 S24_LE, 2 S16_LE);
			 * no MFC, no device channels"):
			 *     rx  1 channel, S24_LE (6), channel map centre (3)
			 *     tx  1 channel, S16_LE (2), channel map front-left (1)
			 *     ec  1 channel, S24_LE (6), centre (3)
			 * This sent 2 channels of "24" and 1 of "16", which are format numbers 24 and 16 -- neither is
			 * an ALSA format, so the DSP was told a layout nothing matches.
			 */
			cvp_h = ans.from_port ? ans.from_port : 1u;
			voice_audio_state.cvp_handle = cvp_h;

			/* (channel info + media format + topology commit before ENABLE, as audio_q6.ko's voice_setup_vocproc) */
			(void)voice_send_cvp_channel_info(cvp_h, "rx", VSS_PARAM_VOCPROC_DEV_CHANNEL_INFO_RX, 1u,
			    VOICE_FMT_S24_LE);
			(void)voice_send_cvp_channel_info(cvp_h, "tx", VSS_PARAM_VOCPROC_DEV_CHANNEL_INFO_TX, 1u,
			    VOICE_FMT_S16_LE);
			(void)voice_send_cvp_channel_info(cvp_h, "ec", VSS_PARAM_VOCPROC_DEV_CHANNEL_INFO_EC_REF, 1u,
			    VOICE_FMT_S24_LE);

			(void)voice_send_cvp_media_fmt(cvp_h, "rx", VSS_PARAM_VOCPROC_MEDIA_FORMAT_RX, cvp_cfg.rx_port_id, 48000u, 1u,
			    VOICE_FMT_S24_LE);
			(void)voice_send_cvp_media_fmt(cvp_h, "tx", VSS_PARAM_VOCPROC_MEDIA_FORMAT_TX, cvp_cfg.tx_port_id, 48000u, 1u,
			    VOICE_FMT_S16_LE);
			/* Internal EC mixing has no external AFE reference endpoint. */

			ok = voice_apr_send_ports(APR_SVC_CVP, voice_session_src_port, cvp_h, VSS_IVOCPROC_CMD_TOPOLOGY_COMMIT,
			    NULL, 0, &ans);
			hakios_tl("voice: CVP TOPOLOGY_COMMIT(cvp=%#x) ok=%d rsp=%#x w0=%#x w1=%#x err=%#x\n",
			    cvp_h, ok ? 1 : 0, ans.opcode, ans.words[0], ans.words[1],
			    ok ? 0u : voice_audio_state.last_err);

			ok = voice_apr_send_ports(APR_SVC_CVP, voice_session_src_port, cvp_h, VSS_IVOCPROC_CMD_ENABLE,
			    NULL, 0, &ans);
			hakios_tl("voice: CVP ENABLE(cvp=%#x) ok=%d rsp=%#x w0=%#x w1=%#x err=%#x\n",
			    cvp_h, ok ? 1 : 0, ans.opcode, ans.words[0], ans.words[1],
			    ok ? 0u : voice_audio_state.last_err);

			ok = voice_apr_send_ports(APR_SVC_MVM, voice_session_src_port, mvm_h, VSS_IMVM_CMD_ATTACH_VOCPROC,
			    &cvp_h, sizeof(cvp_h), &ans);
			hakios_tl("voice: MVM ATTACH_VOCPROC(mvm=%#x, cvp=%#x) ok=%d rsp=%#x w0=%#x w1=%#x err=%#x\n",
			    mvm_h, cvp_h, ok ? 1 : 0, ans.opcode, ans.words[0], ans.words[1],
			    ok ? 0u : voice_audio_state.last_err);

			uint32_t tty_mode = 0u;

			ok = voice_apr_send_ports(APR_SVC_MVM, voice_session_src_port, mvm_h, VSS_ITTY_CMD_SET_TTY_MODE,
			    &tty_mode, sizeof(tty_mode), &ans);
			hakios_tl("voice: MVM SET_TTY_MODE ok=%d rsp=%#x w0=%#x w1=%#x\n",
			    ok ? 1 : 0, ans.opcode, ans.words[0], ans.words[1]);
		}
	}

	/*
	 * Note: for passive modem sessions ("11C05000" / "default modem voice"), audio_q6.ko
	 * skips MVM SET_CAL_NETWORK, SET_CAL_MEDIA_TYPE, CVS SET_MEDIA_TYPE, and SET_TIMING
	 * (modem owns those on the passive stream), and sends VOL_STEP directly to CVP.
	 */
	if (cvp_h != 0) {
		struct __attribute__((packed)) {
			uint16_t direction;
			uint32_t value;
			uint16_t ramp_ms;
		} vol = { .direction = 1u, .value = 5u, .ramp_ms = 0u };

		ok = voice_apr_send_ports(APR_SVC_CVP, voice_session_src_port, cvp_h, VSS_IVOLUME_CMD_SET_STEP,
		    &vol, sizeof(vol), &ans);
		hakios_tl("voice: CVP VOL_STEP(cvp=%#x) ok=%d rsp=%#x w0=%#x w1=%#x\n",
		    cvp_h, ok ? 1 : 0, ans.opcode, ans.words[0], ans.words[1]);
	}


	ok = voice_apr_send_ports(APR_SVC_MVM, voice_session_src_port, mvm_h, VSS_IMVM_CMD_START_VOICE, NULL, 0, &ans);
	hakios_tl("voice: MVM START_VOICE(mvm=%#x) ok=%d rsp=%#x w0=%#x w1=%#x err=%#x\n",
	    mvm_h, ok ? 1 : 0, ans.opcode, ans.words[0], ans.words[1],
	    ok ? 0u : voice_audio_state.last_err);
	voice_audio_state.cvd_active = 1;
	voice_audio_state.sample_rate = sample_rate;
	if (ok) {
		voice_audio_state.last_err = 0;
	}
	hakios_tl("voice: ADSP CVD path armed (rate=%u tx=%#x rx=%#x mvm=%#x cvs=%#x cvp=%#x)\n",
	    sample_rate, voice_audio_state.tx_afe_port, voice_audio_state.rx_afe_port,
	    voice_audio_state.mvm_handle, voice_audio_state.cvs_handle, voice_audio_state.cvp_handle);
}

static void
voice_tear_down_cvd(void)
{
	if (voice_audio_state.mvm_handle != 0) {
		uint16_t mvm_h = (uint16_t)voice_audio_state.mvm_handle;
		(void)voice_apr_send_ports(APR_SVC_MVM, voice_session_src_port, mvm_h, VSS_IMVM_CMD_STOP_VOICE, NULL, 0, NULL);
		if (voice_audio_state.cvp_handle != 0) {
			uint16_t cvp_h = (uint16_t)voice_audio_state.cvp_handle;
			(void)voice_apr_send_ports(APR_SVC_MVM, voice_session_src_port, mvm_h, VSS_IMVM_CMD_DETACH_VOCPROC, &cvp_h, sizeof(cvp_h), NULL);
		}
		if (voice_audio_state.cvs_handle != 0) {
			uint16_t cvs_h = (uint16_t)voice_audio_state.cvs_handle;
			(void)voice_apr_send_ports(APR_SVC_MVM, voice_session_src_port, mvm_h, VSS_IMVM_CMD_DETACH_STREAM, &cvs_h, sizeof(cvs_h), NULL);
		}
		(void)voice_apr_send_ports(APR_SVC_MVM, voice_session_src_port, mvm_h, VSS_IMVM_CMD_DESTROY_SESSION, NULL, 0, NULL);
		voice_audio_state.mvm_handle = 0;
	}
	if (voice_audio_state.cvp_handle != 0) {
		uint16_t cvp_h = (uint16_t)voice_audio_state.cvp_handle;
		(void)voice_apr_send_ports(APR_SVC_CVP, voice_session_src_port, cvp_h, VSS_IMVM_CMD_DESTROY_SESSION, NULL, 0, NULL);
		voice_audio_state.cvp_handle = 0;
	}
	if (voice_audio_state.cvs_handle != 0) {
		uint16_t cvs_h = (uint16_t)voice_audio_state.cvs_handle;
		(void)voice_apr_send_ports(APR_SVC_CVS, voice_session_src_port, cvs_h, VSS_IMVM_CMD_DESTROY_SESSION, NULL, 0, NULL);
		voice_audio_state.cvs_handle = 0;
	}
	voice_audio_state.cvd_active = 0;
}

bool
hakios_voice_is_active(void)
{
	return voice_audio_state.call_active != 0;
}

/*
 * (k30 bili212-tfa3, Option A) Runtime call volume via TFA9874 TDMSPKG (0x61[9:6]) + AMPE.
 * Without CVP volume calibration (0x11374/0x1307b) registered from ACDB, ADSP rejects
 * VSS_IVOLUME_CMD_SET_STEP (0x112c2) with ADSP_EFAILED (w1=0x1) on every step. Drive the
 * speaker amplifier directly instead; hakios.sound.c restores TDMSPKG=4 when the call ends.
 */
/* (k30 bili212-hud) Exported to SpringBoard (libredwood-sb.dylib) for the call volume HUD bar. */
struct hakios_voice_vol_state {
	uint32_t version;   /* 1 */
	uint32_t seq;       /* incremented on every call volume button press */
	uint32_t active;    /* 1 while cellular call is active */
	uint32_t step;      /* 0..max_step */
	uint32_t max_step;  /* HAKIOS_VOICE_VOL_MAX */
};
static struct hakios_voice_vol_state voice_vol_hud = {
	.version = 1u,
	.seq = 0u,
	.active = 0u,
	.step = HAKIOS_VOICE_VOL_DEFAULT,
	.max_step = HAKIOS_VOICE_VOL_MAX,
};
SYSCTL_OPAQUE(_kern_hakios, OID_AUTO, voice_vol_state, CTLFLAG_RD | CTLFLAG_LOCKED,
    &voice_vol_hud, sizeof(voice_vol_hud), "S,hakios_voice_vol_state", "call volume HUD state");

static uint32_t voice_vol_step = HAKIOS_VOICE_VOL_DEFAULT;

uint32_t
hakios_voice_get_volume(void)
{
	return voice_vol_step;
}

void
hakios_voice_volume_poke(void)
{
	voice_vol_hud.active = (voice_audio_state.call_active || voice_audio_state.cvd_active) ? 1u : 0u;
	voice_vol_hud.step = voice_vol_step;
	voice_vol_hud.max_step = HAKIOS_VOICE_VOL_MAX;
	__atomic_add_fetch(&voice_vol_hud.seq, 1u, __ATOMIC_RELEASE);
}

bool
hakios_voice_set_volume(uint32_t step)
{
	bool ok;

	if (step > HAKIOS_VOICE_VOL_MAX) {
		step = HAKIOS_VOICE_VOL_MAX;
	}
	voice_vol_step = step;
	voice_vol_hud.step = step;
	voice_vol_hud.max_step = HAKIOS_VOICE_VOL_MAX;
	if (!voice_audio_state.call_active && !voice_audio_state.cvd_active) {
		voice_vol_hud.active = 0u;
		return false;
	}
	voice_vol_hud.active = 1u;
	__atomic_add_fetch(&voice_vol_hud.seq, 1u, __ATOMIC_RELEASE);
	ok = hakios_tfa_set_volume(step);
	hakios_tl("voice: call volume step=%u -> TFA9874 hw ok=%d\n", step, ok ? 1 : 0);
	return ok;
}

static void
voice_worker(__unused void *param, __unused wait_result_t wr)
{
	bool tried_mcfg = false;
	bool tried_bringup = false;

	for (;;) {
		bool target_active, cur_active, dsp_up, en, need_mcfg, need_cvd;
		uint32_t rate;

		lck_mtx_lock(&voice_lock);
		target_active = voice_want_active;
		rate = voice_want_rate;
		cur_active = voice_audio_state.cvd_active != 0;
		dsp_up = voice_audio_state.dsp_ready != 0;
		en = voice_audio_state.enabled != 0;
		need_mcfg = !tried_mcfg && en && dsp_up && !voice_mailbox_configured && voice_mdm_ready &&
		    voice_adsp_smmu_ready && voice_adsp_mapper != NULL && voice_mdm_mapper != NULL;
		need_cvd = en && dsp_up && (target_active != cur_active) && (!target_active || !tried_bringup);
		if (!need_mcfg && !need_cvd) {
			voice_worker_running = false;
			lck_mtx_unlock(&voice_lock);
			break;
		}
		lck_mtx_unlock(&voice_lock);

		if (need_mcfg) {
			tried_mcfg = true;
			voice_configure_mailbox();
		}
		if (need_cvd) {
			if (target_active) {
				tried_bringup = true;
				voice_bring_up_cvd(rate);
			} else {
				tried_bringup = false;
				voice_tear_down_cvd();
			}
		}
	}
	thread_terminate(current_thread());
}

static void
voice_kick_worker(void)
{
	if (!voice_audio_state.enabled || !voice_audio_state.dsp_ready) {
		return;
	}
	lck_mtx_lock(&voice_lock);
	if (!voice_worker_running) {
		thread_t th = THREAD_NULL;
		voice_worker_running = true;
		lck_mtx_unlock(&voice_lock);
		if (kernel_thread_start(voice_worker, NULL, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		} else {
			lck_mtx_lock(&voice_lock);
			voice_worker_running = false;
			lck_mtx_unlock(&voice_lock);
		}
		return;
	}
	lck_mtx_unlock(&voice_lock);
}

void
hakios_voice_on(bool active, uint32_t sample_rate)
{
	uint32_t sr = (sample_rate == 16000u || sample_rate == 8000u) ? sample_rate : 8000u;

	lck_mtx_lock(&voice_lock);
	voice_audio_state.call_active = active ? 1u : 0u;
	voice_audio_state.sample_rate = sr;
	voice_want_active = active;
	voice_want_rate = sr;
	voice_vol_hud.active = active ? 1u : 0u;
	voice_vol_hud.step = voice_vol_step;
	lck_mtx_unlock(&voice_lock);

	if (voice_audio_state.enabled) {
		hakios_tl("voice: call %s (rate=%u Hz, dsp_ready=%u)\n",
		    active ? "CONNECTED" : "ENDED", sr, voice_audio_state.dsp_ready);
		voice_kick_worker();
	}
}

void
hakios_voice_dsp_up(void)
{
	uint32_t v = 0;

	PE_parse_boot_argn("voice_audio", &v, sizeof(v));
	lck_mtx_lock(&voice_lock);
	voice_audio_state.enabled = (v != 0) ? 1u : 0u;
	voice_audio_state.dsp_ready = 1u;
	lck_mtx_unlock(&voice_lock);
	if (voice_audio_state.enabled) {
		uint32_t probe = 0;

		(void)probe;
		voice_ensure_mailbox();
		hakios_tl("voice: ADSP voice audio armed (voice_audio=%u, mailbox=%#llx)\n",
		    v, (unsigned long long)voice_audio_state.mailbox_phys);
		voice_kick_worker();
	}
}

void
hakios_voice_dsp_down(void)
{
	lck_mtx_lock(&voice_lock);
	voice_want_active = false;
	voice_audio_state.dsp_ready = 0;
	voice_adsp_smmu_ready = false;
	voice_mailbox_adsp_iova = 0;
	voice_mailbox_configured = false;
	lck_mtx_unlock(&voice_lock);
	if (voice_audio_state.cvd_active != 0) {
		voice_tear_down_cvd();
	}
}

void
hakios_voice_diag(const char *tag)
{
	uint32_t hdr[8] = {};

	voice_probe_dump();
	uint32_t nz = 0;
	uint32_t first_nz_off = 0xffffffffu;
	uint32_t first_nz_val = 0;

	if (voice_mailbox_va != 0) {
		for (vm_offset_t line = voice_mailbox_va;
		    line < voice_mailbox_va + LMI_VOICE_MAILBOX_BYTES; line += 64) {
			__asm__ volatile ("dc civac, %0" : : "r" (line));
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		const volatile uint32_t *w = (const volatile uint32_t *)voice_mailbox_va;
		for (uint32_t i = 0; i < 8; i++) {
			hdr[i] = w[i];
		}
		for (uint32_t i = 0; i < LMI_VOICE_MAILBOX_BYTES / 4; i++) {
			uint32_t v = w[i];
			if (v != 0) {
				if (nz == 0) {
					first_nz_off = i * 4;
					first_nz_val = v;
				}
				nz++;
			}
		}
	}
	hakios_tl("voice: diag(%s): active=%u cvd=%u mcfg=%u phys=%#llx adsp=%#llx mdm=%#llx "
	    "nz=%u first=(%#x:%#x) w0..3=[%#x %#x %#x %#x]\n",
	    tag != NULL ? tag : "?", voice_audio_state.call_active, voice_audio_state.cvd_active,
	    voice_mailbox_configured ? 1u : 0u,
	    (unsigned long long)voice_audio_state.mailbox_phys,
	    (unsigned long long)voice_mailbox_adsp_iova,
	    (unsigned long long)voice_mailbox_mdm_iova,
	    nz, first_nz_off, first_nz_val, hdr[0], hdr[1], hdr[2], hdr[3]);
	hakios_sound_dsp_faults();
}

void
hakios_voice_register_adsp_mapper(hakios_voice_mapper_t fn)
{
	lck_mtx_lock(&voice_lock);
	voice_adsp_mapper = fn;
	lck_mtx_unlock(&voice_lock);
	voice_kick_worker();
}

void
hakios_voice_register_mdm_mapper(hakios_voice_mapper_t fn)
{
	lck_mtx_lock(&voice_lock);
	voice_mdm_mapper = fn;
	lck_mtx_unlock(&voice_lock);
	voice_kick_worker();
}

void
hakios_voice_adsp_smmu_up(void)
{
	lck_mtx_lock(&voice_lock);
	voice_adsp_smmu_ready = true;
	lck_mtx_unlock(&voice_lock);
	voice_kick_worker();
}

void
hakios_voice_mdm_up(bool ready)
{
	lck_mtx_lock(&voice_lock);
	voice_mdm_ready = ready;
	if (!ready) {
		voice_mailbox_mdm_iova = 0;
		voice_mailbox_configured = false;
	}
	lck_mtx_unlock(&voice_lock);
	if (ready) {
		voice_kick_worker();
	}
}

static int
voice_dev_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
voice_dev_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
voice_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	if (uio_offset(uio) >= (user_ssize_t)sizeof(voice_audio_state)) {
		return 0;
	}
	return uiomove((caddr_t)&voice_audio_state, sizeof(voice_audio_state), uio);
}

static int
voice_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused struct proc *p)
{
	if (cmd == HAKIOS_VOICE_GET_STATE) {
		memcpy(data, &voice_audio_state, sizeof(voice_audio_state));
		return 0;
	}
	if (cmd == HAKIOS_VOICE_SET_ACTIVE) {
		if (!kauth_cred_issuser(kauth_cred_get())) {
			return EPERM;
		}
		uint32_t on = *(uint32_t *)data;
		hakios_voice_on(on != 0, voice_audio_state.sample_rate);
		return 0;
	}
	return ENOTTY;
}

static const struct cdevsw voice_cdevsw = {
	.d_open = voice_dev_open, .d_close = voice_dev_close, .d_read = voice_dev_read, .d_write = eno_rdwrt,
	.d_ioctl = voice_dev_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
hakios_voice_init(void)
{
	uint32_t v = 0;
	int major = cdevsw_add(-1, &voice_cdevsw);

	PE_parse_boot_argn("voice_audio", &v, sizeof(v));
	voice_audio_state.enabled = (v != 0) ? 1u : 0u;
	if (major >= 0) {
		(void)devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-voice");
	}
}
