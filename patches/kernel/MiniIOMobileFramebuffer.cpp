/*
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). There is no hardware behind it that we drive: a "swap" copies the pixels of the
 * surfaces of its layers into that memory, and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of iOS 16.5. Everything not implemented is logged once.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>

extern "C" {
#include <console/video_console.h>
extern struct vc_info vinfo;            /* the boot framebuffer, as the text console knows it */
}

#include <IOKit/IOBufferMemoryDescriptor.h>

#include "MiniIOSurface.h"

extern "C" void hakios_hud_draw(uint32_t *fb, uint32_t stride, uint32_t width, uint32_t height);

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);
extern "C" void hakios_gpu_screen(bool on);
extern "C" volatile bool hakios_screen_off;
/* the panel's scan (bsd/dev/hakios.display.c; sys/hakios.display.h, which iokit/ does not see) */
struct hakios_display_scan {
	int ok;
	uint32_t lines, shown, millihz;
	uint64_t line_ns, frame_ns;
};
extern "C" int hakios_display_regs_start(void);
extern "C" int hakios_display_brightness_dbv(uint32_t level);   /* bsd/dev/hakios.display.c */
extern "C" int hakios_display_panel_power(int on);
extern "C" void hakios_display_set_active(int on);
extern "C" int hakios_display_is_active(void);
extern "C" void hakios_cpufreq_note_wake(void);
/* (the backlight service, defined below: it needs the display driver, not the other way round) */
extern void HakiosBacklightStart(void);
extern void HakiosBacklightDisplayPower(bool on);
extern "C" int hakios_display_scan_start(void);
extern "C" const struct hakios_display_scan * hakios_display_scan(void);
extern "C" int hakios_display_wait_lines(uint32_t first, uint32_t last, uint64_t limit_ns);
extern "C" uint64_t hakios_display_next_frame_ns(void);
extern "C" int hakios_display_command_mode(void);
/* (k30 sysapp161) fb_flip=2: the engine's frame source address is double buffered; flip between three panel-memory blocks */
extern "C" uint32_t hakios_display_flip_probe(void);
extern "C" int hakios_display_flip_to(uint32_t phys, uint64_t timeout_ns);
extern "C" void hakios_display_flip_state(uint32_t * addr, uint32_t * flush);
extern "C" int hakios_display_wait_copy(uint64_t copy_ns, uint64_t limit_ns);
extern "C" vm_offset_t hakios_display_panel_map(vm_offset_t phys, vm_size_t size);
/* the row the panel's DMA is sending now (hakios.display.c): the copy follows it */
extern "C" uint32_t hakios_display_line(uint32_t *frame);

/* IOConnectCallMethod selectors of the framebuffer user client (iOS 16.5) */
enum {
	kFBMethodGetLayerDefaultSurface = 3,
	kFBMethodSwapBegin              = 4,
	kFBMethodSwapEnd                = 5,
	kFBMethodSwapWait               = 6,
	kFBMethodGetID                  = 7,
	kFBMethodGetDisplaySize         = 8,
	kFBMethodRequestPowerChange     = 12,
	kFBMethodSwapSignal             = 20,
	kFBMethodGetDigitalOutState     = 25,
	kFBMethodGetDotPitch            = 28,
	kFBMethodGetDisplayArea         = 29,
	kFBMethodSwapCancel             = 52,
	kFBMethodGetColorRemapMode      = 57,
	kFBMethodNotifications          = 72,
	kFBMethodChangeFrameInfo        = 73,
	kFBMethodSupportedFrameInfo     = 74,
	kFBMethodGetCurrentAbsoluteTime = 77,
	kFBMethodGetBlock               = 79,
	kFBMethodSwapCancelAll          = 81,
	kFBMethodGetProtectionOptions   = 82,
};

/* The swap request (IOMobileFramebufferSwapEnd): 0x46c bytes, of which we read these. */
#define SWAP_SIZE               0x46c
#define SWAP_ID                 0x50
#define SWAP_SURFACE(layer)     (0x54 + 4 * (layer))    /* surface number, 0 = none */
#define SWAP_SOURCE(layer)      (0x64 + 16 * (layer))   /* x, y, width, height in the surface */
#define SWAP_ENABLED(layer)     (0xa4 + 4 * (layer))
#define SWAP_DEST(layer)        (0xc4 + 16 * (layer))   /* x, y, width, height on the display */
#define SWAP_LAYERS_SET         0x104                   /* bit per layer given in this swap */
#define SWAP_LAYERS_CLEARED     0x108
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          8
#define kFBRefreshHz            60                      /* unless boot-arg fb_hz says otherwise */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define SWAP_GPU_MS             500                     /* a frame the GPU has not drawn by then is shown as it is */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint64_t gFBLogged[2];           /* selectors already reported */
static uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */

/*
 * The display user space is told about. The system carries the identity of the iPhone X
 * (see the loader), and iOS knows what screen that phone has: with any other size
 * MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's, and a swap scales the picture to the panel that is
 * really there (in QEMU the loader makes the panel exactly this size and nothing is scaled).
 * Boot-args fbwidth= and fbheight= change the size reported.
 */
#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBDefaultWidth);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBDefaultHeight);
/*
 * Boot-arg fbscale=2: the same 375 x 812 points drawn at two pixels a point instead of three.
 * Everything that is drawn is drawn by the processor, and this is 2.25 times fewer pixels to
 * draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBPointsWide           375
#define kFBPointsHigh           812
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
static TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);

/*
 * A recording of the screen, for a machine one cannot look at while it runs (the phone is
 * reached only through the boot loader, before and after the kernel).
 * Boot-args rec_secs=N [rec_start=S] [rec_mb=M]: from S seconds after the first frame, for N
 * seconds, every frame that is shown is also kept -- one pixel of every REC_STEP in each
 * direction, three bytes a pixel -- in a piece of memory of M megabytes (default 480, which
 * is 520 frames) that is left in place when the kernel returns to the loader. The loader
 * hands it to the host ("xl recording"), where tools/recording.py makes a video of it.
 *
 *   struct rec_header, then per frame: struct rec_frame, width * height pixels (R, G, B)
 *
 * Boot-arg rec_ring=1: when the memory is full the recording does not stop but goes on over its
 * oldest frames, so that what it holds at the end is the last of the run: for something that
 * happens once in a long session, the run is ended right after it (five fingers) and the frames
 * before it are there. The header ("RWREC003") says where the oldest frame is (frames are all
 * the same size, one after the other) and when the recording began, in the kernel's time, for the
 * frames to be matched with what the window server's per-frame lines (glframes=1,
 * userland/src/eagl.c) say. rec_step=N (2 to 8, default 3) keeps one pixel of every N instead of 3:
 * N = 4 holds 1.8 times as many frames, 6 four times. The memory is taken from the system's for the
 * whole run: 640 MB of it under a long session of applications had iOS killing processes for
 * memory, SpringBoard and the window server among them (two respring in one run); 256 did not.
 */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 0);
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", kFBRefreshHz);
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 1);
/*
 * Boot-arg fb_threads=N (1 to 8): so many processors scale a frame onto the panel together (see
 * drawRows()). Three by default: a frame is in the panel's memory 3 ms after its turn instead of 9
 * to 10 (the phone, 15 October; fb_threads=1 is how it was).
 */
static TUNABLE(uint32_t, gThreads, "fb_threads", 2);
#define SWAP_QUEUE              2                       /* frames that may wait for the panel at most (fb_queue) */
static TUNABLE(uint32_t, gQueue, "fb_queue", 2);
/* (k30 sysapp161) fb_flip=2: three panel-memory blocks, the frame shown by flipping VIG0's source address (no CPU copy);
 * fb_flip=0 keeps the staging buffers and the memcpy. */
static TUNABLE(uint32_t, gFlip, "fb_flip", 2);
#define K30_FLIP_BLOCKS 3
static inline unsigned
swapQueue(void)
{
	return gQueue >= 1 && gQueue <= SWAP_QUEUE ? gQueue : 1;
}
/*
 * Boot-arg touch_lat=1: a line for every swap handed over ("tl: s ID at US") and for every frame
 * put on the panel ("tl: v ID ready US shown US done US": the GPU done with it, its beat come, the
 * pixels in the panel's memory), in microseconds of mach_absolute_time, for measuring how long a
 * touch takes to show (tools/latency.py; the touch's own lines: drivers/input/hakios.input.c).
 */
static TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);

static inline uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

static uint32_t gScanHz;

static inline uint32_t
refreshHz(void)
{
	if (gScanHz != 0) return gScanHz;
	return gRefreshHz >= 1 && gRefreshHz <= 240 ? gRefreshHz : kFBRefreshHz;
}
static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

struct rec_header {
	char     magic[8];              /* "RWREC003" */
	uint32_t width, height;
	uint32_t frames;
	uint32_t oldest;                /* the place of the oldest frame (rec_ring; 0 until the memory has once been full) */
	uint64_t began;                 /* when the first frame was recorded, in nanoseconds of the kernel's time */
};
struct rec_frame {
	uint64_t nanoseconds;           /* since the first frame of the recording */
};

extern "C" uint64_t loader_recording[3];        /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct RowJob;

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	uint8_t *       fBase;                  /* the boot framebuffer: the panel */
	vm_offset_t     fPanelAlias;            /* the panel memory, mapped write-combining */
	IOBufferMemoryDescriptor * fComposeMemory[2];
	uint8_t *       fComposeBase[2];        /* double-buffered command-mode staging */
	uint8_t *       fDrawBase;              /* active composition target (fComposeBase[fComposeIdx] or fBase) */
	uint32_t        fComposeBytes;
	int             fNumCompose;
	int             fComposeIdx;
	int             fShownIdx;
	int             fPrevComposeIdx;
	/* (k30 sysapp161) fb_flip=2 */
	uint8_t *       fFlipBase[K30_FLIP_BLOCKS];
	uint32_t        fFlipPhys[K30_FLIP_BLOCKS];
	int             fFlipOn;
	int             fFlipFail;
	uint64_t        fCopyNs;
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the display as user space sees it */
	MiniIOSurface * fDefaultSurface;
	uint32_t        fSwapID;
	uint32_t        fSwapsShown;
	uint32_t        fLayersShown;           /* which layers the last swap had a surface in */
	bool            fGraphics;              /* the text console has been told to stop */
	/*
	 * A frame goes to the panel when the GPU is done with it: a thread of ours waits for that
	 * and copies it there, and whoever made the frame is back at the next one meanwhile. One
	 * frame waits at a time: the swap after it is held, in SwapEnd, until this one is being
	 * copied to the panel. Whoever draws is so at most two frames ahead of the panel, and
	 * needs a third surface to be that: CoreAnimation makes itself a new one for every frame.
	 * By default two frames may wait (boot-arg fb_queue=1: one, as before): CoreAnimation draws on a
	 * clock of its own, and a SwapEnd held past its next tick makes that tick late, the clock going
	 * on from there (rc.jobs.fps: 28% of the frames over 16.7 ms with two, 33% with one).
	 */
	IOLock *        fSwapLock;              /* around the next five */
	uint8_t         fSwap[SWAP_QUEUE][SWAP_SIZE];
	uint8_t         fLastSwap[SWAP_SIZE];   /* the swaps on their way to the panel (fb_queue), from fSwapFirst on */
	MiniIOSurface * fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]; /* ... their surfaces, held from SwapEnd on: their maker may let go of them */
	unsigned        fSwapFirst, fSwapsWaiting;
	IOLock *        fCopyLock;
	int             fCopyActiveIdx;
	int             fCopyPendingIdx;
	bool            fCopyDone;
	bool            fCopyWanted;
	uint64_t        fCopyWaitedNs;
	uint64_t        fStatScanWaitNs;
	uint64_t        fStatCopyNs;
	uint64_t        fNextTicket, fCompletedTicket;
	/*
	 * ... and not whenever the GPU happens to be done, but on a beat of the refresh rate
	 * (boot-arg fb_beat=0: at once): frames then follow each other at an even pace whatever
	 * each took to draw, as long as there is one for every beat. The beat is this driver's own.
	 * (CoreAnimation does not go by the refresh notifications of this driver -- it never asks
	 * for them -- but by a clock of its own at the rate it reads here; and where the panel's
	 * scan is nobody can read: the display block's register clock is off.) It starts with a
	 * frame that comes later than a beat and a half after the one before -- the first after a
	 * pause, or every one of a renderer that does not keep up, the software one: such a frame
	 * is shown at once, a beat would only make it later still -- and gives way by an eighth of
	 * what a frame is early or late, so that frames are ready some six milliseconds before
	 * their beat: neither a slow one nor a quick one then lands on the wrong side of it.
	 */
	uint64_t        fBeat;                  /* the beat the last frame was shown on */
	uint64_t        fDrawNs;
	uint32_t        fStatScanWaits, fStatScanMissed;
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint8_t *       fRecBase;
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */
	uint64_t        fRecCost, fRecCostMax;  /* what copying the recorded frames took (mach_absolute_time), and the worst */
	uint32_t        fRecCosted;             /* ... of how many frames: a line every 120 */

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	void publishModes(void);
	MiniIOSurface * defaultSurface(void);
	void present(const uint8_t * swap);
	void completeSwap(void);
	void show(const uint8_t * swap, MiniIOSurface ** surfaces);
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	static void copierMain(void * self, wait_result_t result);
	void copier(void);
	void reportFrameTimes(void);
	void drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst, bool alpha);
	void drawLayerYUV(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	void drawRows(const struct RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow);
	static void helperMain(void * self, wait_result_t result);
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersStarted;
	volatile int32_t fHelperNextRow;
	uint32_t *      fHelperBlend[7];
	void record(MiniIOSurface * s);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

static IOMobileFramebuffer *gHakiosFrameBuffer;	/* the one this boot made, for the USB console shot (hakios.usb.c) */

static void
setNumber(OSDictionary * dict, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

/*
 * The modes of the display, the way CoreAnimation reads them (the properties TimingElements
 * and ColorElements; without a mode it draws nothing). One timing, the panel's size at
 * 60 Hz (boot-arg fb_hz=N: at N), with one colour mode, 8-bit RGB. The identifiers are what "the current mode"
 * (block 0x40) answers with.
 */
#define kFBTimingID     1
#define kFBColorID      1

void
IOMobileFramebuffer::publishModes(void)
{
	OSDictionary * timing = OSDictionary::withCapacity(8);
	OSDictionary * horizontal = OSDictionary::withCapacity(4);
	OSDictionary * vertical = OSDictionary::withCapacity(4);
	OSDictionary * color = OSDictionary::withCapacity(8);
	OSArray * timings = OSArray::withCapacity(1);
	OSArray * colors = OSArray::withCapacity(1);
	const uint32_t rate = refreshHz() << 16;                /* 16.16 fixed point */

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL || timings == NULL || colors == NULL) {
		return;
	}
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 1);
	setNumber(color, "EOTF", 1);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "Score", 1);
	color->setObject("IsVirtual", kOSBooleanFalse);
	colors->setObject(color);

	setNumber(horizontal, "Active", fWidth);
	setNumber(horizontal, "Total", fWidth);
	setNumber(horizontal, "SyncRate", rate);
	setNumber(horizontal, "PreciseSyncRate", rate);
	setNumber(vertical, "Active", fHeight);
	setNumber(vertical, "Total", fHeight);
	setNumber(vertical, "SyncRate", rate);
	setNumber(vertical, "PreciseSyncRate", rate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "Score", 1);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
}

