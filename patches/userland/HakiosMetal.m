/*
 * HakiosMetal: the plug-in Metal loads when the kernel names it (boot-arg metal=N): a device, and the first objects it makes
 * that hold something (buffers, libraries, functions: "STEP TWO" below).
 *
 * What Metal does (docs/ru/metal.md section 1): it finds the IOKit service of class IOAcceleratorES, reads its
 * properties MetalPluginName ("HakiosMetal") and MetalPluginClassName ("HakiosMetalDevice"), opens
 * /System/Library/Extensions/HakiosMetal.bundle, takes that class, insists that it is a subclass of Metal's private
 * _MTLDevice, and sends it -initWithAcceleratorPort:. That object is the system's one device.
 *
 * What this is, and is not. HakiosMetalDevice is a subclass of _MTLDevice that answers -initWithAcceleratorPort: and -name,
 * makes buffers that hold memory and libraries read from a .metallib, and stand-ins for the rest (a queue that queues nothing,
 * pipeline and state objects that hold nothing). It cannot run anything on the GPU yet, and says so: a message it does not know
 * is logged ("HakiosMetal: asked and not implemented: -...") and answers nil/0/NO instead of crashing, so that the question
 * "what does iOS ask a device first, and in what order?" can be read off the log rather than guessed. The compiler for the shaders is a separate piece and is largely done
 * (docs/air.md: Apple's shader bitcode into Mesa's NIR); the command queue and the kernel side are not started (docs/metal-plan.md).
 *
 * _MTLDevice is not in the SDK's Metal.tbd (it lives in the system's own copy of the framework), so the class is made at run
 * time, in the constructor that runs when the bundle is loaded, by objc_allocateClassPair on the _MTLDevice that is there.
 * If there is none, nothing is registered, and Metal drops this plug-in as it does any that is not a _MTLDevice.
 *
 * Status. Step one ran in QEMU (docs/metal-plan.md: what it found). Step two -- buffers, libraries, functions -- was built for
 * iOS 16.5 and run on a Mac only, against the Mac's own Metal (tools/metal-plugin-test.sh, under the address sanitizer: every
 * buffer written and read back and freed, the system's five MTLB libraries read, all of their functions by name with their
 * bitcode); it has not run on iOS yet: metal_test's "what the device makes" is the check for that (QEMU, metal=1).
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/message.h>

/* defined below, called from deviceInit (which is early in this file) */
static void metalSelfTest(void);
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static Class gBase;                     /* Metal's private _MTLDevice */
static unsigned int gPort;              /* the IOAcceleratorES service this device was made for */
static id gDevice;                      /* the device, once made: there is one */

static void
say(NSString * text)
{
	/*
	 * Three streams, because which one reaches the log was measured rather
	 * than assumed:
	 *   NSLog     -- reaches it (the plug-in's constructor lines appear)
	 *   stderr    -- does not (writing them there once made every line vanish)
	 *   /dev/console -- what the nx789j port writes, and the one this port had
	 *                not tried
	 * The first two are cheap; the third is here because a reference
	 * implementation for the same class of device uses exactly it.
	 */
	const char * message = text != nil ? [text UTF8String] : NULL;
	const char * safe = message != NULL ? message : "(nil or not UTF-8)";

	NSLog(@"HakiosMetal: %s", safe);
	fprintf(stderr, "HakiosMetal: %s\n", safe);
	fflush(stderr);
	{
		int fd = open("/dev/console", O_WRONLY);

		if (fd >= 0) {
			char line[1024];
			int n = snprintf(line, sizeof(line), "HakiosMetal: %s\n", safe);

			if (n > 0)
				(void)write(fd, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
			close(fd);
		}
	}
}

/* -initWithAcceleratorPort: the fifth step of how Metal finds a device. */
static id
deviceInit(id self, SEL _cmd, unsigned int port)
{
	struct objc_super sup = { self, gBase };
	id (*send)(struct objc_super *, SEL) = (id (*)(struct objc_super *, SEL))objc_msgSendSuper;

	self = send(&sup, @selector(init));
	gPort = port;
	gDevice = self;                         /* what the objects it hands out answer to -device */

	/*
	 * The window server asks CoreAnimation a few questions before it will drive
	 * a display from a device that is not Apple's. The nx789j port of this
	 * class of driver answers them the same way for the same reason, and these
	 * are cheap to set: a GPU that does not do Apple's framebuffer and
	 * IOSurface compression must not be asked to.
	 */
	{
		static dispatch_once_t once;

		dispatch_once(&once, ^{
			CFStringRef key;

			key = CFSTR("CAEnableIOSurfaceCompression");
			CFPreferencesSetAppValue(key, kCFBooleanFalse, kCFPreferencesCurrentApplication);
			key = CFSTR("CAEnableFrameBufferCompression");
			CFPreferencesSetAppValue(key, kCFBooleanFalse, kCFPreferencesCurrentApplication);
			setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1);
			say(@"CA preferences: IOSurface and framebuffer compression off");
		});
	}
	say([NSString stringWithFormat:@"a device for the accelerator port %u (%@)", port, self ? @"made" : @"_MTLDevice's init gave nil"]);
	metalSelfTest();
	return self;
}

static id
deviceName(__unused id self, __unused SEL _cmd)
{
	return @"HakiOS Adreno 642L (Metal: a device that exists, nothing more)";
}

static uint64_t
deviceRegistryID(__unused id self, __unused SEL _cmd)
{
	return gPort;
}

/* the largest buffer: what the GPU memory could hold, not a promise (nothing allocates a buffer yet) */
static uint64_t
deviceMaxBufferLength(__unused id self, __unused SEL _cmd)
{
	return 256ull << 20;
}

/*
 * The command queue: the first thing the window server wants after the device (the second run's log: "[Metal] Failed to create
 * MTLCommandQueue", then the process ends). Made as a subclass of Metal's private _MTLCommandQueue, at the same time as the device's
 * class, with the same stub for what it does not answer. It queues nothing and executes nothing: a command buffer asked of it is
 * nil, and the log says so, which is the next step's list.
 */
static Class gQueueClass;

#ifdef HAKIOS_METAL_GPU
/*
 * The GPU itself, through hakios-metal (github.com/oosexgang/hakios-metal, C++, its C interface hakios_metal.h): buffers in
 * the GPU's memory, command buffers, and blits done by the GPU's command processor. Without the kernel's GPU (no gpu=1,
 * QEMU) nothing of this is used and the device is what it was: buffers in plain memory, a queue that queues nothing.
 */
#include "hakios-metal/hakios_metal.h"

/* defined below, called from deviceInit */
static void metalSelfTest(void);

static void **stateOf(id self);

/* forward: the device and texture methods are registered before the file
 * defines them, because the registration block sits with the other classes'
 */
static void textureDealloc(id self, SEL _cmd);
static unsigned long textureWidth(id self, SEL _cmd);
static unsigned long textureHeight(id self, SEL _cmd);
static unsigned long textureDepth(id self, SEL _cmd);
static unsigned long texturePixelFormat(id self, SEL _cmd);
static unsigned long textureTextureType(id self, SEL _cmd);
static unsigned long textureUsage(id self, SEL _cmd);
static unsigned long textureMipmapLevelCount(id self, SEL _cmd);
static unsigned long textureSampleCount(id self, SEL _cmd);
static void textureReplaceRegion(id self, SEL _cmd, MTLRegion region, unsigned long level,
                                 const void *bytes, unsigned long bytes_per_row);
static id deviceNewTexture(id self, SEL _cmd, id descriptor);
static id deviceNewTextureIOSurface(id self, SEL _cmd, id descriptor, IOSurfaceID surface_id,
                                    unsigned long plane);
static struct texture *textureOf(id self);
static struct renderpipelinestate *pipelineOf(id self);
static void pipelineDealloc(id self, SEL _cmd);
static id deviceNewRenderPipelineState(id self, SEL _cmd, id descriptor, NSError **error);
static struct sampler *samplerOf(id self);
static void samplerDealloc(id self, SEL _cmd);
static id deviceNewSamplerState(id self, SEL _cmd, id descriptor);
static struct library *libraryOf(id self);
static void metalSelfTest(void);

#ifndef MAX2
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#endif
#ifndef MIN2
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#endif

static hakios_metal_device *gGPU;               /* opened once; NULL: the kernel has no GPU to give */
static Class gCommandBufferClass, gBlitEncoderClass, gRenderEncoderClass;

struct commandbuffer {
	hakios_metal_cb *cb;
	id queue;                               /* retained */
	NSMutableArray *handlers;               /* the completed handlers, copied */
	NSMutableArray *scheduled;              /* the scheduled handlers, copied */
	BOOL committed;
	id label;
};

struct blitencoder {
	id commandBuffer;                       /* retained */
	BOOL ended;
	id label;
};

/*
 * The render command encoder. CoreAnimation's Metal renderer records its
 * composite through one: setRenderPipelineState:, setVertexBytes:..., a
 * render pass descriptor, drawPrimitives:, endEncoding. Without the class
 * Metal hands out nil and the compositor stops on it (docs/metal-plan.md
 * step 6), which is why the window server could not use this device at all.
 *
 * What it holds is the state a draw needs, as Metal sets it: the pipeline, the
 * viewport and scissor, the vertex and fragment [[buffer(n)]] tables and the
 * fragment textures and samplers. The draw itself is hakios-metal's
 * hakios_metal_cb_draw2: one call is one complete pass, which is why this
 * encoder records draws as they come rather than batching them.
 *
 * Nothing here judges a shader. A pipeline the driver refused, a vertex table
 * a stage does not want, a texture with no sampler: hakios-metal says which in
 * its return, and that is logged once and not retried.
 */
struct renderencoder {
	id commandBuffer;                       /* retained */
	BOOL ended;
	id label;
	id pipeline;                            /* retained; HakiosMetalRenderPipelineState */
	hakios_metal_program *program;          /* the pipeline's compiled stages, or NULL */
	BOOL have_viewport;
	struct hakios_metal_viewport viewport;
	BOOL have_scissor;
	struct hakios_metal_scissor scissor;
	/* the vertex stage's tables, as -setVertexBuffer:offset:atIndex: filled them */
	hakios_metal_buffer *vs_buffers[16];
	uint64_t vs_offsets[16];
	unsigned vs_count;
	hakios_metal_buffer *fs_buffers[16];
	uint64_t fs_offsets[16];
	unsigned fs_count;
	hakios_metal_texture *fs_textures[16];
	unsigned fs_texture_count;
	hakios_metal_sampler *fs_samplers[16];
	unsigned fs_sampler_count;
	/* the attachment the pass draws into. NULL until this plug-in has a
	 * drawable: Metal's textures are stand-ins here (gStubSpecs), so there is
	 * nothing to draw into yet, and a draw says so instead of drawing nowhere.
	 */
	hakios_metal_texture *color0;
	unsigned load_action, store_action;
	double clear_color[4];
};

static hakios_metal_device *
gpu(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		gGPU = hakios_metal_open();
		say(gGPU != NULL ? [NSString stringWithFormat:@"the GPU: Adreno %llu, through hakios-metal", hakios_metal_gpu_id(gGPU)]
		                 : [NSString stringWithFormat:@"no GPU (%s): buffers in plain memory, no command buffers", hakios_metal_error()]);
	});
	return gGPU;
}
#endif

static id
queueDevice(__unused id self, __unused SEL _cmd)
{
	return gDevice;
}

static id
queueLabel(__unused id self, __unused SEL _cmd)
{
	return @"HakiosMetalQueue";
}

static void
queueSetGPUPriority(__unused id self, __unused SEL _cmd, __unused unsigned long priority)
{
}

static id
deviceNewQueue(id self, __unused SEL _cmd)
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id queue;

	gDevice = self;
	if (gQueueClass == Nil) {
		say(@"newCommandQueue: no queue class (this system has no _MTLCommandQueue): nil");
		return nil;
	}
	queue = plain(plain((id)gQueueClass, sel_registerName("alloc")), sel_registerName("init"));
#ifdef HAKIOS_METAL_GPU
	if (queue != nil && gpu() != NULL) {
		void **slot = stateOf(queue);
		hakios_metal_queue *q = hakios_metal_queue_new(gGPU);

		if (slot != NULL && q != NULL) {
			*slot = q;
			say(@"newCommandQueue: a queue of the GPU's");
			return queue;
		}
		say([NSString stringWithFormat:@"newCommandQueue: no GPU queue (%s)", hakios_metal_error()]);
	}
#endif
	say([NSString stringWithFormat:@"newCommandQueue: a queue that queues nothing (%@)", queue ? @"made" : @"_MTLCommandQueue's init gave nil"]);
	return queue;
}

static id
deviceNewQueueMax(id self, SEL _cmd, __unused unsigned long maxBuffers)
{
	return deviceNewQueue(self, _cmd);
}

/* the protocols the class declares (the ones Metal checks for), for the signatures below */
static Protocol * gProtocols[64];
static unsigned gProtocolCount;

/*
 * A message the class does not have, but a protocol it declares does: Metal sends the whole of MTLDevice and the private
 * MTLDeviceSPI, and a method that is missing would end the process ("unrecognized selector": -featureProfile was the first).
 * The type of the answer is read from the protocol's own description of the method, so that zero comes back in the right
 * size, and the message is logged once. What a method should answer is learned one message at a time from this log.
 */
static id
deviceSignature(id self, SEL _cmd, SEL selector)
{
	for (unsigned i = 0; i < gProtocolCount; i++) {
		for (int required = 1; required >= 0; required--) {
			struct objc_method_description d = protocol_getMethodDescription(gProtocols[i], selector, required, YES);

			if (d.name != NULL && d.types != NULL) {
				id (*make)(Class, SEL, const char *) = (id (*)(Class, SEL, const char *))objc_msgSend;

				return make(objc_getClass("NSMethodSignature"), sel_registerName("signatureWithObjCTypes:"), d.types);
			}
		}
	}
	struct objc_super sup = { self, gBase };
	id (*send)(struct objc_super *, SEL, SEL) = (id (*)(struct objc_super *, SEL, SEL))objc_msgSendSuper;

	(void)_cmd;
	return send(&sup, sel_registerName("methodSignatureForSelector:"), selector);
}


