/*
 * liblmi-metal-inject.dylib: register Adreno 650 Metal device (libhakios.metal.dylib)
 * inside third-party *.app bundles (and MediaRemoteUI when mrui_metal=1), matching
 * alioth inject_ui.c metal_for_allowed() without altering lmi system-process hooks.
 */
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define METAL_DRIVER "/redwood/lib/libhakios.metal.dylib"
#define METAL_APPS_FILE "/redwood/etc/metal-apps"

static void
say(const char *format, ...)
{
	static int console = -1;
	char line[2048];
	int k = snprintf(line, sizeof(line), "hakios: %s[%d]: ", getprogname() ?: "?", (int)getpid());
	va_list args;

	va_start(args, format);
	k += vsnprintf(line + k, sizeof(line) - (size_t)k, format, args);
	va_end(args);
	if (k > (int)sizeof(line) - 1) {
		k = (int)sizeof(line) - 1;
	}
	if (console < 0) {
		console = open("/dev/console", O_WRONLY);
	}
	(void)write(console >= 0 ? console : 2, line, (size_t)k);
}


#include <mach/mach.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <pthread.h>
#include <sys/mman.h>

#define OSMESA_RGBA                     0x1908
#define OSMESA_FORMAT                   0x22
#define OSMESA_DEPTH_BITS               0x30
#define OSMESA_STENCIL_BITS             0x31
#define OSMESA_PROFILE                  0x33
#define OSMESA_CONTEXT_MAJOR_VERSION    0x36
#define OSMESA_CONTEXT_MINOR_VERSION    0x37
#define OSMESA_ES_PROFILE               0x38

#define GL_TEXTURE_2D                   0x0DE1
#define GL_TEXTURE_MIN_FILTER           0x2801
#define GL_TEXTURE_MAG_FILTER           0x2800
#define GL_TEXTURE_WRAP_S               0x2802
#define GL_TEXTURE_WRAP_T               0x2803
#define GL_LINEAR                       0x2601
#define GL_CLAMP_TO_EDGE                0x812F
#define GL_RENDERBUFFER                 0x8D41
#define GL_FRAMEBUFFER                  0x8D40
#define GL_READ_FRAMEBUFFER             0x8CA8
#define GL_DRAW_FRAMEBUFFER             0x8CA9
#define GL_COLOR_ATTACHMENT0            0x8CE0
#define GL_FRAMEBUFFER_COMPLETE         0x8CD5
#define GL_RGBA8                        0x8058
#define GL_RGBA                         0x1908
#define GL_RGB                          0x1907
#define GL_BGRA                         0x80E1
#define GL_RED                          0x1903
#define GL_RG                           0x8227
#define GL_LUMINANCE                    0x1909
#define GL_LUMINANCE_ALPHA              0x190A
#define GL_ALPHA                        0x1906
#define GL_UNSIGNED_BYTE                0x1401
#define GL_UNSIGNED_SHORT               0x1403
#define GL_RENDERBUFFER_BINDING         0x8CA7
#define GL_FRAMEBUFFER_BINDING          0x8CA6
#define GL_TEXTURE_BINDING_2D           0x8069
#define GL_PACK_ALIGNMENT               0x0D05
#define GL_UNPACK_ALIGNMENT             0x0CF5
#define GL_UNPACK_ROW_LENGTH            0x0CF2
#define GL_COMPILE_STATUS               0x8B81
#define GL_LINK_STATUS                  0x8B82

typedef void *(*fn_OSMesaCreateContextAttribs)(const int *, void *);
typedef unsigned char (*fn_OSMesaMakeCurrent)(void *, void *, unsigned, int, int);
typedef void (*fn_OSMesaDestroyContext)(void *);
typedef void *(*fn_OSMesaGetCurrentContext)(void);
typedef void *(*fn_OSMesaGetProcAddress)(const char *);

static void *osmesa_handle;
static fn_OSMesaCreateContextAttribs p_OSMesaCreateContextAttribs;
static fn_OSMesaMakeCurrent p_OSMesaMakeCurrent;
static fn_OSMesaDestroyContext p_OSMesaDestroyContext;
static fn_OSMesaGetCurrentContext p_OSMesaGetCurrentContext;
static fn_OSMesaGetProcAddress p_OSMesaGetProcAddress;

static struct {
	void (*glGetIntegerv)(unsigned, int *);
	unsigned (*glGetError)(void);
	void (*glGenFramebuffers)(int, unsigned *);
	void (*glBindFramebuffer)(unsigned, unsigned);
	void (*glFramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int);
	void (*glFramebufferRenderbuffer)(unsigned, unsigned, unsigned, unsigned);
	unsigned (*glCheckFramebufferStatus)(unsigned);
	void (*glRenderbufferStorage)(unsigned, unsigned, int, int);
	void (*glReadPixels)(int, int, int, int, unsigned, unsigned, void *);
	void (*glPixelStorei)(unsigned, int);
	void (*glFlush)(void);
	void (*glFinish)(void);
	void (*glViewport)(int, int, int, int);
	void (*glActiveTexture)(unsigned);
	void (*glGenTextures)(int, unsigned *);
	void (*glDeleteTextures)(int, const unsigned *);
	void (*glBindTexture)(unsigned, unsigned);
	void (*glTexParameteri)(unsigned, unsigned, int);
	void (*glTexImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
	void (*glTexSubImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
	void (*glShaderSource)(unsigned, int, const char *const *, const int *);
	void (*glCompileShader)(unsigned);
	void (*glGetShaderiv)(unsigned, unsigned, int *);
	void (*glGetShaderInfoLog)(unsigned, int, int *, char *);
	unsigned (*glCreateProgram)(void);
	void (*glLinkProgram)(unsigned);
	void (*glGetProgramiv)(unsigned, unsigned, int *);
	void (*glGetProgramInfoLog)(unsigned, int, int *, char *);
	void (*glDrawArrays)(unsigned, int, int);
	void (*glDrawElements)(unsigned, int, unsigned, const void *);
	void *(*IOSurfaceCreate)(const void *);
	int (*IOSurfaceLock)(void *, unsigned, unsigned *);
	int (*IOSurfaceUnlock)(void *, unsigned, unsigned *);
	void *(*IOSurfaceGetBaseAddress)(void *);
	size_t (*IOSurfaceGetBytesPerRow)(void *);
	int (*CVPixelBufferLockBaseAddress)(void *, uint64_t);
	int (*CVPixelBufferUnlockBaseAddress)(void *, uint64_t);
	unsigned char (*CVPixelBufferIsPlanar)(void *);
	size_t (*CVPixelBufferGetPlaneCount)(void *);
	void *(*CVPixelBufferGetBaseAddress)(void *);
	size_t (*CVPixelBufferGetBytesPerRow)(void *);
	void *(*CVPixelBufferGetBaseAddressOfPlane)(void *, size_t);
	size_t (*CVPixelBufferGetBytesPerRowOfPlane)(void *, size_t);
	unsigned (*CVPixelBufferGetPixelFormatType)(void *);
	void (*CFRelease)(const void *);
	const void *(*CFRetain)(const void *);
} bili_gl;

struct bili_sg_ent {
	id sg;
	void *master_osmesa;
};

#define MAX_FBO_TRACK 64
struct bili_fbo_bind {
	unsigned fbo;
	unsigned tex;
	id cvtex_obj;
	int dirty;
};

struct bili_ctx_ent {
	id obj;
	id sg;
	void *osmesa;
	unsigned long api;
	uint8_t window[16 * 16 * 4];
	unsigned cur_fbo;
	struct bili_fbo_bind fbos[MAX_FBO_TRACK];
};

struct bili_rb {
	id ctx;
	unsigned rb;
	id drawable;
	void *surface;
	int w, h;
	unsigned fbo;
};

struct bili_cv_cache_ent {
	id obj;
	id ctx;
	unsigned pending_del[256];
	int pending_cnt;
};

#define MAX_CV_TEX 1024
struct bili_cv_tex_ent {
	id obj;
	id cache_obj;
	id ctx;
	void *pb;
	unsigned tex;
	unsigned target;
	unsigned format;
	int w, h;
};

static pthread_mutex_t bili_lock = PTHREAD_MUTEX_INITIALIZER;
static struct bili_ctx_ent bili_ctxs[64];
static struct bili_sg_ent bili_sgs[64];
static struct bili_rb bili_rbs[32];
static struct bili_cv_cache_ent bili_cv_caches[32];
static struct bili_cv_tex_ent bili_cv_texs[MAX_CV_TEX];
static Class cls_BiliCVCache, cls_BiliCVTex;
static __thread struct bili_ctx_ent *bili_tls_ctx;
static void *(*real_dlsym)(void *, const char *);

static struct bili_ctx_ent *
bili_find_ctx(id obj)
{
	if (obj == nil)
		return NULL;
	pthread_mutex_lock(&bili_lock);
	for (int i = 0; i < 64; i++) {
		if (bili_ctxs[i].obj == obj) {
			pthread_mutex_unlock(&bili_lock);
			return &bili_ctxs[i];
		}
	}
	pthread_mutex_unlock(&bili_lock);
	return NULL;
}

static void *
bili_sg_master(id sg)
{
	if (sg == nil)
		return NULL;
	pthread_mutex_lock(&bili_lock);
	for (int i = 0; i < 64; i++) {
		if (bili_sgs[i].sg == sg) {
			void *m = bili_sgs[i].master_osmesa;
			pthread_mutex_unlock(&bili_lock);
			return m;
		}
	}
	pthread_mutex_unlock(&bili_lock);
	return NULL;
}

static void
bili_sg_register(id sg, void *osmesa)
{
	if (sg == nil || osmesa == NULL)
		return;
	pthread_mutex_lock(&bili_lock);
	for (int i = 0; i < 64; i++) {
		if (bili_sgs[i].sg == sg) {
			pthread_mutex_unlock(&bili_lock);
			return;
		}
	}
	for (int i = 0; i < 64; i++) {
		if (bili_sgs[i].sg == nil) {
			bili_sgs[i].sg = sg;
			bili_sgs[i].master_osmesa = osmesa;
			break;
		}
	}
	pthread_mutex_unlock(&bili_lock);
}

static id
bili_create_ctx(id self, unsigned long api, id sg)
{
	Class eagl_cls = objc_getClass("EAGLContext");
	struct objc_super sup = { self, class_getSuperclass(eagl_cls) };
	self = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("init"));
	if (self == nil)
		return nil;

	unsigned long eff_api = (api >= 2 && api <= 3) ? api : 2;
	const int attrs[] = {
		OSMESA_FORMAT, OSMESA_RGBA,
		OSMESA_DEPTH_BITS, 24,
		OSMESA_STENCIL_BITS, 8,
		OSMESA_PROFILE, OSMESA_ES_PROFILE,
		OSMESA_CONTEXT_MAJOR_VERSION, (int)eff_api,
		OSMESA_CONTEXT_MINOR_VERSION, 0,
		0
	};
	void *share_osmesa = bili_sg_master(sg);
	void *osmesa = p_OSMesaCreateContextAttribs ? p_OSMesaCreateContextAttribs(attrs, share_osmesa) : NULL;
	if (!osmesa && share_osmesa) {
		say("bili-eagl: OSMesaCreateContextAttribs(share=%p) failed, retrying unshared\n", share_osmesa);
		osmesa = p_OSMesaCreateContextAttribs(attrs, NULL);
	}
	if (!osmesa) {
		say("bili-eagl: OSMesaCreateContextAttribs(api=%lu) failed\n", eff_api);
		((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("dealloc"));
		return nil;
	}

	if (sg == nil) {
		Class sg_cls = objc_getClass("EAGLSharegroup");
		if (sg_cls) {
			sg = ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)sg_cls, sel_registerName("alloc")), sel_registerName("init"));
		}
	} else {
		((id (*)(id, SEL))objc_msgSend)(sg, sel_registerName("retain"));
	}
	bili_sg_register(sg, osmesa);

	pthread_mutex_lock(&bili_lock);
	int slot = -1;
	for (int i = 0; i < 64; i++) {
		if (bili_ctxs[i].obj == nil) { slot = i; break; }
	}
	if (slot >= 0) {
		memset(&bili_ctxs[slot], 0, sizeof(bili_ctxs[slot]));
		bili_ctxs[slot].obj = self;
		bili_ctxs[slot].sg = sg;
		bili_ctxs[slot].osmesa = osmesa;
		bili_ctxs[slot].api = eff_api;
	}
	pthread_mutex_unlock(&bili_lock);

	say("bili-eagl: created ctx=%p api=%lu sg=%p share=%p osmesa=%p (slot=%d)\n",
	    (void *)self, eff_api, (void *)sg, share_osmesa, osmesa, slot);
	return self;
}

