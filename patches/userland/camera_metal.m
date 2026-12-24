/*
 * camera_metal: the camera's picture made on the GPU (cam_gpu=1), one THREAD PER CELL, as the processor's
 * own preview does it (camera_isp.c: preview_setup / preview_row).
 *
 * Why cells and not pixels: the first kernel here made one thread a pixel and read the sensor's 3x3 around
 * it -- the lens shading looked up per pixel, the colour matrix per pixel, and a 1504x1128 picture took
 * 90 ms. A cell is the sensor's 2x2: one lens-shading lookup, one colour matrix, four gamma lookups, and a
 * pixel of the picture is the cell nearest to it -- what preview_row() does. That is a quarter of the work
 * per cell and the same picture as the processor's, within a step of 8 bits.
 *
 * The layout it mirrors (camera_isp.c):
 *   crop():      the picture's part of the sensor (the whole 4:3, less the zoom), centred
 *   cell_places: which of the cell's four sites is R, which B (RGGB: 0 R, 3 B; BGGR: 3 R, 0 B ...)
 *   the cell's colour = each site's value, lens shaded by the 17x13 grid bilinearly at that cell
 *   the matrix and the gamma table's step (the same 4096-entry table the processor uses)
 *   NV12: BT.601 as nv12_pair() does it -- 16-bit fixed point for Y, and for the 2x2 chroma the four
 *         pixels' sums, 18 bits off, which is where the first version's colours went wrong.
 *
 * The white-balance and AE gains the processor folds into its matrix are passed in the matrix already.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <mach/mach_time.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>

#include "camera_isp.h"

#define LSC_GRID (LSC_W * LSC_H)

/* one dispatch's parameters */
struct Params {
	uint32_t raw_w, raw_h, raw_stride;
	uint32_t cw, ch;            /* the crop, in cells */
	uint32_t x0, y0;            /* its place in the sensor, in cells */
	uint32_t out_w, out_h;      /* the picture, in pixels */
	uint32_t black;
	uint32_t r_site, b_site;    /* which of the cell's four sites is red / blue (RGGB: 0 / 3) */
	uint32_t full;              /* 1: 420f (full range), 0: 420v */
};