/*
 * A frame drawn by this port with no CoreAnimation in the way.
 *
 * Everything Metal has been measured through a window server that decides for
 * itself whether to use the device; this asks the one question that decision
 * has been standing in for, and asks it inside the process where the device is
 * known to work (backboardd, metal=4): can a render pass of this port fill an
 * attachment and be read back?
 *
 * A clear is the whole chain with nothing to compile -- memory for the
 * attachment, a command buffer, a submission, a fence, and the GPU's own copy
 * of the rows back. If the four bytes that come back are the colour that was
 * asked for, then every layer below the shader works and what is missing is
 * only the shader. If they are anything else, the fault is in one of those and
 * the colour says which.
 *
 * Off unless the boot-arg metalselftest=1 says so: this allocates GPU memory
 * and submits work in the window server, and nothing should do that by accident.
 */
static void
metalSelfTest(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || strstr(args, "metalselftest=1") == NULL) {
		return;
	}
#ifdef HAKIOS_METAL_GPU
	/* gpu(), not gGPU: the device is opened lazily, on the first queue, and this
	 * runs before that. Asking here is what makes the self-test the thing that
	 * opens it. */
	hakios_metal_device *d = gpu();

	if (d == NULL) {
		say(@"self-test: no GPU, nothing to test");
		return;
	}

	hakios_metal_texture *t = hakios_metal_texture_new(d, 2 /* k2D */, 80 /* BGRA8Unorm */, 64, 64,
	                                                  4 /* render target */);
	if (t == NULL) {
		say([NSString stringWithFormat:@"self-test: no texture (%@)", @(hakios_metal_error() ?: "no reason")]);
		return;
	}
	hakios_metal_queue *q = hakios_metal_queue_new(d);
	hakios_metal_cb *cb = q != NULL ? hakios_metal_cb_new(q) : NULL;
	if (cb == NULL) {
		say(@"self-test: no queue or command buffer");
		hakios_metal_texture_free(t);
		return;
	}

	struct hakios_metal_render_pass pass;
	memset(&pass, 0, sizeof(pass));
	pass.color0 = t;
	pass.load_action = 2;           /* MTLLoadActionClear */
	pass.store_action = 1;          /* MTLStoreActionStore */
	pass.clear_color[0] = 1.0;
	pass.clear_color[1] = 0.5;
	pass.clear_color[2] = 0.0;
	pass.clear_color[3] = 1.0;
	say(@"self-test: clearing 64x64 to orange (1.0, 0.5, 0.0, 1.0)");
	hakios_metal_cb_clear(cb, &pass);
	hakios_metal_cb_commit(cb, NULL, NULL);
	hakios_metal_cb_wait(cb);

	uint8_t pixel[4] = { 0, 0, 0, 0 };

	if (hakios_metal_texture_read(t, 0, 0, 1, 1, pixel, sizeof(pixel)) != 0) {
		say([NSString stringWithFormat:@"self-test: read back failed (%@)", @(hakios_metal_error() ?: "no reason")]);
	} else {
		say([NSString stringWithFormat:@"self-test: pixel at 0,0 is %u %u %u %u (BGRA: 255 128 0 255 is orange)",
		     pixel[0], pixel[1], pixel[2], pixel[3]]);
		if (pixel[0] == 0 && pixel[1] == 128 && pixel[2] == 255 && pixel[3] == 255) {
			say(@"self-test: PASS -- a render pass of this port filled an attachment and read it back");
		} else {
			say(@"self-test: the frame came back a different colour: every layer but the shader needs looking at");
		}
	}
	hakios_metal_cb_free(cb);
	if (q != NULL)
		hakios_metal_queue_free(q);
	hakios_metal_texture_free(t);
#else
	say(@"self-test: this plug-in is built without the GPU");
#endif
}

/*
 * What the device says it can do, answered before deviceForward's zero-fill.
 *
 * The selector names are the nx789j port's (patches/gpu2,
 * crates/adrenometal/src/capabilities.rs): it runs CoreAnimation's Metal
 * compositor on the same generation of Adreno, so the questions its window
 * server asks are the questions this one asks -- the answers come from this
 * port's own tables.
 *
 * -featureProfile came back as eight zero bytes in every process, and a profile
 * of zero says the device can do nothing at all, which is what the window
 * server was told while it decided. The number is a bitfield whose meaning is
 * Apple's, so what this answers is the separate -supports... questions instead,
 * each with a value that is true of an a6xx behind this driver.
 */
static BOOL
deviceCapability(SEL selector, unsigned long argument, unsigned long * answer)
{
	const char * name = sel_getName(selector);
	static const struct { const char * name; unsigned long value; } table[] = {
		{ "isFramebufferReadSupported", 1 },
		{ "supportsMemorylessRenderTargets", 1 },
		{ "isRGB10A2GammaSupported", 1 },
		{ "supports32BitFloatFiltering", 1 },
		{ "supportsNativeHardwareFP16", 0 },
		{ "areRasterOrderGroupsSupported", 0 },
		{ "supportsRasterOrderGroups", 0 },
		{ "supportsTileShaders", 0 },
		{ "supportsImageBlocks", 0 },
		{ "supportsNonSquareTileShaders", 0 },
		{ "isDepth24Stencil8PixelFormatSupported", 0 },
		{ "maxVertexBuffers", 32 },
		{ "maxFragmentBuffers", 32 },
		{ "linearTextureAlignmentBytes", 64 },
		{ "deviceLinearTextureAlignmentBytes", 64 },
		{ "deviceLinearReadOnlyTextureAlignmentBytes", 64 },
		{ "iosurfaceTextureAlignmentBytes", 64 },
		{ "iosurfaceReadOnlyTextureAlignmentBytes", 64 },
		{ "minConstantBufferAlignmentBytes", 64 },
	};

	for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		if (strcmp(name, table[i].name) == 0) {
			*answer = table[i].value;
			say([NSString stringWithFormat:@"%s -> %lu", name, table[i].value]);
			return YES;
		}
	}
	if (strcmp(name, "supportsVertexAmplificationCount:") == 0) {
		*answer = argument == 1;
		return YES;
	}
	if (strcmp(name, "minimumLinearTextureAlignmentForPixelFormat:") == 0) {
		*answer = 64;
		return YES;
	}
	/*
	 * -featureProfile is left to the zero-fill on purpose, and this was
	 * measured: answering 0x1000 made the window server try harder and the
	 * crashes went from 2 to 24 in the same run. The bitfield says which
	 * features the device has, and this device has not got them yet -- a
	 * profile that claims more than the objects can do is worse than an honest
	 * zero. It goes non-zero when the objects behind it exist.
	 */
	/*
	 * -featureProfile, and this is the one that matters.
	 *
	 * The nx789j/jesvi driver for the same iOS measured what Metal asks of a
	 * plug-in's device class: -initWithAcceleratorPort:, -featureProfile,
	 * -maxBufferLength and -supportsVertexAmplificationCount: -- four methods --
	 * and "everything else in the registration path, including the 64-field
	 * limits table and the 42 feature queries, _MTLDevice fills in itself once
	 * -featureProfile answers".
	 *
	 * So a zero here is not caution, it is a switch that turns off Apple's own
	 * answers to everything else. The value is a bitfield whose meaning is
	 * Apple's; GPU family 1 (the oldest, "can do Metal at all") is bit 0, which
	 * is what a device of this class would claim.
	 */
	if (strcmp(name, "featureProfile") == 0) {
		*answer = 1;               /* GPU family 1: the oldest, and "Metal works" */
		say(@"featureProfile -> 1 (GPU family 1, so _MTLDevice fills its own tables)");
		return YES;
	}
	return NO;
}


/*
 * -newComputePipelineStateWithFunction:error: nil, with a reason.
 *
 * hakios-metal has no compute program: every hakios_metal_program_new* takes a
 * vertex and a fragment stage together, so nothing in this library can compile
 * a kernel function into something a dispatch could run. The object this used
 * to return was a stand-in that answered its properties and did nothing, which
 * is the worse of the two answers -- CoreAnimation was told it had a working
 * compute pipeline and found out otherwise later, somewhere else. A nil with an
 * NSError names the problem at the call, and lets the window server choose its
 * CPU path for the same work.
 *
 * Measured 2026-12-14: the window server asks for one 48 to 57 times a run,
 * before it ever asks for a render pipeline state.
 */
static id
deviceNewComputePipelineState(id self, __unused SEL _cmd, id function, NSError ** error)
{
	void *program = NULL;

	(void)self;
	(void)function;
	(void)program;
	say(@"newComputePipelineStateWithFunction: nil (hakios-metal has no compute program: a program is a vertex and a fragment stage together)");
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"HakiosMetal" code:1 userInfo:@{
			NSLocalizedDescriptionKey : @"this port's Metal has no compute pipeline: hakios-metal compiles a vertex and a fragment stage together and has no kernel program",
		}];
	}
	return nil;
}

static void
deviceForward(id self, SEL _cmd, id invocation)
{
	static NSMutableSet * seen;
	SEL selector = ((SEL (*)(id, SEL))objc_msgSend)(invocation, sel_registerName("selector"));
	id signature = ((id (*)(id, SEL))objc_msgSend)(invocation, sel_registerName("methodSignature"));
	NSUInteger length = ((NSUInteger (*)(id, SEL))objc_msgSend)(signature, sel_registerName("methodReturnLength"));
	NSString * name = NSStringFromSelector(selector);

	/* a capability the window server asked for, answered from the table above */
	{
		unsigned long argument = 0, answer = 0;

		if (length == sizeof(BOOL) && sel_getName(selector)[strlen(sel_getName(selector)) - 1] == ':')
			[invocation getArgument:&argument atIndex:2];
		if (deviceCapability(selector, argument, &answer)) {
			if (length >= sizeof(unsigned long))
				[invocation setReturnValue:&answer];
			else if (length > 0) {
				BOOL narrowed = answer != 0;

				[invocation setReturnValue:&narrowed];
			}
			return;
		}
	}

	(void)self;
	(void)_cmd;
	@synchronized(gBase) {
		if (seen == nil) {
			seen = [NSMutableSet new];
		}
		if (![seen containsObject:name]) {
			[seen addObject:name];
			const char * encoding = ((const char * (*)(id, SEL))objc_msgSend)(signature, sel_registerName("methodReturnType"));

			say([NSString stringWithFormat:@"asked and not implemented: -%@ (returns %lu bytes, type %s; answered with zero)", name,
			    (unsigned long)length, encoding ? encoding : "?"]);
		}
	}
	if (length != 0) {
		void * zero = calloc(1, length);

		((void (*)(id, SEL, void *))objc_msgSend)(invocation, sel_registerName("setReturnValue:"), zero);
		free(zero);
	}
}

/*
 * The objects a device hands out. Every one is a class of ours made at load time, a subclass of Metal's private base where this
 * system has one (and of NSObject where it does not), declaring the protocol Metal checks and any private protocol of the same
 * name family, answering the rest through the same logged zero stub as the device. None of them does anything: a state object
 * holds nothing, a buffer has memory and a length and nothing else. They exist so that the next question reaches the log, which is
 * the work list of this plug-in (docs/metal-plan.md).
 */
static const struct stubSpec {
	const char * selector;          /* the device's method that makes it */
	const char * cls;               /* our class */
	const char * base;              /* Metal's private base class, if the system has it */
	const char * protocol;          /* the public protocol, and the family of private ones beginning with it */
} gStubSpecs[] = {
	{ "newDepthStencilStateWithDescriptor:", "HakiosMetalDepthStencilState", "_MTLDepthStencilState", "MTLDepthStencilState" },
	{ "newEventWithOptions:", "HakiosMetalEvent", "_MTLEvent", "MTLEvent" },
	{ "newFence", "HakiosMetalFence", "_MTLFence", "MTLFence" },
};
#define STUB_COUNT (sizeof(gStubSpecs) / sizeof(gStubSpecs[0]))
static Class gStubClass[STUB_COUNT];

/* a device method that makes one of the objects above: the class is found by the selector it was called by */
static id
stubFactory(__unused id self, SEL _cmd)
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	const char * called = sel_getName(_cmd);

	for (unsigned i = 0; i < STUB_COUNT; i++) {
		if (strcmp(gStubSpecs[i].selector, called) == 0) {
			id object;

			if (gStubClass[i] == Nil) {
				return nil;
			}
			object = plain(plain((id)gStubClass[i], sel_registerName("alloc")), sel_registerName("init"));
			say([NSString stringWithFormat:@"%s: a %s that holds nothing (%@)", called, gStubSpecs[i].cls, object ? @"made" : @"init gave nil"]);
			return object;
		}
	}
	return nil;
}

/*
 * STEP TWO (docs/metal-plan.md, steps 3 and 4 as far as they go without the GPU): objects that hold something.
 *
 *   buffers     -newBufferWithLength:options:, ...WithBytes:..., ...WithBytesNoCopy:...: memory a program writes and reads back
 *               through -contents. The Adreno shares the system's memory, so a buffer in shared storage is the same bytes
 *               for the CPU and, later, the GPU; until the GPU is used (hakios.gpu.cpp's buffers, mapped into its address
 *               space) it is ordinary memory of this process, zeroed, and -gpuAddress is 0.
 *   libraries   -newLibraryWithData:error:, -newLibraryWithURL:error:, -newLibraryWithFile:error:, -newDefaultLibrary...:
 *               the .metallib read (hakios_metallib.c, every offset checked), its functions listed by name and type, and
 *               -newFunctionWithName: giving a function that knows its name, its type and its module (the AIR bitcode the
 *               shader compiler of docs/air.md takes). Nothing is compiled yet: a pipeline made of such a function is still
 *               the empty stub above, and the log says so.
 *
 * Each is a class of ours made at load time, as the others are (a subclass of Metal's private _MTLResource, _MTLLibrary and
 * _MTLFunction where this system has them), with one instance variable, _hakios, pointing at its state in C.
 */
#include "hakios_metallib.h"
#include <dispatch/dispatch.h>
#include <sys/mman.h>

static Class gBufferClass, gLibraryClass, gFunctionClass, gTextureClass, gRenderPipelineClass,
    gSamplerClass;

struct buffer {
	void *memory;
	uint64_t length;
	unsigned long options;                  /* MTLResourceOptions: cache mode, storage mode, hazard tracking */
	void (^deallocator)(void *, NSUInteger); /* for ...NoCopy: the caller's, called with its memory when the buffer goes */
	BOOL mapped;                            /* ours, from mmap */
	id label;
	void *gpu;                              /* (HAKIOS_METAL_GPU) GPU memory of hakios-metal's, when the kernel has a GPU */
};