static id
bili_eagl_init(id self, SEL cmd, unsigned long api)
{
	(void)cmd;
	return bili_create_ctx(self, api, nil);
}

static id
bili_eagl_init_props(id self, SEL cmd, unsigned long api, id props)
{
	(void)cmd; (void)props;
	return bili_create_ctx(self, api, nil);
}

static id
bili_eagl_init_sg(id self, SEL cmd, unsigned long api, id sg)
{
	(void)cmd;
	return bili_create_ctx(self, api, sg);
}

static unsigned long
bili_eagl_api(id self, SEL cmd)
{
	(void)cmd;
	struct bili_ctx_ent *c = bili_find_ctx(self);
	return c ? c->api : 2;
}

static id
bili_eagl_sharegroup(id self, SEL cmd)
{
	(void)cmd;
	struct bili_ctx_ent *c = bili_find_ctx(self);
	return c ? c->sg : nil;
}

static BOOL
bili_eagl_set_cur(id cls, SEL cmd, id ctx)
{
	(void)cls; (void)cmd;
	static int log_n = 0;
	if (ctx == nil) {
		bili_tls_ctx = NULL;
		if (p_OSMesaMakeCurrent) p_OSMesaMakeCurrent(NULL, NULL, 0, 0, 0);
		return YES;
	}
	struct bili_ctx_ent *c = bili_find_ctx(ctx);
	if (!c || !c->osmesa || !p_OSMesaMakeCurrent) {
		say("bili-eagl: setCurrentContext:%p -> UNKNOWN CTX\n", (void *)ctx);
		return NO;
	}
	unsigned char ok = p_OSMesaMakeCurrent(c->osmesa, c->window, GL_UNSIGNED_BYTE, 16, 16);
	if (ok) {
		bili_tls_ctx = c;
	}
	if (log_n++ < 12) {
		say("bili-eagl: setCurrentContext:%p osmesa=%p tid=%p -> %u\n",
		    (void *)ctx, c->osmesa, (void *)(uintptr_t)pthread_self(), (unsigned)ok);
	}
	return ok ? YES : NO;
}

static id
bili_eagl_cur(id cls, SEL cmd)
{
	(void)cls; (void)cmd;
	return bili_tls_ctx ? bili_tls_ctx->obj : nil;
}

static void
bili_eagl_dealloc(id self, SEL cmd)
{
	(void)cmd;
	Class eagl_cls = objc_getClass("EAGLContext");
	struct objc_super sup = { self, class_getSuperclass(eagl_cls) };
	void *osmesa = NULL;
	id sg = nil;
	pthread_mutex_lock(&bili_lock);
	for (int i = 0; i < 64; i++) {
		if (bili_ctxs[i].obj == self) {
			osmesa = bili_ctxs[i].osmesa;
			sg = bili_ctxs[i].sg;
			bili_ctxs[i].obj = nil;
			bili_ctxs[i].osmesa = NULL;
			bili_ctxs[i].sg = nil;
			break;
		}
	}
	if (sg != nil && osmesa != NULL) {
		void *repl = NULL;
		for (int i = 0; i < 64; i++) {
			if (bili_ctxs[i].obj != nil && bili_ctxs[i].sg == sg && bili_ctxs[i].osmesa != NULL) {
				repl = bili_ctxs[i].osmesa;
				break;
			}
		}
		for (int i = 0; i < 64; i++) {
			if (bili_sgs[i].sg == sg && bili_sgs[i].master_osmesa == osmesa) {
				if (repl) {
					bili_sgs[i].master_osmesa = repl;
				} else {
					bili_sgs[i].sg = nil;
					bili_sgs[i].master_osmesa = NULL;
				}
				break;
			}
		}
	}
	if (bili_tls_ctx && bili_tls_ctx->obj == self) {
		bili_tls_ctx = NULL;
	}
	pthread_mutex_unlock(&bili_lock);
	if (osmesa && p_OSMesaDestroyContext) p_OSMesaDestroyContext(osmesa);
	if (sg) ((void (*)(id, SEL))objc_msgSend)(sg, sel_registerName("release"));
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("dealloc"));
}

static void *
bili_make_surface(int w, int h)
{
	if (!bili_gl.IOSurfaceCreate || w <= 0 || h <= 0)
		return NULL;
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
	if (!cf)
		return NULL;
	const void *(*str_mk)(const void *, const char *, unsigned int) = dlsym(cf, "CFStringCreateWithCString");
	const void *(*num_mk)(const void *, long, const void *) = dlsym(cf, "CFNumberCreate");
	const void *(*dict_mk)(const void *, const void **, const void **, long, const void *, const void *) =
	    dlsym(cf, "CFDictionaryCreate");
	void (*cf_rel)(const void *) = dlsym(cf, "CFRelease");
	const void *kcb = dlsym(cf, "kCFTypeDictionaryKeyCallBacks");
	const void *vcb = dlsym(cf, "kCFTypeDictionaryValueCallBacks");
	if (!str_mk || !num_mk || !dict_mk || !cf_rel)
		return NULL;
	const void *k[5], *v[5];
	int pitch = w * 4, bpe = 4;
	unsigned int fmt = 0x42475241u;
	k[0] = str_mk(NULL, "IOSurfaceWidth", 0x08000100);
	k[1] = str_mk(NULL, "IOSurfaceHeight", 0x08000100);
	k[2] = str_mk(NULL, "IOSurfaceBytesPerElement", 0x08000100);
	k[3] = str_mk(NULL, "IOSurfaceBytesPerRow", 0x08000100);
	k[4] = str_mk(NULL, "IOSurfacePixelFormat", 0x08000100);
	v[0] = num_mk(NULL, 9, &w);
	v[1] = num_mk(NULL, 9, &h);
	v[2] = num_mk(NULL, 9, &bpe);
	v[3] = num_mk(NULL, 9, &pitch);
	v[4] = num_mk(NULL, 9, &fmt);
	const void *d = dict_mk(NULL, k, v, 5, kcb, vcb);
	void *surf = d ? bili_gl.IOSurfaceCreate(d) : NULL;
	if (d) cf_rel(d);
	for (int i = 0; i < 5; i++) {
		if (k[i]) cf_rel(k[i]);
		if (v[i]) cf_rel(v[i]);
	}
	return surf;
}

typedef struct { struct { double x, y; } origin; struct { double width, height; } size; } bili_rect;

static BOOL
bili_eagl_rb_storage(id self, SEL cmd, unsigned long target, id drawable)
{
	(void)cmd;
	if (bili_tls_ctx == NULL || bili_tls_ctx->obj != self) {
		bili_eagl_set_cur(objc_getClass("EAGLContext"), cmd, self);
	}
	int rb = 0;
	if (bili_gl.glGetIntegerv)
		bili_gl.glGetIntegerv(GL_RENDERBUFFER_BINDING, &rb);
	bili_rect bounds = {{0, 0}, {0, 0}};
	double scale = 1.0;
	if (drawable != nil) {
		bounds = ((bili_rect (*)(id, SEL))objc_msgSend)(drawable, sel_registerName("bounds"));
		scale = ((double (*)(id, SEL))objc_msgSend)(drawable, sel_registerName("contentsScale"));
	}
	int w = (int)(bounds.size.width * scale + 0.5);
	int h = (int)(bounds.size.height * scale + 0.5);
	static int rb_logs = 0;
	if (rb_logs++ < 4)
		say("bili-eagl: renderbufferStorage:0x%lx fromDrawable:%p rb=%d %dx%d (scale=%.1f)\n",
		    target, (void *)drawable, rb, w, h, scale);
	if (drawable == nil || w <= 0 || h <= 0 || !bili_gl.glRenderbufferStorage)
		return NO;
	bili_gl.glRenderbufferStorage((unsigned)target, GL_RGBA8, w, h);
	pthread_mutex_lock(&bili_lock);
	int slot = -1;
	for (int i = 0; i < 32; i++) {
		if (bili_rbs[i].rb == (unsigned)rb && bili_rbs[i].ctx == self) { slot = i; break; }
		if (slot < 0 && bili_rbs[i].ctx == nil) slot = i;
	}
	if (slot < 0) slot = 0;
	void *old_surf = bili_rbs[slot].surface;
	bili_rbs[slot].ctx = self;
	bili_rbs[slot].rb = (unsigned)rb;
	bili_rbs[slot].drawable = drawable;
	bili_rbs[slot].w = w;
	bili_rbs[slot].h = h;
	bili_rbs[slot].surface = bili_make_surface(w, h);
	pthread_mutex_unlock(&bili_lock);
	if (old_surf && bili_gl.CFRelease) {
		bili_gl.CFRelease(old_surf);
	}
	return YES;
}

