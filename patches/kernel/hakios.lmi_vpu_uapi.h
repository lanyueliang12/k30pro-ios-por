#ifndef _HAKIOS_LMI_VPU_UAPI_H_
#define _HAKIOS_LMI_VPU_UAPI_H_

#include <stdint.h>
#if defined(KERNEL) || defined(__APPLE__)
#include <sys/ioccom.h>
#elif !defined(_IOWR)
#define _IOC(inout, group, num, len) \
	((unsigned long)((inout) | (((len) & 0x1fffU) << 16) | ((group) << 8) | (num)))
#define _IOR(g, n, t)   _IOC(0x40000000U, (g), (n), sizeof(t))
#define _IOW(g, n, t)   _IOC(0x80000000U, (g), (n), sizeof(t))
#define _IOWR(g, n, t)  _IOC(0xc0000000U, (g), (n), sizeof(t))
#endif

#define LMI_VPU_UAPI_MAGIC      0x56505532U /* "VPU2" */
#define LMI_VPU_UAPI_VERSION    1U

#define VPU_CODEC_H264          1U

#define VPU_CAP_DEV_PRESENT     (1U << 0)
#define VPU_CAP_FW_READY        (1U << 1)
#define VPU_CAP_HFI_READY       (1U << 2)

#define VPU_OPEN_DECODE_ORDER   (1U << 0) /* 0 = display order, 1 = decode order */

#define VPU_DEC_FLAG_DRAIN      (1U << 0) /* mark EOS on input (or drain remaining if in_len==0) */
#define VPU_DEC_FLAG_POLL       (1U << 1) /* poll for pending output without submitting input */

#define VPU_DEC_OUT_FRAME       (1U << 0) /* valid NV12 frame copied to out_y_ptr / out_uv_ptr */
#define VPU_DEC_OUT_CORRUPT     (1U << 1) /* frame consumed with hw/stream error */
#define VPU_DEC_OUT_EOS         (1U << 2) /* EOS observed */
#define VPU_DEC_OUT_MORE        (1U << 3) /* more pending frames may exist */

struct vpu_uapi_caps {
	uint32_t magic;
	uint32_t version;
	uint32_t codecs;
	uint32_t flags;
	uint32_t max_width;
	uint32_t max_height;
	uint32_t irq_count;
	uint32_t smmu_faults;
	uint64_t frames_decoded;
};

struct vpu_uapi_open {
	uint32_t codec;          /* in: VPU_CODEC_H264 */
	uint32_t width;          /* in */
	uint32_t height;         /* in */
	uint32_t flags;          /* in: VPU_OPEN_* */
	uint32_t session_id;     /* out: non-zero handle */
	uint32_t y_stride;       /* out */
	uint32_t y_scanlines;    /* out */
	uint32_t uv_stride;      /* out */
	uint32_t uv_scanlines;   /* out */
	uint32_t out_buf_size;   /* out */
	uint32_t out_buf_count;  /* out */
	uint32_t reserved;
};

struct vpu_uapi_decode {
	uint32_t session_id;     /* in */
	uint32_t flags;          /* in: VPU_DEC_FLAG_* */
	uint64_t in_ptr;         /* in: user Annex-B buffer VA */
	uint32_t in_len;         /* in: Annex-B length in bytes */
	uint32_t reserved0;
	uint64_t in_tag;         /* in: caller correlation tag */
	uint64_t pts_us;         /* in: presentation timestamp (us) */
	uint64_t out_y_ptr;      /* in: user Y plane buffer */
	uint64_t out_uv_ptr;     /* in: user UV plane buffer */
	uint32_t out_y_stride;   /* in: bytes per row in user Y plane */
	uint32_t out_uv_stride;  /* in: bytes per row in user UV plane */
	uint32_t out_width;      /* in: max Y pixels per row to copy (0 = session w) */
	uint32_t out_height;     /* in: max rows to copy (0 = session h) */

	uint32_t out_flags;      /* out: VPU_DEC_OUT_* */
	uint32_t hw_error;       /* out: firmware error code */
	uint64_t out_tag;        /* out: matched correlation tag */
	uint64_t out_pts_us;     /* out: matched presentation timestamp */
	uint32_t frame_width;    /* out: decoded width */
	uint32_t frame_height;   /* out: decoded height */
	uint32_t y_stride_hw;    /* out: hardware stride */
	uint32_t filled_len;     /* out: firmware FBD filled_len */
	uint32_t picture_type;   /* out */
	uint32_t reserved1;
};

struct vpu_uapi_flush {
	uint32_t session_id;
	uint32_t reserved;
};

#define VPU_IOC_GET_CAPS      _IOR('V', 1, struct vpu_uapi_caps)
#define VPU_IOC_OPEN_SESSION  _IOWR('V', 2, struct vpu_uapi_open)
#define VPU_IOC_DECODE        _IOWR('V', 3, struct vpu_uapi_decode)
#define VPU_IOC_FLUSH         _IOW('V', 4, struct vpu_uapi_flush)
#define VPU_IOC_CLOSE_SESSION _IOW('V', 5, uint32_t)

#endif /* _HAKIOS_LMI_VPU_UAPI_H_ */