/*
 * A texture. Before this, Metal's textures were stand-ins made from a table
 * (gStubSpecs), which held nothing -- and that is why there was no drawable:
 * a render pass needs an attachment with memory behind it.
 *
 * What this holds is hakios-metal's texture, which is a 2D image of one level
 * in GPU memory, laid out as Mesa's fdl6_layout lays one out, and which can be
 * made over an IOSurface's pixels (hakios_metal_texture_new_iosurface): the
 * kernel surface buffer the display reads. That is the path a drawable takes.
 */
struct texture {
	hakios_metal_texture *gpu;      /* (HAKIOS_METAL_GPU) NULL when the kernel has no GPU */
	unsigned width, height, depth;
	unsigned pixel_format;          /* MTLPixelFormat */
	unsigned type;                  /* MTLTextureType */
	unsigned usage;                 /* MTLTextureUsage bitfield */
	unsigned levels, samples;
	unsigned surface_id;            /* the IOSurface its rows are, or 0 */
	id label;
};


struct library {
	NSData *data;                           /* the file's bytes, kept for as long as a function of it may want its module */
	struct hakios_metallib info;
	struct hakios_metallib_function *functions;
	id label;
	id names;                               /* NSArray of the functions' names, made once */
};

struct function {
	id library;                             /* retained: the module is in its bytes */
	struct hakios_metallib_function f;
	id name;
	id label;
};

/*
 * A render pipeline: the vertex and fragment functions compiled and linked for
 * one colour format. Before this it was a stand-in from the table (gStubSpecs),
 * which is why a draw had no program to run.
 *
 * The two stages go to hakios-metal's hakios_metal_program_new_bitcode, which
 * takes the AIR bitcode of each -- the module a .metallib carries at
 * module_offset -- and compiles it here, on the device, through the kernel's
 * GPU. It refuses by name what it cannot do, and the refusal is kept so that
 * the draw can say why rather than draw nothing.
 */
struct renderpipelinestate {
	hakios_metal_program *gpu;      /* (HAKIOS_METAL_GPU) NULL when the kernel has no GPU or it refused */
	char *why;                      /* the refusal, or NULL; owned */
	id label;
};

/*
 * A sampler: the filtering and addressing state a texture is read through.
 * It was a stand-in from the table (gStubSpecs) until now, which meant a
 * fragment stage that samples a texture found nothing bound and the draw was
 * refused -- and the compositor samples as a matter of course.
 *
 * hakios-metal turns the descriptor into the four TEX_SAMP words the Adreno's
 * texture instruction reads (the same words Mesa's fd6_sampler_state_create
 * would write), and refuses a mode it cannot serve by name.
 */
struct sampler {
	hakios_metal_sampler *gpu;      /* (HAKIOS_METAL_GPU) */
	char *why;
	id label;
};


static struct library *libraryOf(id self);
static void *slotState(id self);

static void **
stateOf(id self)
{
	Ivar ivar = class_getInstanceVariable(object_getClass(self), "_hakios");

	return ivar != NULL ? (void **)((char *)(__bridge void *)self + ivar_getOffset(ivar)) : NULL;
}

/* -dealloc: the state freed by FREE, then the superclass's own */
static void
deallocWith(id self, SEL _cmd, Class cls, void (*free_state)(void *))
{
	void **slot = stateOf(self);
	struct objc_super sup = { self, class_getSuperclass(cls) };

	if (slot != NULL && *slot != NULL) {
		free_state(*slot);
		*slot = NULL;
	}
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
}

static id
labelGet(id self, __unused SEL _cmd)
{
	id *label = NULL;
	void **slot = stateOf(self);

	if (slot == NULL || *slot == NULL) {
		return nil;
	}
	if (object_getClass(self) == gBufferClass) {
		label = &((struct buffer *)*slot)->label;
	} else if (object_getClass(self) == gLibraryClass) {
		label = &((struct library *)*slot)->label;
#ifdef HAKIOS_METAL_GPU
	} else if (object_getClass(self) == gCommandBufferClass) {
		label = &((struct commandbuffer *)*slot)->label;
	} else if (object_getClass(self) == gBlitEncoderClass) {
		label = &((struct blitencoder *)*slot)->label;
#endif
	} else {
		label = &((struct function *)*slot)->label;
	}
	return *label;
}

static void
labelSet(id self, __unused SEL _cmd, id text)
{
	void **slot = stateOf(self);
	id *label;

	if (slot == NULL || *slot == NULL) {
		return;
	}
	if (object_getClass(self) == gBufferClass) {
		label = &((struct buffer *)*slot)->label;
	} else if (object_getClass(self) == gLibraryClass) {
		label = &((struct library *)*slot)->label;
#ifdef HAKIOS_METAL_GPU
	} else if (object_getClass(self) == gCommandBufferClass) {
		label = &((struct commandbuffer *)*slot)->label;
	} else if (object_getClass(self) == gBlitEncoderClass) {
		label = &((struct blitencoder *)*slot)->label;
#endif
	} else {
		label = &((struct function *)*slot)->label;
	}
	[*label release];
	*label = [text copy];
}

static id
objectDevice(__unused id self, __unused SEL _cmd)
{
	return gDevice;
}

/* ---- buffers ---- */

static void
bufferFree(void *state)
{
	struct buffer *b = state;

	if (b->mapped) {
		munmap(b->memory, b->length ? b->length : 1);
#ifdef HAKIOS_METAL_GPU
	} else if (b->gpu != NULL) {
		hakios_metal_buffer_free(b->gpu);       /* (a command buffer still using it keeps the memory until it is done) */
#endif
	} else if (b->deallocator != nil) {
		b->deallocator(b->memory, (NSUInteger)b->length);
	}
	[b->deallocator release];
	[b->label release];
	free(b);
}

static void
bufferDealloc(id self, SEL _cmd)
{
	deallocWith(self, _cmd, gBufferClass, bufferFree);
}

static struct buffer *
bufferOf(id self)
{
	void **slot = stateOf(self);

	return slot != NULL ? *slot : NULL;
}

static void *
bufferContents(id self, __unused SEL _cmd)
{
	struct buffer *b = bufferOf(self);

	return b != NULL ? b->memory : NULL;
}

static unsigned long
bufferLength(id self, __unused SEL _cmd)
{
	struct buffer *b = bufferOf(self);

	return b != NULL ? (unsigned long)b->length : 0;
}

static unsigned long
bufferOptions(id self, __unused SEL _cmd)
{
	struct buffer *b = bufferOf(self);

	return b != NULL ? b->options : 0;
}

static unsigned long
bufferStorageMode(id self, SEL _cmd)
{
	return bufferOptions(self, _cmd) >> MTLResourceStorageModeShift & 0xf;
}

static unsigned long
bufferCacheMode(id self, SEL _cmd)
{
	return bufferOptions(self, _cmd) >> MTLResourceCPUCacheModeShift & 0xf;
}

static unsigned long
bufferHazardMode(id self, SEL _cmd)
{
	return bufferOptions(self, _cmd) >> MTLResourceHazardTrackingModeShift & 0x3;
}

/* the memory a buffer takes: its pages */
static unsigned long
bufferAllocatedSize(id self, SEL _cmd)
{
	unsigned long page = (unsigned long)getpagesize();

	return (bufferLength(self, _cmd) + page - 1) / page * page;
}

/* shared memory: what the CPU wrote is what there is; nothing to tell anyone */
static void
bufferDidModify(__unused id self, __unused SEL _cmd, __unused NSRange range)
{
}

/* no GPU address until the GPU's own buffers are used (hakios.gpu.cpp) */
static uint64_t
bufferGPUAddress(__unused id self, __unused SEL _cmd)
{
#ifdef HAKIOS_METAL_GPU
	struct buffer *b = bufferOf(self);

	if (b != NULL && b->gpu != NULL) {
		return hakios_metal_buffer_gpu_address(b->gpu);
	}
#endif
	return 0;
}

static unsigned long
bufferPurgeable(__unused id self, __unused SEL _cmd, __unused unsigned long state)
{
	return MTLPurgeableStateNonVolatile;
}

static id
bufferMake(void *memory, uint64_t length, unsigned long options, BOOL mapped, void (^deallocator)(void *, NSUInteger))
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	struct buffer *b;
	id buffer;
	void **slot;

	if (gBufferClass == Nil || (buffer = plain(plain((id)gBufferClass, sel_registerName("alloc")), sel_registerName("init"))) == nil) {
		say(@"a buffer: the class could not make one (its base's -init gave nil)");
		return nil;
	}
	b = calloc(1, sizeof(*b));
	slot = stateOf(buffer);
	if (b == NULL || slot == NULL) {
		free(b);
		[buffer release];
		return nil;
	}
	b->memory = memory;
	b->length = length;
	b->options = options;
	b->mapped = mapped;
	b->deallocator = [deallocator copy];
	*slot = b;
	return buffer;
}

static void *
pages(uint64_t length)
{
	void *memory = mmap(NULL, length ? length : 1, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);

	return memory == MAP_FAILED ? NULL : memory;
}

static id
deviceNewBuffer(__unused id self, __unused SEL _cmd, unsigned long length, unsigned long options)
{
	void *memory;
	id buffer;

#ifdef HAKIOS_METAL_GPU
	if (gpu() != NULL && length <= deviceMaxBufferLength(nil, NULL)) {
		hakios_metal_buffer *g = hakios_metal_buffer_new(gGPU, length);

		if (g != NULL) {
			buffer = bufferMake(hakios_metal_buffer_contents(g), length, options, NO, nil);
			if (buffer == nil) {
				hakios_metal_buffer_free(g);
				return nil;
			}
			bufferOf(buffer)->gpu = g;
			return buffer;
		}
		say([NSString stringWithFormat:@"newBufferWithLength:%lu: no GPU memory (%s): plain memory instead", length, hakios_metal_error()]);
	}
#endif
	if (length > deviceMaxBufferLength(nil, NULL) || (memory = pages(length)) == NULL) {
		say([NSString stringWithFormat:@"newBufferWithLength:%lu: no (more than maxBufferLength, or no memory): nil", length]);
		return nil;
	}
	buffer = bufferMake(memory, length, options, YES, nil);
	if (buffer == nil) {
		munmap(memory, length ? length : 1);
	}
	return buffer;
}

static id
deviceNewBufferBytes(id self, SEL _cmd, const void *bytes, unsigned long length, unsigned long options)
{
	id buffer = deviceNewBuffer(self, _cmd, length, options);

	if (buffer != nil && bytes != NULL && length != 0) {
		memcpy(bufferContents(buffer, NULL), bytes, length);
	}
	return buffer;
}

static id
deviceNewBufferNoCopy(__unused id self, __unused SEL _cmd, void *bytes, unsigned long length, unsigned long options,
    void (^deallocator)(void *, NSUInteger))
{
	if (bytes == NULL || ((uintptr_t)bytes & (uintptr_t)(getpagesize() - 1)) != 0) {
		say(@"newBufferWithBytesNoCopy: the memory must start on a page (as Metal says): nil");
		return nil;
	}
	return bufferMake(bytes, length, options, NO, deallocator);
}

/* ---- functions ---- */

static void
functionFree(void *state)
{
	struct function *f = state;

	[f->library release];
	[f->name release];
	[f->label release];
	free(f);
}

static void
functionDealloc(id self, SEL _cmd)
{
	deallocWith(self, _cmd, gFunctionClass, functionFree);
}

static struct function *
functionOf(id self)
{
	void **slot = stateOf(self);

	return slot != NULL ? *slot : NULL;
}

static id
functionName(id self, __unused SEL _cmd)
{
	struct function *f = functionOf(self);

	return f != NULL ? f->name : nil;
}

/* MTLFunctionType: the metallib's TYPE as Metal numbers it */
static unsigned long
functionType(id self, __unused SEL _cmd)
{
	struct function *f = functionOf(self);

	switch (f != NULL ? f->f.type : HAKIOS_METALLIB_NO_TYPE) {
	case HAKIOS_METALLIB_VERTEX:
		return MTLFunctionTypeVertex;
	case HAKIOS_METALLIB_FRAGMENT:
		return MTLFunctionTypeFragment;
	case HAKIOS_METALLIB_KERNEL:
		return MTLFunctionTypeKernel;
	case HAKIOS_METALLIB_INTERSECTION:
		return MTLFunctionTypeIntersection;
	default:
		return MTLFunctionTypeVisible;
	}
}

static id
functionNoAttributes(__unused id self, __unused SEL _cmd)
{
	return [NSArray array];
}

static id
functionNoConstants(__unused id self, __unused SEL _cmd)
{
	return [NSDictionary dictionary];
}

/* not Metal's: the function's AIR module, for the shader compiler (docs/air.md) */
static id
functionBitcode(id self, __unused SEL _cmd)
{
	struct function *f = functionOf(self);
	struct library *l;
	const uint8_t *bitcode;
	uint64_t length;

	if (f == NULL || (l = libraryOf(f->library)) == NULL ||
	    hakios_metallib_bitcode([l->data bytes], [l->data length], &f->f, &bitcode, &length) != 0) {
		return nil;
	}
	return [NSData dataWithBytesNoCopy:(void *)bitcode length:(NSUInteger)length freeWhenDone:NO];
}

/* ---- libraries ---- */

static void
libraryFree(void *state)
{
	struct library *l = state;

	[l->data release];
	[l->names release];
	[l->label release];
	free(l->functions);
	free(l);
}

static void
libraryDealloc(id self, SEL _cmd)
{
	deallocWith(self, _cmd, gLibraryClass, libraryFree);
}

static struct library *
libraryOf(id self)
{
	void **slot = stateOf(self);

	return slot != NULL ? *slot : NULL;
}

static id
libraryFunctionNames(id self, __unused SEL _cmd)
{
	struct library *l = libraryOf(self);

	/* asked or not is the question: a library the window server loads and then
	 * never takes a function from is a library it decided not to use. */
	say([NSString stringWithFormat:@"functionNames asked: %lu names",
	     (unsigned long)(l != NULL && l->names != nil ? [l->names count] : 0)]);
	return l != NULL ? l->names : nil;
}