static BOOL
bili_eagl_present(id self, SEL cmd, unsigned long target)
{
	(void)cmd; (void)target;
	static int presents = 0;
	if (bili_tls_ctx == NULL || bili_tls_ctx->obj != self) {
		bili_eagl_set_cur(objc_getClass("EAGLContext"), cmd, self);
	}
	int rb = 0;
	if (bili_gl.glGetIntegerv)
		bili_gl.glGetIntegerv(GL_RENDERBUFFER_BINDING, &rb);
	struct bili_rb ent_copy = {0};
	pthread_mutex_lock(&bili_lock);
	struct bili_rb *ent = NULL;
	for (int i = 0; i < 32; i++) {
		if (bili_rbs[i].ctx == self && (bili_rbs[i].rb == (unsigned)rb || rb == 0)) {
			ent = &bili_rbs[i];
			break;
		}
	}
	if (ent) ent_copy = *ent;
	pthread_mutex_unlock(&bili_lock);
	if (!ent_copy.surface || !bili_gl.glReadPixels) {
		if (presents++ < 10)
			say("bili-eagl: presentRenderbuffer rb=%d -> no entry/surface\n", rb);
		return NO;
	}
	int prev_fbo = 0;
	bili_gl.glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
	if (ent_copy.fbo == 0 && bili_gl.glGenFramebuffers && bili_gl.glFramebufferRenderbuffer) {
		unsigned nfbo = 0;
		bili_gl.glGenFramebuffers(1, &nfbo);
		bili_gl.glBindFramebuffer(GL_FRAMEBUFFER, nfbo);
		bili_gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, ent_copy.rb);
		pthread_mutex_lock(&bili_lock);
		if (ent) ent->fbo = nfbo;
		pthread_mutex_unlock(&bili_lock);
	} else {
		bili_gl.glBindFramebuffer(GL_FRAMEBUFFER, ent_copy.fbo);
	}
	if (bili_gl.IOSurfaceLock && bili_gl.IOSurfaceLock(ent_copy.surface, 0, NULL) == 0) {
		void *base = bili_gl.IOSurfaceGetBaseAddress(ent_copy.surface);
		size_t row = bili_gl.IOSurfaceGetBytesPerRow(ent_copy.surface);
		size_t nbytes = (size_t)ent_copy.w * 4 * (size_t)ent_copy.h;
		uint8_t *tmp = malloc(nbytes);
		if (tmp && base) {
			if (bili_gl.glFinish) bili_gl.glFinish();
			if (bili_gl.glPixelStorei) bili_gl.glPixelStorei(GL_PACK_ALIGNMENT, 1);
			bili_gl.glReadPixels(0, 0, ent_copy.w, ent_copy.h, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
			for (int y = 0; y < ent_copy.h; y++) {
				const uint8_t *src = tmp + (size_t)(ent_copy.h - 1 - y) * (size_t)ent_copy.w * 4;
				uint8_t *dst = (uint8_t *)base + (size_t)y * row;
				for (int x = 0; x < ent_copy.w; x++) {
					dst[x * 4 + 0] = src[x * 4 + 2];
					dst[x * 4 + 1] = src[x * 4 + 1];
					dst[x * 4 + 2] = src[x * 4 + 0];
					dst[x * 4 + 3] = src[x * 4 + 3];
				}
			}
			uint8_t *c = (uint8_t *)base + (size_t)(ent_copy.h / 2) * row + (size_t)(ent_copy.w / 2) * 4;
			if (presents < 3)
				say("bili-eagl: present #%d rb=%u %dx%d midBGRA=(%u,%u,%u,%u)\n",
				    presents, ent_copy.rb, ent_copy.w, ent_copy.h, c[0], c[1], c[2], c[3]);
			free(tmp);
		}
		bili_gl.IOSurfaceUnlock(ent_copy.surface, 0, NULL);
		((void (*)(id, SEL, id))objc_msgSend)(ent_copy.drawable, sel_registerName("setContents:"), (id)ent_copy.surface);
	}
	bili_gl.glBindFramebuffer(GL_FRAMEBUFFER, (unsigned)prev_fbo);
	presents++;
	return YES;
}

/* ---- FBO -> CVPixelBuffer writeback ---- */

static void
bili_sync_fbo(struct bili_ctx_ent *c, unsigned fbo)
{
	static int sync_logs = 0;
	if (!c || fbo == 0 || !bili_gl.glReadPixels)
		return;
	struct bili_fbo_bind *fb = NULL;
	for (int i = 0; i < MAX_FBO_TRACK; i++) {
		if (c->fbos[i].fbo == fbo && c->fbos[i].dirty) {
			fb = &c->fbos[i];
			break;
		}
	}
	if (!fb)
		return;
	fb->dirty = 0;

	void *pb = NULL;
	int w = 0, h = 0;
	unsigned fmt = 0;
	pthread_mutex_lock(&bili_lock);
	for (int i = 0; i < MAX_CV_TEX; i++) {
		if (bili_cv_texs[i].obj == fb->cvtex_obj && bili_cv_texs[i].pb != NULL) {
			pb = bili_cv_texs[i].pb;
			w = bili_cv_texs[i].w;
			h = bili_cv_texs[i].h;
			fmt = bili_cv_texs[i].format;
			break;
		}
	}
	if (pb && bili_gl.CFRetain) bili_gl.CFRetain(pb);
	pthread_mutex_unlock(&bili_lock);

	if (!pb || w <= 0 || h <= 0) {
		if (pb && bili_gl.CFRelease) bili_gl.CFRelease(pb);
		return;
	}

	int prev_fbo = 0;
	if (bili_gl.glGetIntegerv) bili_gl.glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
	if ((unsigned)prev_fbo != fbo && bili_gl.glBindFramebuffer)
		bili_gl.glBindFramebuffer(GL_FRAMEBUFFER, fbo);

	int prev_pack = 4;
	if (bili_gl.glGetIntegerv) bili_gl.glGetIntegerv(GL_PACK_ALIGNMENT, &prev_pack);
	if (bili_gl.glFinish) bili_gl.glFinish();
	if (bili_gl.glPixelStorei && prev_pack != 1) bili_gl.glPixelStorei(GL_PACK_ALIGNMENT, 1);

	uint8_t *tmp = malloc((size_t)w * 4 * (size_t)h);
	if (tmp && bili_gl.CVPixelBufferLockBaseAddress && bili_gl.CVPixelBufferLockBaseAddress(pb, 0) == 0) {
		bili_gl.glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
		void *dst_base = bili_gl.CVPixelBufferGetBaseAddress(pb);
		size_t stride = bili_gl.CVPixelBufferGetBytesPerRow(pb);
		if (dst_base && stride >= (size_t)w * 4) {
			bool is_bgra = (fmt == GL_BGRA);
			for (int y = 0; y < h; y++) {
				const uint8_t *src = tmp + (size_t)y * (size_t)w * 4;
				uint8_t *dst = (uint8_t *)dst_base + (size_t)y * stride;
				if (is_bgra) {
					for (int x = 0; x < w; x++) {
						dst[x * 4 + 0] = src[x * 4 + 2];
						dst[x * 4 + 1] = src[x * 4 + 1];
						dst[x * 4 + 2] = src[x * 4 + 0];
						dst[x * 4 + 3] = src[x * 4 + 3];
					}
				} else {
					memcpy(dst, src, (size_t)w * 4);
				}
			}
			const uint8_t *top = (const uint8_t *)dst_base + (size_t)(h / 8) * stride + (size_t)(w / 2) * 4;
			const uint8_t *mid = (const uint8_t *)dst_base + (size_t)(h / 2) * stride + (size_t)(w / 2) * 4;
			const uint8_t *bot = (const uint8_t *)dst_base + (size_t)(h * 7 / 8) * stride + (size_t)(w / 2) * 4;
			if (sync_logs < 4) {
				say("bili-cv: writeback #%d fbo=%u tex=%u %dx%d str=%zu top=(%u,%u,%u) mid=(%u,%u,%u) bot=(%u,%u,%u)\n",
				    sync_logs, fbo, fb->tex, w, h, stride, top[0], top[1], top[2], mid[0], mid[1], mid[2], bot[0], bot[1], bot[2]);
			}
			sync_logs++;
		}
		bili_gl.CVPixelBufferUnlockBaseAddress(pb, 0);
	}
	if (tmp) free(tmp);
	if (bili_gl.glPixelStorei && prev_pack != 1) bili_gl.glPixelStorei(GL_PACK_ALIGNMENT, prev_pack);

	if ((unsigned)prev_fbo != fbo && bili_gl.glBindFramebuffer)
		bili_gl.glBindFramebuffer(GL_FRAMEBUFFER, (unsigned)prev_fbo);
	if (bili_gl.CFRelease) bili_gl.CFRelease(pb);
}

static void
bili_sync_all_dirty(struct bili_ctx_ent *c)
{
	if (!c) return;
	for (int i = 0; i < MAX_FBO_TRACK; i++) {
		if (c->fbos[i].fbo != 0 && c->fbos[i].dirty) {
			bili_sync_fbo(c, c->fbos[i].fbo);
		}
	}
}

/* ---- CoreVideo CVOpenGLESTextureCache bridge ---- */

static void
bili_cv_flush_pending(struct bili_cv_cache_ent *ce)
{
	unsigned del[256];
	int n = 0;
	pthread_mutex_lock(&bili_lock);
	n = ce->pending_cnt;
	if (n > 0) {
		memcpy(del, ce->pending_del, (size_t)n * sizeof(unsigned));
		ce->pending_cnt = 0;
	}
	pthread_mutex_unlock(&bili_lock);
	if (n > 0 && bili_gl.glDeleteTextures) {
		bili_gl.glDeleteTextures(n, del);
	}
}

static void
bili_cv_cache_dealloc(id self, SEL cmd)
{
	(void)cmd;
	id ctx = nil;
	pthread_mutex_lock(&bili_lock);
	for (int i = 0; i < 32; i++) {
		if (bili_cv_caches[i].obj == self) {
			ctx = bili_cv_caches[i].ctx;
			bili_cv_caches[i].obj = nil;
			bili_cv_caches[i].ctx = nil;
			bili_cv_caches[i].pending_cnt = 0;
			break;
		}
	}
	pthread_mutex_unlock(&bili_lock);
	if (ctx) ((void (*)(id, SEL))objc_msgSend)(ctx, sel_registerName("release"));
	struct objc_super sup = { self, objc_getClass("NSObject") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("dealloc"));
}

