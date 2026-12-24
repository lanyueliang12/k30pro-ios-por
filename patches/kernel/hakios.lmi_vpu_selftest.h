#ifndef _HAKIOS_LMI_VPU_SELFTEST_H_
#define _HAKIOS_LMI_VPU_SELFTEST_H_

#include <stdint.h>
#include <stddef.h>

#define VPU_TEST_W      320U
#define VPU_TEST_H      240U
#define VPU_TEST_WMBS   (VPU_TEST_W / 16U)
#define VPU_TEST_HMBS   (VPU_TEST_H / 16U)

struct vpu_bw {
	uint8_t *buf;
	uint32_t pos;
	uint32_t cap;
	uint8_t  cur;
	uint8_t  nbits;
};

static inline void
vpu_bw_bit(struct vpu_bw *bw, uint32_t b)
{
	bw->cur = (uint8_t)((bw->cur << 1) | (b & 1U));
	bw->nbits++;
	if (bw->nbits == 8U) {
		if (bw->pos < bw->cap)
			bw->buf[bw->pos++] = bw->cur;
		bw->cur = 0;
		bw->nbits = 0;
	}
}

static inline void
vpu_bw_bits(struct vpu_bw *bw, uint32_t val, int n)
{
	for (int i = n - 1; i >= 0; i--)
		vpu_bw_bit(bw, (val >> i) & 1U);
}

static inline void
vpu_bw_ue(struct vpu_bw *bw, uint32_t v)
{
	uint32_t code = v + 1U;
	int bits = 0;
	for (uint32_t t = code; t; t >>= 1)
		bits++;
	for (int i = 0; i < bits - 1; i++)
		vpu_bw_bit(bw, 0U);
	vpu_bw_bits(bw, code, bits);
}

static inline void
vpu_bw_se(struct vpu_bw *bw, int v)
{
	vpu_bw_ue(bw, (v <= 0) ? (uint32_t)(-2 * v) : (uint32_t)(2 * v - 1));
}

static inline void
vpu_bw_align0(struct vpu_bw *bw)
{
	while (bw->nbits != 0U)
		vpu_bw_bit(bw, 0U);
}

static inline uint32_t
vpu_bw_finish_rbsp(struct vpu_bw *bw)
{
	vpu_bw_bit(bw, 1U);
	vpu_bw_align0(bw);
	return bw->pos;
}

static inline uint32_t
vpu_emit_annexb_nal(uint8_t *dst, uint32_t max_out, uint8_t nal_hdr, const uint8_t *rbsp, uint32_t rbsp_len)
{
	uint32_t o = 0;
	if (max_out < 5U)
		return 0;
	dst[o++] = 0x00; dst[o++] = 0x00; dst[o++] = 0x00; dst[o++] = 0x01;
	dst[o++] = nal_hdr;
	uint32_t zeros = 0;
	for (uint32_t i = 0; i < rbsp_len; i++) {
		uint8_t b = rbsp[i];
		if (zeros == 2U && b <= 3U) {
			if (o < max_out) dst[o++] = 3U;
			zeros = 0;
		}
		if (o < max_out) dst[o++] = b;
		zeros = (b == 0U) ? (zeros + 1U) : 0U;
	}
	return o;
}

static inline void
vpu_test_colorbar(uint32_t x, uint32_t shift, uint8_t *y, uint8_t *cb, uint8_t *cr)
{
	static const uint8_t bars[8][3] = {
		{ 235, 128, 128 },
		{ 210,  16, 146 },
		{ 170, 166,  16 },
		{ 145,  54,  34 },
		{ 106, 202, 222 },
		{  81,  90, 240 },
		{  41, 240, 110 },
		{  16, 128, 128 },
	};
	uint32_t idx = (((x * 8U) / VPU_TEST_W) + shift) & 7U;
	*y  = bars[idx][0];
	*cb = bars[idx][1];
	*cr = bars[idx][2];
}