static const char *hk_isp_msl =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Params { uint raw_w, raw_h, raw_stride, cw, ch, x0, y0, out_w, out_h, black, r_site, b_site, full; };\n"
    "static inline float site(device const uchar *raw, uint stride, uint x, uint y) {\n"
    "  uint ix = (x >> 2) * 5, k = x & 3;\n"
    "  uint v = (uint(raw[y * stride + ix + k]) << 2) | ((uint(raw[y * stride + ix + 4]) >> (k * 2)) & 3);\n"
    "  return float(v);\n"
    "}\n"
    "static inline float grid_at(device const float *g, float u, float v, int c) {\n"
    "  float gx = u * 16.0, gy = v * 12.0;\n"
    "  int x = clamp(int(gx), 0, 15), y = clamp(int(gy), 0, 11);\n"
    "  float fx = gx - float(x), fy = gy - float(y);\n"
    "  device const float *t = g + c * 221;\n"
    "  return mix(mix(t[y*17+x], t[y*17+x+1], fx), mix(t[(y+1)*17+x], t[(y+1)*17+x+1], fx), fy);\n"
    "}\n"
    "kernel void isp_cells(device const uchar *raw [[buffer(0)]],\n"
    "                      device const float *lsc [[buffer(1)]],\n"
    "                      device const float *ccm [[buffer(2)]],\n"
    "                      device const uchar *gamma [[buffer(3)]],\n"
    "                      device uchar *out [[buffer(4)]],\n"
    "                      constant Params &p [[buffer(5)]],\n"
    "                      uint2 gid [[thread_position_in_grid]]) {\n"
    "  if (gid.x >= p.cw || gid.y >= p.ch) return;\n"
    "  uint px = gid.x + p.x0, py = gid.y + p.y0;\n"
    "  /* the cell's four sites, dark-subtracted into the gamma table's linear domain */\n"
    "  float v[4];\n"
    "  uint sx = px * 2, sy = py * 2;\n"
    "  v[0] = site(raw, p.raw_stride, sx, sy);\n"
    "  v[1] = site(raw, p.raw_stride, sx + 1, sy);\n"
    "  v[2] = site(raw, p.raw_stride, sx, sy + 1);\n"
    "  v[3] = site(raw, p.raw_stride, sx + 1, sy + 1);\n"
    "  float r = 0, g = 0, b = 0, gn = 0;\n"
    "  for (int k = 0; k < 4; k++) {\n"
    "    float val = max(v[k] - float(p.black), 0.0) * 4.0;\n"
    "    int site_c = (k & 1) | ((k & 2) << 0);      /* 0 1 / 2 3 in row-major */\n"
    "    int c;\n"
    "    if (uint(site_c) == p.r_site) c = 0;\n"
    "    else if (uint(site_c) == p.b_site) c = 2;\n"
    "    else c = 1;\n"
    "    float sh = grid_at(lsc, (float(px) + 0.5) / float(p.raw_w / 2), (float(py) + 0.5) / float(p.raw_h / 2), c);\n"
    "    val *= sh;\n"
    "    if (c == 0) r = val; else if (c == 2) b = val; else { g += val; gn += 1.0; }\n"
    "  }\n"
    "  g = gn > 0.0 ? g / gn : g;\n"
    "  float3 rgb = float3(ccm[0]*r + ccm[1]*g + ccm[2]*b,\n"
    "                      ccm[3]*r + ccm[4]*g + ccm[5]*b,\n"
    "                      ccm[6]*r + ccm[7]*g + ccm[8]*b);\n"
    "  uchar3 o = uchar3(gamma[clamp(int(rgb.x), 0, 4095)], gamma[clamp(int(rgb.y), 0, 4095)],\n"
    "                    gamma[clamp(int(rgb.z), 0, 4095)]);\n"
    "  /* every picture pixel nearest this cell gets its colour (a cell is one pixel or a block of them) */\n"
    "  uint px0 = uint(p.cw) > 0 ? (gid.x * p.out_w) / p.cw : 0;\n"
    "  uint px1 = (gid.x + 1) * p.out_w / p.cw;\n"
    "  uint py0 = (gid.y * p.out_h) / p.ch;\n"
    "  uint py1 = (gid.y + 1) * p.out_h / p.ch;\n"
    "  for (uint yy = py0; yy < py1 && yy < p.out_h; yy++) {\n"
    "    for (uint xx = px0; xx < px1 && xx < p.out_w; xx++) {\n"
    "      uint o_at = (yy * p.out_w + xx) * 3;\n"
    "      out[o_at + 0] = o.x;\n"
    "      out[o_at + 1] = o.y;\n"
    "      out[o_at + 2] = o.z;\n"
    "    }\n"
    "  }\n"
    "}\n"
    "kernel void isp_nv12(device const uchar *rgb [[buffer(0)]],\n"
    "                     device uchar *out [[buffer(1)]],\n"
    "                     constant Params &p [[buffer(2)]],\n"
    "                     constant int &amount [[buffer(3)]],\n"
    "                     uint2 gid [[thread_position_in_grid]]) {\n"
    "  if (gid.x >= p.out_w || gid.y >= p.out_h) return;\n"
    "  uint w = p.out_w, h = p.out_h, o = gid.y * w + gid.x;\n"
    "  device const uchar *q = rgb + o * 3;\n"
    "  float yv = p.full ? ((19595.0*q[0] + 38470.0*q[1] + 7471.0*q[2]) / 65536.0)\n"
    "                    : ((16829.0*q[0] + 33039.0*q[1] + 6416.0*q[2]) / 65536.0);\n"
    "  if (amount != 0) {\n"
    "    int x0 = max(int(gid.x) - 1, 0), x1 = min(int(gid.x) + 1, int(w) - 1);\n"
    "    int y0 = max(int(gid.y) - 1, 0), y1 = min(int(gid.y) + 1, int(h) - 1);\n"
    "    device const uchar *q0 = rgb + (gid.y * w + uint(x0)) * 3;\n"
    "    device const uchar *q1 = rgb + (gid.y * w + uint(x1)) * 3;\n"
    "    device const uchar *q2 = rgb + (uint(y0) * w + gid.x) * 3;\n"
    "    device const uchar *q3 = rgb + (uint(y1) * w + gid.x) * 3;\n"
    "    float n0 = 0.2568*q0[0] + 0.5041*q0[1] + 0.0979*q0[2];\n"
    "    float n1 = 0.2568*q1[0] + 0.5041*q1[1] + 0.0979*q1[2];\n"
    "    float n2 = 0.2568*q2[0] + 0.5041*q2[1] + 0.0979*q2[2];\n"
    "    float n3 = 0.2568*q3[0] + 0.5041*q3[1] + 0.0979*q3[2];\n"
    "    float blur = (n0 + n1 + n2 + n3 + yv * 4.0) / 8.0;\n"
    "    yv += float(amount) * (yv - blur) / 100.0;\n"
    "  }\n"
    "  out[o] = uchar(clamp(yv + (p.full ? 0.0 : 16.0), 0.0, 255.0));\n"
    "  if ((gid.x & 1) == 0 && (gid.y & 1) == 0) {\n"
    "    int x1 = min(int(gid.x) + 1, int(w) - 1), y1 = min(int(gid.y) + 1, int(h) - 1);\n"
    "    float sr = 0, sg = 0, sb = 0;\n"
    "    for (int k = 0; k < 4; k++) {\n"
    "      uint xx = (k & 1) ? uint(x1) : gid.x, yy = (k & 2) ? uint(y1) : gid.y;\n"
    "      device const uchar *c = rgb + (yy * w + xx) * 3;\n"
    "      sr += c[0]; sg += c[1]; sb += c[2];\n"
    "    }\n"
    "    float cb = (p.full ? (-11058.0 * sr - 21710.0 * sg + 32768.0 * sb) : (-9714.0 * sr - 19070.0 * sg + 28784.0 * sb)) / 262144.0;\n"
    "    float cr = (p.full ? (32768.0 * sr - 27439.0 * sg - 5329.0 * sb) : (28784.0 * sr - 24103.0 * sg - 4681.0 * sb)) / 262144.0;\n"
    "    uint uv_at = (gid.y / 2) * (w / 2) + gid.x / 2;\n"
    "    out[w * h + uv_at * 2 + 0] = uchar(clamp(cb + 128.0, 0.0, 255.0));\n"
    "    out[w * h + uv_at * 2 + 1] = uchar(clamp(cr + 128.0, 0.0, 255.0));\n"
    "  }\n"
    "}\n";