static id
libraryNewFunction(id self, __unused SEL _cmd, id name)
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	struct library *l = libraryOf(self);
	const char *wanted = [name UTF8String];
	size_t length = wanted != NULL ? strlen(wanted) : 0;

	if (l == NULL || wanted == NULL) {
		return nil;
	}
	say([NSString stringWithFormat:@"newFunctionWithName:%s (the library has %u functions)", wanted, l->info.count]);
	for (uint32_t i = 0; i < l->info.count; i++) {
		struct hakios_metallib_function *f = &l->functions[i];

		if (f->name_length == length && memcmp(f->name, wanted, length) == 0) {
			struct function *state = calloc(1, sizeof(*state));
			id function = gFunctionClass != Nil ? plain(plain((id)gFunctionClass, sel_registerName("alloc")), sel_registerName("init")) : nil;
			void **slot = function != nil ? stateOf(function) : NULL;

			if (state == NULL || slot == NULL) {
				free(state);
				[function release];
				say([NSString stringWithFormat:@"newFunctionWithName:%@: the function class could not make one: nil", name]);
				return nil;
			}
			state->library = [self retain];
			state->f = *f;
			state->name = [name copy];
			*slot = state;
			return function;
		}
	}
	return nil;
}

/* the same, with function constants: there is no compiler yet to specialise with them, so they are only said */
static id
libraryNewFunctionConstants(id self, SEL _cmd, id name, id constants, NSError **error)
{
	id function = libraryNewFunction(self, _cmd, name);

	say([NSString stringWithFormat:@"newFunctionWithName:%@ constantValues: the constants are not applied (no compiler yet)", name]);
	(void)constants;
	if (function == nil && error != NULL) {
		*error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound
		    userInfo:@{ NSLocalizedDescriptionKey: [NSString stringWithFormat:@"no function %@ in the library", name] }];
	}
	return function;
}

static unsigned long
libraryType(__unused id self, __unused SEL _cmd)
{
	return MTLLibraryTypeExecutable;
}

static id
libraryError(MTLLibraryError code, NSString *text, NSError **error)
{
	say(text);
	if (error != NULL) {
		*error = [NSError errorWithDomain:MTLLibraryErrorDomain code:code userInfo:@{ NSLocalizedDescriptionKey: text }];
	}
	return nil;
}

/* a library of the bytes of a .metallib (DATA retained by the library); WHERE names them in the log */
static id
libraryMake(NSData *data, NSString *where, NSError **error)
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	struct library *l;
	const char *why = NULL;
	id library;
	void **slot;
	unsigned kinds[8] = { 0 };

	if (gLibraryClass == Nil) {
		return libraryError(MTLLibraryErrorInternal, @"a library: this system has no class for one", error);
	}
	/* a universal file (AIR64 beside code for Apple's GPUs): its AIR64 slice is the library, as Metal itself takes it */
	const uint8_t *thin;
	size_t thin_size;
	if (hakios_metallib_thin([data bytes], [data length], &thin, &thin_size, &why) != 0) {
		return libraryError(MTLLibraryErrorInternal, [NSString stringWithFormat:@"a library from %@: %s", where, why], error);
	}
	if (thin != [data bytes]) {
		data = [data subdataWithRange:NSMakeRange((NSUInteger)(thin - (const uint8_t *)[data bytes]), thin_size)];
		say([NSString stringWithFormat:@"a library from %@: a universal file, its AIR64 slice taken (%zu bytes)", where, thin_size]);
	}
	l = calloc(1, sizeof(*l));
	if (l == NULL) {
		return libraryError(MTLLibraryErrorInternal, @"a library: no memory", error);
	}
	if (hakios_metallib_parse([data bytes], [data length], &l->info, NULL, 0, &why) != 0 ||
	    (l->functions = calloc(l->info.count ? l->info.count : 1, sizeof(*l->functions))) == NULL ||
	    hakios_metallib_parse([data bytes], [data length], &l->info, l->functions, l->info.count, &why) != 0) {
		free(l->functions);
		free(l);
		return libraryError(MTLLibraryErrorInternal, [NSString stringWithFormat:@"a library from %@: %s", where,
		    why ? why : "no memory"], error);
	}
	NSMutableArray *names = [NSMutableArray arrayWithCapacity:l->info.count];
	for (uint32_t i = 0; i < l->info.count; i++) {
		NSString *name = [[NSString alloc] initWithBytes:l->functions[i].name length:l->functions[i].name_length encoding:NSUTF8StringEncoding];

		if (name != nil) {
			[names addObject:name];
			[name release];
		}
		kinds[l->functions[i].type < 7 ? l->functions[i].type : 7]++;
	}
	library = plain(plain((id)gLibraryClass, sel_registerName("alloc")), sel_registerName("init"));
	slot = library != nil ? stateOf(library) : NULL;
	if (slot == NULL) {
		free(l->functions);
		free(l);
		[library release];
		return libraryError(MTLLibraryErrorInternal, @"a library: the class could not make one (its base's -init gave nil)", error);
	}
	l->data = [data retain];
	l->names = [names copy];
	*slot = l;
	say([NSString stringWithFormat:@"a library from %@: %u functions (%u vertex, %u fragment, %u kernel, %u other), container %u.%u",
	    where, l->info.count, kinds[0], kinds[1], kinds[2], l->info.count - kinds[0] - kinds[1] - kinds[2],
	    l->info.version[0], l->info.version[1]]);
	return library;
}

static id
deviceNewLibraryURL(__unused id self, __unused SEL _cmd, NSURL *url, NSError **error)
{
	NSData *data = url != nil ? [NSData dataWithContentsOfURL:url options:NSDataReadingMappedIfSafe error:NULL] : nil;

	if (data == nil) {
		return libraryError(MTLLibraryErrorFileNotFound, [NSString stringWithFormat:@"a library from %@: no such file", url], error);
	}
	return libraryMake(data, [url path], error);
}

static id
deviceNewLibraryFile(id self, SEL _cmd, NSString *path, NSError **error)
{
	return deviceNewLibraryURL(self, _cmd, path != nil ? [NSURL fileURLWithPath:path] : nil, error);
}

static id
deviceNewLibraryData(__unused id self, __unused SEL _cmd, dispatch_data_t data, NSError **error)
{
	const void *bytes = NULL;
	size_t size = 0;
	dispatch_data_t map;
	NSData *copy;

	if (data == nil) {
		return libraryError(MTLLibraryErrorFileNotFound, @"a library from data: no data", error);
	}
	map = dispatch_data_create_map(data, &bytes, &size);
	copy = [NSData dataWithBytes:bytes length:size];        /* the caller may let go of its data; the library keeps its own */
	dispatch_release(map);
	return libraryMake(copy, @"data", error);
}

/* a bundle's default.metallib: the main bundle's for -newDefaultLibrary */
static id
deviceNewDefaultLibraryBundle(id self, SEL _cmd, NSBundle *bundle, NSError **error)
{
	NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];

	if (url == nil) {
		return libraryError(MTLLibraryErrorFileNotFound, [NSString stringWithFormat:@"the default library of %@: no default.metallib",
		    [bundle bundlePath]], error);
	}
	return deviceNewLibraryURL(self, _cmd, url, error);
}

static id
deviceNewDefaultLibrary(id self, SEL _cmd)
{
	return deviceNewDefaultLibraryBundle(self, _cmd, [NSBundle mainBundle], NULL);
}

static BOOL
deviceUnifiedMemory(__unused id self, __unused SEL _cmd)
{
	return YES;                             /* the Adreno has no memory of its own */
}

/*
 * What CoreImage's CIMetalDeviceGetLimits reads of a device and _MTLDevice does not answer (Apple's own GPU devices do): without
 * them every CIContext creation throws, and a process drawing symbols through CoreImage (iconservicesagent) ends. UniXNU's
 * AdrenoMetal found this on iPadOS 17; the answers are the same here: no memory of its own, the system's shared.
 */
static uint64_t
deviceNoDedicatedMemory(__unused id self, __unused SEL _cmd)
{
	return 0;
}

static uint64_t
deviceSharedMemory(__unused id self, __unused SEL _cmd)
{
	return [[NSProcessInfo processInfo] physicalMemory];
}

static BOOL
deviceNo(__unused id self, __unused SEL _cmd)
{
	return NO;
}

/*
 * -supportsFamily:, kept because it was measured to be a gate.
 *
 * Measured 2026-12-14 (auto_cap1 vs auto_cap2): the window server asks exactly
 * one family, 1001 (MTLGPUFamilyApple1), and with "no" for an answer
 * CoreAnimation goes back to OpenGL ES -- every attempt to hand it a Metal
 * device ended with the desktop still on GL until this said yes. 1001 is the
 * family whose whole meaning is "can do Metal at all".
 *
 * This is the one feature query NOT left to _MTLDevice: Apple's table is a
 * table of Apple's GPUs, and an Adreno is not in it, so its own answer for 1001
 * would be no. Everything else in the family list stays the old answer until a
 * log shows one being asked for.
 */
static BOOL
deviceSupportsFamily(__unused id self, __unused SEL _cmd, uint64_t family)
{
	BOOL yes = family == 1001;

	say([NSString stringWithFormat:@"supportsFamily:%llu -> %@", (unsigned long long)family,
	     yes ? @"YES" : @"NO"]);
	return yes;
}




/*
 * The public protocol and Metal's private one of the same name (MTLBufferSPI ...), where this system has it: not every protocol
 * whose name begins the same, as for the stub objects, because MTLFunction begins a dozen others (MTLFunctionStitchingNode ...)
 * that a function is not.
 */
static void
declareProtocols(Class cls, const char *const *names)
{
	char spi[96];

	for (; *names != NULL; names++) {
		for (int private = 0; private < 2; private++) {
			Protocol *protocol;

			snprintf(spi, sizeof(spi), "%s%s", *names, private ? "SPI" : "");
			if ((protocol = objc_getProtocol(spi)) == NULL) {
				continue;
			}
			class_addProtocol(cls, protocol);
			if (gProtocolCount < sizeof(gProtocols) / sizeof(gProtocols[0])) {
				gProtocols[gProtocolCount++] = protocol;
			}
		}
	}
}

/* a class of ours with the _hakios slot, on Metal's private BASE where there is one */
static Class
objectClass(const char *name, const char *base, const char *const *protocols, IMP dealloc)
{
	Class super = objc_getClass(base);
	Class cls = objc_allocateClassPair(super != Nil ? super : objc_getClass("NSObject"), name, 0);

	if (cls == Nil) {
		say([NSString stringWithFormat:@"could not make the class %s", name]);
		return Nil;
	}
	class_addIvar(cls, "_hakios", sizeof(void *), sizeof(void *) == 8 ? 3 : 2, "^v");
	declareProtocols(cls, protocols);
	class_addMethod(cls, sel_registerName("dealloc"), dealloc, "v@:");
	class_addMethod(cls, sel_registerName("device"), (IMP)objectDevice, "@@:");
	class_addMethod(cls, sel_registerName("label"), (IMP)labelGet, "@@:");
	class_addMethod(cls, sel_registerName("setLabel:"), (IMP)labelSet, "v@:@");
	class_addMethod(cls, sel_registerName("methodSignatureForSelector:"), (IMP)deviceSignature, "@@::");
	class_addMethod(cls, sel_registerName("forwardInvocation:"), (IMP)deviceForward, "v@:@");
	say([NSString stringWithFormat:@"%s is registered (a subclass of %s)", name, super != Nil ? base : "NSObject: this system has no such class"]);
	return cls;
}