/* Scratch buffer `rbsp_tmp` must be at least 120000 bytes; `out` at least 122000 bytes */
static inline uint32_t
vpu_gen_test_frame(uint8_t *out, uint32_t max_out, uint8_t *rbsp_tmp, uint32_t rbsp_cap,
    uint32_t idr_id, uint32_t shift, int include_sps_pps)
{
	uint32_t total = 0;
	struct vpu_bw bw;

	if (include_sps_pps) {
		/* SPS 320x240 Baseline */
		bw = (struct vpu_bw){ rbsp_tmp, 0, rbsp_cap, 0, 0 };
		vpu_bw_bits(&bw, 66, 8);
		vpu_bw_bits(&bw, 0xC0, 8);
		vpu_bw_bits(&bw, 30, 8);
		vpu_bw_ue(&bw, 0);
		vpu_bw_ue(&bw, 0);
		vpu_bw_ue(&bw, 2);
		vpu_bw_ue(&bw, 1);
		vpu_bw_bit(&bw, 0);
		vpu_bw_ue(&bw, VPU_TEST_WMBS - 1U);
		vpu_bw_ue(&bw, VPU_TEST_HMBS - 1U);
		vpu_bw_bit(&bw, 1);
		vpu_bw_bit(&bw, 0);
		vpu_bw_bit(&bw, 0);
		vpu_bw_bit(&bw, 0);
		uint32_t slen = vpu_bw_finish_rbsp(&bw);
		total += vpu_emit_annexb_nal(out + total, max_out - total, 0x67, rbsp_tmp, slen);

		/* PPS */
		bw = (struct vpu_bw){ rbsp_tmp, 0, rbsp_cap, 0, 0 };
		vpu_bw_ue(&bw, 0);
		vpu_bw_ue(&bw, 0);
		vpu_bw_bit(&bw, 0);
		vpu_bw_bit(&bw, 0);
		vpu_bw_ue(&bw, 0);
		vpu_bw_ue(&bw, 0);
		vpu_bw_ue(&bw, 0);
		vpu_bw_bit(&bw, 0);
		vpu_bw_bits(&bw, 0, 2);
		vpu_bw_se(&bw, 0);
		vpu_bw_se(&bw, 0);
		vpu_bw_se(&bw, 0);
		vpu_bw_bit(&bw, 0);
		vpu_bw_bit(&bw, 0);
		vpu_bw_bit(&bw, 0);
		uint32_t plen = vpu_bw_finish_rbsp(&bw);
		total += vpu_emit_annexb_nal(out + total, max_out - total, 0x68, rbsp_tmp, plen);
	}

	/* IDR slice with I_PCM macroblocks */
	bw = (struct vpu_bw){ rbsp_tmp, 0, rbsp_cap, 0, 0 };
	vpu_bw_ue(&bw, 0);
	vpu_bw_ue(&bw, 7);
	vpu_bw_ue(&bw, 0);
	vpu_bw_bits(&bw, 0, 4);
	vpu_bw_ue(&bw, idr_id);
	vpu_bw_bit(&bw, 0);
	vpu_bw_bit(&bw, 0);
	vpu_bw_se(&bw, 0);

	for (uint32_t mb_y = 0; mb_y < VPU_TEST_HMBS; mb_y++) {
		for (uint32_t mb_x = 0; mb_x < VPU_TEST_WMBS; mb_x++) {
			vpu_bw_ue(&bw, 25U); /* I_PCM */
			vpu_bw_align0(&bw);
			for (uint32_t r = 0; r < 16U; r++) {
				for (uint32_t c = 0; c < 16U; c++) {
					uint8_t yv, cbv, crv;
					vpu_test_colorbar(mb_x * 16U + c, shift, &yv, &cbv, &crv);
					if (bw.pos < bw.cap) bw.buf[bw.pos++] = yv;
				}
			}
			for (uint32_t r = 0; r < 8U; r++) {
				for (uint32_t c = 0; c < 8U; c++) {
					uint8_t yv, cbv, crv;
					vpu_test_colorbar(mb_x * 16U + c * 2U, shift, &yv, &cbv, &crv);
					if (bw.pos < bw.cap) bw.buf[bw.pos++] = cbv;
				}
			}
			for (uint32_t r = 0; r < 8U; r++) {
				for (uint32_t c = 0; c < 8U; c++) {
					uint8_t yv, cbv, crv;
					vpu_test_colorbar(mb_x * 16U + c * 2U, shift, &yv, &cbv, &crv);
					if (bw.pos < bw.cap) bw.buf[bw.pos++] = crv;
				}
			}
		}
	}
	uint32_t ilen = vpu_bw_finish_rbsp(&bw);
	total += vpu_emit_annexb_nal(out + total, max_out - total, 0x65, rbsp_tmp, ilen);
	return total;
}

static inline uint32_t
vpu_verify_nv12_frame(const uint8_t *y_plane, uint32_t y_stride,
    const uint8_t *uv_plane, uint32_t uv_stride, uint32_t shift)
{
	uint32_t mismatches = 0;
	for (uint32_t row = 0; row < VPU_TEST_H; row++) {
		for (uint32_t col = 0; col < VPU_TEST_W; col++) {
			uint8_t ey, ecb, ecr;
			vpu_test_colorbar(col, shift, &ey, &ecb, &ecr);
			if (y_plane[row * y_stride + col] != ey)
				mismatches++;
		}
	}
	for (uint32_t row = 0; row < VPU_TEST_H / 2U; row++) {
		for (uint32_t col = 0; col < VPU_TEST_W; col += 2U) {
			uint8_t ey, ecb, ecr;
			vpu_test_colorbar(col, shift, &ey, &ecb, &ecr);
			if (uv_plane[row * uv_stride + col] != ecb ||
			    uv_plane[row * uv_stride + col + 1U] != ecr)
				mismatches++;
		}
	}
	return mismatches;
}

#endif /* _HAKIOS_LMI_VPU_SELFTEST_H_ */