bool
IOMobileFramebuffer::start(IOService * provider)
{
	thread_t thread;
	fPanelAlias = 0;
	fComposeMemory[0] = fComposeMemory[1] = NULL;
	fComposeBase[0] = fComposeBase[1] = NULL;
	fDrawBase = NULL;
	fComposeBytes = 0;
	fNumCompose = 0;
	fComposeIdx = fShownIdx = 0;
	fPrevComposeIdx = -1;
	fFlipOn = 0;
	fFlipFail = 0;
	for (int i = 0; i < K30_FLIP_BLOCKS; i++) {
		fFlipBase[i] = NULL;
		fFlipPhys[i] = 0;
	}
	fCopyLock = NULL;
	fCopyActiveIdx = fCopyPendingIdx = -1;
	fCopyDone = true;
	fCopyWanted = false;
	fCopyWaitedNs = 0;
	fStatScanWaitNs = 0;
	fStatCopyNs = 0;
	fCopyNs = 1200000;
	fNextTicket = fCompletedTicket = 0;

	if (!IOService::start(provider)) {
		return false;
	}
	if (vinfo.v_baseaddr == 0 || vinfo.v_width == 0 || vinfo.v_height == 0 || vinfo.v_depth != 32) {
		IOLog("MiniIOMobileFramebuffer: no usable boot framebuffer (%ux%u, depth %u)\n", vinfo.v_width, vinfo.v_height,
		    vinfo.v_depth);
		return false;
	}
	fLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	if (kernel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fCopyLock = IOLockAlloc();
	if (fCopyLock == NULL || kernel_thread_start(&IOMobileFramebuffer::copierMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to copy frames into the panel's memory with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames into the panel's memory");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	/* (k30 sysapp126) do NOT force 3->6; keep fb_threads as tuned (default 2) to stop saturating big cores */
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (kernel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
			fThreads = i + 1;
			break;
		}
		thread_set_thread_name(thread, "frames to the panel: a helper");
		thread_deallocate(thread);
	}
	fBase = (uint8_t *) vinfo.v_baseaddr;
	{
		uint64_t phys = vinfo.v_physaddr != 0 ? vinfo.v_physaddr : 0x9c000000ULL;
		unsigned given = 0, wcomb = 1;

		if (PE_parse_boot_argn("fb_phys", &given, sizeof(given)) && given != 0) {
			phys = given;
		}
		PE_parse_boot_argn("fb_wcomb", &wcomb, sizeof(wcomb));
		{
			uint64_t fbytes = (uint64_t) vinfo.v_rowbytes * vinfo.v_height;
			uint64_t step = (fbytes + 4095) & ~4095ULL;
			vm_size_t mapsz = (vm_size_t) fbytes;

			if (gFlip == 2) {
				mapsz = (vm_size_t) (step * K30_FLIP_BLOCKS);
				for (int i = 0; i < K30_FLIP_BLOCKS; i++) {
					fFlipPhys[i] = (uint32_t) (phys + (uint64_t) i * step);
				}
			}
			if (wcomb != 0 && phys != 0) {
				fPanelAlias = hakios_display_panel_map((vm_offset_t) phys, mapsz);
				for (int i = 0; i < K30_FLIP_BLOCKS; i++) {
					fFlipBase[i] = fPanelAlias ? (uint8_t *) fPanelAlias + (size_t) i * step : NULL;
				}
			}
		}
		hakios_tl("fb: panel phys %#llx (vinfo %#llx), wcomb=%u alias=%#lx\n",
		    (unsigned long long) phys, (unsigned long long) vinfo.v_physaddr,
		    (uint64_t) wcomb, (unsigned long) fPanelAlias);
	}
	fPanelWidth = vinfo.v_width;
	fPanelHeight = vinfo.v_height;
	fRowBytes = vinfo.v_rowbytes;
	fWidth = gFBWidth ? gFBWidth : fPanelWidth;
	fHeight = gFBHeight ? gFBHeight : fPanelHeight;
	if (gFBScale != 0 && gFBScale != kFBDefaultScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		fWidth = kFBPointsWide * scale;
		fHeight = kFBPointsHigh * scale;
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	{
		uint32_t torch_mode = 3;
		(void) PE_parse_boot_argn("torch", &torch_mode, sizeof(torch_mode));
		if (torch_mode != 0) {
			IORegistryEntry * cam = IORegistryEntry::fromPath("/product/camera", gIODTPlane);
			if (cam != NULL) {
				uint32_t one = 1;
				cam->setProperty("flash", &one, sizeof(one));
				cam->release();
				IOLog("MiniIOMobileFramebuffer: /product/camera flash=set (torch=%u)\n", torch_mode);
			} else {
				IORegistryEntry * prod = IORegistryEntry::fromPath("/product", gIODTPlane);
				IOLog("MiniIOMobileFramebuffer: /product/camera MISSING (prod=%p, torch=%u)\n", prod, torch_mode);
				if (prod != NULL) {
					IORegistryEntry * new_cam = new IORegistryEntry;
					if (new_cam != NULL && new_cam->init()) {
						new_cam->setName("camera");
						if (new_cam->attachToParent(prod, gIODTPlane)) {
							uint32_t one = 1;
							new_cam->setProperty("flash", &one, sizeof(one));
							IOLog("MiniIOMobileFramebuffer: created /product/camera with flash=1\n");
						}
						new_cam->release();
					}
					prod->release();
				}
			}
		}
	}
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fDiff = gDiff != 0;
	fDiffLeft = fDiffTop = ~0u;
	IOLog("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\n", fWidth, fHeight,
	    fPanelWidth, fPanelHeight, fRowBytes);

	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecBase = (uint8_t *) header;
			fRecSize = (uint64_t) gRecMegabytes << 20;
			fRecUsed = sizeof(*header);
			bzero(header, sizeof(*header));
			memcpy(header->magic, "RWREC003", 8);
			header->width = fWidth / REC_STEP;
			header->height = fHeight / REC_STEP;
			loader_recording[0] = memory->getPhysicalSegment(0, NULL);
			loader_recording[1] = fRecUsed;
			loader_recording[2] = (uint64_t) (uintptr_t) fRecBase;
			IOLog("MiniIOMobileFramebuffer: recording %u s of the screen at %ux%u from second %u, into %u MB at %#llx%s\n",
			    gRecSeconds, header->width, header->height, gRecStart, gRecMegabytes, loader_recording[0],
			    gRecRing ? ", the last of it kept (rec_ring)" : "");
		} else {
			IOLog("MiniIOMobileFramebuffer: no memory for a recording of %u MB\n", gRecMegabytes);
		}
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	/* for who draws with the GPU (userland/src/eagl.c): a frame need not be waited for before it is handed over */
	setProperty("HakiosWaitsForGPU", kOSBooleanTrue);
	/* the panel's scan, if it can be read: its rate is then the one published, unless fb_hz= is given */
	{
		uint32_t want = 0, beat = 99;

		PE_parse_boot_argn("fb_beat", &beat, sizeof(beat));
		/*
		 * What the display driver will decide from, before it decides: the two
		 * pacing arguments, and which INTF address the scan start would take --
		 * the Kona one only when hakios-board says "umi" or "lmi". A run that
		 * shows tearing, or one that stops before launchd, otherwise says nothing
		 * about which was in force. (The board name itself is read inside
		 * hakios.display.c, whose logging already covers it.)
		 */
		hakios_tl("display: start(): fb_scan=%u fb_beat=%u\n",
		    (uint64_t)(!PE_parse_boot_argn("fb_scan", &want, sizeof(want)) || want != 0),
		    (uint64_t)beat);
	}
	/*
	 * The display block's registers and clocks, before anything else: the brightness
	 * is a DCS write through them and does not need the scan, which is off in the
	 * runs that have a picture (fb_scan, see hakios.display.c). Asking for them here
	 * as well as from the scan start is deliberate -- whichever path runs first maps
	 * them, and the other finds them made.
	 */
	hakios_display_regs_start();
	if (hakios_display_scan_start()) {
		uint32_t hz;
		const struct hakios_display_scan * scan = hakios_display_scan();

		if (!PE_parse_boot_argn("fb_hz", &hz, sizeof(hz)) && scan != NULL) {
			gScanHz = (scan->millihz + 500) / 1000;
		}
		IOLog("MiniIOMobileFramebuffer: frames follow the panel's scan, at %u a second\n", refreshHz());
		if (hakios_display_command_mode()) {
			uint64_t bytes = (uint64_t)fRowBytes * fPanelHeight;
			bool flipped = false;

#ifdef K30_FB_FLIP
			flipped = true;
#endif
			if (gFlip == 2 && fPanelAlias != 0) {
				uint32_t cur = hakios_display_flip_probe();
								if (cur != 0 && cur == fFlipPhys[0]) {
					fComposeBytes = (uint32_t)bytes;
					fNumCompose = 2;
					fComposeIdx = fShownIdx = 0;
					fDrawBase = fFlipBase[0];
					memcpy(fFlipBase[1], fBase, (size_t) bytes);
					memcpy(fFlipBase[2], fBase, (size_t) bytes);
					fFlipOn = 1;
					flipped = true;
									} else {
									}
			}
			if (bytes <= 64 * 1024 * 1024 && !flipped) {
				fComposeBytes = (uint32_t)bytes;
				for (int i = 0; i < 2; i++) {
					fComposeMemory[i] = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
					    kIODirectionInOut, bytes, PAGE_SIZE);
					if (fComposeMemory[i] == NULL) break;
					fComposeBase[i] = (uint8_t *)fComposeMemory[i]->getBytesNoCopy();
					memcpy(fComposeBase[i], fBase, bytes);
					fNumCompose++;
				}
			}
			if (fNumCompose > 0 && !fFlipOn) {
				fDrawBase = fComposeBase[0];
				hakios_tl("display: command-mode staging buffers=%d (%llu bytes each), fb_threads=%u\n",
				    (int64_t)fNumCompose, bytes, (uint64_t)fThreads);
			} else if (fNumCompose == 0) hakios_tl("display: no staging buffer; command-mode presentation remains unsynchronized\n");
		}
	}
	publishModes();
	setName("disp0");
	registerService();
	/*
	 * The brightness service, after this one is in the registry: CoreBrightness looks for it
	 * while the window server starts, which is after both are made.
	 */
	HakiosBacklightStart();
	return true;
}

/*
 * Are the first `rows` rows of a surface, `columns` 32-bit pixels of each, inside the memory it
 * has? Its stride, element height and size come from whoever made it, so they are checked here,
 * before anything reads the rows: in 64 bits, so that nothing wraps.
 */
static bool
surfaceHolds(const MiniIOSurface * s, uint64_t rows, uint64_t columns)
{
	if (rows == 0 || columns == 0) {
		return true;
	}
	return (uint64_t) s->info.offset + (rows - 1) * s->info.bytesPerRow + columns * 4 <= s->info.allocSize;
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */
void
IOMobileFramebuffer::record(MiniIOSurface * s)
{
	struct rec_header * header = (struct rec_header *) fRecBase;
	uint64_t now = mach_absolute_time(), since_first, since_start = 0, frame_size;
	struct rec_frame * frame;
	uint8_t * to;

	if (fFirstFrame == 0) {
		fFirstFrame = now;
	}
	if (fRecBase == NULL || fRecDone || s->info.width < fWidth || s->info.height < fHeight) {
		return;
	}
	/* a surface whose rows do not fit in its memory is not read */
	if (!surfaceHolds(s, fHeight, fWidth)) {
		return;
	}
	absolutetime_to_nanoseconds(now - fFirstFrame, &since_first);
	if (since_first < (uint64_t) gRecStart * NSEC_PER_SEC) {
		return;
	}
	if (fRecFirst == 0) {
		uint64_t began;

		fRecFirst = now;
		absolutetime_to_nanoseconds(now, &began);
		header->began = began;
		IOLog("MiniIOMobileFramebuffer: the recording begins at %llu.%03llu s of the kernel's time (mach_absolute_time)\n",
		    began / NSEC_PER_SEC, began / NSEC_PER_MSEC % 1000);
	}
	absolutetime_to_nanoseconds(now - fRecFirst, &since_start);
	frame_size = sizeof(*frame) + (uint64_t) header->width * header->height * 3;
	if (since_start > (uint64_t) gRecSeconds * NSEC_PER_SEC || (fRecUsed + frame_size > fRecSize && !gRecRing)) {
		fRecDone = true;
		IOLog("MiniIOMobileFramebuffer: recording finished: %u frames, %llu MB\n", header->frames, fRecUsed >> 20);
		return;
	}
	if (fRecUsed + frame_size > fRecSize) {
		/* (rec_ring) round again: over the oldest, which is the next one */
		fRecUsed = sizeof(*header);
		fRecWrapped = true;
	}
	frame = (struct rec_frame *) (fRecBase + fRecUsed);
	frame->nanoseconds = since_start;
	to = (uint8_t *) (frame + 1);
	for (uint32_t y = 0; y < header->height; y++) {
		const uint32_t * from = (const uint32_t *) (s->pixels() + (size_t) (y * REC_STEP + 1) * s->info.bytesPerRow);

		for (uint32_t x = 0; x < header->width; x++) {
			uint32_t pixel = from[x * REC_STEP + 1];        /* B G R A in memory */

			*to++ = (uint8_t) (pixel >> 16);
			*to++ = (uint8_t) (pixel >> 8);
			*to++ = (uint8_t) pixel;
		}
	}
	fRecUsed += frame_size;
	/* what the copy cost: it runs in the display's thread, between one frame and the next */
	now = mach_absolute_time() - now;
	fRecCost += now;
	fRecCostMax = now > fRecCostMax ? now : fRecCostMax;
	if (++fRecCosted == 120) {
		IOLog("MiniIOMobileFramebuffer: recording a frame took %llu us on average, %llu at worst (the last 120)\n",
		    micros(fRecCost) / 120, micros(fRecCostMax));
		fRecCost = fRecCostMax = 0;
		fRecCosted = 0;
	}
	if (!fRecWrapped) {
		header->frames++;
		loader_recording[1] = fRecUsed;
	} else {
		/* the memory full of frames: all of them are handed over, from the one after this */
		header->oldest = (uint32_t) ((fRecUsed - sizeof(*header)) / frame_size);
		if (header->oldest >= header->frames) {
			header->oldest = 0;
		}
		loader_recording[1] = sizeof(*header) + (uint64_t) header->frames * frame_size;
	}
}

MiniIOSurface *
IOMobileFramebuffer::defaultSurface(void)
{
	IOLockLock(fLock);
	if (fDefaultSurface == NULL) {
		fDefaultSurface = MiniIOSurfaceCreateSimple(fWidth, fHeight, FOURCC('B', 'G', 'R', 'A'));
	}
	IOLockUnlock(fLock);
	return fDefaultSurface;
}

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w) & 0xff00ff00;

	return rb | ga;
}