static void
registerObjectClasses(Class device)
{
	static const char *const buffer[] = { "MTLBuffer", "MTLResource", NULL }, *const function[] = { "MTLFunction", NULL },
	    *const library[] = { "MTLLibrary", NULL };

	if ((gBufferClass = objectClass("HakiosMetalBuffer", "_MTLResource", buffer, (IMP)bufferDealloc)) != Nil) {
		class_addMethod(gBufferClass, sel_registerName("contents"), (IMP)bufferContents, "^v@:");
		class_addMethod(gBufferClass, sel_registerName("length"), (IMP)bufferLength, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("resourceOptions"), (IMP)bufferOptions, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("storageMode"), (IMP)bufferStorageMode, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("cpuCacheMode"), (IMP)bufferCacheMode, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("hazardTrackingMode"), (IMP)bufferHazardMode, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("allocatedSize"), (IMP)bufferAllocatedSize, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("didModifyRange:"), (IMP)bufferDidModify, "v@:{_NSRange=QQ}");
		class_addMethod(gBufferClass, sel_registerName("gpuAddress"), (IMP)bufferGPUAddress, "Q@:");
		class_addMethod(gBufferClass, sel_registerName("setPurgeableState:"), (IMP)bufferPurgeable, "Q@:Q");
		objc_registerClassPair(gBufferClass);
		class_addMethod(device, sel_registerName("newBufferWithLength:options:"), (IMP)deviceNewBuffer, "@@:QQ");
		class_addMethod(device, sel_registerName("newBufferWithBytes:length:options:"), (IMP)deviceNewBufferBytes, "@@:r^vQQ");
		class_addMethod(device, sel_registerName("newBufferWithBytesNoCopy:length:options:deallocator:"), (IMP)deviceNewBufferNoCopy,
		    "@@:^vQQ@?");
	}
	if ((gFunctionClass = objectClass("HakiosMetalFunction", "_MTLFunction", function, (IMP)functionDealloc)) != Nil) {
		class_addMethod(gFunctionClass, sel_registerName("name"), (IMP)functionName, "@@:");
		class_addMethod(gFunctionClass, sel_registerName("functionType"), (IMP)functionType, "Q@:");
		class_addMethod(gFunctionClass, sel_registerName("vertexAttributes"), (IMP)functionNoAttributes, "@@:");
		class_addMethod(gFunctionClass, sel_registerName("stageInputAttributes"), (IMP)functionNoAttributes, "@@:");
		class_addMethod(gFunctionClass, sel_registerName("functionConstantsDictionary"), (IMP)functionNoConstants, "@@:");
		class_addMethod(gFunctionClass, sel_registerName("hakiosBitcode"), (IMP)functionBitcode, "@@:");
		objc_registerClassPair(gFunctionClass);
	}
	if ((gLibraryClass = objectClass("HakiosMetalLibrary", "_MTLLibrary", library, (IMP)libraryDealloc)) != Nil) {
		class_addMethod(gLibraryClass, sel_registerName("functionNames"), (IMP)libraryFunctionNames, "@@:");
		class_addMethod(gLibraryClass, sel_registerName("newFunctionWithName:"), (IMP)libraryNewFunction, "@@:@");
		class_addMethod(gLibraryClass, sel_registerName("newFunctionWithName:constantValues:error:"), (IMP)libraryNewFunctionConstants,
		    "@@:@@^@");
		class_addMethod(gLibraryClass, sel_registerName("type"), (IMP)libraryType, "Q@:");
		/*
		 * -device, which every MTLLibrary answers and this one did not.
		 *
		 * Measured on 2026-12-14: the window server loaded the QuartzCore library
		 * fifty-one times in a run and then asked it for nothing at all -- not
		 * functionNames, not a function. A library that answers no device is one
		 * the caller cannot tell it may use, and the metal renderer was abandoned
		 * silently at that point. Nothing crashed; the screen simply stayed on
		 * OpenGL's.
		 */
		class_addMethod(gLibraryClass, sel_registerName("device"), (IMP)objectDevice, "@@:");
		objc_registerClassPair(gLibraryClass);
		/* textures: real objects with GPU memory behind them (or, without a
		 * GPU, ones that answer their dimensions and have none). A texture
		 * over an IOSurface is how a drawable is made.
		 */
		{
			static const char *const tex[] = { "MTLTexture", "MTLResource", NULL };

			if ((gTextureClass = objectClass("HakiosMetalTexture", "_MTLTexture", tex,
			                                 (IMP)textureDealloc)) != Nil) {
				class_addMethod(gTextureClass, sel_registerName("width"), (IMP)textureWidth, "Q@:");
				class_addMethod(gTextureClass, sel_registerName("height"), (IMP)textureHeight, "Q@:");
				class_addMethod(gTextureClass, sel_registerName("depth"), (IMP)textureDepth, "Q@:");
				class_addMethod(gTextureClass, sel_registerName("pixelFormat"), (IMP)texturePixelFormat, "Q@:");
				class_addMethod(gTextureClass, sel_registerName("textureType"), (IMP)textureTextureType, "Q@:");
				class_addMethod(gTextureClass, sel_registerName("usage"), (IMP)textureUsage, "Q@:");
				class_addMethod(gTextureClass, sel_registerName("mipmapLevelCount"),
				                (IMP)textureMipmapLevelCount, "Q@:");
				class_addMethod(gTextureClass, sel_registerName("sampleCount"), (IMP)textureSampleCount, "Q@:");
				class_addMethod(gTextureClass,
				                sel_registerName("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"),
				                (IMP)textureReplaceRegion, "v@:{_MTLRegion={_MTLOrigin=QQQ}{_MTLSize=QQQ}}Qr^vQ");
				objc_registerClassPair(gTextureClass);
			}
		}
		class_addMethod(device, sel_registerName("newTextureWithDescriptor:"), (IMP)deviceNewTexture, "@@:@");
		class_addMethod(device, sel_registerName("newTextureWithDescriptor:iosurface:plane:"),
		                (IMP)deviceNewTextureIOSurface, "@@:@#Q");
		/* render pipeline states: the two stages compiled and linked for one
		 * colour format (hakios_metal_program_new_bitcode). */
		{
			static const char *const rp[] = { "MTLRenderPipelineState", "MTLResource", NULL };

			if ((gRenderPipelineClass = objectClass("HakiosMetalRenderPipelineState",
			                                        "_MTLRenderPipelineState", rp,
			                                        (IMP)pipelineDealloc)) != Nil)
				objc_registerClassPair(gRenderPipelineClass);
		}
		class_addMethod(device, sel_registerName("newRenderPipelineStateWithDescriptor:error:"),
		                (IMP)deviceNewRenderPipelineState, "@@:@^@");
		/* samplers: the filtering and addressing a texture is read through. */
		{
			static const char *const sp[] = { "MTLSamplerState", "MTLResource", NULL };

			if ((gSamplerClass = objectClass("HakiosMetalSamplerState", "_MTLSamplerState", sp,
			                                 (IMP)samplerDealloc)) != Nil)
				objc_registerClassPair(gSamplerClass);
		}
		class_addMethod(device, sel_registerName("newSamplerStateWithDescriptor:"),
		                (IMP)deviceNewSamplerState, "@@:@");
		class_addMethod(device, sel_registerName("newLibraryWithURL:error:"), (IMP)deviceNewLibraryURL, "@@:@^@");
		class_addMethod(device, sel_registerName("newLibraryWithFile:error:"), (IMP)deviceNewLibraryFile, "@@:@^@");
		class_addMethod(device, sel_registerName("newLibraryWithData:error:"), (IMP)deviceNewLibraryData, "@@:@^@");
		class_addMethod(device, sel_registerName("newDefaultLibrary"), (IMP)deviceNewDefaultLibrary, "@@:");
		class_addMethod(device, sel_registerName("newDefaultLibraryWithBundle:error:"), (IMP)deviceNewDefaultLibraryBundle, "@@:@^@");
	}
	class_addMethod(device, sel_registerName("hasUnifiedMemory"), (IMP)deviceUnifiedMemory, "B@:");
	class_addMethod(device, sel_registerName("dedicatedMemorySize"), (IMP)deviceNoDedicatedMemory, "Q@:");
	class_addMethod(device, sel_registerName("sharedMemorySize"), (IMP)deviceSharedMemory, "Q@:");
	class_addMethod(device, sel_registerName("isLowPower"), (IMP)deviceNo, "B@:");
	class_addMethod(device, sel_registerName("isRemovable"), (IMP)deviceNo, "B@:");
	class_addMethod(device, sel_registerName("isHeadless"), (IMP)deviceNo, "B@:");
}

/* Declares `protocol` and every private protocol whose name begins with it on `cls`, and keeps them for the stub's signatures. */
static void
declareProtocolFamily(Class cls, const char * protocolName)
{
	unsigned int count = 0;
	Protocol * __unsafe_unretained * all = objc_copyProtocolList(&count);

	for (unsigned int i = 0; i < count; i++) {
		if (strncmp(protocol_getName(all[i]), protocolName, strlen(protocolName)) == 0) {
			class_addProtocol(cls, all[i]);
			if (gProtocolCount < sizeof(gProtocols) / sizeof(gProtocols[0])) {
				gProtocols[gProtocolCount++] = all[i];
			}
		}
	}
	free(all);
}

static void
registerStubClasses(Class device)
{
	for (unsigned i = 0; i < STUB_COUNT; i++) {
		Class base = objc_getClass(gStubSpecs[i].base);
		Class cls = objc_allocateClassPair(base != Nil ? base : objc_getClass("NSObject"), gStubSpecs[i].cls, 0);

		if (cls == Nil) {
			say([NSString stringWithFormat:@"could not make the class %s", gStubSpecs[i].cls]);
			continue;
		}
		declareProtocolFamily(cls, gStubSpecs[i].protocol);
		class_addMethod(cls, sel_registerName("methodSignatureForSelector:"), (IMP)deviceSignature, "@@::");
		class_addMethod(cls, sel_registerName("forwardInvocation:"), (IMP)deviceForward, "v@:@");
		objc_registerClassPair(cls);
		gStubClass[i] = cls;
		class_addMethod(device, sel_registerName(gStubSpecs[i].selector), (IMP)stubFactory, "@@:@");
		say([NSString stringWithFormat:@"%s is a %s (a subclass of %s)", gStubSpecs[i].selector, gStubSpecs[i].cls,
		    base != Nil ? gStubSpecs[i].base : "NSObject: this system has no such class"]);
	}
}

#ifdef HAKIOS_METAL_GPU
/* ---- command buffers and blits, on the GPU (hakios-metal) ---- */

static void *
slotState(id self)
{
	void **slot = stateOf(self);

	return slot != NULL ? *slot : NULL;
}

static void
queueDealloc(id self, SEL _cmd)
{
	/* (no command buffer is in flight: each holds its queue) */
	deallocWith(self, _cmd, gQueueClass, (void (*)(void *))hakios_metal_queue_free);
}

static void
commandBufferFree(void *state)
{
	struct commandbuffer *c = state;

	hakios_metal_cb_free(c->cb);
	[c->handlers release];
	[c->scheduled release];
	[c->queue release];
	[c->label release];
	free(c);
}

static void
commandBufferDealloc(id self, SEL _cmd)
{
	deallocWith(self, _cmd, gCommandBufferClass, commandBufferFree);
}

static id
queueCommandBuffer(id self, __unused SEL _cmd)
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	hakios_metal_queue *q = slotState(self);
	struct commandbuffer *c;
	void **slot;
	id cb;

	if (q == NULL || gCommandBufferClass == Nil) {
		say(@"commandBuffer: the queue has no GPU queue: nil");
		return nil;
	}
	if ((cb = plain(plain((id)gCommandBufferClass, sel_registerName("alloc")), sel_registerName("init"))) == nil) {
		return nil;
	}
	c = calloc(1, sizeof(*c));
	slot = stateOf(cb);
	if (c == NULL || slot == NULL || (c->cb = hakios_metal_cb_new(q)) == NULL) {
		free(c);
		[cb release];
		return nil;
	}
	c->queue = [self retain];
	c->handlers = [[NSMutableArray alloc] init];
	c->scheduled = [[NSMutableArray alloc] init];
	*slot = c;
	return [cb autorelease];
}

/* on the queue's thread, once the GPU is done with it (or it ended in error): its handlers, then the reference commit took */
static void
commandBufferDone(__unused hakios_metal_cb *cb, void *context)
{
	id self = (id)context;
	struct commandbuffer *c = slotState(self);

	@autoreleasepool {
		for (void (^handler)(id) in c->handlers) {
			handler(self);
		}
	}
	[self release];
}

static void
commandBufferCommit(id self, __unused SEL _cmd)
{
	struct commandbuffer *c = slotState(self);

	if (c == NULL || c->committed) {
		return;
	}
	c->committed = YES;
	for (void (^handler)(id) in c->scheduled) {
		handler(self);
	}
	hakios_metal_cb_commit(c->cb, commandBufferDone, [self retain]);
}

static void
commandBufferEnqueue(__unused id self, __unused SEL _cmd)
{
}

static void
commandBufferWait(id self, __unused SEL _cmd)
{
	struct commandbuffer *c = slotState(self);

	if (c != NULL && c->committed) {
		hakios_metal_cb_wait(c->cb);    /* (its completed handlers have run when this returns) */
	}
}

static void
commandBufferWaitScheduled(__unused id self, __unused SEL _cmd)
{
}

static void
commandBufferAddHandler(id self, __unused SEL _cmd, void (^handler)(id))
{
	struct commandbuffer *c = slotState(self);

	if (c != NULL && !c->committed && handler != nil) {
		[c->handlers addObject:[[handler copy] autorelease]];
	}
}

static void
commandBufferAddScheduled(id self, __unused SEL _cmd, void (^handler)(id))
{
	struct commandbuffer *c = slotState(self);

	if (c != NULL && !c->committed && handler != nil) {
		[c->scheduled addObject:[[handler copy] autorelease]];
	}
}

static unsigned long
commandBufferStatus(id self, __unused SEL _cmd)
{
	struct commandbuffer *c = slotState(self);

	return c == NULL || !c->committed ? MTLCommandBufferStatusNotEnqueued : (unsigned long)hakios_metal_cb_status(c->cb);
}

static id
commandBufferError(id self, __unused SEL _cmd)
{
	struct commandbuffer *c = slotState(self);

	if (c == NULL || !c->committed || hakios_metal_cb_status(c->cb) != HAKIOS_METAL_ERROR) {
		return nil;
	}
	return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
	    userInfo:@{ NSLocalizedDescriptionKey: [NSString stringWithUTF8String:hakios_metal_cb_error(c->cb)] }];
}

static id
commandBufferQueue(id self, __unused SEL _cmd)
{
	struct commandbuffer *c = slotState(self);

	return c != NULL ? c->queue : nil;
}

static double
commandBufferNoTime(__unused id self, __unused SEL _cmd)
{
	return 0;
}

static void
blitEncoderFree(void *state)
{
	struct blitencoder *e = state;

	[e->commandBuffer release];
	[e->label release];
	free(e);
}

static void
blitEncoderDealloc(id self, SEL _cmd)
{
	deallocWith(self, _cmd, gBlitEncoderClass, blitEncoderFree);
}

/* -- render pipeline states ---------------------------------------------- */

static struct renderpipelinestate *
pipelineOf(id self)
{
	void **slot = stateOf(self);

	return slot != NULL ? *slot : NULL;
}

static void
pipelineFree(void *state)
{
	struct renderpipelinestate *p = state;

	if (p == NULL)
		return;
#ifdef HAKIOS_METAL_GPU
	if (p->gpu != NULL)
		hakios_metal_program_free(p->gpu);
#endif
	free(p->why);
	[p->label release];
	free(p);
}

static void
pipelineDealloc(id self, SEL _cmd)
{
	deallocWith(self, _cmd, gRenderPipelineClass, pipelineFree);
}

/* the module a function's library carries, as the bitcode hakios-metal reads */
static const void *
stageBitcode(id fn, size_t *size)
{
	struct function *f = functionOf(fn);
	struct library *lib;
	const uint8_t *bitcode;
	uint64_t length;

	if (f == NULL || (lib = libraryOf(f->library)) == NULL || lib->data == nil)
		return NULL;
	if (hakios_metallib_bitcode([lib->data bytes], [lib->data length], &f->f, &bitcode, &length) != 0)
		return NULL;
	*size = (size_t)length;
	return bitcode;
}

/* -newRenderPipelineStateWithDescriptor:error: the two stages compiled and
 * linked for the descriptor's colour format.
 *
 * Both stages are ordinary MTLFunctions of an MTLibrary this plug-in made over
 * a .metallib, so their bitcode is in the library's bytes. What comes back is
 * one program: the pair of stage programs and the registers that link them.
 */