static const char *hk_why;

static void
hk_ready_say(const char *why)
{
	hk_why = why;
}

static id<MTLDevice> hk_dev;
static id<MTLCommandQueue> hk_queue;
static id<MTLComputePipelineState> hk_pipe_cells, hk_pipe_nv12;
static id<MTLBuffer> hk_lsc_buf, hk_ccm_buf, hk_gamma_buf, hk_tmp_buf, hk_out_buf, hk_raw_buf;
static size_t hk_tmp_size, hk_out_size, hk_raw_size;
static int hk_state;

int hakios_display_panel_power(int on);

static int
hk_ready(void)
{
	NSError *error = nil;
	id<MTLLibrary> library;
	id<MTLFunction> f1, f2;

	if (hk_state != 0) {
		return hk_state == 1;
	}
	hk_state = -1;
	hk_dev = MTLCreateSystemDefaultDevice();
	if (hk_dev == nil) {
		/* the road inject.c takes (camtl=1): the driver as a dylib, an AliothMetalDevice over the
		 * accelerator service, and Metal told about it */
		void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
		void (*add_device)(id) = metal ? (void (*)(id))dlsym(metal, "MTLAddDevice") : NULL;
		void *driver = dlopen("/redwood/lib/libhakios.metal.dylib", RTLD_NOW);
		Class cls;
		io_service_t service;
		id device = nil;

		if (driver == NULL) {
			hk_ready_say("libhakios.metal.dylib would not load");
			return 0;
		}
		if (add_device == NULL) {
			hk_ready_say("Metal has no MTLAddDevice");
			return 0;
		}
		cls = objc_getClass("AliothMetalDevice");
		service = IOServiceGetMatchingService((mach_port_t)0, IOServiceMatching("IOAcceleratorES"));
		if (cls == Nil) {
			hk_ready_say("AliothMetalDevice is not in the driver");
			return 0;
		}
		if (service == 0) {
			hk_ready_say("no IOAcceleratorES service");
			return 0;
		}
		{
			id allocated = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));

			device = ((id (*)(id, SEL, unsigned))objc_msgSend)(allocated,
			    sel_registerName("initWithAcceleratorPort:"), (unsigned)service);
			if (device == nil && allocated != nil) {
				((void (*)(id, SEL))objc_msgSend)(allocated, sel_registerName("release"));
			}
		}
		IOObjectRelease(service);
		if (device == nil) {
			hk_ready_say("AliothMetalDevice would not take the accelerator port");
			return 0;
		}
		add_device(device);
		hk_dev = MTLCreateSystemDefaultDevice();
	}
	if (hk_dev == nil) {
		hk_ready_say("no Metal device after registration");
		return 0;
	}
	hk_queue = [hk_dev newCommandQueue];
	if (hk_queue == nil) {
		hk_ready_say("no command queue");
		return 0;
	}
	library = [hk_dev newLibraryWithSource:[NSString stringWithUTF8String:hk_isp_msl] options:nil error:&error];
	if (library == nil) {
		hk_ready_say("the kernels would not compile");
		return 0;
	}
	f1 = [library newFunctionWithName:@"isp_cells"];
	f2 = [library newFunctionWithName:@"isp_nv12"];
	if (f1 == nil || f2 == nil) {
		hk_ready_say("a kernel function is missing from the library");
		return 0;
	}
	hk_pipe_cells = [hk_dev newComputePipelineStateWithFunction:f1 error:&error];
	hk_pipe_nv12 = [hk_dev newComputePipelineStateWithFunction:f2 error:&error];
	if (hk_pipe_cells == nil || hk_pipe_nv12 == nil) {
		hk_ready_say("a compute pipeline would not be made");
		return 0;
	}
	hk_lsc_buf = [hk_dev newBufferWithLength:3 * LSC_GRID * sizeof(float) options:MTLResourceStorageModeShared];
	hk_ccm_buf = [hk_dev newBufferWithLength:9 * sizeof(float) options:MTLResourceStorageModeShared];
	hk_gamma_buf = [hk_dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
	if (hk_lsc_buf == nil || hk_ccm_buf == nil || hk_gamma_buf == nil) {
		hk_ready_say("the tables would not be made");
		return 0;
	}
	hk_state = 1;
	return 1;
}