static inline uint64_t
blend2(uint64_t a2, uint64_t b2, uint32_t w)
{
	const uint64_t mask = 0x00ff00ff00ff00ffULL;
	uint64_t inv = 256u - w;
	uint64_t rb = (((a2 & mask) * inv + (b2 & mask) * w) >> 8) & mask;
	uint64_t ga = (((a2 >> 8) & mask) * inv + ((b2 >> 8) & mask) * w) & 0xff00ff00ff00ff00ULL;

	return rb | ga;
}

/*
 * Premultiplied BGRA SrcOver: composite `src` onto `dst`.
 */
static inline uint32_t
blendOver(uint32_t dst, uint32_t src)
{
	uint32_t a = src >> 24;

	if (a == 0) {
		return dst;
	}
	if (a == 255) {
		return src;
	}
	uint32_t inv = 255 - a;
	uint32_t rb = (dst & 0x00ff00ffu) * inv + 0x00800080u;
	rb = ((rb + ((rb >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
	uint32_t ga = ((dst >> 8) & 0x00ff00ffu) * inv + 0x00800080u;
	ga = ((ga + ((ga >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
	uint32_t rbSum = (src & 0x00ff00ffu) + rb;
	uint32_t gaSum = ((src >> 8) & 0x00ff00ffu) + ga;
	uint32_t rbOv = (rbSum >> 8) & 0x00010001u;
	uint32_t gaOv = (gaSum >> 8) & 0x00010001u;

	rbSum = (rbSum & 0x00ff00ffu) | (rbOv * 0xffu);
	gaSum = (gaSum & 0x00ff00ffu) | (gaOv * 0xffu);
	return rbSum | (gaSum << 8);
}

static inline uint32_t
clampU8(int32_t v)
{
	return (uint32_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * The rows of one layer, from `y0` to `y1` (panel rows), as drawLayer() has worked them out:
 * scaling a whole frame takes one processor some 9 ms, so with boot-arg fb_threads=N it is shared
 * out between N of them, each with rows of its own and a row of blending of its own.
 */
/* A layer's rectangle on the panel, in pixels, further out than this is not drawn (the panel is a few thousand wide). */
#define DST_LIMIT       (1 << 24)

struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	int32_t         ry0, ry1;       /* the rows of the rectangle that are on the panel: all that is looked at, whatever its size */
	bool            filter, unscaled, alpha;
};

void
IOMobileFramebuffer::drawRows(const RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, px1 = job->px1, py1 = job->py1, cx0 = job->cx0, cx1 = job->cx1;
	bool filter = job->filter;

	for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;

		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		to = (uint32_t *) ((fDrawBase != NULL ? fDrawBase : fBase) + (size_t) y * fRowBytes);
		if (job->unscaled) {
			const uint32_t * __restrict srcRow = (const uint32_t *) (pixels + (size_t) (sy + y - py0) * stride + (size_t) sx * 4);

			if (job->alpha) {
				uint32_t * __restrict out = to + px0;

				for (int32_t x = 0; x < sw; x++) {
					uint32_t px = srcRow[x];

					if (px != 0) {
						out[x] = blendOver(out[x], px);
					}
				}
			} else {
				/* not scaled at all */
				memcpy(to + px0, srcRow, (size_t) sw * 4);
			}
			continue;
		}
		if (filter) {
			int64_t at = sample_at(y - py0, sh, py1 - py0);
			uint32_t row = (uint32_t) (at >> 8), weight = (uint32_t) (at & 255);
			const uint32_t * upper = (const uint32_t *) (pixels + (size_t) (sy + row) * stride) + sx;

			if (weight == 0 || row + 1 >= (uint32_t) sh) {
				from = upper;
			} else {
				const uint32_t * lower = (const uint32_t *) (pixels + (size_t) (sy + row + 1) * stride) + sx;
				uint32_t first = fColumn[cx0], last = fColumn[cx1 - 1] + 1 < (uint32_t) sw ? fColumn[cx1 - 1] + 1 : fColumn[cx1 - 1];

				uint32_t * __restrict mixed = blendRow;

				uint32_t c = first;
				for (; c + 1 <= last; c += 2) {
					uint64_t a2, b2, m2;
					memcpy(&a2, upper + c, 8);
					memcpy(&b2, lower + c, 8);
					m2 = blend2(a2, b2, weight);
					memcpy(mixed + c, &m2, 8);
				}
				for (; c <= last; c++) {
					mixed[c] = blend(upper[c], lower[c], weight);
				}
				from = blendRow;
			}
		} else {
			from = (const uint32_t *) (pixels + (size_t) (sy + (int64_t) (y - py0) * sh / (py1 - py0)) * stride);
		}
		if (fDiff) {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = filter ? blend(from[fColumn[x]], from[fColumn[x] + (fColumnWeight[x] != 0)], fColumnWeight[x]) :
				    from[fColumn[x]];

				if (to[x] != value) {
					fDiffPixels++;
					fDiffLeft = (uint32_t) x < fDiffLeft ? (uint32_t) x : fDiffLeft;
					fDiffRight = (uint32_t) x > fDiffRight ? (uint32_t) x : fDiffRight;
					fDiffTop = (uint32_t) y < fDiffTop ? (uint32_t) y : fDiffTop;
					fDiffBottom = (uint32_t) y > fDiffBottom ? (uint32_t) y : fDiffBottom;
				}
			}
		}
		if (filter) {
			const uint32_t * __restrict column = fColumn + cx0;
			const uint16_t * __restrict weights = fColumnWeight + cx0;
			uint32_t * __restrict out = to + cx0;

			if (job->alpha) {
				for (uint32_t i = 0, n = (uint32_t) (cx1 - cx0); i < n; i++) {
					uint32_t c = column[i], w = weights[i], a = from[c];
					uint32_t px = w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);

					if (px != 0) {
						out[i] = blendOver(out[i], px);
					}
				}
			} else {
				uint32_t n = (uint32_t) (cx1 - cx0);
				uint32_t safe = n;
				while (safe > 0 && column[safe - 1] + 1 >= (uint32_t) sw) {
					safe--;
				}
				uint32_t i = 0;
				for (; i + 1 < safe; i += 2) {
					uint64_t ab0, ab1, out2;
					memcpy(&ab0, from + column[i], 8);
					memcpy(&ab1, from + column[i + 1], 8);
					uint32_t p0 = blend((uint32_t) ab0, (uint32_t) (ab0 >> 32), weights[i]);
					uint32_t p1 = blend((uint32_t) ab1, (uint32_t) (ab1 >> 32), weights[i + 1]);
					out2 = (uint64_t) p0 | ((uint64_t) p1 << 32);
					memcpy(out + i, &out2, 8);
				}
				for (; i < safe; i++) {
					uint64_t ab;
					memcpy(&ab, from + column[i], 8);
					out[i] = blend((uint32_t) ab, (uint32_t) (ab >> 32), weights[i]);
				}
				for (; i < n; i++) {
					uint32_t c = column[i], w = weights[i], a = from[c];
					out[i] = w == 0 ? a : blend(a, from[c + 1], w);
				}
			}
		} else if (job->alpha) {
			/* (k30 sysapp129) fast sequential 64-bit zero-skip on source row before touching fColumn/to */
			uint64_t row_any = 0;
			const uint32_t * __restrict srow = from + sx;
			int32_t sc = 0;
			for (; sc + 3 < sw; sc += 4) {
				uint64_t p0, p1;
				memcpy(&p0, srow + sc, 8);
				memcpy(&p1, srow + sc + 2, 8);
				row_any |= p0 | p1;
			}
			for (; sc < sw; sc++) row_any |= srow[sc];
			if (row_any == 0) continue;
			/* skip only non-transparent pixels (alpha != 0 in high byte) */
			const uint32_t * __restrict col = fColumn;
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t px = from[col[x]];
				if ((px & 0xff000000u) != 0) {
					to[x] = blendOver(to[x], px);
				}
			}
		} else {
			/* (k30 sysapp129) 4-px unrolled with packed 64-bit stores */
			const uint32_t * __restrict col = fColumn + cx0;
			uint32_t * __restrict out = to + cx0;
			int32_t n = cx1 - cx0, i = 0;
			for (; i + 3 < n; i += 4) {
				uint64_t p01 = (uint64_t)from[col[i]] | ((uint64_t)from[col[i + 1]] << 32);
				uint64_t p23 = (uint64_t)from[col[i + 2]] | ((uint64_t)from[col[i + 3]] << 32);
				memcpy(out + i, &p01, 8);
				memcpy(out + i + 2, &p23, 8);
			}
			for (; i < n; i++) {
				out[i] = from[col[i]];
			}
		}
	}
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersStarted++;
	IOLockUnlock(fb->fHelperLock);
	for (;;) {
		const RowJob * job;
		int32_t rows, y0, y1;
		uint32_t * blend;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		(void)rows;
		blend = fb->fHelperBlend[index];
		for (;;) {
			y0 = __atomic_fetch_add(&fb->fHelperNextRow, 32, __ATOMIC_RELAXED);
			if (y0 >= job->ry1) break;
			y1 = y0 + 32;
			if (y1 > job->ry1) y1 = job->ry1;
			fb->drawRows(job, y0, y1, blend);
		}
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0).
 */
void
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst, bool alpha)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1;
	bool filter = gFilter != 0;
	RowJob job;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	/* the rows and columns named must be in the surface's memory, whatever stride and size it was made with */
	if (!surfaceHolds(s, (uint32_t) (sy + sh), (uint32_t) (sx + sw))) {
		return;
	}
	/*
	 * the rectangle on the panel, worked out in 64 bits: the request's numbers are the caller's, and a
	 * rectangle of billions of rows is not drawn (nor looked at row by row)
	 */
	int64_t qx0 = (int64_t) dx * fPanelWidth / fWidth;
	int64_t qy0 = (int64_t) dy * fPanelHeight / fHeight;
	int64_t qx1 = ((int64_t) dx + dw) * fPanelWidth / fWidth;
	int64_t qy1 = ((int64_t) dy + dh) * fPanelHeight / fHeight;

	if (qx0 < -DST_LIMIT || qy0 < -DST_LIMIT || qx1 > DST_LIMIT || qy1 > DST_LIMIT) {
		return;
	}
	px0 = (int32_t) qx0;
	py0 = (int32_t) qy0;
	px1 = (int32_t) qx1;
	py1 = (int32_t) qy1;
	if (px1 <= px0 || py1 <= py0) {
		return;
	}
	/* nothing of it on the panel: nothing to draw (and the columns below are only worked out for ones that are) */
	if (px1 <= 0 || px0 >= (int32_t) fPanelWidth || py1 <= 0 || py0 >= (int32_t) fPanelHeight) {
		return;
	}
	/* (blending, a row of the picture mixed from two: room for it, for every one who draws rows) */
	if (filter && fBlendRowSize < (uint32_t) sw) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, fBlendRowSize);
		}
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
			}
		}
		fBlendRowSize = (uint32_t) sw;
		fBlendRow = IONew(uint32_t, fBlendRowSize);
		bool allocated = fBlendRow != NULL;

		for (unsigned i = 0; i + 1 < fThreads; i++) {
			fHelperBlend[i] = IONew(uint32_t, fBlendRowSize);
			allocated = allocated && fHelperBlend[i] != NULL;
		}
		if (!allocated) {
			/* every array that did get made is given back at the size it was made with, so that no later growth frees one with the wrong size */
			if (fBlendRow != NULL) {
				IODelete(fBlendRow, uint32_t, fBlendRowSize);
				fBlendRow = NULL;
			}
			for (unsigned i = 0; i + 1 < fThreads; i++) {
				if (fHelperBlend[i] != NULL) {
					IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
					fHelperBlend[i] = NULL;
				}
			}
			fBlendRowSize = 0;
		}
	}
	filter = filter && fBlendRow != NULL;
	/* which pixel of a source row each pixel of a panel row takes: worked out once, not 2.6 million times */
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = (uint32_t) px1 > fPanelWidth ? (int32_t) fPanelWidth : px1;
	for (int32_t x = cx0; x < cx1; x++) {
		if (filter) {
			int64_t at = sample_at(x - px0, sw, px1 - px0);

			fColumn[x] = (uint32_t) (at >> 8);              /* (in the blended row: from sx on) */
			fColumnWeight[x] = (uint16_t) (fColumn[x] + 1 < (uint32_t) sw ? at & 255 : 0);
		} else {
			fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
		}
	}
	job.pixels = s->pixels();
	job.stride = s->info.bytesPerRow;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.ry0 = py0 < 0 ? 0 : py0;
	job.ry1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	job.filter = filter;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && px0 >= 0 && (uint32_t) px1 <= fPanelWidth;
	job.alpha = alpha;
	if (fThreads <= 1 || fDiff || fHelpersStarted + 1 < fThreads) {
		drawRows(&job, job.ry0, job.ry1, fBlendRow);
		return;
	}
	/* work-steal in 32-row chunks so big A77 cores finish fast without waiting on LITTLE cores */
	IOLockLock(fHelperLock);
	fHelperNextRow = job.ry0;
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	for (;;) {
		int32_t y0 = __atomic_fetch_add(&fHelperNextRow, 32, __ATOMIC_RELAXED);
		if (y0 >= job.ry1) break;
		int32_t y1 = y0 + 32;
		if (y1 > job.ry1) y1 = job.ry1;
		drawRows(&job, y0, y1, fBlendRow);
	}
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}