static void
bili_cv_tex_dealloc(id self, SEL cmd)
{
	(void)cmd;
	id cache_obj = nil;
	id ctx = nil;
	void *pb = NULL;
	unsigned tex = 0;
	pthread_mutex_lock(&bili_lock);
	for (int i = 0; i < MAX_CV_TEX; i++) {
		if (bili_cv_texs[i].obj == self) {
			cache_obj = bili_cv_texs[i].cache_obj;
			ctx = bili_cv_texs[i].ctx;
			pb = bili_cv_texs[i].pb;
			tex = bili_cv_texs[i].tex;
			bili_cv_texs[i].obj = nil;
			bili_cv_texs[i].cache_obj = nil;
			bili_cv_texs[i].ctx = nil;
			bili_cv_texs[i].pb = NULL;
			bili_cv_texs[i].tex = 0;
			break;
		}
	}
	if (tex != 0) {
		if (bili_tls_ctx != NULL && bili_tls_ctx->obj == ctx && bili_gl.glDeleteTextures) {
			pthread_mutex_unlock(&bili_lock);
			bili_gl.glDeleteTextures(1, &tex);
			pthread_mutex_lock(&bili_lock);
		} else if (cache_obj != nil) {
			for (int j = 0; j < 32; j++) {
				if (bili_cv_caches[j].obj == cache_obj && bili_cv_caches[j].pending_cnt < 256) {
					bili_cv_caches[j].pending_del[bili_cv_caches[j].pending_cnt++] = tex;
					break;
				}
			}
		}
	}
	pthread_mutex_unlock(&bili_lock);
	if (pb && bili_gl.CFRelease) bili_gl.CFRelease(pb);
	if (cache_obj) ((void (*)(id, SEL))objc_msgSend)(cache_obj, sel_registerName("release"));
	struct objc_super sup = { self, objc_getClass("NSObject") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("dealloc"));
}

static int
wrap_CVOpenGLESTextureCacheCreate(const void *allocator, const void *cacheAttributes,
    id eaglContext, const void *textureAttributes, void **cacheOut)
{
	(void)allocator; (void)cacheAttributes; (void)textureAttributes;
	if (!cacheOut || !eaglContext || !cls_BiliCVCache)
		return -6661;
	id obj = ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)cls_BiliCVCache, sel_registerName("alloc")), sel_registerName("init"));
	if (!obj)
		return -6662;
	((id (*)(id, SEL))objc_msgSend)(eaglContext, sel_registerName("retain"));
	pthread_mutex_lock(&bili_lock);
	int slot = -1;
	for (int i = 0; i < 32; i++) {
		if (bili_cv_caches[i].obj == nil) { slot = i; break; }
	}
	if (slot >= 0) {
		bili_cv_caches[slot].obj = obj;
		bili_cv_caches[slot].ctx = eaglContext;
		bili_cv_caches[slot].pending_cnt = 0;
	}
	pthread_mutex_unlock(&bili_lock);
	*cacheOut = (void *)obj;
	static int cvc_logs = 0; if (cvc_logs++ < 4) say("bili-cv: CVOpenGLESTextureCacheCreate(ctx=%p) -> %p (slot=%d)\n", (void *)eaglContext, (void *)obj, slot);
	return 0;
}

static int
wrap_CVOpenGLESTextureCacheCreateTextureFromImage(const void *allocator, void *textureCache,
    void *sourceImage, const void *textureAttributes, unsigned target, int internalFormat,
    int width, int height, unsigned format, unsigned type, size_t planeIndex, void **textureOut)
{
	(void)allocator; (void)textureAttributes;
	static int log_n = 0;
	if (!textureCache || !sourceImage || !textureOut || !cls_BiliCVTex)
		return -6661;

	struct bili_cv_cache_ent *ce = NULL;
	id ctx = nil;
	pthread_mutex_lock(&bili_lock);
	for (int i = 0; i < 32; i++) {
		if (bili_cv_caches[i].obj == (id)textureCache) {
			ce = &bili_cv_caches[i];
			ctx = ce->ctx;
			break;
		}
	}
	pthread_mutex_unlock(&bili_lock);
	if (!ce || !ctx)
		return -6661;

	if (bili_tls_ctx == NULL || bili_tls_ctx->obj != ctx) {
		bili_eagl_set_cur(objc_getClass("EAGLContext"), NULL, ctx);
	}
	bili_cv_flush_pending(ce);

	if (bili_gl.glGetError) {
		while (bili_gl.glGetError() != 0) {}
	}

	if (!bili_gl.CVPixelBufferLockBaseAddress || bili_gl.CVPixelBufferLockBaseAddress(sourceImage, 1) != 0)
		return -6662;

	void *base = NULL;
	size_t stride = 0;
	if (bili_gl.CVPixelBufferIsPlanar && bili_gl.CVPixelBufferIsPlanar(sourceImage)) {
		base = bili_gl.CVPixelBufferGetBaseAddressOfPlane(sourceImage, planeIndex);
		stride = bili_gl.CVPixelBufferGetBytesPerRowOfPlane(sourceImage, planeIndex);
	} else {
		base = bili_gl.CVPixelBufferGetBaseAddress(sourceImage);
		stride = bili_gl.CVPixelBufferGetBytesPerRow(sourceImage);
	}
	unsigned pfmt = bili_gl.CVPixelBufferGetPixelFormatType ? bili_gl.CVPixelBufferGetPixelFormatType(sourceImage) : 0;

	int bpp = 1;
	if (format == GL_LUMINANCE_ALPHA || format == GL_RG) bpp = 2;
	else if (format == GL_RGB) bpp = 3;
	else if (format == GL_RGBA || format == GL_BGRA) bpp = 4;
	if (type == GL_UNSIGNED_SHORT) bpp *= 2;

	/* Convert BGRA (including 0x8367 UNSIGNED_INT_8_8_8_8_REV on little-endian) -> RGBA UBYTE */
	bool is_bgra_u8 = (format == GL_BGRA && (type == GL_UNSIGNED_BYTE || type == 0x8367));
	int eff_ifmt = (format == GL_BGRA) ? GL_RGBA : internalFormat;
	unsigned eff_fmt = (format == GL_BGRA) ? GL_RGBA : format;
	unsigned eff_type = is_bgra_u8 ? GL_UNSIGNED_BYTE : type;

	const void *upload_ptr = base;
	uint8_t *packed = NULL;
	size_t row_bytes = (size_t)width * (size_t)bpp;
	if (base && width > 0 && height > 0 && (stride > row_bytes || is_bgra_u8)) {
		packed = malloc(row_bytes * (size_t)height);
		if (packed) {
			for (int y = 0; y < height; y++) {
				const uint8_t *src = (const uint8_t *)base + (size_t)y * stride;
				uint8_t *dst = packed + (size_t)y * row_bytes;
				if (is_bgra_u8) {
					for (int x = 0; x < width; x++) {
						dst[x * 4 + 0] = src[x * 4 + 2];
						dst[x * 4 + 1] = src[x * 4 + 1];
						dst[x * 4 + 2] = src[x * 4 + 0];
						dst[x * 4 + 3] = src[x * 4 + 3];
					}
				} else {
					memcpy(dst, src, row_bytes);
				}
			}
			upload_ptr = packed;
		}
	}

	uint8_t st0 = 0, st1 = 0, sm0 = 0, sm1 = 0, sb0 = 0, sb1 = 0;
	if (base && width >= 2 && height >= 8 && stride >= row_bytes) {
		size_t xoff = (size_t)(width / 2) * (size_t)bpp;
		if (xoff + 1 >= stride) xoff = 0;
		const uint8_t *rt = (const uint8_t *)base + xoff;
		const uint8_t *rm = (const uint8_t *)base + (size_t)(height / 2) * stride + xoff;
		const uint8_t *rb = (const uint8_t *)base + (size_t)(height * 7 / 8) * stride + xoff;
		st0 = rt[0]; st1 = rt[1];
		sm0 = rm[0]; sm1 = rm[1];
		sb0 = rb[0]; sb1 = rb[1];
	}

	void *cur_osm = p_OSMesaGetCurrentContext ? p_OSMesaGetCurrentContext() : NULL;
	int switched = 0;
	struct bili_ctx_ent *target_ce = bili_find_ctx(ctx);
	if (target_ce && target_ce->osmesa && cur_osm != target_ce->osmesa && p_OSMesaMakeCurrent) {
		p_OSMesaMakeCurrent(target_ce->osmesa, target_ce->window, 0x1908, 16, 16);
		switched = 1;
	}
	int prev_tex = 0;
	unsigned gltex = 0;
	if (bili_gl.glGetIntegerv) bili_gl.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
	if (bili_gl.glGenTextures) bili_gl.glGenTextures(1, &gltex);
	unsigned e1 = bili_gl.glGetError ? bili_gl.glGetError() : 0;
	if (gltex && bili_gl.glBindTexture && bili_gl.glTexImage2D) {
		bili_gl.glBindTexture(target, gltex);
		if (bili_gl.glTexParameteri) {
			bili_gl.glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			bili_gl.glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			bili_gl.glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			bili_gl.glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		}
		int prev_unpack = 4;
		if (bili_gl.glGetIntegerv) bili_gl.glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_unpack);
		if (bili_gl.glPixelStorei && prev_unpack != 1) bili_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		bili_gl.glTexImage2D(target, 0, eff_ifmt, width, height, 0, eff_fmt, eff_type, upload_ptr);
		if (bili_gl.glPixelStorei && prev_unpack != 1) bili_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, prev_unpack);
		bili_gl.glBindTexture(target, (unsigned)prev_tex);
	}
	unsigned err = bili_gl.glGetError ? bili_gl.glGetError() : 0;
	if (!err) err = e1;
	if (switched && bili_tls_ctx && bili_tls_ctx->osmesa && p_OSMesaMakeCurrent)
		p_OSMesaMakeCurrent(bili_tls_ctx->osmesa, bili_tls_ctx->window, 0x1908, 16, 16);
	if (packed) free(packed);
	bili_gl.CVPixelBufferUnlockBaseAddress(sourceImage, 1);

	id tobj = ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)cls_BiliCVTex, sel_registerName("alloc")), sel_registerName("init"));
	if (!tobj) {
		if (gltex && bili_gl.glDeleteTextures) bili_gl.glDeleteTextures(1, &gltex);
		return -6662;
	}
	((id (*)(id, SEL))objc_msgSend)((id)textureCache, sel_registerName("retain"));
	if (bili_gl.CFRetain) bili_gl.CFRetain(sourceImage);
	pthread_mutex_lock(&bili_lock);
	int tslot = -1;
	for (int i = 0; i < MAX_CV_TEX; i++) {
		if (bili_cv_texs[i].obj == nil) {
			bili_cv_texs[i].obj = tobj;
			bili_cv_texs[i].cache_obj = (id)textureCache;
			bili_cv_texs[i].ctx = ctx;
			bili_cv_texs[i].pb = sourceImage;
			bili_cv_texs[i].tex = gltex;
			bili_cv_texs[i].target = target;
			bili_cv_texs[i].format = format;
			bili_cv_texs[i].w = width;
			bili_cv_texs[i].h = height;
			tslot = i;
			break;
		}
	}
	pthread_mutex_unlock(&bili_lock);
	*textureOut = (void *)tobj;
	if (log_n < 6 || err != 0) {
		say("bili-cv: CreateTextureFromImage #%d ctx=%p(api=%lu) pfmt=0x%x pl=%zu %dx%d str=%zu(rb=%zu) ifmt=0x%x fmt=0x%x type=0x%x -> tex=%u err=0x%x\n",
		    log_n, (void *)ctx, target_ce ? target_ce->api : 0, pfmt, planeIndex, width, height, stride, row_bytes,
		    internalFormat, format, type, gltex, err);
	}
	log_n++;
	return 0;
}