int
camera_metal_ready(void)
{
	return hk_ready();
}

const char *
camera_metal_why(void)
{
	(void)hk_ready();
	return hk_ready() ? NULL : (hk_why != NULL ? hk_why : "not tried");
}

/*
 * One picture: RAW10 to NV12, one dispatch of cells and one of the NV12 packing. `isp` carries the crop
 * (zoom and turning included), the matrix (white balance and AE folded in), the lens-shading grids and
 * the gamma table -- the same values the processor's preview uses. cell_places()'s answer is passed as
 * the R and B sites. 0 on success.
 */
int
camera_metal_render_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height,
    const float ccm[9], const float *lsc, const uint8_t *gamma, int sharpen, bool full_range)
{
	struct Params p;
	id<MTLCommandBuffer> cb;
	id<MTLComputeCommandEncoder> e;
	size_t raw_bytes = (size_t)f->stride * f->height;
	size_t rgb_bytes = (size_t)width * height * 3;
	size_t out_bytes = (size_t)width * height + (size_t)(width / 2) * (height / 2) * 2;
	int amount = sharpen;
	uint32_t x0, y0, cw, ch;
	int r_site, b_site;
	uint64_t began;

	if (!hk_ready() || width < 2 || height < 2) {
		return 1;
	}
	/* the crop and the sites, exactly as the processor takes them */
	{
		uint32_t w = f->width / 2, h = f->height / 2;
		float zoom = isp->zoom < 1 ? 1 : isp->zoom;

		if ((uint64_t)width * h > (uint64_t)height * w) {
			cw = w;
			ch = (uint32_t)((uint64_t)w * height / width);
		} else {
			ch = h;
			cw = (uint32_t)((uint64_t)h * width / height);
		}
		cw = (uint32_t)(cw / zoom) < 2 ? 2 : (uint32_t)(cw / zoom);
		ch = (uint32_t)(ch / zoom) < 2 ? 2 : (uint32_t)(ch / zoom);
		x0 = (w - cw) / 2;
		y0 = (h - ch) / 2;
	}
	{
		/* cell_places(): RGGB 0 R 3 B, BGGR 3 R 0 B, GRBG 1 R 2 B, GBRG 2 R 1 B */
		static const int r_tab[4] = { 0, 1, 3, 2 }, b_tab[4] = { 3, 2, 0, 1 };
		int colour = f->bayer & 3;

		r_site = r_tab[colour];
		b_site = b_tab[colour];
	}
	if (hk_raw_buf == nil || hk_raw_size < raw_bytes) {
		[hk_raw_buf release];
		hk_raw_size = raw_bytes;
		hk_raw_buf = [hk_dev newBufferWithLength:hk_raw_size options:MTLResourceStorageModeShared];
	}
	if (hk_tmp_buf == nil || hk_tmp_size < rgb_bytes) {
		[hk_tmp_buf release];
		hk_tmp_size = rgb_bytes;
		hk_tmp_buf = [hk_dev newBufferWithLength:hk_tmp_size options:MTLResourceStorageModeShared];
	}
	if (hk_out_buf == nil || hk_out_size < out_bytes) {
		[hk_out_buf release];
		hk_out_size = out_bytes;
		hk_out_buf = [hk_dev newBufferWithLength:hk_out_size options:MTLResourceStorageModeShared];
	}
	if (hk_raw_buf == nil || hk_tmp_buf == nil || hk_out_buf == nil) {
		return 3;
	}
	memcpy(hk_raw_buf.contents, raw, raw_bytes);
	memcpy(hk_lsc_buf.contents, lsc, 3 * LSC_GRID * sizeof(float));
	memcpy(hk_ccm_buf.contents, ccm, 9 * sizeof(float));
	memcpy(hk_gamma_buf.contents, gamma, 4096);
	p.raw_w = f->width;
	p.raw_h = f->height;
	p.raw_stride = f->stride;
	p.cw = cw;
	p.ch = ch;
	p.x0 = x0;
	p.y0 = y0;
	p.out_w = width;
	p.out_h = height;
	p.black = f->black;
	p.r_site = (uint32_t)r_site;
	p.b_site = (uint32_t)b_site;
	p.full = full_range ? 1 : 0;
	began = mach_absolute_time();
	cb = [hk_queue commandBuffer];
	e = [cb computeCommandEncoder];
	[e setComputePipelineState:hk_pipe_cells];
	[e setBuffer:hk_raw_buf offset:0 atIndex:0];
	[e setBuffer:hk_lsc_buf offset:0 atIndex:1];
	[e setBuffer:hk_ccm_buf offset:0 atIndex:2];
	[e setBuffer:hk_gamma_buf offset:0 atIndex:3];
	[e setBuffer:hk_tmp_buf offset:0 atIndex:4];
	[e setBytes:&p length:sizeof(p) atIndex:5];
	[e dispatchThreadgroups:MTLSizeMake((cw + 7) / 8, (ch + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
	[e endEncoding];
	e = [cb computeCommandEncoder];
	[e setComputePipelineState:hk_pipe_nv12];
	[e setBuffer:hk_tmp_buf offset:0 atIndex:0];
	[e setBuffer:hk_out_buf offset:0 atIndex:1];
	[e setBytes:&p length:sizeof(p) atIndex:2];
	[e setBytes:&amount length:sizeof(amount) atIndex:3];
	[e dispatchThreadgroups:MTLSizeMake((width + 7) / 8, (height + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	{
		static mach_timebase_info_data_t tb;
		static unsigned calls;
		const uint8_t *src = hk_out_buf.contents;

		for (uint32_t row = 0; row < height; row++) {
			memcpy(y + (size_t)row * y_stride, src + (size_t)row * width, width);
		}
		for (uint32_t row = 0; row < height / 2; row++) {
			memcpy(uv + (size_t)row * uv_stride, src + (size_t)width * height + (size_t)row * width, width);
		}
		if (tb.denom == 0) {
			mach_timebase_info(&tb);
		}
		if ((calls++ % 30) == 0) {
			extern void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

			hakios_camera_say("camera metal: %ux%u from %ux%u cells on the GPU in %.1f ms", width, height, cw, ch,
			    (double)(mach_absolute_time() - began) * tb.numer / tb.denom / 1e6);
		}
	}
	return 0;
}