/*
 * Draw a 2-plane 8-bit 4:2:0 YCbCr surface ('420v' / '420f') onto the panel.
 */
void
IOMobileFramebuffer::drawLayerYUV(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1, ry0, ry1;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	uint64_t yNeed = (uint64_t) s->info.offset + s->planes[0].offset + (uint64_t) (sy + sh - 1) * s->planes[0].bytesPerRow + (uint64_t) (sx + sw);
	uint32_t uvRowMax = (uint32_t) ((sy + sh + 1) / 2);
	uint32_t uvColMax = (uint32_t) ((sx + sw + 1) / 2);
	uint64_t uvNeed = (uint64_t) s->info.offset + s->planes[1].offset + (uint64_t) (uvRowMax ? uvRowMax - 1 : 0) * s->planes[1].bytesPerRow + (uint64_t) uvColMax * 2;
	if (yNeed > s->info.allocSize || uvNeed > s->info.allocSize) {
		return;
	}
	int64_t qx0 = (int64_t) dx * fPanelWidth / fWidth;
	int64_t qy0 = (int64_t) dy * fPanelHeight / fHeight;
	int64_t qx1 = ((int64_t) dx + dw) * fPanelWidth / fWidth;
	int64_t qy1 = ((int64_t) dy + dh) * fPanelHeight / fHeight;
	if (qx0 < -DST_LIMIT || qy0 < -DST_LIMIT || qx1 > DST_LIMIT || qy1 > DST_LIMIT) {
		return;
	}
	px0 = (int32_t) qx0; py0 = (int32_t) qy0;
	px1 = (int32_t) qx1; py1 = (int32_t) qy1;
	if (px1 <= px0 || py1 <= py0 || px1 <= 0 || px0 >= (int32_t) fPanelWidth || py1 <= 0 || py0 >= (int32_t) fPanelHeight) {
		return;
	}
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = (uint32_t) px1 > fPanelWidth ? (int32_t) fPanelWidth : px1;
	ry0 = py0 < 0 ? 0 : py0;
	ry1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	for (int32_t x = cx0; x < cx1; x++) {
		fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
	}
	const uint8_t * yBase = s->pixels() + s->planes[0].offset;
	const uint8_t * uvBase = s->pixels() + s->planes[1].offset;
	uint32_t yStride = s->planes[0].bytesPerRow;
	uint32_t uvStride = s->planes[1].bytesPerRow;
	bool fullRange = (s->info.pixelFormat == 0x34323066u /* '420f' */);
	uint8_t * fbBase = (fDrawBase != NULL ? fDrawBase : fBase);

	for (int32_t y = ry0; y < ry1; y++) {
		uint32_t srcY = (uint32_t) (sy + (int64_t) (y - py0) * sh / (py1 - py0));
		const uint8_t * yRow = yBase + (size_t) srcY * yStride;
		const uint8_t * uvRow = uvBase + (size_t) (srcY >> 1) * uvStride;
		uint32_t * __restrict to = (uint32_t *) (fbBase + (size_t) y * fRowBytes);

		for (int32_t x = cx0; x < cx1; x++) {
			uint32_t srcX = fColumn[x];
			int32_t yy = yRow[srcX];
			size_t uvOff = (size_t) (srcX & ~1u);
			int32_t u = (int32_t) uvRow[uvOff] - 128;
			int32_t v = (int32_t) uvRow[uvOff + 1] - 128;
			int32_t r, g, b;

			if (fullRange) {
				r = yy + ((403 * v + 128) >> 8);
				g = yy - ((48 * u + 120 * v + 128) >> 8);
				b = yy + ((475 * u + 128) >> 8);
			} else {
				int32_t c = (yy - 16) * 298;
				r = (c + 459 * v + 128) >> 8;
				g = (c - 55 * u - 136 * v + 128) >> 8;
				b = (c + 541 * u + 128) >> 8;
			}
			to[x] = 0xff000000u | (clampU8(r) << 16) | (clampU8(g) << 8) | clampU8(b);
		}
	}
}

/*
 * How evenly the frames of the last seconds came: how many followed the one before within the
 * time of one refresh at 120, 60, 40 and 30 a second, and the times half and 95 in 100 of them
 * stayed under. With the lock held.
 */
void
IOMobileFramebuffer::reportFrameTimes(void)
{
	static const uint32_t limits[] = { 10, 18, 26, 35, FRAME_TIMES + 1 };
	uint32_t within[sizeof(limits) / sizeof(limits[0])] = { 0 }, total = 0, sum = 0, half = 0, most = 0;

	for (uint32_t ms = 0; ms <= FRAME_TIMES; ms++) {
		for (uint32_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
			if (ms < limits[i]) {
				within[i] += fFrameTimes[ms];
				break;
			}
		}
		total += fFrameTimes[ms];
	}
	for (uint32_t ms = 0; ms <= FRAME_TIMES && total != 0; ms++) {
		sum += fFrameTimes[ms];
		if (half == 0 && 2 * sum >= total) {
			half = ms + 1;
		}
		if (most == 0 && 100 * sum >= 95 * total) {
			most = ms + 1;
		}
	}
	if (total != 0) {
		IOLog("MiniIOMobileFramebuffer: from one frame to the next: %u times under 10 ms, %u under 18, %u under 26, %u under 35, "
		    "%u longer (the longest %u ms); half under %u ms, 95 in 100 under %u ms; %u pauses\n", within[0], within[1],
		    within[2], within[3], within[4], fFrameLongest, half, most, fFramePauses);
	}
	bzero(fFrameTimes, sizeof(fFrameTimes));
	fFramePauses = fFrameLongest = 0;
}

/* SwapEnd: the swap is handed to the thread that puts frames on the panel, as soon as that has no other waiting. */
void
IOMobileFramebuffer::present(const uint8_t * swap)
{
	AbsoluteTime deadline;

	uint64_t now = mach_absolute_time(), period, pause;

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		hakios_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	IOLockLock(fSwapLock);
	fStatSwapsLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fSwapTime = now;
	fStatHeld += fSwapsWaiting >= swapQueue();
	while (fSwapsWaiting >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			IOLockUnlock(fSwapLock);
			return;
		}
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	memcpy(fSwap[slot], swap, SWAP_SIZE);
	{
		uint8_t * now_swap = fSwap[slot];
		uint32_t set = swapWord(swap, SWAP_LAYERS_SET), cleared = swapWord(swap, SWAP_LAYERS_CLEARED), kept = 0;

		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			uint32_t bit = 1u << layer;

			if ((set & bit) || (cleared & bit) || swapWord(fLastSwap, SWAP_SURFACE(layer)) == 0) {
				continue;
			}
			memcpy(now_swap + SWAP_SURFACE(layer), fLastSwap + SWAP_SURFACE(layer), 4);
			memcpy(now_swap + SWAP_SOURCE(layer), fLastSwap + SWAP_SOURCE(layer), 16);
			memcpy(now_swap + SWAP_ENABLED(layer), fLastSwap + SWAP_ENABLED(layer), 4);
			memcpy(now_swap + SWAP_DEST(layer), fLastSwap + SWAP_DEST(layer), 16);
			kept |= bit;
		}
		if (kept != 0) {
			set |= kept;
			memcpy(now_swap + SWAP_LAYERS_SET, &set, 4);
		}
		memcpy(fLastSwap, now_swap, SWAP_SIZE);
	}
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(fSwap[slot], SWAP_SURFACE(layer));

		fSwapSurfaces[slot][layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
	}
	fSwapsWaiting++;
	uint64_t ticket = ++fNextTicket;
	IOLockWakeup(fSwapLock, fSwap, true);
	/* A source surface must not be handed back to CoreAnimation while the CPU
	 * is still scaling it into the command-mode staging buffer. Once staged,
	 * the panel wait no longer needs the source and can overlap the next render.
	 */
	while (fNumCompose > 0 && fCompletedTicket < ticket) {
		if (IOLockSleepDeadline(fSwapLock, &fCompletedTicket, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fCompletedTicket < ticket) {
			hakios_tl("display: staged swap completion timed out\n");
			break;
		}
	}
	IOLockUnlock(fSwapLock);
}

void
IOMobileFramebuffer::completeSwap(void)
{
	IOLockLock(fSwapLock);
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	fCompletedTicket++;
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockWakeup(fSwapLock, &fCompletedTicket, false);
	IOLockUnlock(fSwapLock);
}

void
IOMobileFramebuffer::presenterMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->presenter();
}

void
IOMobileFramebuffer::copierMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->copier();
}