static void
wrap_CVOpenGLESTextureCacheFlush(void *textureCache, uint64_t options)
{
	(void)options;
	if (!textureCache)
		return;
	struct bili_cv_cache_ent *ce = NULL;
	id ctx = nil;
	pthread_mutex_lock(&bili_lock);
	for (int i = 0; i < 32; i++) {
		if (bili_cv_caches[i].obj == (id)textureCache) {
			ce = &bili_cv_caches[i];
			ctx = ce->ctx;
			break;
		}
	}
	pthread_mutex_unlock(&bili_lock);
	if (ce && ctx && bili_tls_ctx != NULL && bili_tls_ctx->obj == ctx) {
		bili_sync_all_dirty(bili_tls_ctx);
		bili_cv_flush_pending(ce);
	}
}

static unsigned
wrap_CVOpenGLESTextureGetTarget(void *image)
{
	unsigned t = GL_TEXTURE_2D;
	pthread_mutex_lock(&bili_lock);
	for (int i = 0; i < MAX_CV_TEX; i++) {
		if (bili_cv_texs[i].obj == (id)image) { t = bili_cv_texs[i].target; break; }
	}
	pthread_mutex_unlock(&bili_lock);
	return t;
}

static unsigned
wrap_CVOpenGLESTextureGetName(void *image)
{
	unsigned name = 0;
	pthread_mutex_lock(&bili_lock);
	for (int i = 0; i < MAX_CV_TEX; i++) {
		if (bili_cv_texs[i].obj == (id)image) { name = bili_cv_texs[i].tex; break; }
	}
	pthread_mutex_unlock(&bili_lock);
	return name;
}

static unsigned char
wrap_CVOpenGLESTextureIsFlipped(void *image)
{
	(void)image;
	return 1;
}

static void
wrap_CVOpenGLESTextureGetCleanTexCoords(void *image, float lowerLeft[2], float lowerRight[2],
    float upperRight[2], float upperLeft[2])
{
	(void)image;
	if (lowerLeft)  { lowerLeft[0]  = 0.0f; lowerLeft[1]  = 1.0f; }
	if (lowerRight) { lowerRight[0] = 1.0f; lowerRight[1] = 1.0f; }
	if (upperRight) { upperRight[0] = 1.0f; upperRight[1] = 0.0f; }
	if (upperLeft)  { upperLeft[0]  = 0.0f; upperLeft[1]  = 0.0f; }
}

/* ---- GL hooks ---- */

static void
wrap_glBindFramebuffer(unsigned target, unsigned framebuffer)
{
	static int log_n = 0;
	struct bili_ctx_ent *c = bili_tls_ctx;
	if (c && (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER)) {
		if (c->cur_fbo != 0 && c->cur_fbo != framebuffer) {
			bili_sync_fbo(c, c->cur_fbo);
		}
		c->cur_fbo = framebuffer;
	}
	if (log_n++ < 0)
		say("bili-gl: glBindFramebuffer(0x%x, %u) ctx=%p\n", target, framebuffer, c ? (void *)c->obj : NULL);
	if (bili_gl.glBindFramebuffer)
		bili_gl.glBindFramebuffer(target, framebuffer);
}

static void
wrap_glFramebufferTexture2D(unsigned target, unsigned attachment, unsigned textarget, unsigned texture, int level)
{
	static int log_n = 0;
	struct bili_ctx_ent *c = bili_tls_ctx;
	if (c && attachment == GL_COLOR_ATTACHMENT0 && (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER)) {
		unsigned fbo = c->cur_fbo;
		if (fbo != 0) {
			bili_sync_fbo(c, fbo);
			id cvobj = nil;
			if (texture != 0) {
				pthread_mutex_lock(&bili_lock);
				for (int i = 0; i < MAX_CV_TEX; i++) {
					if (bili_cv_texs[i].tex == texture && bili_cv_texs[i].ctx == c->obj) {
						cvobj = bili_cv_texs[i].obj;
						break;
					}
				}
				pthread_mutex_unlock(&bili_lock);
			}
			struct bili_fbo_bind *slot = NULL;
			for (int i = 0; i < MAX_FBO_TRACK; i++) {
				if (c->fbos[i].fbo == fbo) { slot = &c->fbos[i]; break; }
				if (!slot && c->fbos[i].fbo == 0) slot = &c->fbos[i];
			}
			if (slot) {
				slot->fbo = fbo;
				slot->tex = texture;
				slot->cvtex_obj = cvobj;
				slot->dirty = 0;
			}
			if (log_n++ < 0)
				say("bili-gl: glFramebufferTexture2D fbo=%u tex=%u cvtex=%p\n", fbo, texture, (void *)cvobj);
		}
	}
	if (bili_gl.glFramebufferTexture2D)
		bili_gl.glFramebufferTexture2D(target, attachment, textarget, texture, level);
}

static void
wrap_glFramebufferRenderbuffer(unsigned target, unsigned attachment, unsigned rbtarget, unsigned rb)
{
	static int log_n = 0;
	if (log_n++ < 0)
		say("bili-gl: glFramebufferRenderbuffer(0x%x, 0x%x, rb=%u)\n", target, attachment, rb);
	if (bili_gl.glFramebufferRenderbuffer)
		bili_gl.glFramebufferRenderbuffer(target, attachment, rbtarget, rb);
}

static int bili_video_tex_logs = 0;

static void
wrap_glPixelStorei(unsigned pname, int param)
{
	static int n = 0;
	if (bili_gl.glPixelStorei)
		bili_gl.glPixelStorei(pname, param);
	unsigned err = bili_gl.glGetError ? bili_gl.glGetError() : 0;
	if (err != 0) {
		n++;
		say("bili-gl: glPixelStorei(0x%x, %d) ctx=%p err=0x%x\n", pname, param, bili_tls_ctx ? (void *)bili_tls_ctx->obj : NULL, err);
	}
}

static void
wrap_glTexImage2D(unsigned target, int level, int ifmt, int w, int h, int border, unsigned fmt, unsigned type, const void *pixels)
{
	static int log_n = 0;
	struct bili_ctx_ent *c = bili_tls_ctx;
	if (bili_gl.glTexImage2D)
		bili_gl.glTexImage2D(target, level, ifmt, w, h, border, fmt, type, pixels);
	unsigned err = bili_gl.glGetError ? bili_gl.glGetError() : 0;
	if (err != 0) {
		log_n++;
		if (c && c->api == 2) bili_video_tex_logs++;
		const uint8_t *p = (const uint8_t *)pixels;
		say("bili-gl: glTexImage2D #%d ctx=%p(api=%lu) %dx%d ifmt=0x%x fmt=0x%x type=0x%x px=%p (%u,%u,%u,%u) err=0x%x\n",
		    log_n, c ? (void *)c->obj : NULL, c ? c->api : 0, w, h, ifmt, fmt, type, pixels,
		    p ? p[0] : 0, p ? p[1] : 0, p ? p[2] : 0, p ? p[3] : 0, err);
	}
}

static void
wrap_glTexSubImage2D(unsigned target, int level, int xoff, int yoff, int w, int h, unsigned fmt, unsigned type, const void *pixels)
{
	static int log_n = 0;
	struct bili_ctx_ent *c = bili_tls_ctx;
	if (bili_gl.glTexSubImage2D)
		bili_gl.glTexSubImage2D(target, level, xoff, yoff, w, h, fmt, type, pixels);
	unsigned err = bili_gl.glGetError ? bili_gl.glGetError() : 0;
	if (err != 0) {
		log_n++;
		if (c && c->api == 2) bili_video_tex_logs++;
		const uint8_t *p = (const uint8_t *)pixels;
		say("bili-gl: glTexSubImage2D #%d ctx=%p(api=%lu) (%d,%d) %dx%d fmt=0x%x type=0x%x px=%p (%u,%u,%u,%u) err=0x%x\n",
		    log_n, c ? (void *)c->obj : NULL, c ? c->api : 0, xoff, yoff, w, h, fmt, type, pixels,
		    p ? p[0] : 0, p ? p[1] : 0, p ? p[2] : 0, p ? p[3] : 0, err);
	}
}

static void
wrap_glViewport(int x, int y, int w, int h)
{
	static int log_n = 0;
	struct bili_ctx_ent *c = bili_tls_ctx;
	if (0 && c && c->api == 2 && log_n < 0) {
		log_n++;
		say("bili-gl: glViewport(%d, %d, %d, %d) ctx=%p fbo=%u\n", x, y, w, h, (void *)c->obj, c->cur_fbo);
	}
	if (bili_gl.glViewport)
		bili_gl.glViewport(x, y, w, h);
}

static void
wrap_glFlush(void)
{
	if (bili_tls_ctx) bili_sync_all_dirty(bili_tls_ctx);
	if (bili_gl.glFlush) bili_gl.glFlush();
}

static void
wrap_glFinish(void)
{
	if (bili_tls_ctx) bili_sync_all_dirty(bili_tls_ctx);
	if (bili_gl.glFinish) bili_gl.glFinish();
}