static id
deviceNewRenderPipelineState(id self, __unused SEL _cmd, id descriptor, NSError **error)
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id (*oget)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	Class cls = gRenderPipelineClass;
	id state = nil;
	struct renderpipelinestate *p;
	void **slot;
	id vs_fn = nil, fs_fn = nil;
	const void *vs_bc = NULL, *fs_bc = NULL;
	size_t vs_size = 0, fs_size = 0;
	unsigned fmt = 0;
	const char *why = NULL;

	if (cls == Nil || descriptor == nil)
		return nil;

	vs_fn = oget(descriptor, sel_registerName("vertexFunction"));
	fs_fn = oget(descriptor, sel_registerName("fragmentFunction"));
	/* The colour format of attachment 0: -colorAttachments is an array of
	 * MTLRenderPipelineColorAttachmentDescriptor, each with -pixelFormat. An
	 * attachment nothing set answers 0, and then the format is the
	 * compositor's own -- BGRA8Unorm (80), which is what every surface
	 * CoreAnimation hands the window server is.
	 */
	{
		id attachments = oget(descriptor, sel_registerName("colorAttachments"));
		if (attachments != nil) {
			id att = ((id (*)(id, SEL, unsigned long))objc_msgSend)(
			    attachments, sel_registerName("objectAtIndexedSubscript:"), 0);
			if (att != nil)
				fmt = (unsigned)oget(att, sel_registerName("pixelFormat"));
		}
	}
	if (fmt == 0)
		fmt = 80;               /* MTLPixelFormatBGRA8Unorm */

	vs_bc = stageBitcode(vs_fn, &vs_size);
	fs_bc = stageBitcode(fs_fn, &fs_size);

	state = plain(plain((id)cls, sel_registerName("alloc")), sel_registerName("init"));
	if (state == nil)
		return nil;
	p = calloc(1, sizeof(*p));
	slot = stateOf(state);
	if (p == NULL || slot == NULL) {
		free(p);
		[state release];
		return nil;
	}

	if (vs_bc == NULL) {
		why = "the vertex function has no bitcode in its library";
	} else {
#ifdef HAKIOS_METAL_GPU
		if (gGPU != NULL)
			p->gpu = hakios_metal_program_new_bitcode(vs_bc, vs_size, fs_bc, fs_size, fmt);
#endif
		if (p->gpu == NULL)
			why = hakios_metal_error();
	}
	if (p->gpu == NULL) {
		p->why = why != NULL ? strdup(why) : NULL;
		say([NSString stringWithFormat:@"newRenderPipelineState: no program (%@): a draw will be refused",
		     p->why != NULL ? @(p->why) : @"no reason given"]);
	}
	*slot = p;
	(void)error;
	(void)self;
	return [state autorelease];
}



static struct texture *
textureOf(id self)
{
	void **slot = stateOf(self);

	return slot != NULL ? *slot : NULL;
}

static void
textureFree(void *state)
{
	struct texture *t = state;

	if (t == NULL)
		return;
#ifdef HAKIOS_METAL_GPU
	if (t->gpu != NULL)
		hakios_metal_texture_free(t->gpu);
#endif
	[t->label release];
	free(t);
}

static void
textureDealloc(id self, SEL _cmd)
{
	deallocWith(self, _cmd, gTextureClass, textureFree);
}

static unsigned long
textureWidth(id self, __unused SEL _cmd)
{
	struct texture *t = textureOf(self);

	return t != NULL ? t->width : 0;
}

static unsigned long
textureHeight(id self, __unused SEL _cmd)
{
	struct texture *t = textureOf(self);

	return t != NULL ? t->height : 0;
}

static unsigned long
textureDepth(id self, __unused SEL _cmd)
{
	struct texture *t = textureOf(self);

	return t != NULL && t->depth > 0 ? t->depth : 1;
}

static unsigned long
texturePixelFormat(id self, __unused SEL _cmd)
{
	struct texture *t = textureOf(self);

	return t != NULL ? t->pixel_format : 0;
}

static unsigned long
textureTextureType(id self, __unused SEL _cmd)
{
	struct texture *t = textureOf(self);

	return t != NULL ? t->type : 0;
}

static unsigned long
textureUsage(id self, __unused SEL _cmd)
{
	struct texture *t = textureOf(self);

	return t != NULL ? t->usage : 0;
}

static unsigned long
textureMipmapLevelCount(id self, __unused SEL _cmd)
{
	struct texture *t = textureOf(self);

	return t != NULL && t->levels > 0 ? t->levels : 1;
}

static unsigned long
textureSampleCount(id self, __unused SEL _cmd)
{
	struct texture *t = textureOf(self);

	return t != NULL && t->samples > 0 ? t->samples : 1;
}

/* -replaceRegion:mipmapLevel:withBytes:bytesPerRow: the CPU filling a texture.
 *
 * Served only for a texture that is an IOSurface's: those bytes are the
 * surface's, which the CPU can write, and a drawable is one. A texture of the
 * GPU's own memory has no CPU mapping in this port, so the write is refused by
 * name rather than silently dropped -- a texture CoreAnimation uploads into
 * and finds empty would be a much harder thing to see than a log line.
 */
static void
textureReplaceRegion(id self, __unused SEL _cmd, MTLRegion region, unsigned long level, const void *bytes,
                     unsigned long bytes_per_row)
{
	struct texture *t = textureOf(self);

	if (t == NULL)
		return;
	if (level != 0) {
		say([NSString stringWithFormat:@"replaceRegion at level %lu: only level 0 is served", level]);
		return;
	}
	if (t->surface_id == 0) {
		say(@"replaceRegion on a texture that is not an IOSurface's: this port has no "
		    @"CPU mapping of the GPU's own memory");
		return;
	}
	/* the surface's pixels, plane 0 */
	{
		IOSurfaceRef s = IOSurfaceLookup((IOSurfaceID)t->surface_id);
		uint8_t *base;
		size_t pitch, rows;

		if (s == NULL) {
			say([NSString stringWithFormat:@"replaceRegion: no IOSurface %u", t->surface_id]);
			return;
		}
		IOSurfaceLock(s, 0, NULL);
		base = IOSurfaceGetBaseAddress(s);
		pitch = IOSurfaceGetBytesPerRow(s);
		rows = region.size.height;
		for (size_t r = 0; r < rows; r++) {
			size_t dst_row = region.origin.y + r;
			if (dst_row >= IOSurfaceGetHeight(s))
				break;
			memcpy(base + dst_row * pitch + region.origin.x * 4,
			       (const uint8_t *)bytes + r * bytes_per_row,
			       MIN2(region.size.width * 4, bytes_per_row));
		}
		IOSurfaceUnlock(s, 0, NULL);
		CFRelease(s);
	}
}

/* -newTextureWithDescriptor: a texture of the GPU's own memory.
 *
 * The descriptor's fields go straight to hakios-metal, which lays the image
 * out and allocates it. Without the GPU (no boot-arg gpu=1, QEMU) there is no
 * memory to lay out, and the object is still made -- with dimensions and
 * format answering correctly -- so that a program asking about a texture it
 * just made gets an answer; a draw through it is then refused by name.
 */
static id
deviceNewTexture(id self, __unused SEL _cmd, id descriptor)
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	Class cls = gTextureClass;
	id texture;
	struct texture *t;
	void **slot;
	unsigned type, fmt, w, h, depth, levels, samples, usage;

	if (cls == Nil || descriptor == nil)
		return nil;

	type = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("textureType"));
	fmt = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("pixelFormat"));
	w = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("width"));
	h = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("height"));
	depth = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("depth"));
	levels = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("mipmapLevelCount"));
	samples = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("sampleCount"));
	usage = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("usage"));

	texture = plain(plain((id)cls, sel_registerName("alloc")), sel_registerName("init"));
	if (texture == nil)
		return nil;
	t = calloc(1, sizeof(*t));
	slot = stateOf(texture);
	if (t == NULL || slot == NULL) {
		free(t);
		[texture release];
		return nil;
	}
	t->width = w;
	t->height = h;
	t->depth = depth ? depth : 1;
	t->pixel_format = fmt;
	t->type = type;
	t->usage = usage;
	t->levels = levels;
	t->samples = samples;
#ifdef HAKIOS_METAL_GPU
	if (gGPU != NULL)
		t->gpu = hakios_metal_texture_new(gGPU, type, fmt, w, h, usage);
#endif
	if (t->gpu == NULL)
		say([NSString stringWithFormat:@"newTextureWithDescriptor: %ux%u fmt %u: a texture with no GPU memory "
		                               @"(no GPU, or hakios-metal refused it: %@)",
		     w, h, fmt, @(hakios_metal_error() ?: "no reason given")]);
	*slot = t;
	(void)self;
	return [texture autorelease];
}

/* -newTextureWithDescriptor:iosurface:plane: a texture whose rows are an
 * IOSurface's pixels -- the kernel surface buffer the display reads. This is
 * how a drawable is made: the surface CoreAnimation hands over becomes the
 * attachment a pass draws into.
 */
static id
deviceNewTextureIOSurface(id self, __unused SEL _cmd, id descriptor, IOSurfaceID surface_id, unsigned long plane)
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	Class cls = gTextureClass;
	id texture;
	struct texture *t;
	void **slot;
	unsigned type, fmt, w, h, usage;

	if (cls == Nil || descriptor == nil)
		return nil;

	type = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("textureType"));
	fmt = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("pixelFormat"));
	w = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("width"));
	h = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("height"));
	usage = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("usage"));

	texture = plain(plain((id)cls, sel_registerName("alloc")), sel_registerName("init"));
	if (texture == nil)
		return nil;
	t = calloc(1, sizeof(*t));
	slot = stateOf(texture);
	if (t == NULL || slot == NULL) {
		free(t);
		[texture release];
		return nil;
	}
	t->width = w;
	t->height = h;
	t->depth = 1;
	t->pixel_format = fmt;
	t->type = type;
	t->usage = usage;
	t->levels = 1;
	t->samples = 1;
	t->surface_id = surface_id;
#ifdef HAKIOS_METAL_GPU
	if (gGPU != NULL)
		t->gpu = hakios_metal_texture_new_iosurface(gGPU, surface_id, (unsigned)plane, fmt, w, h, usage);
#endif
	if (t->gpu == NULL)
		say([NSString stringWithFormat:@"newTextureWithDescriptor:iosurface:%u: no GPU texture over it (%@)",
		     surface_id, @(hakios_metal_error() ?: "no reason given")]);
	*slot = t;
	(void)self;
	return [texture autorelease];
}



/* -- samplers ------------------------------------------------------------ */

static struct sampler *
samplerOf(id self)
{
	void **slot = stateOf(self);

	return slot != NULL ? *slot : NULL;
}

static void
samplerFree(void *state)
{
	struct sampler *s = state;

	if (s == NULL)
		return;
#ifdef HAKIOS_METAL_GPU
	if (s->gpu != NULL)
		hakios_metal_sampler_free(s->gpu);
#endif
	free(s->why);
	[s->label release];
	free(s);
}

static void
samplerDealloc(id self, SEL _cmd)
{
	deallocWith(self, _cmd, gSamplerClass, samplerFree);
}

/* -newSamplerStateWithDescriptor: the descriptor's fields, in hakios-metal's
 * own names -- the numbers are Metal's in both (MTLSamplerMinMagFilter and
 * friends), so nothing is translated but the container.
 */
static id
deviceNewSamplerState(id self, __unused SEL _cmd, id descriptor)
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	unsigned long (*uget)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;
	float (*fget)(id, SEL) = (float (*)(id, SEL))objc_msgSend;
	BOOL (*bget)(id, SEL) = (BOOL (*)(id, SEL))objc_msgSend;
	Class cls = gSamplerClass;
	id state;
	struct sampler *s;
	void **slot;
	struct hakios_metal_sampler_desc d;

	if (cls == Nil || descriptor == nil)
		return nil;

	memset(&d, 0, sizeof(d));
	d.min_filter = (unsigned)uget(descriptor, sel_registerName("minFilter"));
	d.mag_filter = (unsigned)uget(descriptor, sel_registerName("magFilter"));
	d.mip_filter = (unsigned)uget(descriptor, sel_registerName("mipFilter"));
	d.s_address = (unsigned)uget(descriptor, sel_registerName("sAddressMode"));
	d.t_address = (unsigned)uget(descriptor, sel_registerName("tAddressMode"));
	d.r_address = (unsigned)uget(descriptor, sel_registerName("rAddressMode"));
	d.normalized_coordinates = bget(descriptor, sel_registerName("normalizedCoordinates")) ? 1 : 0;
	d.lod_min_clamp = fget(descriptor, sel_registerName("lodMinClamp"));
	d.lod_max_clamp = fget(descriptor, sel_registerName("lodMaxClamp"));
	d.max_anisotropy = (unsigned)uget(descriptor, sel_registerName("maxAnisotropy"));
	d.compare_function = (unsigned)uget(descriptor, sel_registerName("compareFunction"));
	d.border_color = (unsigned)uget(descriptor, sel_registerName("borderColor"));

	state = plain(plain((id)cls, sel_registerName("alloc")), sel_registerName("init"));
	if (state == nil)
		return nil;
	s = calloc(1, sizeof(*s));
	slot = stateOf(state);
	if (s == NULL || slot == NULL) {
		free(s);
		[state release];
		return nil;
	}
#ifdef HAKIOS_METAL_GPU
	if (gGPU != NULL)
		s->gpu = hakios_metal_sampler_new(gGPU, &d);
#endif
	if (s->gpu == NULL) {
		const char *why = hakios_metal_error();
		s->why = why != NULL ? strdup(why) : NULL;
		say([NSString stringWithFormat:@"newSamplerStateWithDescriptor: no sampler (%@)",
		     s->why != NULL ? @(s->why) : @"no reason given"]);
	}
	*slot = s;
	(void)self;
	return [state autorelease];
}

/* -- the render command encoder ----------------------------------------- */

static struct renderencoder *
renderEncoderOf(id self)
{
	void **slot = stateOf(self);

	return slot != NULL ? *slot : NULL;
}

static void
renderEncoderFree(void *state)
{
	struct renderencoder *e = state;

	if (e == NULL)
		return;
	[e->commandBuffer release];
	[e->pipeline release];
	[e->label release];
	free(e);
}

static void
renderEncoderDealloc(id self, SEL _cmd)
{
	deallocWith(self, _cmd, gRenderEncoderClass, renderEncoderFree);
}

/* -setRenderPipelineState: the pipeline a draw runs. hakios-metal's program
 * is the compiled pair of stages; the Metal-side object holds it. */
static void
renderEncoderSetPipeline(id self, __unused SEL _cmd, id pipeline)
{
	struct renderencoder *e = renderEncoderOf(self);
	struct renderpipelinestate *p;

	if (e == NULL || e->ended)
		return;
	[e->pipeline release];
	e->pipeline = [pipeline retain];
	p = pipelineOf(pipeline);
	e->program = (p != NULL) ? p->gpu : NULL;
	if (e->program == NULL && p != NULL)
		say([NSString stringWithFormat:@"setRenderPipelineState: the pipeline has no program (%@)",
		     p->why != NULL ? @(p->why) : @"no reason given"]);
}

/* -setViewport: the rectangle the draw covers. Metal's MTLViewport is
 * (originX, originY, width, height, znear, zfar), all doubles. */