void
IOMobileFramebuffer::copier(void)
{
	for (;;) {
		IOLockLock(fCopyLock);
		while (fCopyPendingIdx < 0) {
			IOLockSleep(fCopyLock, &fCopyWanted, THREAD_UNINT);
		}
		int copyIdx = fCopyPendingIdx;
		fCopyPendingIdx = -1;
		fCopyWanted = false;
		fCopyActiveIdx = copyIdx;
		IOLockUnlock(fCopyLock);

		uint64_t wait_start = mach_absolute_time(), waited;
		const struct hakios_display_scan * scan = hakios_display_scan();
		if (fFlipOn) {
			/* (k30 sysapp161) fb_flip=2: the frame is already in panel memory block copyIdx; flip VIG0's source address
			 * (write SRC0_ADDR, CTL_FLUSH bit0, poll it taken). No CPU copy. */
			int ok = hakios_display_flip_to(fFlipPhys[copyIdx], 40000000ULL);
			if (ok) {
				fShownIdx = copyIdx;
			} else {
				uint32_t a = 0, fl = 0;
				fFlipFail++;
				/* fall back: the drawn block goes back to the block the engine is still reading */
				memcpy(fFlipBase[fShownIdx], fFlipBase[copyIdx], (size_t) fComposeBytes);
				__asm__ volatile("dsb sy" ::: "memory");
				(void) hakios_display_flip_to(fFlipPhys[fShownIdx], 40000000ULL);
				hakios_display_flip_state(&a, &fl);
									if (fFlipFail >= 3) {
					fFlipOn = 0;
									}
			}
			IOLockLock(fCopyLock);
			fCopyActiveIdx = -1;
			fCopyDone = true;
			IOLockWakeup(fCopyLock, &fCopyDone, false);
			IOLockUnlock(fCopyLock);
			continue;
		}
		fStatScanWaits++;
		if (scan != NULL && hakios_display_wait_copy(fCopyNs, scan->frame_ns * 3 / 2)) {
			uint64_t copy_start = mach_absolute_time(), copy_ns;
			uint32_t phase_admit = hakios_display_line(NULL);
			memcpy(fPanelAlias ? (void *) fPanelAlias : (void *) fBase, fComposeBase[copyIdx],
			    (size_t) fRowBytes * fPanelHeight);
			__asm__ volatile("dsb oshst" ::: "memory");
			/* (2026-12-15 20:30, K30 tearing probe) the scan phase at admission and after the
			 * copy: whether a copy that crossed TE actually did so (phase_end < phase_admit)
			 * and how late it was admitted.  64 copies a line to the console log. */
			{
				uint32_t phase_end = hakios_display_line(NULL);
				static uint64_t n, cross, max_end, max_admit;
				n++;
				if (phase_end < phase_admit) cross++;
				if (phase_end > max_end) max_end = phase_end;
				if (phase_admit > max_admit) max_admit = phase_admit;
				static uint32_t disp_stats = 0, disp_stats_init = 0;
				if (!disp_stats_init) { disp_stats_init = 1; PE_parse_boot_argn("disp_stats", &disp_stats, sizeof(disp_stats)); }
				if (disp_stats && (n % 64) == 0)
					hakios_tl("display: copy phases n=%llu admit_max=%llu end_max=%llu crossed=%llu lines=%u last admit=%u end=%u\n",
					    n, max_admit, max_end, cross, (unsigned)scan->lines,
					    (unsigned)phase_admit, (unsigned)phase_end);
			}
			absolutetime_to_nanoseconds(mach_absolute_time() - copy_start, &copy_ns);
			absolutetime_to_nanoseconds(copy_start - wait_start, &waited);
			fStatScanWaitNs += waited;
			fStatCopyNs += copy_ns;
			fCopyNs = (fCopyNs * 15 + copy_ns) / 16;
			if (fSwapsShown < 10)
				hakios_tl("display: staged frame %u copied in %llu us\n", fSwapsShown, copy_ns / 1000);
		} else {
			fStatScanMissed++;
			fCopyNs = fCopyNs > 1000000 ? fCopyNs * 7 / 8 : 1000000;
			if (fSwapsShown < 10) hakios_tl("display: staged frame %u missed its idle window\n", fSwapsShown);
		}

		IOLockLock(fCopyLock);
		fShownIdx = copyIdx;
		fCopyActiveIdx = -1;
		fCopyDone = true;
		IOLockWakeup(fCopyLock, &fCopyDone, false);
		IOLockUnlock(fCopyLock);
	}
}

void
IOMobileFramebuffer::presenter(void)
{
	static uint8_t swap[SWAP_SIZE];         /* (one thread) */
	MiniIOSurface * surfaces[SWAP_LAYERS];

	/*
	 * The queue's state is said for the first frames and then every hundredth, so
	 * that a picture that stops can be told from a presenter that stopped: present()
	 * is what the window server calls, show() is what this thread calls after taking
	 * a swap off the queue, and if the second never runs the queue's count is where
	 * to look.
	 */
	static unsigned wake_logged, wake_total;

	for (;;) {
		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0) {
			IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
		}
		wake_total++;
		if (wake_logged < 20 || wake_total % 100 == 0) {
			wake_logged++;
			hakios_tl("display: presenter woke #%u (total %u) waiting=%u first=%u queue=%u\n",
			    (uint64_t)wake_logged, (uint64_t)wake_total, (uint64_t)fSwapsWaiting,
			    (uint64_t)fSwapFirst, (uint64_t)swapQueue());
		}
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		IOLockUnlock(fSwapLock);
		show(swap, surfaces);
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
			}
		}
		IOLockLock(fSwapLock);
		bool idle = (fSwapsWaiting == 0);
		IOLockUnlock(fSwapLock);
		if (idle) {
			MiniIOSurfaceClearKept();
		}
	}
}