static unsigned
wrap_glCreateProgram(void)
{
	static int n = 0;
	unsigned p = bili_gl.glCreateProgram ? bili_gl.glCreateProgram() : 0;
	void *cur = p_OSMesaGetCurrentContext ? p_OSMesaGetCurrentContext() : NULL;
	if (p == 0)
		say("bili-gl: glCreateProgram() -> %u (osmesa=%p)\n", p, cur);
	return p;
}

static void
wrap_glShaderSource(unsigned shader, int count, const char *const *strings, const int *lengths)
{
	static int logged = 0;
	if (0 && logged < 0 && strings && count > 0) {
		logged++;
		char snippet[1800] = "";
		int off = 0;
		for (int i = 0; i < count && off < (int)sizeof(snippet) - 2; i++) {
			if (!strings[i]) continue;
			int len = (lengths && lengths[i] >= 0) ? lengths[i] : (int)strlen(strings[i]);
			int cp = len;
			if (cp > (int)sizeof(snippet) - 1 - off) cp = (int)sizeof(snippet) - 1 - off;
			memcpy(snippet + off, strings[i], (size_t)cp);
			off += cp;
		}
		snippet[off] = 0;
		for (int i = 0; i < off; i++) if (snippet[i] == '\n' || snippet[i] == '\r') snippet[i] = ' ';
		say("bili-gl: glShaderSource(%u): %s\n", shader, snippet);
	}
	if (bili_gl.glShaderSource)
		bili_gl.glShaderSource(shader, count, strings, lengths);
}

static void
wrap_glCompileShader(unsigned shader)
{
	static int logged = 0;
	if (bili_gl.glCompileShader)
		bili_gl.glCompileShader(shader);
	int ok = 0;
	if (bili_gl.glGetShaderiv)
		bili_gl.glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		logged++;
		char err[256] = "";
		if (!ok && bili_gl.glGetShaderInfoLog)
			bili_gl.glGetShaderInfoLog(shader, sizeof(err), NULL, err);
		say("bili-gl: glCompileShader(%u) -> ok=%d %s\n", shader, ok, err);
	}
}

static void
wrap_glLinkProgram(unsigned prog)
{
	static int logged = 0;
	if (bili_gl.glLinkProgram)
		bili_gl.glLinkProgram(prog);
	int ok = 0;
	if (bili_gl.glGetProgramiv)
		bili_gl.glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		logged++;
		char err[256] = "";
		if (!ok && bili_gl.glGetProgramInfoLog)
			bili_gl.glGetProgramInfoLog(prog, sizeof(err), NULL, err);
		say("bili-gl: glLinkProgram(%u) -> ok=%d %s\n", prog, ok, err);
	}
}

static void
wrap_glDrawArrays(unsigned mode, int first, int count)
{
	static int n = 0;
	struct bili_ctx_ent *c = bili_tls_ctx;
	if (c && c->cur_fbo != 0) {
		for (int i = 0; i < MAX_FBO_TRACK; i++) {
			if (c->fbos[i].fbo == c->cur_fbo && c->fbos[i].cvtex_obj != nil) {
				c->fbos[i].dirty = 1;
				break;
			}
		}
	}
	if (n++ < 0)
		say("bili-gl: glDrawArrays(mode=0x%x first=%d count=%d) fbo=%u\n", mode, first, count, c ? c->cur_fbo : 0);
	if (bili_gl.glDrawArrays)
		bili_gl.glDrawArrays(mode, first, count);
}

static void
wrap_glDrawElements(unsigned mode, int count, unsigned type, const void *indices)
{
	static int n = 0;
	struct bili_ctx_ent *c = bili_tls_ctx;
	if (c && c->cur_fbo != 0) {
		for (int i = 0; i < MAX_FBO_TRACK; i++) {
			if (c->fbos[i].fbo == c->cur_fbo && c->fbos[i].cvtex_obj != nil) {
				c->fbos[i].dirty = 1;
				break;
			}
		}
	}
	if (n++ < 0)
		say("bili-gl: glDrawElements(mode=0x%x count=%d type=0x%x) fbo=%u\n", mode, count, type, c ? c->cur_fbo : 0);
	if (bili_gl.glDrawElements)
		bili_gl.glDrawElements(mode, count, type, indices);
}

static void
wrap_gl_noop_discard(unsigned target, int num, const unsigned *att)
{
	(void)target; (void)num; (void)att;
}

static void
wrap_gl_noop_void(void)
{
}

static void
wrap_gl_noop_str(int len, const char *marker)
{
	(void)len; (void)marker;
}

/* ---- VideoToolbox block (force IJKPlayer FFmpeg software decode) ---- */

static unsigned char
wrap_VTIsHardwareDecodeSupported(uint32_t codecType)
{
	static int n = 0;
	if (n++ < 20) {
		say("bili-vt: VTIsHardwareDecodeSupported(0x%08x '%c%c%c%c') -> 0\n",
		    codecType,
		    (char)((codecType >> 24) & 0xff), (char)((codecType >> 16) & 0xff),
		    (char)((codecType >> 8) & 0xff), (char)(codecType & 0xff));
	}
	return 0;
}

static int
wrap_VTDecompressionSessionCreate(const void *allocator, const void *fmtDesc,
    const void *decSpec, const void *imgAttr, const void *outCb, void **sessionOut)
{
	(void)allocator; (void)decSpec; (void)imgAttr; (void)outCb;
	static uint32_t (*p_subtype)(const void *) = NULL;
	static int inited = 0;
	if (!inited) {
		inited = 1;
		void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY);
		if (cm) p_subtype = (uint32_t (*)(const void *))dlsym(cm, "CMFormatDescriptionGetMediaSubType");
	}
	uint32_t codec = (fmtDesc && p_subtype) ? p_subtype(fmtDesc) : 0;
	say("bili-vt: VTDecompressionSessionCreate(codec=0x%08x '%c%c%c%c') -> -12910\n",
	    codec,
	    (char)((codec >> 24) & 0xff), (char)((codec >> 16) & 0xff),
	    (char)((codec >> 8) & 0xff), (char)(codec & 0xff));
	if (sessionOut) *sessionOut = NULL;
	return -12910;
}

static void *
bili_resolve_cv(const char *name)
{
	if (!name) return NULL;
	if (strcmp(name, "CVOpenGLESTextureCacheCreate") == 0) return (void *)wrap_CVOpenGLESTextureCacheCreate;
	if (strcmp(name, "CVOpenGLESTextureCacheCreateTextureFromImage") == 0) return (void *)wrap_CVOpenGLESTextureCacheCreateTextureFromImage;
	if (strcmp(name, "CVOpenGLESTextureCacheFlush") == 0) return (void *)wrap_CVOpenGLESTextureCacheFlush;
	if (strcmp(name, "CVOpenGLESTextureGetTarget") == 0) return (void *)wrap_CVOpenGLESTextureGetTarget;
	if (strcmp(name, "CVOpenGLESTextureGetName") == 0) return (void *)wrap_CVOpenGLESTextureGetName;
	if (strcmp(name, "CVOpenGLESTextureIsFlipped") == 0) return (void *)wrap_CVOpenGLESTextureIsFlipped;
	if (strcmp(name, "CVOpenGLESTextureGetCleanTexCoords") == 0) return (void *)wrap_CVOpenGLESTextureGetCleanTexCoords;
	return NULL;
}

static void *
bili_resolve_gl(const char *name)
{
	if (!name || !osmesa_handle)
		return NULL;
	if (strcmp(name, "glCreateProgram") == 0) return (void *)wrap_glCreateProgram;
	if (strcmp(name, "glShaderSource") == 0) return (void *)wrap_glShaderSource;
	if (strcmp(name, "glCompileShader") == 0) return (void *)wrap_glCompileShader;
	if (strcmp(name, "glLinkProgram") == 0) return (void *)wrap_glLinkProgram;
	if (strcmp(name, "glDrawArrays") == 0) return (void *)wrap_glDrawArrays;
	if (strcmp(name, "glDrawElements") == 0) return (void *)wrap_glDrawElements;
	if (strcmp(name, "glBindFramebuffer") == 0 || strcmp(name, "glBindFramebufferOES") == 0)
		return (void *)wrap_glBindFramebuffer;
	if (strcmp(name, "glFramebufferTexture2D") == 0 || strcmp(name, "glFramebufferTexture2DOES") == 0)
		return (void *)wrap_glFramebufferTexture2D;
	if (strcmp(name, "glFramebufferRenderbuffer") == 0 || strcmp(name, "glFramebufferRenderbufferOES") == 0)
		return (void *)wrap_glFramebufferRenderbuffer;
	if (strcmp(name, "glTexImage2D") == 0) return (void *)wrap_glTexImage2D;
	if (strcmp(name, "glTexSubImage2D") == 0) return (void *)wrap_glTexSubImage2D;
	if (strcmp(name, "glPixelStorei") == 0) return (void *)wrap_glPixelStorei;
	if (strcmp(name, "glViewport") == 0) return (void *)wrap_glViewport;
	if (strcmp(name, "glFlush") == 0) return (void *)wrap_glFlush;
	if (strcmp(name, "glFinish") == 0) return (void *)wrap_glFinish;
	if (strcmp(name, "glDiscardFramebufferEXT") == 0) return (void *)wrap_gl_noop_discard;
	if (strcmp(name, "glPushGroupMarkerEXT") == 0 || strcmp(name, "glInsertEventMarkerEXT") == 0)
		return (void *)wrap_gl_noop_str;
	if (strcmp(name, "glPopGroupMarkerEXT") == 0) return (void *)wrap_gl_noop_void;

	void *fn = dlsym(osmesa_handle, name);
	if (!fn && p_OSMesaGetProcAddress)
		fn = p_OSMesaGetProcAddress(name);
	if (!fn) {
		size_t len = strlen(name);
		char buf[128];
		if (len > 4 && len < sizeof(buf)) {
			if (strcmp(name + len - 3, "OES") == 0 || strcmp(name + len - 3, "EXT") == 0) {
				memcpy(buf, name, len - 3);
				buf[len - 3] = '\0';
				fn = dlsym(osmesa_handle, buf);
				if (!fn && p_OSMesaGetProcAddress)
					fn = p_OSMesaGetProcAddress(buf);
			}
		}
	}
	return fn;
}