static void
renderEncoderSetViewport(id self, __unused SEL _cmd, MTLViewport vp)
{
	struct renderencoder *e = renderEncoderOf(self);

	if (e == NULL || e->ended)
		return;
	e->have_viewport = YES;
	e->viewport.x = vp.originX;
	e->viewport.y = vp.originY;
	e->viewport.width = vp.width;
	e->viewport.height = vp.height;
	e->viewport.znear = vp.znear;
	e->viewport.zfar = vp.zfar;
}

static void
renderEncoderSetScissor(id self, __unused SEL _cmd, MTLScissorRect r)
{
	struct renderencoder *e = renderEncoderOf(self);

	if (e == NULL || e->ended)
		return;
	e->have_scissor = YES;
	e->scissor.x = (unsigned)r.x;
	e->scissor.y = (unsigned)r.y;
	e->scissor.width = (unsigned)r.width;
	e->scissor.height = (unsigned)r.height;
}

/* -setVertexBuffer:offset:atIndex: and the fragment twin. An index past the
 * table is Metal's own error, and is logged rather than written past the end. */
static void
renderEncoderSetBuffer(id self, __unused SEL _cmd, id buffer, unsigned long offset, unsigned long index,
                       BOOL fragment)
{
	struct renderencoder *e = renderEncoderOf(self);
	struct buffer *b;
	hakios_metal_buffer **table;
	uint64_t *offsets;

	if (e == NULL || e->ended)
		return;
	if (index >= 16) {
		say([NSString stringWithFormat:@"setBuffer at index %lu: the table holds 16", index]);
		return;
	}
	b = bufferOf(buffer);
	table = fragment ? e->fs_buffers : e->vs_buffers;
	offsets = fragment ? e->fs_offsets : e->vs_offsets;
	table[index] = (b != NULL) ? b->gpu : NULL;
	offsets[index] = offset;
	if (fragment) {
		e->fs_count = MAX2(e->fs_count, (unsigned)index + 1);
	} else {
		e->vs_count = MAX2(e->vs_count, (unsigned)index + 1);
	}
}

static void
renderEncoderSetVertexBuffer(id self, SEL _cmd, id buffer, unsigned long offset, unsigned long index)
{
	renderEncoderSetBuffer(self, _cmd, buffer, offset, index, NO);
}

static void
renderEncoderSetFragmentBuffer(id self, SEL _cmd, id buffer, unsigned long offset, unsigned long index)
{
	renderEncoderSetBuffer(self, _cmd, buffer, offset, index, YES);
}

static void
renderEncoderSetFragmentTexture(id self, __unused SEL _cmd, id texture, unsigned long index)
{
	struct renderencoder *e = renderEncoderOf(self);
	struct texture *t;

	if (e == NULL || e->ended)
		return;
	if (index >= 16) {
		say([NSString stringWithFormat:@"setFragmentTexture at index %lu: the table holds 16", index]);
		return;
	}
	t = textureOf(texture);
	e->fs_textures[index] = (t != NULL) ? t->gpu : NULL;
	e->fs_texture_count = MAX2(e->fs_texture_count, (unsigned)index + 1);
}

static void
renderEncoderSetFragmentSampler(id self, __unused SEL _cmd, id sampler, unsigned long index)
{
	struct renderencoder *e = renderEncoderOf(self);
	struct sampler *s;

	if (e == NULL || e->ended)
		return;
	if (index >= 16) {
		say([NSString stringWithFormat:@"setFragmentSamplerState at index %lu: the table holds 16", index]);
		return;
	}
	s = samplerOf(sampler);
	e->fs_samplers[index] = (s != NULL) ? s->gpu : NULL;
	e->fs_sampler_count = MAX2(e->fs_sampler_count, (unsigned)index + 1);
}

/* One draw, which is one complete pass in hakios-metal.
 *
 * At this step the pass has no colour attachment and the stages have no
 * buffers: Metal's textures and samplers are still stand-ins in this plug-in
 * (gStubSpecs) and there is no drawable yet, so what this records is the
 * geometry and the state, with the tables empty. That is what measures the
 * next wall -- a pass with nowhere to draw into is refused by name instead of
 * drawn nowhere, and the log says which piece is missing.
 */
static void
renderEncoderDraw(id self, __unused SEL _cmd, unsigned primitive, unsigned vertex_start,
                  unsigned vertex_count, unsigned instance_count)
{
	struct renderencoder *e = renderEncoderOf(self);
	struct commandbuffer *c;
	struct hakios_metal_render_pass pass;
	int rc;

	if (e == NULL || e->ended)
		return;
	if (e->program == NULL) {
		say(@"draw without a program: the pipeline set has none (no GPU, or hakios-metal refused it)");
		return;
	}
	if (e->color0 == NULL) {
		say(@"draw without a colour attachment: this plug-in has no drawable yet, "
		    @"so the pass has nowhere to go");
		return;
	}
	c = slotState(e->commandBuffer);
	if (c == NULL || c->cb == NULL) {
		say(@"draw on a command buffer with no queue; nothing drawn");
		return;
	}

	memset(&pass, 0, sizeof(pass));
	pass.color0 = e->color0;
	pass.load_action = e->load_action;
	pass.store_action = e->store_action;
	memcpy(pass.clear_color, e->clear_color, sizeof(pass.clear_color));

	rc = hakios_metal_cb_draw2(c->cb, e->program, &pass,
	                           e->have_viewport ? &e->viewport : NULL,
	                           e->have_scissor ? &e->scissor : NULL,
	                           primitive, vertex_start, vertex_count, MAX2(instance_count, 1),
	                           e->vs_buffers, e->vs_offsets, e->vs_count,
	                           e->fs_buffers, e->fs_offsets, e->fs_count,
	                           e->fs_textures, e->fs_texture_count,
	                           e->fs_samplers, e->fs_sampler_count);
	if (rc != 0)
		say([NSString stringWithFormat:@"draw refused: %@",
		     @(hakios_metal_error() ?: "unknown reason")]);
}

static void
renderEncoderDrawPrimitives(id self, SEL _cmd, unsigned primitive, unsigned vertex_start, unsigned vertex_count)
{
	renderEncoderDraw(self, _cmd, primitive, vertex_start, vertex_count, 1);
}

static void
renderEncoderDrawPrimitivesInstanced(id self, SEL _cmd, unsigned primitive, unsigned vertex_start,
                                     unsigned vertex_count, unsigned instance_count)
{
	renderEncoderDraw(self, _cmd, primitive, vertex_start, vertex_count, instance_count);
}

/* -endEncoding: nothing to flush, because each draw was already a whole pass.
 * The flag stops a draw recorded after it, which Metal would refuse too. */
static void
renderEncoderEndEncoding(id self, __unused SEL _cmd)
{
	struct renderencoder *e = renderEncoderOf(self);

	if (e != NULL)
		e->ended = YES;
}

static id
commandBufferBlitEncoder(id self, __unused SEL _cmd)
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	struct commandbuffer *c = slotState(self);
	struct blitencoder *e;
	void **slot;
	id encoder;

	if (c == NULL || c->committed || gBlitEncoderClass == Nil ||
	    (encoder = plain(plain((id)gBlitEncoderClass, sel_registerName("alloc")), sel_registerName("init"))) == nil) {
		return nil;
	}
	e = calloc(1, sizeof(*e));
	slot = stateOf(encoder);
	if (e == NULL || slot == NULL) {
		free(e);
		[encoder release];
		return nil;
	}
	e->commandBuffer = [self retain];
	*slot = e;
	return [encoder autorelease];
}

/* -renderCommandEncoderWithDescriptor: the encoder CoreAnimation records its
 * composite through. The descriptor's colour attachment 0 is what the pass
 * draws into; this plug-in has no drawable yet, so it is recorded and a draw
 * says so, rather than the encoder being nil (which is what made the window
 * server stop before this class existed).
 */
static id
commandBufferRenderEncoder(id self, __unused SEL _cmd, id descriptor)
{
	id (*plain)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	unsigned long (*uget)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;
	struct commandbuffer *c = slotState(self);
	struct renderencoder *e;
	void **slot;
	id encoder;

	if (c == NULL || c->committed || gRenderEncoderClass == Nil ||
	    (encoder = plain(plain((id)gRenderEncoderClass, sel_registerName("alloc")),
	                     sel_registerName("init"))) == nil) {
		return nil;
	}
	e = calloc(1, sizeof(*e));
	slot = stateOf(encoder);
	if (e == NULL || slot == NULL) {
		free(e);
		[encoder release];
		return nil;
	}
	e->commandBuffer = [self retain];
	e->load_action = 1;             /* MTLLoadActionLoad: keep what is there */
	e->store_action = 1;            /* MTLStoreActionStore */

	/* The pass's colour attachment 0, which is where a draw goes. A drawable
	 * is this: CoreAnimation sets the descriptor's attachment to the texture
	 * over the surface it wants drawn into.
	 */
	if (descriptor != nil) {
		id *(*oget)(id, SEL) = (id *(*)(id, SEL))objc_msgSend;
		id *(*oga)(id, SEL, unsigned long) = (id *(*)(id, SEL, unsigned long))objc_msgSend;
		id *attachments = oget(descriptor, sel_registerName("colorAttachments"));
		id attachment = attachments != NULL
			? oga((id)attachments, sel_registerName("objectAtIndexedSubscript:"), 0) : nil;

		if (attachment != nil) {
			id tex = oget(attachment, sel_registerName("texture"));
			struct texture *t = tex != nil ? textureOf(tex) : NULL;

			if (t != NULL) {
				e->color0 = t->gpu;
				e->load_action = (unsigned)uget(attachment, sel_registerName("loadAction"));
				e->store_action = (unsigned)uget(attachment, sel_registerName("storeAction"));
			}
		}
	}

	*slot = e;
	return [encoder autorelease];
}

/* the command buffer an encoder records into, while it may */
static struct commandbuffer *
recording(id encoder)
{
	struct blitencoder *e = slotState(encoder);
	struct commandbuffer *c = e != NULL && !e->ended ? slotState(e->commandBuffer) : NULL;

	return c != NULL && !c->committed ? c : NULL;
}

/* a buffer of the GPU's, or NULL (made from the caller's memory, or not ours at all) */
static hakios_metal_buffer *
gpuBufferOf(id buffer)
{
	struct buffer *b = object_getClass(buffer) == gBufferClass ? bufferOf(buffer) : NULL;

	return b != NULL ? b->gpu : NULL;
}

static void
blitCopy(id self, __unused SEL _cmd, id from, unsigned long fromOffset, id to, unsigned long toOffset, unsigned long size)
{
	struct commandbuffer *c = recording(self);
	hakios_metal_buffer *a = gpuBufferOf(from), *b = gpuBufferOf(to);

	if (c == NULL) {
		return;
	}
	if (a == NULL || b == NULL) {
		hakios_metal_cb_fail(c->cb, "copyFromBuffer: a buffer that is not in the GPU's memory (made with ...BytesNoCopy?)");
	} else if (hakios_metal_cb_copy(c->cb, a, fromOffset, b, toOffset, size) != 0) {
		say([NSString stringWithFormat:@"copyFromBuffer: %s", hakios_metal_error()]);
	}
}

static void
blitFill(id self, __unused SEL _cmd, id buffer, NSRange range, unsigned char value)
{
	struct commandbuffer *c = recording(self);
	hakios_metal_buffer *b = gpuBufferOf(buffer);

	if (c == NULL) {
		return;
	}
	if (b == NULL) {
		hakios_metal_cb_fail(c->cb, "fillBuffer: a buffer that is not in the GPU's memory");
	} else if (hakios_metal_cb_fill(c->cb, b, range.location, range.length, value) != 0) {
		say([NSString stringWithFormat:@"fillBuffer: %s", hakios_metal_error()]);
	}
}

static void
blitEnd(id self, __unused SEL _cmd)
{
	struct blitencoder *e = slotState(self);

	if (e != NULL) {
		e->ended = YES;
	}
}

static void
blitNothing(__unused id self, __unused SEL _cmd, __unused id resource)
{
	/* synchronizeResource: the memory is the CPU's and the GPU's both (write-combined): there is nothing to copy back */
}