/* A swap's surfaces onto the panel, once the GPU is done with them. */
void
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);

	if (!hakios_display_is_active()) {
		completeSwap();
		return;
	}

	/*
	 * The first frames, to the loader's log.
	 *
	 * Every diagnostic in this function used IOLog, which goes to the os_log
	 * stream and never reaches the buffer the loader hands back -- so a run whose
	 * picture never appears says nothing about where this function stopped. These
	 * six lines say whether it ran at all, how far, and what the staging path
	 * decided.
	 */
	/*
	 * Every call is counted; the first twenty and every hundredth are logged.
	 *
	 * Twenty lines said nothing useful: a run is ten seconds long and the first two
	 * frames are the whole of what it manages, so the log could not tell "the
	 * compositor stopped after two frames" from "twenty was the cap and it kept
	 * going". A count that is never capped, printed every hundred frames, answers
	 * that -- and if the count stays at two, the compositor really did stop.
	 */
	static unsigned shown_logged, shown_total;

	static uint32_t show_stats = 0, show_stats_init = 0;
	if (!show_stats_init) { show_stats_init = 1; PE_parse_boot_argn("disp_stats", &show_stats, sizeof(show_stats)); }
	shown_total++;
	if (shown_logged < 20 || (show_stats && shown_total % 100 == 0)) {
		shown_logged++;
		hakios_tl("display: show() #%u (total %u) layers=0x%x compose=%d\n", (uint64_t)shown_logged,
		    (uint64_t)shown_total, (uint64_t)set, (uint64_t)fNumCompose);
	}
	uint64_t began = mach_absolute_time(), nanos, ready, shown, drawn;
	uint32_t layers = 0;
	MiniIOSurface * recorded = NULL;
	bool report, stagedReleased = false;

	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && !MiniIOSurfaceDrawn(surfaces[layer], SWAP_GPU_MS)) {
			IOLog("MiniIOMobileFramebuffer: swap %u: the GPU is not done with surface %u after %u ms; shown as it is\n",
			    swapWord(swap, SWAP_ID), swapWord(swap, SWAP_SURFACE(layer)), SWAP_GPU_MS);
			hakios_tl("display: swap %u layer %u: the GPU was not done after %u ms\n",
			    (uint64_t)swapWord(swap, SWAP_ID), (uint64_t)layer, (uint64_t)SWAP_GPU_MS);
		}
	}
	fStatWaiting += mach_absolute_time() - began;
	began = ready = mach_absolute_time();
	if (hakios_display_scan() != NULL && !hakios_display_command_mode()) {
		/*
		 * Where the copy may start (fb_scan): every band of rows (fThreads of them, drawn side by side, each top
		 * to bottom in about fDrawNs) has to stay behind the scan in this refresh -- written after the scan has
		 * passed it, so it is first shown in the next -- and to be done before the next refresh's scan gets to
		 * it. The last band starts below the scan and must not catch it up; the first must be done before the
		 * scan comes round to its last row. That is a window of lines for the scan to be in when the copy starts:
		 *   from  max(shown (n-1)/n, shown - D/line) and   up to  lines + shown/n - D/line.
		 * Waited for, a frame and a half at most: a frame is never held longer than that for it.
		 */
		const struct hakios_display_scan * scan = hakios_display_scan();
		uint64_t d = fDrawNs != 0 ? fDrawNs : scan->frame_ns / 3, dl = d / scan->line_ns;
		uint32_t n = fThreads != 0 ? fThreads : 1, S = scan->shown, T = scan->lines;
		uint64_t lo = (uint64_t) S * (n - 1) / n, hi = (uint64_t) T + S / n;

		lo = S > dl && S - dl > lo ? S - dl : lo;
		lo += 16;
		hi = hi > dl + 16 ? hi - dl - 16 : 0;
		if (hi > T) {
			hi = T;
		}
		if (lo >= hi) {
			lo = S;                         /* (a copy too slow for any window: at least start in the blanking) */
			hi = T;
		}
		fStatScanWaits++;
		if (!hakios_display_wait_lines((uint32_t) lo, (uint32_t) hi, scan->frame_ns * 3 / 2)) {
			fStatScanMissed++;
		}
		fBeat = began = mach_absolute_time();
	} else if (!hakios_display_command_mode() && gOnTheBeat) {
		uint64_t period, aim, next;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
		aim = period * 3 / 8;
		next = fReady;
		fReady = began;
		if (fBeat == 0 || began - next > period * 3 / 2) {
			fBeat = began;
		} else {
			for (next = fBeat + period; next < began; next += period) {
			}
			if (next - began > aim) {
				next -= (next - began - aim) / 8;
			} else {
				next += (aim - (next - began)) / 8;
			}
			clock_delay_until(next);
			fBeat = next;
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		}
	}
	shown = began;
	/* Staged sources stay owned until the CPU has consumed every layer. */
	if (fNumCompose == 0) completeSwap();
	IOLockLock(fLock);
	if (fLastFrame != 0) {
		absolutetime_to_nanoseconds(began - fLastFrame, &nanos);
		nanos /= NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			fFramePauses++;
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
		}
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		IOLog("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	int drawIdx = 0;
	if (fNumCompose > 0 && fFlipOn) {
		/* (k30 sysapp161) fb_flip=2: draw into the block that is neither shown nor being flipped */
		uint64_t cw0 = mach_absolute_time(), cwaited;
		IOLockLock(fCopyLock);
		for (;;) {
			int freeIdx = -1;
			for (int i = 0; i < K30_FLIP_BLOCKS; i++) {
				if (i == fShownIdx || i == fCopyPendingIdx || i == fCopyActiveIdx) continue;
				freeIdx = i;
				break;
			}
			if (freeIdx >= 0) {
				drawIdx = freeIdx;
				break;
			}
			IOLockSleep(fCopyLock, &fCopyDone, THREAD_UNINT);
		}
		fDrawBase = fFlipBase[drawIdx];
		fComposeIdx = drawIdx;
		IOLockUnlock(fCopyLock);
		absolutetime_to_nanoseconds(mach_absolute_time() - cw0, &cwaited);
		fCopyWaitedNs += cwaited;
		if (fPrevComposeIdx >= 0 && drawIdx != fPrevComposeIdx) {
			bool fullCover = false;
			uint32_t sid0 = swapWord(swap, SWAP_SURFACE(0));
			if (sid0 != 0 && surfaces[0] != NULL) {
				int32_t d0[4];
				memcpy(d0, swap + SWAP_DEST(0), sizeof(d0));
				if (d0[2] <= 0 || d0[3] <= 0 ||
				    (d0[0] <= 0 && d0[1] <= 0 && d0[0] + d0[2] >= (int32_t)fWidth && d0[1] + d0[3] >= (int32_t)fHeight)) {
					fullCover = true;
				}
			} else if (sid0 == 0 && (set & 1) && fGraphics) {
				fullCover = true;
			}
			if (!fullCover) {
				memcpy(fDrawBase, fFlipBase[fPrevComposeIdx], fComposeBytes);
			}
		}
	} else if (fNumCompose > 0) {
		uint64_t cw0 = mach_absolute_time(), cwaited;
		IOLockLock(fCopyLock);
		if (fNumCompose == 1) {
			while (fCopyPendingIdx >= 0 || fCopyActiveIdx >= 0) {
				IOLockSleep(fCopyLock, &fCopyDone, THREAD_UNINT);
			}
			drawIdx = 0;
		} else {
			while (fCopyActiveIdx >= 0 && fCopyPendingIdx >= 0) {
				IOLockSleep(fCopyLock, &fCopyDone, THREAD_UNINT);
			}
			drawIdx = (fCopyActiveIdx == fComposeIdx || fCopyPendingIdx == fComposeIdx) ? (fComposeIdx ^ 1) : fComposeIdx;
		}
		fDrawBase = fComposeBase[drawIdx];
		fComposeIdx = drawIdx;
		IOLockUnlock(fCopyLock);
		absolutetime_to_nanoseconds(mach_absolute_time() - cw0, &cwaited);
		fCopyWaitedNs += cwaited;
		if (fNumCompose == 2 && fPrevComposeIdx >= 0 && drawIdx != fPrevComposeIdx) {
			bool fullCover = false;
			uint32_t sid0 = swapWord(swap, SWAP_SURFACE(0));
			if (sid0 != 0 && surfaces[0] != NULL) {
				int32_t d0[4];
				memcpy(d0, swap + SWAP_DEST(0), sizeof(d0));
				if (d0[2] <= 0 || d0[3] <= 0 ||
				    (d0[0] <= 0 && d0[1] <= 0 && d0[0] + d0[2] >= (int32_t)fWidth && d0[1] + d0[3] >= (int32_t)fHeight)) {
					fullCover = true;
				}
			} else if (sid0 == 0 && (set & 1) && fGraphics) {
				fullCover = true;
			}
			if (!fullCover) {
				memcpy(fDrawBase, fComposeBase[fPrevComposeIdx], fComposeBytes);
			}
		}
	}
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
		int32_t src[4], dst[4];
		MiniIOSurface * s;

		layers |= sid != 0 ? 1u << layer : 0;
		/* the frames' surfaces: is it a few, in turn? */
		for (unsigned i = 0; layer == 0 && sid != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (sid == 0) {
			/* the bottom layer taken away: nothing is shown, the screen is black */
			if (layer == 0 && (set & 1) && fGraphics) {
				for (uint32_t y = 0; y < fPanelHeight; y++) {
					bzero((fDrawBase != NULL ? fDrawBase : fBase) + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);
				}
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		if (report) {
			IOLog("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (s == NULL) {
			continue;
		}
		bool alpha = layer > 0 &&
		    s->info.pixelFormat != 0x42475258u /* 'BGRX' */ &&
		    s->info.pixelFormat != 0x52474258u /* 'RGBX' */ &&
		    s->info.pixelFormat != 0x58524742u /* 'XRGB' */ &&
		    s->info.pixelFormat != 0x58424752u /* 'XBGR' */;
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0) {
			if (!fGraphics) {
				/* the first picture: the kernel's text console must stop drawing over it */
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
			}
			drawLayer(s, src, dst, alpha);
			if (layer == 0) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
			}
		} else if (s->info.planeCount == 2 &&
		    (s->info.pixelFormat == 0x34323076u /* '420v' */ || s->info.pixelFormat == 0x34323066u /* '420f' */) &&
		    s->planes[0].bytesPerElement == 1 && s->planes[1].bytesPerElement == 2) {
			if (!fGraphics) {
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
			}
			drawLayerYUV(s, src, dst);
		}
	}
	/* (hakios) the performance HUD, boot-arg hud=1: drawn into the frame just composed, before its copy */
	hakios_hud_draw((uint32_t *) fDrawBase, fRowBytes / 4, fWidth, fHeight);
	if (fNumCompose > 0 && fFlipOn) {
		/* (k30 sysapp161) fb_flip=2: the frame is in panel memory already; make the writes visible before the flip */
		__asm__ volatile("dsb sy" ::: "memory");
	}
	if (fNumCompose > 0) {
		if (fRecBase == NULL) {
			completeSwap();
			stagedReleased = true;
		}
		IOLockLock(fCopyLock);
		fCopyPendingIdx = drawIdx;
		fPrevComposeIdx = drawIdx;
		fCopyDone = false;
		fCopyWanted = true;
		IOLockWakeup(fCopyLock, &fCopyWanted, false);
		IOLockUnlock(fCopyLock);
	}
	drawn = mach_absolute_time();
	absolutetime_to_nanoseconds(drawn - began, &nanos);
	fDrawNs = fDrawNs == 0 ? nanos : (fDrawNs * 7 + nanos) / 8;
	if (recorded != NULL) {
		record(recorded);
	}
	fSwapsShown++;
	if (gTouchLat) {
		hakios_tl("tl: v %u ready %llu shown %llu done %llu\n", swapWord(swap, SWAP_ID), micros(ready), micros(shown),
		    micros(drawn));
	}
	if (layers != fLayersShown) {
		IOLog("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
		    fLayersShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
		    swapWord(swap, SWAP_SURFACE(3)));
		fLayersShown = layers;
	}

	/* every five seconds in which something was drawn: how many frames, and what each cost here */
	fStatFrames++;
	fStatDrawing += mach_absolute_time() - began;
	if (fStatSince == 0) {
		fStatSince = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - fStatSince, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t drawing, waiting, beat;
		unsigned different;

		absolutetime_to_nanoseconds(fStatDrawing, &drawing);
		absolutetime_to_nanoseconds(fStatWaiting, &waiting);
		absolutetime_to_nanoseconds(fStatBeatWait, &beat);
		IOLog("MiniIOMobileFramebuffer: %u frames in %llu ms (%llu a second), %llu us each in the driver, after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate);
		fStatSwapsLate = 0;
		if (fStatScanWaits != 0) {
						fStatScanWaits = fStatScanMissed = 0;
			fStatCopyNs = fStatScanWaitNs = fCopyWaitedNs = 0;
		}
		for (different = 0; different < 8 && fStatSurfaces[different] != 0; different++) {
		}
		if (different == 8 && fStatFrames > 8) {
			uint32_t made, freed, again;
			uint64_t making, freeing;

			/* (CoreAnimation has made itself a new surface for every frame: see "the frames' surfaces" above) */
			MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
			IOLog("MiniIOMobileFramebuffer: the frames came in surfaces %u, %u, %u, %u, %u and on, none twice; in that time "
			    "%u surfaces of all kinds were made, in %llu us each (%u of them of memory kept from one before), and %u "
			    "freed, in %llu us each\n", fStatSurfaces[0], fStatSurfaces[1], fStatSurfaces[2], fStatSurfaces[3],
			    fStatSurfaces[4], made, making, again, freed, freeing);
		}
		bzero(fStatSurfaces, sizeof(fStatSurfaces));
		fStatHeld = fStatLost = fStatOnBeat = 0;
		fStatWaiting = fStatBeatWait = 0;
		reportFrameTimes();
		if (fDiff) {
			IOLog("MiniIOMobileFramebuffer: %llu pixels of the panel changed a frame, all within %u,%u to %u,%u\n",
			    fDiffPixels / fStatFrames, fDiffLeft, fDiffTop, fDiffRight, fDiffBottom);
			fDiffPixels = 0;
			fDiffLeft = fDiffTop = ~0u;
			fDiffRight = fDiffBottom = 0;
		}
		fStatFrames = 0;
		fStatDrawing = 0;
		fStatSince = 0;
	}
	IOLockUnlock(fLock);
	if (fNumCompose > 0 && !stagedReleased) completeSwap();
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOMobileFramebufferUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

	task_t                  fTask;
	IOMobileFramebuffer *   fOwner;
	IOLock *                fLock;
	mach_port_t             fPorts[kFBNotifyTypes];
	mach_vm_address_t       fCallbacks[kFBNotifyTypes];
	io_user_reference_t     fRefcons[kFBNotifyTypes];
	thread_call_t           fVSyncCall;
	uint64_t                fVSyncCount;
	uint64_t                fVSyncTime;             /* when the refresh being waited for is due */
	bool                    fVSyncRunning;
	bool                    fClosed;

	static void vsyncFired(thread_call_param_t self, thread_call_param_t unused);
	void vsync(void);
	void armVSync(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOMobileFramebuffer, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fVSyncCall = thread_call_allocate(&IOMobileFramebufferUserClient::vsyncFired, this);
	return fLock != NULL && fVSyncCall != NULL;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		IOLockUnlock(fLock);
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::free(void)
{
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
		thread_call_free(fVSyncCall);
		fVSyncCall = NULL;
	}
	for (unsigned i = 0; i < kFBNotifyTypes; i++) {
		if (fPorts[i] != NULL) {
			releaseNotificationPort(fPorts[i]);
			fPorts[i] = NULL;
		}
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old;

	IOLog("MiniIOMobileFramebuffer: notification port for type %u\n", (unsigned) type);
	if (type >= kFBNotifyTypes) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	old = fPorts[type];
	fPorts[type] = port;
	IOLockUnlock(fLock);
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::vsyncFired(thread_call_param_t self, thread_call_param_t unused)
{
	((IOMobileFramebufferUserClient *) self)->vsync();
}

/* With the lock held. */
void
IOMobileFramebufferUserClient::armVSync(void)
{
	uint64_t period, now = mach_absolute_time();

	if (!hakios_display_is_active()) {
		nanoseconds_to_absolutetime(200ULL * NSEC_PER_MSEC, &period);
		fVSyncTime = now + period;
		thread_call_enter_delayed(fVSyncCall, fVSyncTime);
		return;
	}
	/* one refresh after the last, not after whenever we got round to this: the rate does not drift */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
	if (hakios_display_scan() != NULL) {
		/* fb_scan: when the panel's next frame begins, by its scan -- locked to it, never drifting */
		uint64_t ahead;

		uint64_t next_ns = hakios_display_next_frame_ns();
		nanoseconds_to_absolutetime(next_ns > 500000 ? next_ns : NSEC_PER_SEC / refreshHz(), &ahead);
		fVSyncTime = now + (ahead != 0 ? ahead : period);
		thread_call_enter_delayed(fVSyncCall, fVSyncTime);
		return;
	}
	fVSyncTime += period;
	if (fVSyncTime <= now || fVSyncTime > now + 2 * period) {
		fVSyncTime = now + period;
	}
	thread_call_enter_delayed(fVSyncCall, fVSyncTime);
}

/*
 * One refresh: tell the client, which gets three 64-bit numbers as six 32-bit halves --
 * the time of this refresh, the same again (the time it was presented), and a counter.
 */
void
IOMobileFramebufferUserClient::vsync(void)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[6];
	uint64_t now;

	IOLockLock(fLock);
	now = fVSyncTime;
	if (fClosed || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
		fVSyncRunning = false;
	} else {
		fVSyncCount++;
		setAsyncReference64(ref, fPorts[kFBNotifyVSync], fCallbacks[kFBNotifyVSync], fRefcons[kFBNotifyVSync], fTask);
		args[0] = (uint32_t) now;
		args[1] = now >> 32;
		args[2] = (uint32_t) now;
		args[3] = now >> 32;
		args[4] = (uint32_t) fVSyncCount;
		args[5] = fVSyncCount >> 32;
		armVSync();
		/*
		 * sent with the lock held: registerNotificationPort() swaps the port under this lock and
		 * only then lets go of the old one, so the port in `ref` cannot be released while it is sent to
		 * (the send does not wait: a full queue drops the message)
		 */
		sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, 6, kIOUserNotifyOptionCanDrop);
	}
	IOLockUnlock(fLock);
}

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;

	if (selector < 128 && gFBCalls[selector] < gFBTrace) {
		char procname[32] = "?";

		gFBCalls[selector]++;
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOMobileFramebuffer: %s[%d] selector %u (scalars %u in [0x%llx 0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    args->scalarInputCount > 2 ? in[2] : 0, args->scalarInputCount > 3 ? in[3] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
		/*
		 * The same line into the loader's log, which is the only one that can be
		 * read back from this phone: IOLog goes to os_log and never arrives there,
		 * so a run whose picture never changes says nothing about whether the
		 * window server opened this user client at all, or which selectors it
		 * called and with what. fbtrace= (default 3) still bounds it per selector.
		 */
		hakios_tl("display: %s[%d] selector %u: scalars %u in, %u out; structure %u in, %u out\n",
		    procname, (uint64_t)proc_selfpid(), (uint64_t)selector,
		    (uint64_t)args->scalarInputCount, (uint64_t)args->scalarOutputCount,
		    (uint64_t)args->structureInputSize, (uint64_t)args->structureOutputSize);
	}

	switch (selector) {
	case kFBMethodGetDisplaySize:                   /* out: width, height */
		if (args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner->fWidth;
		out[1] = fOwner->fHeight;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kFBMethodGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetDotPitch:                      /* out: pixels per inch */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kFBDotsPerInch * fOwner->fWidth / kFBDefaultWidth;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetLayerDefaultSurface:           /* in: size wanted (or 0, 0); out: a send right for the surface */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		s = fOwner->defaultSurface();
		if (s == NULL) {
			return kIOReturnNoMemory;
		}
		out[0] = MiniIOSurfaceMakeSendRight(fTask, s);
		args->scalarOutputCount = 1;
		return out[0] != 0 ? kIOReturnSuccess : kIOReturnNoMemory;

	case kFBMethodSwapBegin:                        /* out: the number of the new swap */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = OSIncrementAtomic(&fOwner->fSwapID) + 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodSwapEnd:
		if (args->structureInput == NULL || args->structureInputSize < SWAP_SIZE) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, expected %u\n", args->structureInputSize, SWAP_SIZE);
			return kIOReturnBadArgument;
		}
		/*
		 * How many frames the window server has handed over, and at what second.
		 *
		 * Whether CoreAnimation reaches this at all is the first question a run
		 * with a still picture has to answer, and no line in this driver said it:
		 * present() logs only with touch_lat=1, and show() -- the other end -- said
		 * nothing in the runs captured so far. A counter here separates "the window
		 * server is not submitting" from "it submits and the frame does not land".
		 */
		{
			static unsigned swaps_logged;
			static uint64_t first;

			if (swaps_logged == 0) {
				first = mach_absolute_time();
			}
			if (swaps_logged < 24) {
				uint64_t uptime_ms = (mach_absolute_time() - first) / 1000000ULL;

				swaps_logged++;
				hakios_tl("display: swapEnd #%u id=%u set=0x%x at %llu ms\n",
				    (uint64_t)swaps_logged, (uint64_t)swapWord((const uint8_t *) args->structureInput, SWAP_ID),
				    (uint64_t)swapWord((const uint8_t *) args->structureInput, SWAP_LAYERS_SET),
				    uptime_ms);
			}
		}
		fOwner->present((const uint8_t *) args->structureInput);
		return kIOReturnSuccess;

	case kFBMethodSwapWait:                         /* a swap is on the screen as soon as it is made */
		if (gTouchLat) {
			hakios_tl("tl: w %llu %#llx %#llx at %llu\n", args->scalarInputCount > 0 ? in[0] : 0,
			    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, micros(mach_absolute_time()));
		}
		return kIOReturnSuccess;
	case kFBMethodSwapSignal:
	case kFBMethodSwapCancel:
	case kFBMethodSwapCancelAll:
	case kFBMethodRequestPowerChange:
		/*
		 * The display going off: the panel to DBV 0, and back to the level it had. What iOS
		 * asks for here is the display's power, and the backlight is part of the picture --
		 * a panel left lit behind a black screen is what "brightness 0" alone gave on the
		 * port this follows: the panel, the DSI link and the display engine stayed at 60 Hz.
		 */
		if (args->scalarInputCount >= 1) {
			HakiosBacklightDisplayPower(in[0] != 0);
		}
		return kIOReturnSuccess;

	case kFBMethodChangeFrameInfo:
		return kIOReturnSuccess;

	case kFBMethodNotifications:                    /* in: callback (0 = off), its argument, type, 0 */
		if (args->scalarInputCount < 3 || in[2] >= kFBNotifyTypes) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		fCallbacks[in[2]] = in[0];
		fRefcons[in[2]] = in[1];
		if (in[2] == kFBNotifyVSync && in[0] != 0 && !fVSyncRunning && !fClosed) {
			fVSyncRunning = true;
			armVSync();
		}
		IOLockUnlock(fLock);
		return kIOReturnSuccess;

	case kFBMethodSupportedFrameInfo:               /* in: type; out: how many, and their tags: none */
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;

	case kFBMethodGetBlock:                         /* in: which block; out: its bytes */
		if (args->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		bzero(args->structureOutput, args->structureOutputSize);
		if (args->scalarInputCount >= 1 && in[0] == 0x40 && args->structureOutputSize >= 12) {
			/* the current mode: its colour and timing identifiers */
			uint32_t ids[2] = { kFBColorID, kFBTimingID };

			memcpy((uint8_t *) args->structureOutput + 4, ids, sizeof(ids));
		}
		return kIOReturnSuccess;

	case kFBMethodGetCurrentAbsoluteTime:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = mach_absolute_time();
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		/*
		 * The selectors the window server calls that this driver does not answer.
		 *
		 * Nine of them are called on every run (15, 17, 22, 27, 33, 50, 55, 68, 84),
		 * and one of them is how the brightness slider asks for a level: the shape of
		 * the call says which -- a setter takes one scalar and returns nothing (22, 33),
		 * a setter/getter pair takes two and returns one (15), and 50 takes two.
		 *
		 * They were logged with IOLog, which goes to the os_log stream and never
		 * reaches the buffer the loader hands back, so what looked like "not
		 * implemented, nothing to learn" was a message nobody could read. The values
		 * go to the loader's log here: move the brightness slider once and the one
		 * that follows it, with its range, is the one to implement.
		 */
		if (selector == 15 || selector == 22 || selector == 33 || selector == 50 ||
		    selector == 17 || selector == 27 || selector == 55 || selector == 68 || selector == 84) {
			/*
			 * The structure a selector is given, not only how big it is.
			 *
			 * 68 is the one that looks most like a brightness setter: it takes one
			 * scalar and eight bytes of structure, and eight bytes is a double or two
			 * floats. What is printed here is both -- the structure as two 32-bit
			 * words, and again as one 64-bit double -- so that a slider moved while
			 * a run is going says which of the selectors follows it and in what
			 * units, instead of that being inferred from a size.
			 */
			char hex[128];
			int at = 0;
			const uint8_t *sp = (const uint8_t *)args->structureInput;
			uint32_t n = args->structureInputSize > 24 ? 24 : args->structureInputSize;

			for (uint32_t i = 0; i < n && at < (int)sizeof(hex) - 4; i++) {
				at += snprintf(hex + at, sizeof(hex) - (size_t)at, "%02x ", sp[i]);
			}
			if (at == 0) {
				hex[at++] = '-';
				hex[at] = 0;
			}
			hakios_tl("display: UNHANDLED %u: scalars %u [0x%llx 0x%llx 0x%llx 0x%llx] out %u; "
			    "struct %u in [%s] %u out\n", (uint64_t)selector,
			    (uint64_t)args->scalarInputCount,
			    (uint64_t)(args->scalarInputCount > 0 ? in[0] : 0),
			    (uint64_t)(args->scalarInputCount > 1 ? in[1] : 0),
			    (uint64_t)(args->scalarInputCount > 2 ? in[2] : 0),
			    (uint64_t)(args->scalarInputCount > 3 ? in[3] : 0),
			    (uint64_t)args->scalarOutputCount, (uint64_t)args->structureInputSize, hex,
			    (uint64_t)args->structureOutputSize);
			if (selector == 68 && args->structureInputSize >= 8) {
				uint32_t w0, w1;
				double d;

				memcpy(&w0, sp, 4);
				memcpy(&w1, sp + 4, 4);
				memcpy(&d, sp, 8);
				hakios_tl("display: 68 as words %#x %#x; as double %d.%06d\n", (uint64_t)w0, (uint64_t)w1,
				    (int64_t)d, (int64_t)((d - (double)(int64_t)d) * 1000000));
			}
		}
		break;
	}

	if (selector < 128 && !(gFBLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gFBLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOMobileFramebuffer: selector %u not implemented (scalars %u in [0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", selector, args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0,
		    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}
	/* a request that only sets something is accepted; one that wants an answer gets zeros */
	if (args->scalarOutputCount != 0) {
		bzero(out, args->scalarOutputCount * sizeof(out[0]));
	}
	if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOMobileFramebuffer.framework counts the displays it should wait for by looking for
 * children of /arm-io in the device tree whose device_type is "display-subsystem".
 */
static void
publishDisplayNode(void)
{
	IORegistryEntry * armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry * node;
	OSDictionary * props;
	OSData * data;

	if (armio == NULL) {
		IOLog("MiniIOMobileFramebuffer: no /arm-io in the device tree\n");
		return;
	}
	node = OSTypeAlloc(IORegistryEntry);
	props = OSDictionary::withCapacity(4);
	if (node != NULL && props != NULL) {
		data = OSData::withBytes("display-subsystem", sizeof("display-subsystem"));
		props->setObject("device_type", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("redwood,framebuffer", sizeof("redwood,framebuffer"));
		props->setObject("compatible", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("disp0", sizeof("disp0"));
		props->setObject("name", data);
		OSSafeReleaseNULL(data);
		if (node->init(props)) {
			node->setName("disp0");
			node->attachToParent(armio, gIODTPlane);
		}
	}
	OSSafeReleaseNULL(props);
	OSSafeReleaseNULL(node);
	armio->release();
}

/*
 * The graphics accelerator. There is none, but CoreAnimation waits half a minute for a
 * service of this class to appear before it looks for a GPU at all (once per process). An
 * accelerator without the properties that name its Metal and OpenGL ES drivers is passed
 * over by both, which leaves CoreAnimation with its software renderer, as before.
 */
class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

static void
publishAccelerator(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);

	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		uint32_t metal = 0;

		accelerator->setName("sgx");
		/*
		 * Boot-arg metal=1: say where Metal's device is (docs/metal-plan.md, step 1). Metal reads these two
		 * properties, opens /System/Library/Extensions/<name>.bundle and takes the class (userland/src/HakiosMetal.m).
		 * Never by default: with them a program that asks for Metal gets a device, and CoreAnimation would choose
		 * Metal for the screen; until that device can draw, a screen drawn without it is the working one.
		 */
		if (PE_parse_boot_argn("metal", &metal, sizeof(metal)) && metal != 0) {
			accelerator->setProperty("MetalPluginName", "HakiosMetal");
			accelerator->setProperty("MetalPluginClassName", "HakiosMetalDevice");
			IOLog("MiniIOMobileFramebuffer: metal=1: the accelerator names HakiosMetal as its Metal plug-in\n");
		}
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);
}

/*
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((void *) (vinfo.v_baseaddr + (size_t) y * vinfo.v_rowbytes), pixels + (size_t) y * rowBytes,
		    (size_t) columns * 4);
	}
}

/*
 * The pixels the panel is showing now, for the USB console's "shot" (hakios.usb.c, redwood_fb_scanned()).
 * In command mode the frames are composed into fComposeBase (then copied to the panel by the copier);
 * fBase is only the boot framebuffer and stays zero after the first present.  Return 1 = a 32-bit
 * BGRA buffer the caller may read; index is always 0.  (2026-12-17: the old stub returned ENODEV and
 * shot read vinfo.v_baseaddr, which was all zeros.)
 */
extern "C" int
hakios_lmi_fb_current_frame(uintptr_t * base, uint32_t * width, uint32_t * height, uint32_t * rowbytes, unsigned * index)
{
	IOMobileFramebuffer * fb = gHakiosFrameBuffer;
	uint8_t * pixels;

	if (fb == NULL) {
		return 0;
	}
	pixels = fb->fNumCompose > 0 ? (fb->fFlipOn ? fb->fFlipBase[fb->fShownIdx] : fb->fComposeBase[fb->fShownIdx]) : fb->fBase;
	if (pixels == NULL || fb->fPanelWidth == 0 || fb->fPanelHeight == 0) {
		return 0;
	}
	*base = (uintptr_t) pixels;
	*width = fb->fPanelWidth;
	*height = fb->fPanelHeight;
	*rowbytes = fb->fRowBytes;
	if (index != NULL) {
		*index = 0;
	}
	return 1;
}

void
MiniIOMobileFramebufferStart(IOService * provider)
{
	IOMobileFramebuffer * fb = OSTypeAlloc(IOMobileFramebuffer);

	if (fb == NULL || !fb->init() || !fb->attach(provider)) {
		OSSafeReleaseNULL(fb);
		return;
	}
	if (fb->start(provider)) {
		gHakiosFrameBuffer = fb;
		publishDisplayNode();
		publishAccelerator(provider);
	} else {
		fb->detach(provider);
	}
	fb->release();
}


/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * The panel's brightness, for iOS.
 *
 * CoreBrightness (in backboardd) does not ask the framebuffer's user client for a
 * level: it looks in the registry for a service that conforms to AppleARMBacklight and
 * has "backlight-control", then sets two properties on it through
 * IORegistryEntrySetCFProperties -- "brightness" (a device level within the range the
 * same service publishes in IODisplayParameters) and "FadePeriod" (a 16.16 count of
 * seconds to take getting there). iOSPlus10 (patch 0250, NegroniBacklight.cpp) found
 * this; its notes are followed here: never block in setProperties, and never publish
 * "digital-dimming-min-nits", which turns on per-frame dimming.
 *
 * The level goes to the panel as DCS 0x51, two bytes high first, which is the DBV the
 * panel itself works in (0..0x7ff) -- the same command the display driver already
 * sends (bsd/dev/hakios.display.c, umi_dsi_send_backlight). A fade is steps of 33 ms,
 * because a DCS write waits for the controller to be idle and that can take up to a
 * frame at 60 Hz.
 *
 * Two things are worth knowing before changing this:
 *
 *   - The "min" of the range must be 0. With 1 there, CoreBrightness sent nothing but
 *     "brightness -1": a level below its range is its way of saying it wants none.
 *   - "new-backlight-architecture" is NOT published. It would have CoreBrightness send
 *     nits instead of a level, and then wait for display hardware this phone has not
 *     ("Modules not ready"); on the port this was found on, the screen stopped drawing
 *     at the home screen. The legacy path is the one that works.
 *
 * What the panel gives in nits is published anyway (backlight-calibration-parameters),
 * because without it CoreBrightness takes the panel to be 0, 0.5 and 1 nit at the
 * slider's bottom, middle and top, and every auto-brightness target came out 1 nit.
 */

#define HK_BL_MAX           0x7ffu
/* (iOS's scale) 400 squared is DBV 78, about 19 nits: what the panel shows until somebody
   moves the slider -- CoreBrightness sets nothing before that, and the UEFI leaves the panel
   bright, which is too bright in a dark room. */
#define HK_BL_INIT          400u
#define HK_BL_STEP_MS       33u
#define HK_BL_RETRY_MS      100u    /* how soon to try a brightness write the panel refused */
#define HK_BL_NITS_MAX      500u        /* (the panel's light at DBV 0x7ff, outside its high-brightness mode) */
#define HK_BL_FADE_MAX_MS   5000u

class AppleARMBacklight : public IOService
{
	OSDeclareDefaultStructors(AppleARMBacklight);

	IOWorkLoop *            fWL;
	IOTimerEventSource *    fTimer;
	IOSimpleLock *          fState;         /* the requests below */
	uint32_t                fTarget, fFadeFrom, fLastLit;
	uint64_t                fFadeStart, fFadePeriod;
	bool                    fDisplayOn, fPowerEdge;
	uint32_t                fLogged;
	/* the work loop's */
	bool                    fKnown;
	bool                    fPanelPowerKnown;
	uint32_t                fLevel, fChanges, fWrites;
	uint64_t                fLastLog;

	static void timerFired(OSObject * owner, IOTimerEventSource * sender);
	void step(void);
	bool apply(uint32_t level, bool final);
	void publish(uint32_t level);

public:
	bool                    fCurve;

	bool startBacklight(uint32_t initial);
	IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
	void displayPower(bool on);
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

static AppleARMBacklight * gHakiosBacklight;

void
AppleARMBacklight::publish(uint32_t level)
{
	OSDictionary * b = OSDictionary::withCapacity(3), * p = OSDictionary::withCapacity(1);

	if (b != NULL && p != NULL) {
		OSNumber * n;

		/* (min 0: with 1 there, CoreBrightness sent nothing but "brightness -1") */
		n = OSNumber::withNumber(0ULL, 32); b->setObject("min", n); OSSafeReleaseNULL(n);
		n = OSNumber::withNumber((unsigned long long)HK_BL_MAX, 32); b->setObject("max", n); OSSafeReleaseNULL(n);
		n = OSNumber::withNumber((unsigned long long)level, 32); b->setObject("value", n); OSSafeReleaseNULL(n);
		p->setObject("brightness", b);
		setProperty("IODisplayParameters", p);
	}
	OSSafeReleaseNULL(b);
	OSSafeReleaseNULL(p);
}

bool
AppleARMBacklight::startBacklight(uint32_t initial)
{
	fState = IOSimpleLockAlloc();
	fWL = IOWorkLoop::workLoop();
	fTimer = IOTimerEventSource::timerEventSource(this, &AppleARMBacklight::timerFired);
	if (fState == NULL || fWL == NULL || fTimer == NULL || fWL->addEventSource(fTimer) != kIOReturnSuccess) {
		return false;
	}
	fCurve = true;
	{
		uint32_t flat = 0;

		if (PE_parse_boot_argn("panel_bl_curve", &flat, sizeof(flat)) && flat == 1) {
			fCurve = false;         /* (the boot-arg means: as it is, not squared) */
		}
	}
	fDisplayOn = true;
	fPanelPowerKnown = true;
	fTarget = fLastLit = fFadeFrom = initial;
	setProperty("backlight-control", true);
	publish(initial);
	/*
	 * What the panel gives in nits, for CoreBrightness (_DisplayCreateWithID reads this
	 * dictionary off the backlight, as floats): without it the panel's light is taken to be
	 * 0, 0.5 and 1 nit at the slider's bottom, middle and top, hardwareAccessibleMaxNits is
	 * 1, and every auto-brightness target came out 1 nit whatever the light. The slider's
	 * level goes to the panel squared (step() below), and the DBV is about linear in light:
	 * 500 nits at the top, a quarter of that half way, the dimmest step about 2. The currents
	 * are only for CoreBrightness's power estimate (nits = mA x the factor).
	 */
	{
		OSDictionary * cal = OSDictionary::withCapacity(10);

		if (cal != NULL) {
			static const struct { const char * key; uint32_t value; } values[] = {
				{ "lMaxPanel", HK_BL_NITS_MAX }, { "lMidPanel", HK_BL_NITS_MAX / 4 }, { "lMinPanel", 2 },
				{ "lMaxProduct", HK_BL_NITS_MAX }, { "lMidProduct", HK_BL_NITS_MAX / 4 }, { "lMinProduct", 2 },
				{ "current-for-max-backlight", 20 }, { "current-for-mid-backlight", 5 },
				{ "hardware-max-current-limit", 25 }, { "milliAmps2NitsScaleFactor", HK_BL_NITS_MAX / 20 },
			};

			/* (in 16.16: it divides what it reads by 65536) */
			for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
				OSNumber * n = OSNumber::withNumber((unsigned long long)values[i].value << 16, 32);

				cal->setObject(values[i].key, n);
				OSSafeReleaseNULL(n);
			}
			setProperty("backlight-calibration-parameters", cal);
			OSSafeReleaseNULL(cal);
		}
	}
	registerService();
	hakios_tl("backlight: AppleARMBacklight up: the panel's DBV 0..%u by DCS 0x51; %u to start with (iOS's scale)%s\n",
	    (uint64_t)HK_BL_MAX, (uint64_t)initial, fCurve ? "" : ", linear");
	/* Set now: CoreBrightness asks for no level of its own until the slider is moved,
	   and the UEFI leaves the panel bright -- too bright in a dark room. */
	fTimer->setTimeoutUS(1);
	return true;
}

bool
AppleARMBacklight::apply(uint32_t level, bool final)
{
	int rc;

	if (fKnown && level == fLevel) {
		return true;
	}
	rc = hakios_display_brightness_dbv(level);
	{
		uint64_t now = mach_absolute_time(), second;

		fChanges++;
		nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
		if (rc == 0 || !fKnown || fWrites++ < 8 || (final && now - fLastLog >= second / 4) || now - fLastLog >= second) {
			hakios_tl("backlight: panel DBV %u%s (%u writes since the last line)\n",
			    (uint64_t)level, rc ? "" : " FAILED", (uint64_t)fChanges);
			fLastLog = now;
			fChanges = 0;
		}
	}
	if (rc) {
		fKnown = true;
		fLevel = level;
	}
	return rc != 0;
}

void
AppleARMBacklight::step(void)
{
	uint64_t now = mach_absolute_time();
	IOInterruptState is = IOSimpleLockLockDisableInterrupt(fState);
	bool on = fDisplayOn, edge = fPowerEdge;
	uint32_t to = fTarget, from = fFadeFrom, lit = fLastLit;
	uint64_t t = now - fFadeStart, period = fFadePeriod;

	fPowerEdge = false;
	IOSimpleLockUnlockEnableInterrupt(fState, is);

	if (!on) {
		if (edge || !fPanelPowerKnown) {
			hakios_screen_off = true;
			hakios_gpu_screen(false);
			hakios_display_set_active(0);
			apply(0, true);
			bool ptold = (hakios_display_panel_power(0) != 0);
			fPanelPowerKnown = ptold;
			if (edge) {
				hakios_tl("backlight: the display off: panel DBV 0, DCS 0x28/0x10 (%s)\n",
				    ptold ? "ok" : "retry");
			}
			if (!ptold) {
				fTimer->setTimeoutMS(HK_BL_RETRY_MS);
			}
		}
		return;
	}
	uint32_t level = to;
	bool more = false;
	bool ptold = fPanelPowerKnown;

	if (period != 0 && t < period) {
		level = (uint32_t)((int64_t)from + ((int64_t)to - (int64_t)from) * (int64_t)t / (int64_t)period);
		more = true;
	}
	if (edge || !fPanelPowerKnown) {
		hakios_screen_off = false;
		hakios_cpufreq_note_wake();
		ptold = (hakios_display_panel_power(1) != 0);
		fPanelPowerKnown = ptold;
		if (ptold) {
			hakios_display_set_active(1);
		}
		hakios_gpu_screen(true);
		if (edge) {
			level = to != 0 ? to : lit;     /* the level from before the display went off */
			more = false;
			hakios_tl("backlight: the display on: DCS 0x11/0x29 (%s), panel DBV %u\n",
			    ptold ? "ok" : "retry", (uint64_t)level);
		}
	}
	/* iOS's level to the panel's: squared (boot-arg panel_bl_curve=1: as it is) */
	if (level != 0 && fCurve) {
		level = (uint32_t)((uint64_t)level * level / HK_BL_MAX);
	}
	level = level == 0 ? 1 : level;             /* (the display is on: never dark) */
	bool told = apply(level, !more);

	if (more) {
		fTimer->setTimeoutMS(HK_BL_STEP_MS);
	} else if (!told || !ptold) {
		/*
		 * The panel did not take it: come back for it.
		 *
		 * The first request of a run arrives while the DSI block is still being
		 * brought up, and it is refused. Nothing used to try again -- the timer was
		 * re-armed only while a fade was running -- so the panel kept the brightness
		 * the boot loader had left and the slider did nothing until the next change
		 * happened to arrive after the block was ready.
		 */
		fTimer->setTimeoutMS(HK_BL_RETRY_MS);
	}
}

void
AppleARMBacklight::timerFired(OSObject * owner, IOTimerEventSource * sender)
{
	(void)sender;
	((AppleARMBacklight *)owner)->step();
}

IOReturn
AppleARMBacklight::setProperties(OSObject * properties)
{
	OSDictionary * d = OSDynamicCast(OSDictionary, properties);

	if (d == NULL) {
		return kIOReturnBadArgument;
	}
	OSNumber * b = OSDynamicCast(OSNumber, d->getObject("brightness"));
	OSNumber * f = OSDynamicCast(OSNumber, d->getObject("FadePeriod"));

	if (fLogged < 24) {
		char name[32];

		fLogged++;
		proc_selfname(name, sizeof(name));
		hakios_tl("backlight: %s sets %u keys: brightness %d FadePeriod %#x\n", name, (uint64_t)d->getCount(),
		    b ? (int)b->unsigned32BitValue() : -1, f ? (unsigned)f->unsigned32BitValue() : 0);
	}
	if (b == NULL) {
		return kIOReturnSuccess;
	}
	int32_t v = (int32_t)b->unsigned32BitValue();

	if (v < 0) {
		return kIOReturnSuccess;                /* ("brightness -1": no level asked for) */
	}
	/* (the slider's bottom is the dimmest light, not none: 0 is for the display going off) */
	uint32_t to = v < 1 ? 1 : (uint32_t)MIN((uint32_t)v, HK_BL_MAX);
	uint64_t ms = f != NULL ? (((uint64_t)f->unsigned32BitValue() * 1000) >> 16) : 0, period, now = mach_absolute_time();

	nanoseconds_to_absolutetime(MIN(ms, (uint64_t)HK_BL_FADE_MAX_MS) * NSEC_PER_MSEC, &period);
	IOInterruptState is = IOSimpleLockLockDisableInterrupt(fState);
	uint32_t cur = fTarget;

	if (fFadePeriod != 0 && now - fFadeStart < fFadePeriod) {
		cur = (uint32_t)((int64_t)fFadeFrom + ((int64_t)fTarget - (int64_t)fFadeFrom) *
		    (int64_t)(now - fFadeStart) / (int64_t)fFadePeriod);
	}
	fFadeFrom = cur;
	fTarget = to;
	fFadeStart = now;
	fFadePeriod = period;
	IOSimpleLockUnlockEnableInterrupt(fState, is);
	publish(to);
	fTimer->setTimeoutUS(1);
	return kIOReturnSuccess;
}

void
AppleARMBacklight::displayPower(bool on)
{
	IOInterruptState is = IOSimpleLockLockDisableInterrupt(fState);

	if (fDisplayOn != on) {
		fDisplayOn = on;
		fPowerEdge = true;
		if (!on) {
			fLastLit = fTarget;
		}
	}
	IOSimpleLockUnlockEnableInterrupt(fState, is);
	fTimer->setTimeoutUS(1);
}

/* ---- made when the framebuffer starts -------------------------------------------------------- */

void
HakiosBacklightStart(void)
{
	IOService * platform;

	if (gHakiosBacklight != NULL) {
		return;
	}
	gHakiosBacklight = OSTypeAlloc(AppleARMBacklight);
	if (gHakiosBacklight == NULL) {
		return;
	}
	platform = (IOService *)IOService::getPlatform();
	if (platform == NULL || !gHakiosBacklight->init(NULL)) {
		OSSafeReleaseNULL(gHakiosBacklight);
		return;
	}
	if (!gHakiosBacklight->startBacklight(HK_BL_INIT)) {
		gHakiosBacklight->detach(platform);
		OSSafeReleaseNULL(gHakiosBacklight);
		return;
	}
	if (!gHakiosBacklight->attach(platform)) {
		OSSafeReleaseNULL(gHakiosBacklight);
		return;
	}
	gHakiosBacklight->registerService();
}

void
HakiosBacklightDisplayPower(bool on)
{
	/* (the idle sleep's first question: did iOS ask at all? One line, and the driver's own
	 * "panel DCS 0x28 off" says whether the panel obeyed.) */
	hakios_tl("backlight: the display's power was asked to go %s%s\n", on ? "on" : "off",
	    gHakiosBacklight == NULL ? " (no backlight service)" : "");
	if (gHakiosBacklight != NULL) {
		gHakiosBacklight->displayPower(on);
	}
}