static void *
bili_dlsym(void *handle, const char *symbol)
{
	if (symbol) {
		if (strncmp(symbol, "gl", 2) == 0) {
			void *fn = bili_resolve_gl(symbol);
			if (fn) return fn;
		} else if (strncmp(symbol, "CVOpenGLESTexture", 17) == 0) {
			void *fn = bili_resolve_cv(symbol);
			if (fn) return fn;
		} else if (strcmp(symbol, "VTIsHardwareDecodeSupported") == 0) {
			return (void *)wrap_VTIsHardwareDecodeSupported;
		} else if (strcmp(symbol, "VTDecompressionSessionCreate") == 0) {
			return (void *)wrap_VTDecompressionSessionCreate;
		}
	}
	return real_dlsym ? real_dlsym(handle, symbol) : NULL;
}

static void
bili_rebind_image(const struct mach_header *mh, intptr_t slide)
{
	Dl_info dli = {0};
	if (dladdr(mh, &dli) && dli.dli_fname) {
		if (strstr(dli.dli_fname, "OSMesa") || strstr(dli.dli_fname, "lmi-metal-inject") ||
		    strstr(dli.dli_fname, "libhakios") || strstr(dli.dli_fname, "libredwood") ||
		    strstr(dli.dli_fname, "OpenGLES") || strstr(dli.dli_fname, "libSystem") ||
		    strstr(dli.dli_fname, "/usr/lib/")) {
			return;
		}
	}
	if (mh->magic != MH_MAGIC_64)
		return;

	const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
	uintptr_t cur = (uintptr_t)mh64 + sizeof(struct mach_header_64);
	const struct segment_command_64 *linkedit_seg = NULL;
	const struct symtab_command *symtab_cmd = NULL;
	const struct dysymtab_command *dysymtab_cmd = NULL;

	for (uint32_t i = 0; i < mh64->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)cur;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
			if (strcmp(seg->segname, SEG_LINKEDIT) == 0)
				linkedit_seg = seg;
		} else if (lc->cmd == LC_SYMTAB) {
			symtab_cmd = (const struct symtab_command *)lc;
		} else if (lc->cmd == LC_DYSYMTAB) {
			dysymtab_cmd = (const struct dysymtab_command *)lc;
		}
		cur += lc->cmdsize;
	}
	if (!linkedit_seg || !symtab_cmd || !dysymtab_cmd || dysymtab_cmd->nindirectsyms == 0) {
		return;
	}

	uintptr_t linkedit_base = (uintptr_t)slide + linkedit_seg->vmaddr - linkedit_seg->fileoff;
	const struct nlist_64 *symtab = (const struct nlist_64 *)(linkedit_base + symtab_cmd->symoff);
	const char *strtab = (const char *)(linkedit_base + symtab_cmd->stroff);
	const uint32_t *indirect_symtab = (const uint32_t *)(linkedit_base + dysymtab_cmd->indirectsymoff);

	bool is_app_img = (dli.dli_fname && strstr(dli.dli_fname, ".app/") != NULL);
	unsigned rebound = 0;
	cur = (uintptr_t)mh64 + sizeof(struct mach_header_64);
	for (uint32_t i = 0; i < mh64->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)cur;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
			if (strcmp(seg->segname, SEG_DATA) == 0 || strcmp(seg->segname, "__DATA_CONST") == 0 ||
			    strcmp(seg->segname, "__AUTH") == 0 || strcmp(seg->segname, "__AUTH_CONST") == 0) {
				const struct section_64 *secs = (const struct section_64 *)((uintptr_t)seg + sizeof(struct segment_command_64));
				for (uint32_t s = 0; s < seg->nsects; s++) {
					uint32_t st = secs[s].flags & SECTION_TYPE;
					if (st != S_NON_LAZY_SYMBOL_POINTERS && st != S_LAZY_SYMBOL_POINTERS)
						continue;
					const uint32_t *indirect_indices = indirect_symtab + secs[s].reserved1;
					void **bindings = (void **)((uintptr_t)slide + secs[s].addr);
					uint32_t count = (uint32_t)(secs[s].size / sizeof(void *));
					for (uint32_t j = 0; j < count; j++) {
						uint32_t symidx = indirect_indices[j];
						if (symidx == INDIRECT_SYMBOL_ABS || symidx == INDIRECT_SYMBOL_LOCAL ||
						    symidx == (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS) ||
						    symidx >= symtab_cmd->nsyms)
							continue;
						const char *sname = strtab + symtab[symidx].n_un.n_strx;
						void *rep = NULL;
						if (strcmp(sname, "_dlsym") == 0) {
							rep = (void *)bili_dlsym;
						} else if (strncmp(sname, "_gl", 3) == 0) {
							rep = bili_resolve_gl(sname + 1);
						} else if (strncmp(sname, "_CVOpenGLESTexture", 18) == 0) {
							rep = bili_resolve_cv(sname + 1);
						} else if (is_app_img && strcmp(sname, "_VTIsHardwareDecodeSupported") == 0) {
							rep = (void *)wrap_VTIsHardwareDecodeSupported;
						} else if (is_app_img && strcmp(sname, "_VTDecompressionSessionCreate") == 0) {
							rep = (void *)wrap_VTDecompressionSessionCreate;
						}
						if (rep && bindings[j] != rep) {
							uintptr_t addr = (uintptr_t)&bindings[j];
							uintptr_t page = addr & ~(uintptr_t)0x3fff;
							vm_protect(mach_task_self(), page, 0x4000, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
							bindings[j] = rep;
							rebound++;
						}
					}
				}
			}
		}
		cur += lc->cmdsize;
	}
	if (rebound > 10 && dli.dli_fname && strstr(dli.dli_fname, ".app/") && !strstr(dli.dli_fname, ".framework/")) {
		const char *base = strrchr(dli.dli_fname, '/') ? strrchr(dli.dli_fname, '/') + 1 : dli.dli_fname;
		say("bili-rebind: %s rebound %u GL/CV symbols\n", base, rebound);
	}
}

static void
lmi_crash_sig(int sig, siginfo_t *info, void *ctx)
{
	(void)ctx;
	void *frames[24];
	int n = backtrace(frames, 24);
	say("CRASH sig=%d addr=%p n=%d\n", sig, info ? info->si_addr : NULL, n);
	for (int i = 0; i < n; i++) {
		Dl_info d = {0};
		dladdr(frames[i], &d);
		const char *fn = d.dli_fname ? (strrchr(d.dli_fname, '/') ? strrchr(d.dli_fname, '/') + 1 : d.dli_fname) : "?";
		say("  #%d %p %s!%s + 0x%lx (fbase+0x%lx)\n",
		    i, frames[i], fn, d.dli_sname ? d.dli_sname : "?",
		    d.dli_saddr ? (unsigned long)((uintptr_t)frames[i] - (uintptr_t)d.dli_saddr) : 0UL,
		    d.dli_fbase ? (unsigned long)((uintptr_t)frames[i] - (uintptr_t)d.dli_fbase) : 0UL);
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static void
lmi_install_crash_handler(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = lmi_crash_sig;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGSEGV, &sa, NULL);
}

static void
setup_bili_gl(void)
{
	real_dlsym = dlsym;
	osmesa_handle = dlopen("/redwood/lib/libOSMesa.8.dylib", RTLD_NOW | RTLD_GLOBAL);
	say("bili-eagl: dlopen libOSMesa.8.dylib -> %p (%s)\n", osmesa_handle, osmesa_handle ? "ok" : (dlerror() ?: "?"));
	if (!osmesa_handle)
		return;
	p_OSMesaCreateContextAttribs = dlsym(osmesa_handle, "OSMesaCreateContextAttribs");
	p_OSMesaMakeCurrent = dlsym(osmesa_handle, "OSMesaMakeCurrent");
	p_OSMesaDestroyContext = dlsym(osmesa_handle, "OSMesaDestroyContext");
	p_OSMesaGetCurrentContext = dlsym(osmesa_handle, "OSMesaGetCurrentContext");
	p_OSMesaGetProcAddress = dlsym(osmesa_handle, "OSMesaGetProcAddress");

	bili_gl.glGetIntegerv = dlsym(osmesa_handle, "glGetIntegerv");
	bili_gl.glGetError = dlsym(osmesa_handle, "glGetError");
	bili_gl.glGenFramebuffers = dlsym(osmesa_handle, "glGenFramebuffers");
	bili_gl.glBindFramebuffer = dlsym(osmesa_handle, "glBindFramebuffer");
	bili_gl.glFramebufferTexture2D = dlsym(osmesa_handle, "glFramebufferTexture2D");
	bili_gl.glFramebufferRenderbuffer = dlsym(osmesa_handle, "glFramebufferRenderbuffer");
	bili_gl.glCheckFramebufferStatus = dlsym(osmesa_handle, "glCheckFramebufferStatus");
	bili_gl.glRenderbufferStorage = dlsym(osmesa_handle, "glRenderbufferStorage");
	bili_gl.glReadPixels = dlsym(osmesa_handle, "glReadPixels");
	bili_gl.glPixelStorei = dlsym(osmesa_handle, "glPixelStorei");
	bili_gl.glFlush = dlsym(osmesa_handle, "glFlush");
	bili_gl.glFinish = dlsym(osmesa_handle, "glFinish");
	bili_gl.glViewport = dlsym(osmesa_handle, "glViewport");
	bili_gl.glGenTextures = dlsym(osmesa_handle, "glGenTextures");
	bili_gl.glDeleteTextures = dlsym(osmesa_handle, "glDeleteTextures");
	bili_gl.glBindTexture = dlsym(osmesa_handle, "glBindTexture");
	bili_gl.glTexParameteri = dlsym(osmesa_handle, "glTexParameteri");
	bili_gl.glTexImage2D = dlsym(osmesa_handle, "glTexImage2D");
	bili_gl.glTexSubImage2D = dlsym(osmesa_handle, "glTexSubImage2D");
	bili_gl.glShaderSource = dlsym(osmesa_handle, "glShaderSource");
	bili_gl.glCompileShader = dlsym(osmesa_handle, "glCompileShader");
	bili_gl.glGetShaderiv = dlsym(osmesa_handle, "glGetShaderiv");
	bili_gl.glGetShaderInfoLog = dlsym(osmesa_handle, "glGetShaderInfoLog");
	bili_gl.glCreateProgram = dlsym(osmesa_handle, "glCreateProgram");
	bili_gl.glLinkProgram = dlsym(osmesa_handle, "glLinkProgram");
	bili_gl.glGetProgramiv = dlsym(osmesa_handle, "glGetProgramiv");
	bili_gl.glGetProgramInfoLog = dlsym(osmesa_handle, "glGetProgramInfoLog");
	bili_gl.glDrawArrays = dlsym(osmesa_handle, "glDrawArrays");
	bili_gl.glDrawElements = dlsym(osmesa_handle, "glDrawElements");

	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
	if (cf) {
		bili_gl.CFRelease = dlsym(cf, "CFRelease");
		bili_gl.CFRetain = dlsym(cf, "CFRetain");
	}
	void *ios = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_LAZY);
	if (ios) {
		bili_gl.IOSurfaceCreate = dlsym(ios, "IOSurfaceCreate");
		bili_gl.IOSurfaceLock = dlsym(ios, "IOSurfaceLock");
		bili_gl.IOSurfaceUnlock = dlsym(ios, "IOSurfaceUnlock");
		bili_gl.IOSurfaceGetBaseAddress = dlsym(ios, "IOSurfaceGetBaseAddress");
		bili_gl.IOSurfaceGetBytesPerRow = dlsym(ios, "IOSurfaceGetBytesPerRow");
	}
	void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY);
	if (cv) {
		bili_gl.CVPixelBufferLockBaseAddress = dlsym(cv, "CVPixelBufferLockBaseAddress");
		bili_gl.CVPixelBufferUnlockBaseAddress = dlsym(cv, "CVPixelBufferUnlockBaseAddress");
		bili_gl.CVPixelBufferIsPlanar = dlsym(cv, "CVPixelBufferIsPlanar");
		bili_gl.CVPixelBufferGetPlaneCount = dlsym(cv, "CVPixelBufferGetPlaneCount");
		bili_gl.CVPixelBufferGetBaseAddress = dlsym(cv, "CVPixelBufferGetBaseAddress");
		bili_gl.CVPixelBufferGetBytesPerRow = dlsym(cv, "CVPixelBufferGetBytesPerRow");
		bili_gl.CVPixelBufferGetBaseAddressOfPlane = dlsym(cv, "CVPixelBufferGetBaseAddressOfPlane");
		bili_gl.CVPixelBufferGetBytesPerRowOfPlane = dlsym(cv, "CVPixelBufferGetBytesPerRowOfPlane");
		bili_gl.CVPixelBufferGetPixelFormatType = dlsym(cv, "CVPixelBufferGetPixelFormatType");
	}

	Class ns = objc_getClass("NSObject");
	if (ns) {
		cls_BiliCVCache = objc_allocateClassPair(ns, "BiliCVCache", 0);
		if (cls_BiliCVCache) {
			class_addMethod(cls_BiliCVCache, sel_registerName("dealloc"), (IMP)bili_cv_cache_dealloc, "v@:");
			objc_registerClassPair(cls_BiliCVCache);
		}
		cls_BiliCVTex = objc_allocateClassPair(ns, "BiliCVTex", 0);
		if (cls_BiliCVTex) {
			class_addMethod(cls_BiliCVTex, sel_registerName("dealloc"), (IMP)bili_cv_tex_dealloc, "v@:");
			objc_registerClassPair(cls_BiliCVTex);
		}
	}

	dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", RTLD_NOW);
	Class cls = objc_getClass("EAGLContext");
	if (cls) {
		struct { const char *s; IMP f; bool is_cls; } hooks[] = {
			{ "initWithAPI:", (IMP)bili_eagl_init, false },
			{ "initWithAPI:properties:", (IMP)bili_eagl_init_props, false },
			{ "initWithAPI:sharegroup:", (IMP)bili_eagl_init_sg, false },
			{ "API", (IMP)bili_eagl_api, false },
			{ "sharegroup", (IMP)bili_eagl_sharegroup, false },
			{ "dealloc", (IMP)bili_eagl_dealloc, false },
			{ "renderbufferStorage:fromDrawable:", (IMP)bili_eagl_rb_storage, false },
			{ "presentRenderbuffer:", (IMP)bili_eagl_present, false },
			{ "setCurrentContext:", (IMP)bili_eagl_set_cur, true },
			{ "currentContext", (IMP)bili_eagl_cur, true },
		};
		for (unsigned i = 0; i < sizeof(hooks) / sizeof(hooks[0]); i++) {
			SEL sel = sel_registerName(hooks[i].s);
			Method m = hooks[i].is_cls ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
			if (m) method_setImplementation(m, hooks[i].f);
		}
		say("bili-eagl: EAGLContext hooks installed\n");
	}
	_dyld_register_func_for_add_image(bili_rebind_image);
}