static void
registerCommandClasses(void)
{
	static const char *const cb[] = { "MTLCommandBuffer", NULL }, *const blit[] = { "MTLBlitCommandEncoder", "MTLCommandEncoder", NULL };

	if ((gCommandBufferClass = objectClass("HakiosMetalCommandBuffer", "_MTLCommandBuffer", cb, (IMP)commandBufferDealloc)) != Nil) {
		class_addMethod(gCommandBufferClass, sel_registerName("commit"), (IMP)commandBufferCommit, "v@:");
		class_addMethod(gCommandBufferClass, sel_registerName("enqueue"), (IMP)commandBufferEnqueue, "v@:");
		class_addMethod(gCommandBufferClass, sel_registerName("waitUntilCompleted"), (IMP)commandBufferWait, "v@:");
		class_addMethod(gCommandBufferClass, sel_registerName("waitUntilScheduled"), (IMP)commandBufferWaitScheduled, "v@:");
		class_addMethod(gCommandBufferClass, sel_registerName("addCompletedHandler:"), (IMP)commandBufferAddHandler, "v@:@?");
		class_addMethod(gCommandBufferClass, sel_registerName("addScheduledHandler:"), (IMP)commandBufferAddScheduled, "v@:@?");
		class_addMethod(gCommandBufferClass, sel_registerName("status"), (IMP)commandBufferStatus, "Q@:");
		class_addMethod(gCommandBufferClass, sel_registerName("error"), (IMP)commandBufferError, "@@:");
		class_addMethod(gCommandBufferClass, sel_registerName("commandQueue"), (IMP)commandBufferQueue, "@@:");
		class_addMethod(gCommandBufferClass, sel_registerName("blitCommandEncoder"), (IMP)commandBufferBlitEncoder, "@@:");
		class_addMethod(gCommandBufferClass, sel_registerName("renderCommandEncoderWithDescriptor:"),
		                (IMP)commandBufferRenderEncoder, "@@:@");
		class_addMethod(gCommandBufferClass, sel_registerName("GPUStartTime"), (IMP)commandBufferNoTime, "d@:");
		class_addMethod(gCommandBufferClass, sel_registerName("GPUEndTime"), (IMP)commandBufferNoTime, "d@:");
		objc_registerClassPair(gCommandBufferClass);
	}
	if ((gBlitEncoderClass = objectClass("HakiosMetalBlitEncoder", "_MTLCommandEncoder", blit, (IMP)blitEncoderDealloc)) != Nil) {
		class_addMethod(gBlitEncoderClass, sel_registerName("copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:"),
		    (IMP)blitCopy, "v@:@Q@QQ");
		class_addMethod(gBlitEncoderClass, sel_registerName("fillBuffer:range:value:"), (IMP)blitFill, "v@:@{_NSRange=QQ}C");
		class_addMethod(gBlitEncoderClass, sel_registerName("endEncoding"), (IMP)blitEnd, "v@:");
		class_addMethod(gBlitEncoderClass, sel_registerName("synchronizeResource:"), (IMP)blitNothing, "v@:@");
		objc_registerClassPair(gBlitEncoderClass);
	}

	/* The render command encoder: what CoreAnimation's Metal compositor
	 * records through. Its absence is why the window server could not use this
	 * device (docs/metal-plan.md step 6): it asked for one, got nil, and
	 * stopped. The class exists now; the draw it records is refused by name
	 * until this plug-in has a drawable, which is the next piece.
	 */
	static const char *const re[] = { "MTLRenderCommandEncoder", "MTLCommandEncoder", NULL };
	if ((gRenderEncoderClass = objectClass("HakiosMetalRenderEncoder", "_MTLCommandEncoder",
	                                       re, (IMP)renderEncoderDealloc)) != Nil) {
		class_addMethod(gRenderEncoderClass, sel_registerName("setRenderPipelineState:"),
		                (IMP)renderEncoderSetPipeline, "v@:@");
		class_addMethod(gRenderEncoderClass, sel_registerName("setViewport:"),
		                (IMP)renderEncoderSetViewport, "v@:{_MTLViewport=dddddd}");
		class_addMethod(gRenderEncoderClass, sel_registerName("setScissorRect:"),
		                (IMP)renderEncoderSetScissor, "v@:{_MTLScissorRect=QQQQ}");
		class_addMethod(gRenderEncoderClass, sel_registerName("setVertexBuffer:offset:atIndex:"),
		                (IMP)renderEncoderSetVertexBuffer, "v@:@QQ");
		class_addMethod(gRenderEncoderClass, sel_registerName("setFragmentBuffer:offset:atIndex:"),
		                (IMP)renderEncoderSetFragmentBuffer, "v@:@QQ");
		class_addMethod(gRenderEncoderClass, sel_registerName("setFragmentTexture:atIndex:"),
		                (IMP)renderEncoderSetFragmentTexture, "v@:@Q");
		class_addMethod(gRenderEncoderClass, sel_registerName("setFragmentSamplerState:atIndex:"),
		                (IMP)renderEncoderSetFragmentSampler, "v@:@Q");
		class_addMethod(gRenderEncoderClass, sel_registerName("drawPrimitives:vertexStart:vertexCount:"),
		                (IMP)renderEncoderDrawPrimitives, "v@:QQQ");
		class_addMethod(gRenderEncoderClass,
		                sel_registerName("drawPrimitives:vertexStart:vertexCount:instanceCount:"),
		                (IMP)renderEncoderDrawPrimitivesInstanced, "v@:QQQQ");
		class_addMethod(gRenderEncoderClass, sel_registerName("endEncoding"),
		                (IMP)renderEncoderEndEncoding, "v@:");
		objc_registerClassPair(gRenderEncoderClass);
	}
}
#endif

static void
registerQueueClass(void)
{
	Class base = objc_getClass("_MTLCommandQueue");
	Protocol * protocol = @protocol(MTLCommandQueue);

	if (base == Nil) {
		say(@"this system has no _MTLCommandQueue: no queue class is registered");
		return;
	}
	gQueueClass = objc_allocateClassPair(base, "HakiosMetalQueue", 0);
	if (gQueueClass == Nil) {
		say(@"could not make the class HakiosMetalQueue");
		return;
	}
	class_addProtocol(gQueueClass, protocol);
	if (gProtocolCount < sizeof(gProtocols) / sizeof(gProtocols[0])) {
		gProtocols[gProtocolCount++] = protocol;
	}
	/*
	 * The third run: -setCompletionQueue: is not in MTLCommandQueue but in a private protocol of Metal's own (as MTLDeviceSPI is
	 * for the device), and the window server sends it. Every protocol of this process whose name begins with MTLCommandQueue is
	 * taken, so that the stub answers what any of them declares; their names go to the log, which is how the next one is found.
	 */
	unsigned int count = 0;
	Protocol * __unsafe_unretained * all = objc_copyProtocolList(&count);

	for (unsigned int i = 0; i < count; i++) {
		const char * name = protocol_getName(all[i]);

		if (strncmp(name, "MTLCommandQueue", 15) == 0 && all[i] != protocol && gProtocolCount < sizeof(gProtocols) / sizeof(gProtocols[0])) {
			class_addProtocol(gQueueClass, all[i]);
			gProtocols[gProtocolCount++] = all[i];
			say([NSString stringWithFormat:@"the queue also declares the protocol %s", name]);
		}
	}
	free(all);
	class_addMethod(gQueueClass, sel_registerName("device"), (IMP)queueDevice, "@@:");
	class_addMethod(gQueueClass, sel_registerName("label"), (IMP)queueLabel, "@@:");
	class_addMethod(gQueueClass, sel_registerName("setGPUPriority:"), (IMP)queueSetGPUPriority, "v@:Q");
	class_addMethod(gQueueClass, sel_registerName("methodSignatureForSelector:"), (IMP)deviceSignature, "@@::");
	class_addMethod(gQueueClass, sel_registerName("forwardInvocation:"), (IMP)deviceForward, "v@:@");
#ifdef HAKIOS_METAL_GPU
	class_addIvar(gQueueClass, "_hakios", sizeof(void *), sizeof(void *) == 8 ? 3 : 2, "^v");
	class_addMethod(gQueueClass, sel_registerName("dealloc"), (IMP)queueDealloc, "v@:");
	class_addMethod(gQueueClass, sel_registerName("commandBuffer"), (IMP)queueCommandBuffer, "@@:");
	class_addMethod(gQueueClass, sel_registerName("commandBufferWithUnretainedReferences"), (IMP)queueCommandBuffer, "@@:");
#endif
	objc_registerClassPair(gQueueClass);
	say(@"the class HakiosMetalQueue is registered (a subclass of _MTLCommandQueue)");
#ifdef HAKIOS_METAL_GPU
	registerCommandClasses();
#endif
}

/*
 * Whether this process may be shown the device, by the level of boot-arg metal (read from sysctl kern.bootargs):
 *
 *   metal=1  only the program metal_test (userland/src/metal_test.m): the safe level, for seeing what Metal does with the device
 *   metal=2  every process but backboardd
 *   metal=3  every process, backboardd too, to find out what the window server asks
 *
 * Why not simply everyone. CoreAnimation's window server tries Metal FIRST and goes to its OpenGL ES path (which works on this port)
 * only when no Metal device exists; with ours it takes Metal and stops on "metallib_url != nil": its own shader library,
 * QuartzCore.framework/default.metallib, is not in this system image (the framework has only a default.pipelinelib that names
 * it), so the window server cannot run on Metal here at all. And mediaserverd, given a device that cannot do anything, ends and
 * is started again. A device that is shown to a process that cannot use it costs that process, so it is shown to as few as the
 * experiment needs.
 *
 * Besides the level, a file HakiosMetal.clients beside the bundle (the way UniXNU's AdrenoMetal chooses its clients) names more
 * processes, one per line, "*" for every one: an image can show the device to the one program being worked on without a boot-arg.
 */
static BOOL
listedBesideTheBundle(const char *name)
{
	Dl_info info;
	char path[1024], line[256];
	char *slash;
	FILE *file;
	BOOL listed = NO;

	if (dladdr((const void *)&listedBesideTheBundle, &info) == 0 || info.dli_fname == NULL) {
		return NO;
	}
	strlcpy(path, info.dli_fname, sizeof(path));            /* <Extensions>/HakiosMetal.bundle/HakiosMetal */
	if ((slash = strrchr(path, '/')) == NULL) {
		return NO;
	}
	*slash = '\0';
	if ((slash = strrchr(path, '/')) == NULL) {
		return NO;
	}
	strlcpy(slash + 1, "HakiosMetal.clients", sizeof(path) - (size_t)(slash + 1 - path));
	if ((file = fopen(path, "r")) == NULL) {
		return NO;
	}
	while (!listed && fgets(line, sizeof(line), file) != NULL) {
		line[strcspn(line, " \t\r\n#")] = '\0';
		listed = strcmp(line, "*") == 0 || (line[0] != '\0' && strcmp(line, name) == 0);
	}
	fclose(file);
	return listed;
}

static BOOL
shownToThisProcess(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char * name = getprogname();
	int level = 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0) {
		const char * at = strstr(args, "metal=");

		if (at != NULL) {
			level = atoi(at + 6);
		}
	}
	if (name == NULL) {
		return NO;
	}
	/*
	 * metal=4: backboardd and nothing else.
	 *
	 * The levels were 1 (metal_test only), 2 (all but backboardd) and 3 (all),
	 * and none of them is the one the screen needs. Measured on 2026-12-14 with
	 * the plug-in's bundle finally in place: at 3 the device is shown to
	 * SpringBoard and mediaserverd too, and both die on it -- SpringBoard with
	 * SIGSEGV, mediaserverd with SIGABRT, hundreds of lines each, and the system
	 * never finishes booting. The window server is backboardd; every other
	 * process should stay on OpenGL ES until this device can actually draw.
	 */
	if (level == 4 && strcmp(name, "backboardd") == 0) {
		say(@"shown the device: metal=4 and this is backboardd, the window server");
		return YES;
	}
	if ((level == 3 || level > 4) || (level == 2 && strcmp(name, "backboardd") != 0) || (level == 1 && strcmp(name, "metal_test") == 0)) {
		return YES;
	}
	if (listedBesideTheBundle(name)) {
		say([NSString stringWithFormat:@"%s is shown the device: HakiosMetal.clients beside the bundle names it", name]);
		return YES;
	}
	say([NSString stringWithFormat:@"%s is not shown the device (metal=%d; 1 is metal_test only, 2 all but backboardd, 3 all)", name, level]);
	return NO;
}

__attribute__((constructor)) static void
registerDevice(void)
{
	Class device;

	/*
	 * First line, before the level check: whether this library was loaded into
	 * the process at all is a different question from whether it was shown the
	 * device, and when camtl=1 left no line in the log neither could be told
	 * apart. This answers the first one unconditionally.
	 */
	say([NSString stringWithFormat:@"HakiosMetal: constructor running in %s", getprogname()]);

	if (!shownToThisProcess()) {
		return;
	}

	gBase = objc_getClass("_MTLDevice");
	if (gBase == Nil) {
		say(@"this system has no _MTLDevice: no device class is registered");
		return;
	}
	if (objc_getClass("HakiosMetalDevice") != Nil) {
		return;
	}
	device = objc_allocateClassPair(gBase, "HakiosMetalDevice", 0);
	if (device == Nil) {
		say(@"could not make the class HakiosMetalDevice");
		return;
	}
	/*
	 * The first run said it: MTLAddDevice asserts [newDevice conformsToProtocol:@protocol(MTLDevice)] and aborts the process
	 * (backboardd) when the class does not declare it. _MTLDevice itself does not, so the class does.
	 */
	class_addProtocol(device, @protocol(MTLDevice));
	gProtocols[gProtocolCount++] = @protocol(MTLDevice);
	/*
	 * ... and the second run said that MTLAddDevice asserts the private protocol MTLDeviceSPI as well (line 835). Private
	 * protocols are not in the SDK, so they are taken by name from the system's own Metal; each next assertion of this kind
	 * that a run shows is a name for this list.
	 */
	static const char * const privateProtocols[] = { "MTLDeviceSPI", NULL };
	for (const char * const * name = privateProtocols; *name != NULL; name++) {
		Protocol * protocol = objc_getProtocol(*name);

		if (protocol != NULL && gProtocolCount < sizeof(gProtocols) / sizeof(gProtocols[0])) {
			class_addProtocol(device, protocol);
			gProtocols[gProtocolCount++] = protocol;
		} else {
			say([NSString stringWithFormat:@"the protocol %s is not in this system's Metal", *name]);
		}
	}
	class_addMethod(device, @selector(initWithAcceleratorPort:), (IMP)deviceInit, "@@:I");
	class_addMethod(device, sel_registerName("supportsFamily:"), (IMP)deviceSupportsFamily, "B@:Q");
	class_addMethod(device, @selector(name), (IMP)deviceName, "@@:");
	class_addMethod(device, @selector(registryID), (IMP)deviceRegistryID, "Q@:");
	class_addMethod(device, sel_registerName("maxBufferLength"), (IMP)deviceMaxBufferLength, "Q@:");
	class_addMethod(device, sel_registerName("newCommandQueue"), (IMP)deviceNewQueue, "@@:");
	class_addMethod(device, sel_registerName("newComputePipelineStateWithFunction:error:"),
	                (IMP)deviceNewComputePipelineState, "@@:@^@");
	class_addMethod(device, sel_registerName("newCommandQueueWithMaxCommandBufferCount:"), (IMP)deviceNewQueueMax, "@@:Q");
	class_addMethod(device, sel_registerName("methodSignatureForSelector:"), (IMP)deviceSignature, "@@::");
	class_addMethod(device, sel_registerName("forwardInvocation:"), (IMP)deviceForward, "v@:@");
	objc_registerClassPair(device);
	say(@"the class HakiosMetalDevice is registered (a subclass of _MTLDevice)");
	/*
	 * ... and under the name the window server's own injector asks for.
	 *
	 * userland/src/inject.c (the library that goes into backboardd) looks the
	 * device class up as objc_getClass("AliothMetalDevice") -- the name this
	 * port used before it became hakios-metal's. A class is registered under
	 * one name only, so this is a subclass with nothing of its own: every
	 * method, -initWithAcceleratorPort: included, is inherited, and the object
	 * it makes is the same device.
	 *
	 * Without it objc_getClass returned nil and ca_ensure_metal_device() gave
	 * up -- silently, because it reports through a `say` the caller never
	 * reached. That is why camtl=1 left no line in the log at all.
	 */
	if (objc_getClass("AliothMetalDevice") == Nil) {
		Class alias = objc_allocateClassPair(device, "AliothMetalDevice", 0);

		if (alias != Nil) {
			objc_registerClassPair(alias);
			say(@"the class AliothMetalDevice is registered (the same device, under the name the injector asks for)");
		} else {
			say(@"could not make the alias AliothMetalDevice");
		}
	}
	registerQueueClass();
	registerStubClasses(device);
	registerObjectClasses(device);
}