static bool
third_party(void)
{
	char path[1024];
	uint32_t size = sizeof(path);

	if (_NSGetExecutablePath(path, &size) != 0) {
		return false;
	}
	return strstr(path, ".app/") != NULL &&
	    strncmp(path, "/Applications/", 14) != 0 &&
	    strncmp(path, "/System/", 8) != 0 &&
	    strncmp(path, "/usr/", 5) != 0;
}

static bool
metal_listed(const char *want, const char *list, char separator)
{
	size_t n = strlen(want);

	for (const char *p = list; p != NULL && *p != '\0';) {
		const char *end = strchr(p, separator);
		size_t len = end != NULL ? (size_t)(end - p) : strlen(p);

		while (len != 0 && (*p == ' ' || *p == '\t')) {
			p++;
			len--;
		}
		while (len != 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r' || p[len - 1] == '\n')) {
			len--;
		}
		if (len == n && strncmp(p, want, n) == 0) {
			return true;
		}
		if (end == NULL) {
			break;
		}
		p = end + 1;
	}
	return false;
}

__attribute__((constructor))
static void
metal_for_allowed(void)
{
	char path[1024], args[1024] = "", apps[1024] = "", file[4096] = "", bundle_id[256] = "";
	uint32_t path_size = sizeof(path);
	size_t args_size = sizeof(args) - 1;
	const char *a;
	int fd;
	bool mrui = getprogname() != NULL && strcmp(getprogname(), "MediaRemoteUI") == 0;

	(void)sysctlbyname("kern.bootargs", args, &args_size, NULL, 0);
	mrui = mrui && strstr(args, "mrui_metal=1") != NULL;
	if ((!third_party() && !mrui) || _NSGetExecutablePath(path, &path_size) != 0 || strstr(path, ".appex/") != NULL) {
		return;
	}
	if ((a = strstr(args, "metal_apps=")) != NULL) {
		size_t k = 0;

		for (a += 11; *a != '\0' && *a != ' ' && k < sizeof(apps) - 1; a++) {
			apps[k++] = *a;
		}
		apps[k] = '\0';
	} else {
		strcpy(apps, "*");
	}
	if ((fd = open(METAL_APPS_FILE, O_RDONLY)) >= 0) {
		ssize_t got = read(fd, file, sizeof(file) - 1);

		file[got > 0 ? got : 0] = '\0';
		close(fd);
	}
	bool flutter = false;

	if (strstr(args, "metal_flutter=1") != NULL) {
		char framework[sizeof(path) + 48];
		const char *slash = strrchr(path, '/');

		if (slash != NULL) {
			snprintf(framework, sizeof(framework), "%.*s/Frameworks/Flutter.framework/Flutter", (int)(slash - path), path);
			flutter = access(framework, F_OK) == 0;
		}
	}
	if (apps[0] == '\0' && file[0] == '\0' && !flutter && !mrui) {
		return;
	}

	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_NOW);
	void *(*main_bundle)(void) = cf ? (void *(*)(void))dlsym(cf, "CFBundleGetMainBundle") : NULL;
	const void *(*identifier)(void *) = cf ? (const void *(*)(void *))dlsym(cf, "CFBundleGetIdentifier") : NULL;
	bool (*c_string)(const void *, char *, long, uint32_t) =
	    cf ? (bool (*)(const void *, char *, long, uint32_t))dlsym(cf, "CFStringGetCString") : NULL;
	void *bundle = main_bundle ? main_bundle() : NULL;
	const void *bid = bundle && identifier ? identifier(bundle) : NULL;

	if (bid == NULL || c_string == NULL ||
	    !c_string(bid, bundle_id, sizeof(bundle_id), 0x08000100)) {
		say("metal: no bundle ID; not allowed\n");
		return;
	}
	bool everyone = metal_listed("*", apps, ',') || metal_listed("*", file, '\n');
	char refused[260];

	snprintf(refused, sizeof(refused), "-%s", bundle_id);
	if (mrui) {
		say("metal: %s (mrui_metal=1): allowed\n", bundle_id);
	} else if (everyone && (metal_listed(refused, apps, ',') || metal_listed(refused, file, '\n'))) {
		say("metal: %s excluded by -%s\n", bundle_id, bundle_id);
		return;
	} else if (everyone) {
		say("metal: %s (metal_apps=*): allowed\n", bundle_id);
	} else if (!metal_listed(bundle_id, apps, ',') && !metal_listed(bundle_id, file, '\n')) {
		if (!flutter) {
			return;
		}
		say("metal: %s (Flutter): allowed\n", bundle_id);
	}

	void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
	void (*add)(id) = metal ? (void (*)(id))dlsym(metal, "MTLAddDevice") : NULL;
	id (*system_default)(void) = metal ? (id (*)(void))dlsym(metal, "MTLCreateSystemDefaultDevice") : NULL;
	void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
	void *(*matching)(const char *) = iokit ? (void *(*)(const char *))dlsym(iokit, "IOServiceMatching") : NULL;
	unsigned (*service_of)(unsigned, void *) = iokit ? (unsigned (*)(unsigned, void *))dlsym(iokit, "IOServiceGetMatchingService") : NULL;
	Class device_class;
	unsigned service;
	id device;

	if (add == NULL || system_default == NULL || matching == NULL || service_of == NULL) {
		say("metal: %s missing Metal/IOKit symbols\n", bundle_id);
		return;
	}
	id found = system_default();
	if (found != nil) {
		((void (*)(id, SEL))objc_msgSend)(found, sel_registerName("release"));
		return;
	}
	if (dlopen(METAL_DRIVER, RTLD_NOW) == NULL || (device_class = objc_getClass("AliothMetalDevice")) == Nil) {
		say("metal: %s cannot load %s: %s\n", bundle_id, METAL_DRIVER, dlerror() ?: "no AliothMetalDevice");
		return;
	}
	if ((service = service_of(0, matching("IOAcceleratorES"))) == 0) {
		say("metal: %s no IOAcceleratorES service\n", bundle_id);
		return;
	}
	device = ((id (*)(id, SEL, unsigned))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)device_class,
	    sel_registerName("alloc")), sel_registerName("initWithAcceleratorPort:"), service);
	if (device == nil) {
		say("metal: %s initWithAcceleratorPort failed\n", bundle_id);
		return;
	}
	add(device);
	say("metal: %s registered AliothMetalDevice\n", bundle_id);
	if (!mrui) {
		lmi_install_crash_handler();
		setup_bili_gl();
	}
}
