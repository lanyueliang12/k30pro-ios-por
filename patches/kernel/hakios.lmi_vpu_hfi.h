#ifndef _HAKIOS_LMI_VPU_HFI_H_
#define _HAKIOS_LMI_VPU_HFI_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#ifdef LMI_VPU_HOST_TEST
#include <string.h>
#include <errno.h>
#else
#include <sys/errno.h>
#include <string.h>
#endif

/* ============================================================================
 * SM8250 (kona / lmi) IRIS2 Hardware Constants & Register Offsets
 * Sources: lmi-live.dts, hfi_iris2.c, videocc-kona.c, gcc-kona.c
 * ============================================================================ */

#define LMI_VPU_MMIO_BASE               0x0aa00000ULL
#define LMI_VPU_MMIO_SIZE               0x00100000ULL
#define LMI_VPU_IRQ_SPI                 0xaeU /* 174 (GIC SPI 174 => IRQ 206) */

#define LMI_VPU_VENUS_WRAPPER_BASE      0x0aab0000ULL
#define LMI_VPU_PAS_ID                  9U
#define LMI_VPU_PIL_PHYS_BASE           0x86e00000ULL
#define LMI_VPU_PIL_SIZE                0x00500000ULL

#define LMI_VIDEOCC_BASE                0x0abf0000ULL
#define LMI_VIDEOCC_SIZE                0x00010000ULL

/* Apps SMMU (lmi-live.dts: iommus = <&apps_smmu 0x2100 0x400>) */
#define LMI_VPU_SMMU_SID                0x2100U
#define LMI_VPU_SMMU_MASK               0x0400U
/*
 * Low 32-bit IOVA window for IRIS2: IRIS2 HFI queues and packet_buffer fields
 * are 32-bit u32 DMA addresses, so keep all VPU IOVAs in [0x01000000, 0x80000000).
 */
#define LMI_VPU_IOVA_BASE               0x25800000U
#define LMI_VPU_IOVA_LIMIT              0x80000000U

/* IRIS2 register offsets (relative to 0x0aa00000) */
#define IRIS2_NOC_ERL_BASE              0x00010000U
#define IRIS2_NOC_ERL_MAIN_SWID_LOW     0x00011200U
#define IRIS2_NOC_ERL_MAIN_MAINCTL_LOW  0x00011208U
#define IRIS2_NOC_ERL_MAIN_ERRVLD_LOW   0x00011210U
#define IRIS2_NOC_ERL_MAIN_ERRCLR_LOW   0x00011218U
#define IRIS2_NOC_ERL_MAIN_ERRLOG0_LOW  0x00011220U

#define IRIS2_VBIF_BASE                 0x00080000U
#define IRIS2_CPU_CS_BASE               0x000A0000U
#define IRIS2_WRAPPER_BASE              0x000B0000U
#define IRIS2_WRAPPER_TZ_BASE           0x000C0000U
#define IRIS2_AON_BASE                  0x000E0000U

#define IRIS2_A2HSOFTINTCLR             (IRIS2_CPU_CS_BASE + 0x01CU)
#define IRIS2_VCICMD                    (IRIS2_CPU_CS_BASE + 0x020U)
#define IRIS2_VCICMDARG0                (IRIS2_CPU_CS_BASE + 0x024U)
#define IRIS2_VCICMDARG1                (IRIS2_CPU_CS_BASE + 0x028U)
#define IRIS2_CTRL_INIT                 (IRIS2_CPU_CS_BASE + 0x048U)
#define IRIS2_CTRL_STATUS               (IRIS2_CPU_CS_BASE + 0x04CU)
#define IRIS2_CTRL_ERROR_STATUS_MASK    0x000000FEU
#define IRIS2_CTRL_ERROR_UC_REGION      0x00000004U
#define IRIS2_CTRL_PC_READY             0x00000100U
#define IRIS2_CTRL_INIT_IDLE_MSG        0x40000000U
#define IRIS2_QTBL_INFO                 (IRIS2_CPU_CS_BASE + 0x050U)
#define IRIS2_QTBL_ADDR                 (IRIS2_CPU_CS_BASE + 0x054U)
#define IRIS2_VERSION_INFO              (IRIS2_CPU_CS_BASE + 0x058U)
#define IRIS2_SFR_ADDR                  (IRIS2_CPU_CS_BASE + 0x05CU)
#define IRIS2_MMAP_ADDR                 (IRIS2_CPU_CS_BASE + 0x060U)
#define IRIS2_UC_REGION_ADDR            (IRIS2_CPU_CS_BASE + 0x064U)
#define IRIS2_UC_REGION_SIZE            (IRIS2_CPU_CS_BASE + 0x068U)
#define IRIS2_H2XSOFTINTEN              (IRIS2_CPU_CS_BASE + 0x148U)
#define IRIS2_CPU_IC_SOFTINT            (IRIS2_CPU_CS_BASE + 0x150U)
#define IRIS2_X2RPMH                    (IRIS2_CPU_CS_BASE + 0x168U)

#define IRIS2_WRAPPER_INTR_STATUS       (IRIS2_WRAPPER_BASE + 0x00CU)
#define IRIS2_WRAPPER_INTR_MASK         (IRIS2_WRAPPER_BASE + 0x010U)
#define IRIS2_WRAPPER_INTR_A2H          0x4U
#define IRIS2_WRAPPER_INTR_A2HWD        0x8U
#define IRIS2_WRAPPER_DBG_BRIDGE_CTRL   (IRIS2_WRAPPER_BASE + 0x054U)
#define IRIS2_WRAPPER_DBG_BRIDGE_STAT   (IRIS2_WRAPPER_BASE + 0x058U)
#define IRIS2_WRAPPER_CPU_CLK_CFG       (IRIS2_WRAPPER_BASE + 0x2000U)
#define IRIS2_WRAPPER_CPU_CGC_DIS       (IRIS2_WRAPPER_BASE + 0x2010U)
#define IRIS2_WRAPPER_CPU_STATUS        (IRIS2_WRAPPER_BASE + 0x2014U)

#define IRIS2_WRAPPER_TZ_CPU_CLK_CFG    (IRIS2_WRAPPER_TZ_BASE + 0x000U)
#define IRIS2_WRAPPER_TZ_CPU_STATUS     (IRIS2_WRAPPER_TZ_BASE + 0x010U)

#define IRIS2_AON_MVP_NOC_LPI_CTRL      (IRIS2_AON_BASE + 0x000U)
#define IRIS2_AON_MVP_NOC_LPI_STAT      (IRIS2_AON_BASE + 0x004U)

/* ============================================================================
 * HFI Gen1 (4XX) Queue Geometry (hfi_common.h)
 * ============================================================================ */

#define LMI_HFI_NUM_QUEUES              3U
#define LMI_HFI_CMDQ_IDX                0U
#define LMI_HFI_MSGQ_IDX                1U
#define LMI_HFI_DBGQ_IDX                2U

#define LMI_HFI_Q_ID_CMD                0x00U
#define LMI_HFI_Q_ID_MSG                0x01U
#define LMI_HFI_Q_ID_DBG                0x02U
#define LMI_HFI_DFLT_QHDR               0x01010000U

#define LMI_HFI_MAX_PKT_SIZE            1024U
#define LMI_HFI_VAR_HUGE_PKT_SIZE       (1024U * 12U)
#define LMI_HFI_MAX_BUF_COUNT           50U
#define LMI_HFI_MAX_PARALLEL_CLNTS      16U
#define LMI_HFI_QUEUE_SIZE              (LMI_HFI_MAX_PKT_SIZE * LMI_HFI_MAX_BUF_COUNT * LMI_HFI_MAX_PARALLEL_CLNTS) /* 0xC8000 */
#define LMI_HFI_QUEUE_DWORDS            (LMI_HFI_QUEUE_SIZE >> 2) /* 204800 */

#define LMI_HFI_QTBL_HDR_SIZE           288U /* 0x120 */
#define LMI_HFI_QHDR_SIZE               56U  /* 0x38 */
#define LMI_HFI_TABLE_SIZE              (LMI_HFI_QTBL_HDR_SIZE + LMI_HFI_QHDR_SIZE * LMI_HFI_NUM_QUEUES) /* 0x1c8 = 456 */

#define LMI_HFI_CMDQ_OFF                LMI_HFI_TABLE_SIZE                        /* 0x0001c8 */
#define LMI_HFI_MSGQ_OFF                (LMI_HFI_CMDQ_OFF + LMI_HFI_QUEUE_SIZE)   /* 0x0c81c8 */
#define LMI_HFI_DBGQ_OFF                (LMI_HFI_MSGQ_OFF + LMI_HFI_QUEUE_SIZE)   /* 0x1901c8 */
#define LMI_HFI_QUEUE_TOTAL             (LMI_HFI_DBGQ_OFF + LMI_HFI_QUEUE_SIZE)   /* 0x2581c8 */
#define LMI_HFI_SHARED_QSIZE            0x00300000U                               /* 3 MiB UC window */
#define LMI_HFI_SFR_SIZE                4096U
#define LMI_HFI_QMEM_ALLOC_SIZE         (LMI_HFI_SHARED_QSIZE - 2U * 4096U)       /* 0x2fe000 */

struct hfi_queue_table_header {
	uint32_t qtbl_version;
	uint32_t qtbl_size;
	uint32_t qtbl_qhdr0_offset;
	uint32_t qtbl_qhdr_size;
	uint32_t qtbl_num_q;
	uint32_t qtbl_num_active_q;
	uint64_t device_addr; /* void * on LP64 / arm64 */
	char     name[256];
};

struct hfi_queue_header {
	uint32_t qhdr_status;
	uint32_t qhdr_start_addr;
	uint32_t qhdr_type;
	uint32_t qhdr_q_size;
	uint32_t qhdr_pkt_size;
	uint32_t qhdr_pkt_drop_cnt;
	uint32_t qhdr_rx_wm;
	uint32_t qhdr_tx_wm;
	uint32_t qhdr_rx_req;
	uint32_t qhdr_tx_req;
	uint32_t qhdr_rx_irq_status;
	uint32_t qhdr_tx_irq_status;
	uint32_t qhdr_read_idx;
	uint32_t qhdr_write_idx;
};

struct hfi_sfr_struct {
	uint32_t buf_size;
	uint8_t  rg_data[4092];
};

/* ============================================================================
 * HFI Gen1 (4XX) Domains, Codecs, Buffers, Errors, Flags, Commands & Messages
 * ============================================================================ */

#define HFI_COMMON_BASE                         0x00000000U
#define HFI_OX_BASE                             0x01000000U

#define HFI_VIDEO_DOMAIN_ENCODER                0x00000001U
#define HFI_VIDEO_DOMAIN_DECODER                0x00000002U
#define HFI_VIDEO_ARCH_OX                       0x00000001U

#define HFI_DOMAIN_BASE_COMMON                  0x00000000U
#define HFI_DOMAIN_BASE_VDEC                    0x01000000U
#define HFI_ARCH_COMMON_OFFSET                  0x00000000U
#define HFI_ARCH_OX_OFFSET                      0x00200000U
#define HFI_CMD_START_OFFSET                    0x00010000U
#define HFI_MSG_START_OFFSET                    0x00020000U

#define HFI_VIDEO_CODEC_H264                    0x00000002U
#define HFI_VIDEO_CODEC_HEVC                    0x00002000U
#define HFI_VIDEO_CODEC_VP9                     0x00004000U

#define HFI_H264_PROFILE_BASELINE               0x00000001U
#define HFI_H264_PROFILE_MAIN                   0x00000002U
#define HFI_H264_PROFILE_HIGH                   0x00000004U
#define HFI_H264_PROFILE_CONSTRAINED_BASE       0x00000020U
#define HFI_H264_PROFILE_CONSTRAINED_HIGH       0x00000040U
#define HFI_LEVEL_UNKNOWN                       0x00000000U

/* Buffer types */
#define HFI_BUFFER_INPUT                        0x00000001U
#define HFI_BUFFER_OUTPUT                       0x00000002U
#define HFI_BUFFER_OUTPUT2                      0x00000003U
#define HFI_BUFFER_INTERNAL_PERSIST             0x00000004U
#define HFI_BUFFER_INTERNAL_PERSIST_1           0x00000005U
#define HFI_BUFFER_COMMON_INTERNAL_SCRATCH      0x00000006U
#define HFI_BUFFER_COMMON_INTERNAL_SCRATCH_1    0x00000007U
#define HFI_BUFFER_COMMON_INTERNAL_SCRATCH_2    0x00000008U
#define HFI_BUFFER_COMMON_INTERNAL_RECON        0x00000009U

/* Color formats & bit depths */
#define HFI_COLOR_FORMAT_NV12                   0x00000002U
#define HFI_COLOR_FORMAT_NV21                   0x00000003U
#define HFI_COLOR_FORMAT_NV12_UBWC              0x00008002U
#define HFI_BITDEPTH_8                          0x00000000U

/* Output order */
#define HFI_OUTPUT_ORDER_DISPLAY                (HFI_OX_BASE + 0x1U) /* 0x01000001 */
#define HFI_OUTPUT_ORDER_DECODE                 (HFI_OX_BASE + 0x2U) /* 0x01000002 */

/* Flush types */
#define HFI_FLUSH_INPUT                         (HFI_OX_BASE + 0x1U)
#define HFI_FLUSH_OUTPUT                        (HFI_OX_BASE + 0x2U)
#define HFI_FLUSH_OUTPUT2                       (HFI_OX_BASE + 0x3U)
#define HFI_FLUSH_ALL                           (HFI_OX_BASE + 0x4U)

/* Buffer flags */
#define HFI_BUFFERFLAG_EOS                      0x00000001U
#define HFI_BUFFERFLAG_STARTTIME                0x00000002U
#define HFI_BUFFERFLAG_DECODEONLY               0x00000004U
#define HFI_BUFFERFLAG_DATACORRUPT              0x00000008U
#define HFI_BUFFERFLAG_ENDOFFRAME               0x00000010U
#define HFI_BUFFERFLAG_SYNCFRAME                0x00000020U
#define HFI_BUFFERFLAG_TIMESTAMPINVALID         0x00000100U

/* Event notify IDs */
#define HFI_EVENT_SYS_ERROR                     0x00000001U
#define HFI_EVENT_SESSION_ERROR                 0x00000002U
#define HFI_EVENT_DATA_SEQUENCE_CHANGED_SUFFICIENT   (HFI_OX_BASE + 0x1U)
#define HFI_EVENT_DATA_SEQUENCE_CHANGED_INSUFFICIENT (HFI_OX_BASE + 0x2U)
#define HFI_EVENT_SESSION_SEQUENCE_CHANGED           (HFI_OX_BASE + 0x3U)
#define HFI_EVENT_RELEASE_BUFFER_REFERENCE          (HFI_OX_BASE + 0x4U)

/* Error codes */
#define HFI_ERR_NONE                            0x00000000U
#define HFI_ERR_SYS_FATAL                       0x00000001U
#define HFI_ERR_SYS_INVALID_PARAMETER           0x00000002U
#define HFI_ERR_SYS_INSUFFICIENT_RESOURCES      0x00000004U
#define HFI_ERR_SYS_NOC_ERROR                   0x00000011U
#define HFI_ERR_SESSION_FATAL                   0x00001001U
#define HFI_ERR_SESSION_INVALID_PARAMETER       0x00001002U
#define HFI_ERR_SESSION_INVALID_SESSION_ID      0x00001004U
#define HFI_ERR_SESSION_INCORRECT_STATE         0x00001006U
#define HFI_ERR_SESSION_UNSUPPORTED_PROPERTY    0x00001007U
#define HFI_ERR_SESSION_INSUFFICIENT_RESOURCES  0x00001009U
#define HFI_ERR_SESSION_STREAM_CORRUPT          0x0000100BU
#define HFI_ERR_SESSION_BUFFERCOUNT_TOOSMALL    0x00001011U

/* Commands */
#define HFI_CMD_SYS_INIT                        0x00010001U
#define HFI_CMD_SYS_PC_PREP                     0x00010002U
#define HFI_CMD_SYS_SET_PROPERTY                0x00010005U
#define HFI_CMD_SYS_GET_PROPERTY                0x00010006U
#define HFI_CMD_SYS_SESSION_INIT                0x00010007U
#define HFI_CMD_SYS_SESSION_END                 0x00010008U
#define HFI_CMD_SESSION_SET_PROPERTY            0x00011001U
#define HFI_CMD_SESSION_SET_BUFFERS             0x00011002U
#define HFI_CMD_SYS_SESSION_ABORT               0x00210001U
#define HFI_CMD_SESSION_LOAD_RESOURCES          0x00211001U
#define HFI_CMD_SESSION_START                   0x00211002U
#define HFI_CMD_SESSION_STOP                    0x00211003U
#define HFI_CMD_SESSION_EMPTY_BUFFER            0x00211004U
#define HFI_CMD_SESSION_FILL_BUFFER             0x00211005U
#define HFI_CMD_SESSION_RESUME                  0x00211007U
#define HFI_CMD_SESSION_FLUSH                   0x00211008U
#define HFI_CMD_SESSION_GET_PROPERTY            0x00211009U
#define HFI_CMD_SESSION_RELEASE_BUFFERS         0x0021100BU
#define HFI_CMD_SESSION_RELEASE_RESOURCES       0x0021100CU
#define HFI_CMD_SESSION_CONTINUE                0x0021100DU

/* Messages */
#define HFI_MSG_SYS_INIT_DONE                   0x00020001U
#define HFI_MSG_SYS_PC_PREP_DONE                0x00020002U
#define HFI_MSG_SYS_DEBUG                       0x00020004U
#define HFI_MSG_SYS_SESSION_INIT_DONE           0x00020006U
#define HFI_MSG_SYS_SESSION_END_DONE            0x00020007U
#define HFI_MSG_SYS_IDLE                        0x00020008U
#define HFI_MSG_SYS_PROPERTY_INFO               0x0002000AU
#define HFI_MSG_EVENT_NOTIFY                    0x00021001U
#define HFI_MSG_SYS_SESSION_ABORT_DONE          0x00220004U
#define HFI_MSG_SESSION_LOAD_RESOURCES_DONE     0x00221001U
#define HFI_MSG_SESSION_START_DONE              0x00221002U
#define HFI_MSG_SESSION_STOP_DONE               0x00221003U
#define HFI_MSG_SESSION_RESUME_DONE             0x00221005U
#define HFI_MSG_SESSION_FLUSH_DONE              0x00221006U
#define HFI_MSG_SESSION_EMPTY_BUFFER_DONE       0x00221007U
#define HFI_MSG_SESSION_FILL_BUFFER_DONE        0x00221008U
#define HFI_MSG_SESSION_PROPERTY_INFO           0x00221009U
#define HFI_MSG_SESSION_RELEASE_RESOURCES_DONE  0x0022100AU
#define HFI_MSG_SESSION_RELEASE_BUFFERS_DONE    0x0022100CU

/* Properties */
#define HFI_PROPERTY_SYS_DEBUG_CONFIG           0x00000001U
#define HFI_PROPERTY_SYS_IMAGE_VERSION          0x00000006U
#define HFI_PROPERTY_SYS_UBWC_CONFIG            0x00000008U
#define HFI_PROPERTY_PARAM_FRAME_SIZE           0x00001001U
#define HFI_PROPERTY_PARAM_UNCOMPRESSED_PLANE_ACTUAL_INFO 0x00001002U
#define HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT     0x00001003U
#define HFI_PROPERTY_PARAM_PROFILE_LEVEL_CURRENT          0x00001005U
#define HFI_PROPERTY_PARAM_NAL_STREAM_FORMAT_SELECT       0x0000100BU
#define HFI_PROPERTY_PARAM_WORK_MODE                      0x00001015U
#define HFI_PROPERTY_PARAM_WORK_ROUTE                     0x00001017U
#define HFI_PROPERTY_CONFIG_VIDEOCORES_USAGE              0x00002002U
#define HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL  0x00201001U
#define HFI_PROPERTY_PARAM_UNCOMPRESSED_PLANE_ACTUAL_CONSTRAINTS_INFO 0x00201002U
#define HFI_PROPERTY_PARAM_BUFFER_SIZE_MINIMUM  0x0020100CU
#define HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS 0x00202001U
#define HFI_PROPERTY_CONFIG_REALTIME            0x00202002U
#define HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM    0x01003001U
#define HFI_PROPERTY_PARAM_VDEC_PIXEL_BITDEPTH  0x01003007U
#define HFI_PROPERTY_PARAM_VDEC_PIC_STRUCT      0x01003009U
#define HFI_PROPERTY_PARAM_VDEC_COLOUR_SPACE    0x0100300AU
#define HFI_PROPERTY_PARAM_VDEC_CONTINUE_DATA_TRANSFER 0x01203001U
#define HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER    0x01203005U
#define HFI_PROPERTY_PARAM_VDEC_DPB_COUNTS      0x0120300EU
#define HFI_PROPERTY_CONFIG_VDEC_ENTROPY        0x01204004U
#define HFI_INDEX_EXTRADATA_INPUT_CROP          0x0700000EU

#define HFI_WORKMODE_1                          0x00000001U
#define HFI_WORKMODE_2                          0x00000002U

#define HFI_DEBUG_MSG_LOW                       0x00000001U
#define HFI_DEBUG_MSG_MEDIUM                    0x00000002U
#define HFI_DEBUG_MSG_HIGH                      0x00000004U
#define HFI_DEBUG_MSG_ERROR                     0x00000008U
#define HFI_DEBUG_MSG_FATAL                     0x00000010U
#define HFI_DEBUG_MODE_QUEUE                    0x00000001U

/* Packet Structures */
struct hfi_packet_header {
	uint32_t size;
	uint32_t packet_type;
};

struct hfi_session_packet_header {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
};

struct hfi_cmd_sys_init_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t arch_type;
};

struct hfi_cmd_sys_set_property_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t num_properties;
	uint32_t rg_property_data[1];
};

struct hfi_debug_config {
	uint32_t debug_config;
	uint32_t debug_mode;
};

struct hfi_cmd_sys_set_ubwc_config_packet_type {
	uint32_t size;
	uint32_t packet_type;
	struct {
		uint32_t max_channel_override : 1;
		uint32_t mal_length_override : 1;
		uint32_t hb_override : 1;
		uint32_t bank_swzl_level_override : 1;
		uint32_t bank_spreading_override : 1;
		uint32_t reserved : 27;
	} override_bit_info;
	uint32_t max_channels;
	uint32_t mal_length;
	uint32_t highest_bank_bit;
	uint32_t bank_swzl_level;
	uint32_t bank_spreading;
	uint32_t reserved[2];
};

struct hfi_cmd_sys_get_property_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t num_properties;
	uint32_t rg_property_data[1];
};

struct hfi_cmd_sys_session_init_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t session_domain;
	uint32_t session_codec;
};

struct hfi_cmd_sys_session_end_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
};

struct hfi_cmd_session_set_property_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t num_properties;
	uint32_t rg_property_data[1];
};

struct hfi_buffer_info {
	uint32_t buffer_addr;
	uint32_t extra_data_addr;
};

struct hfi_cmd_session_set_buffers_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t buffer_type;
	uint32_t buffer_size;
	uint32_t extra_data_size;
	uint32_t min_buffer_size;
	uint32_t num_buffers;
	uint32_t rg_buffer_info[1];
};

struct hfi_cmd_session_release_buffer_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t buffer_type;
	uint32_t buffer_size;
	uint32_t extra_data_size;
	int32_t  response_req;
	uint32_t num_buffers;
	uint32_t rg_buffer_info[1];
};

struct hfi_cmd_session_start_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
};

struct hfi_cmd_session_stop_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
};

struct hfi_cmd_session_empty_buffer_compressed_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t time_stamp_hi;
	uint32_t time_stamp_lo;
	uint32_t flags;
	uint32_t mark_target;
	uint32_t mark_data;
	uint32_t offset;
	uint32_t alloc_len;
	uint32_t filled_len;
	uint32_t input_tag;
	uint32_t packet_buffer;
	uint32_t extra_data_buffer;
	uint32_t rg_data[1];
};

struct hfi_cmd_session_fill_buffer_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t stream_id;
	uint32_t offset;
	uint32_t alloc_len;
	uint32_t filled_len;
	uint32_t output_tag;
	uint32_t packet_buffer;
	uint32_t extra_data_buffer;
	uint32_t rg_data[1];
};

struct hfi_cmd_session_flush_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t flush_type;
};

struct hfi_cmd_session_resume_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
};

struct hfi_cmd_session_continue_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
};

struct hfi_cmd_session_get_property_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t num_properties;
	uint32_t rg_property_data[1];
};

struct hfi_cmd_sys_session_abort_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
};

/* Response Structures */
struct hfi_msg_sys_init_done_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t error_type;
	uint32_t num_properties;
	uint32_t rg_property_data[1];
};

struct hfi_msg_sys_session_init_done_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t error_type;
	uint32_t num_properties;
	uint32_t rg_property_data[1];
};

struct hfi_msg_sys_session_end_done_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t error_type;
};

struct hfi_msg_sys_debug_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t msg_type;
	uint32_t msg_size;
	uint32_t time_stamp_hi;
	uint32_t time_stamp_lo;
	uint8_t  rg_msg_data[1];
};

struct hfi_msg_session_done_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t error_type;
};

struct hfi_msg_session_flush_done_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t error_type;
	uint32_t flush_type;
};

struct hfi_ubwc_cr_stats_info_type {
	uint32_t cr_stats_info[7];
};

struct hfi_frame_cr_stats_type {
	uint32_t frame_index;
	struct hfi_ubwc_cr_stats_info_type ubwc_stats_info;
	uint32_t complexity_number;
};

struct hfi_msg_session_empty_buffer_done_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t error_type;
	uint32_t offset;
	uint32_t filled_len;
	uint32_t input_tag;
	uint32_t packet_buffer;
	uint32_t extra_data_buffer;
	uint32_t flags;
	struct hfi_frame_cr_stats_type ubwc_cr_stats;
	uint32_t rg_data[1];
};

struct hfi_msg_session_fbd_uncompressed_plane0_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t stream_id;
	uint32_t view_id;
	uint32_t error_type;
	uint32_t time_stamp_hi;
	uint32_t time_stamp_lo;
	uint32_t flags;
	uint32_t mark_target;
	uint32_t mark_data;
	uint32_t stats;
	uint32_t alloc_len;
	uint32_t filled_len;
	uint32_t offset;
	uint32_t frame_width;
	uint32_t frame_height;
	uint32_t start_x_coord;
	uint32_t start_y_coord;
	uint32_t input_tag;
	uint32_t input_tag2;
	uint32_t output_tag;
	uint32_t picture_type;
	uint32_t packet_buffer;
	uint32_t extra_data_buffer;
};

struct hfi_msg_session_property_info_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t num_properties;
	uint32_t rg_property_data[1];
};

struct hfi_msg_event_notify_packet {
	uint32_t size;
	uint32_t packet_type;
	uint32_t sid;
	uint32_t event_id;
	uint32_t event_data1;
	uint32_t event_data2;
	uint32_t rg_ext_event_data[1];
};

/* Property payloads */
struct hfi_frame_size {
	uint32_t buffer_type;
	uint32_t width;
	uint32_t height;
};

struct hfi_profile_level {
	uint32_t profile;
	uint32_t level;
};

struct hfi_bit_depth {
	uint32_t buffer_type;
	uint32_t bit_depth;
};

struct hfi_uncompressed_format_select {
	uint32_t buffer_type;
	uint32_t format;
};

struct hfi_buffer_count_actual {
	uint32_t buffer_type;
	uint32_t buffer_count_actual;
	uint32_t buffer_count_min_host;
};

struct hfi_multi_stream {
	uint32_t buffer_type;
	uint32_t enable;
};

struct hfi_buffer_size_minimum {
	uint32_t buffer_type;
	uint32_t buffer_size;
};

struct hfi_video_work_mode {
	uint32_t video_work_mode;
};

struct hfi_video_work_route {
	uint32_t video_work_route;
};

struct hfi_uncompressed_plane_constraints {
	uint32_t stride_multiples;
	uint32_t max_stride;
	uint32_t min_plane_buffer_height_multiple;
	uint32_t buffer_alignment;
};

struct hfi_uncompressed_plane_actual_constraints_2 {
	uint32_t buffer_type;
	uint32_t num_planes;
	struct hfi_uncompressed_plane_constraints rg_plane_format[2];
};

struct hfi_buffer_requirements {
	uint32_t buffer_type;
	uint32_t buffer_size;
	uint32_t buffer_region_size;
	uint32_t buffer_count_min;
	uint32_t buffer_count_min_host;
	uint32_t buffer_count_actual;
	uint32_t contiguous;
	uint32_t buffer_alignment;
};

struct hfi_dpb_counts {
	uint32_t max_dpb_count;
	uint32_t max_ref_frames;
	uint32_t max_dec_buffering;
	uint32_t max_reorder_frames;
	uint32_t fw_min_cnt;
};

/* ============================================================================
 * Buffer Size Calculations (IRIS2 / msm_vidc_buffer_calculations.c + msm_media_info.h)
 * ============================================================================ */

static inline uint32_t
vpu_align_up(uint32_t val, uint32_t align)
{
	return (val + align - 1U) & ~(align - 1U);
}

static inline uint32_t
vpu_min_u32(uint32_t a, uint32_t b)
{
	return a < b ? a : b;
}

static inline uint32_t
lmi_vpu_nv12_y_stride(uint32_t width)
{
	return vpu_align_up(width, 128U);
}

static inline uint32_t
lmi_vpu_nv12_y_scanlines(uint32_t height)
{
	return vpu_align_up(height, 32U);
}

static inline uint32_t
lmi_vpu_nv12_uv_stride(uint32_t width)
{
	return vpu_align_up(width, 128U);
}

static inline uint32_t
lmi_vpu_nv12_uv_scanlines(uint32_t height)
{
	return vpu_align_up((height + 1U) >> 1, 16U);
}

static inline uint32_t
lmi_vpu_nv12_buf_size(uint32_t width, uint32_t height)
{
	uint32_t y_sz = lmi_vpu_nv12_y_stride(width) * lmi_vpu_nv12_y_scanlines(height);
	uint32_t uv_sz = lmi_vpu_nv12_uv_stride(width) * lmi_vpu_nv12_uv_scanlines(height);
	return vpu_align_up(y_sz + uv_sz, 4096U);
}

static inline uint32_t
lmi_vpu_nv12_ubwc_buf_size(uint32_t width, uint32_t height)
{
	uint32_t y_str = vpu_align_up(width, 128U);
	uint32_t y_scl = vpu_align_up(height, 32U);
	uint32_t y_sz = vpu_align_up(y_str * y_scl, 4096U);
	uint32_t uv_scl = vpu_align_up((height + 1U) >> 1, 32U);
	uint32_t uv_sz = vpu_align_up(y_str * uv_scl, 4096U);
	uint32_t ym_str = vpu_align_up((width + 31U) >> 5, 64U);
	uint32_t ym_scl = vpu_align_up((height + 7U) >> 3, 16U);
	uint32_t ym_sz = vpu_align_up(ym_str * ym_scl, 4096U);
	uint32_t uvm_str = vpu_align_up((((width + 1U) >> 1) + 15U) >> 4, 64U);
	uint32_t uvm_scl = vpu_align_up((((height + 1U) >> 1) + 7U) >> 3, 16U);
	uint32_t uvm_sz = vpu_align_up(uvm_str * uvm_scl, 4096U);
	return y_sz + uv_sz + ym_sz + uvm_sz;
}

static inline uint32_t
lmi_vpu_dec_input_size(uint32_t width, uint32_t height)
{
	uint32_t mbs_per_frame = ((width + 15U) >> 4) * ((height + 15U) >> 4);
	uint32_t num_mbs_4k = (4096U / 16U) * (2176U / 16U); /* 256 * 136 = 34816 */
	uint32_t base_res_mbs = (mbs_per_frame > num_mbs_4k) ? mbs_per_frame : num_mbs_4k;
	uint32_t div_factor = (mbs_per_frame > num_mbs_4k) ? 4U : 2U;
	uint32_t frame_size = (base_res_mbs * 256U * 3U / 2U) / div_factor;
	return vpu_align_up(frame_size, 4096U);
}

static inline uint32_t
lmi_vpu_h264d_comv_size(uint32_t width, uint32_t height, uint32_t yuv_buf_min_count)
{
	uint32_t mbs_w = (width + 15U) >> 4;
	uint32_t mbs_h = (height + 15U) >> 4;
	uint32_t col_mv_w = vpu_align_up(mbs_w << 7, 16U);
	uint32_t col_zero_w = vpu_align_up(mbs_w << 2, 16U);
	uint32_t rows_half = (mbs_h + 1U) >> 1;

	uint32_t col_zero_sz = vpu_align_up(col_zero_w * rows_half, 64U) << 1;
	col_zero_sz = vpu_align_up(col_zero_sz, 512U);

	uint32_t size_colloc = vpu_align_up(col_mv_w * rows_half, 64U) << 1;
	size_colloc = vpu_align_up(size_colloc, 512U);
	size_colloc += col_zero_sz + (256U * 2U);

	return (size_colloc * yuv_buf_min_count) + 512U;
}

static inline uint32_t
lmi_vpu_size_vpss_lb(uint32_t width, uint32_t height)
{
	uint32_t opb_top = (vpu_align_up(width, 32U) / 32U) * 256U;
	opb_top = vpu_align_up(opb_top, 256U) + (32U - 1U) * 256U;
	uint32_t alt_h = 32U * vpu_align_up(height, 16U);
	if (alt_h > opb_top)
		opb_top = alt_h;
	uint32_t opb_llb = vpu_align_up((vpu_align_up(height, 16U) / 2U) * 64U, 32U);
	return (opb_top * 2U) + (opb_llb * 2U);
}

static inline uint32_t
lmi_vpu_h264d_non_comv_size(uint32_t width, uint32_t height, uint32_t num_vpp_pipes)
{
	uint32_t dma_align = 256U;
	uint32_t al_h32 = vpu_align_up(height, 32U);
	uint32_t slices = vpu_min_u32(((al_h32 + 15U) >> 4) * 3U * 4U, 1800U);
	uint32_t size_bse = slices * (32U * 4U);
	uint32_t size_vpp = slices * 512U;

	uint32_t mbs_w = (width + 15U) >> 4;
	uint32_t mbs_h = (height + 15U) >> 4;
	uint32_t al_w16 = vpu_align_up(width, 16U);
	uint32_t al_h16 = vpu_align_up(height, 16U);

	uint32_t size = 0;
	size += vpu_align_up(size_bse, dma_align);
	size += vpu_align_up(size_vpp, dma_align);
	size += vpu_align_up(32U * (1U << 11), dma_align); /* NUM_HW_PIC_BUF(32) * SIZE_H264D_HW_PIC_T */
	size += vpu_align_up(640U * al_w16 * 3U, dma_align); /* LB_FE_TOP_DATA */
	size += vpu_align_up(64U * mbs_w, dma_align);        /* LB_FE_TOP_CTRL */
	size += vpu_align_up(64U * mbs_h, dma_align) * num_vpp_pipes; /* LB_FE_LEFT_CTRL */
	size += vpu_align_up(16U * mbs_w, dma_align);        /* LB_SE_TOP_CTRL */
	size += vpu_align_up(16U * mbs_h, dma_align) * num_vpp_pipes; /* LB_SE_LEFT_CTRL */
	size += vpu_align_up((64U * 2U * 3U) * mbs_w, dma_align); /* LB_PE_TOP_DATA */
	size += vpu_align_up(mbs_w << 7, dma_align);         /* LB_VSP_TOP */
	size += vpu_align_up(al_h16 * 32U, dma_align) * 2U;  /* LB_RECON_DMA_METADATA_WR * 2 */
	size += vpu_align_up(((width + 63U) >> 6) * ((height + 63U) >> 6) * 128U, dma_align); /* QP */
	return vpu_align_up(size, dma_align);
}

static inline uint32_t
lmi_vpu_h264d_scratch_size(uint32_t width, uint32_t height)
{
	uint32_t al_w = vpu_align_up(width, 16U);
	uint32_t al_h = vpu_align_up(height, 16U);
	uint32_t prod = al_w * al_h;
	uint32_t thresh = 1280U * 736U;
	uint32_t size_yuv = (prod <= thresh) ? ((thresh * 3U) >> 1) : ((prod * 3U) >> 1);
	uint32_t hdr = vpu_align_up(size_yuv * 1U, 256U);
	uint32_t res = vpu_align_up(size_yuv * 3U, 256U);
	return hdr + res;
}

static inline uint32_t
lmi_vpu_h264d_scratch1_size(uint32_t width, uint32_t height, uint32_t min_buf_count)
{
	/* SM8250 kona_data: num_vpp_pipes = 4, split_mode = true (OUTPUT=UBWC, OUTPUT2=NV12) */
	uint32_t cnt = (min_buf_count < 16U) ? 16U : min_buf_count;
	return lmi_vpu_h264d_comv_size(width, height, cnt) +
	       lmi_vpu_h264d_non_comv_size(width, height, 4U) +
	       lmi_vpu_size_vpss_lb(width, height);
}

static inline uint32_t
lmi_vpu_h264d_persist1_size(void)
{
	return vpu_align_up((256U + 32U) * 512U, 256U); /* 147456 = 0x24000 */
}

/* ============================================================================
 * Queue Initialization & Ring I/O Helpers
 * ============================================================================ */

struct lmi_hfi_queue_view {
	volatile struct hfi_queue_header *hdr;
	volatile uint8_t                 *ring;
	uint32_t                          ring_bytes;
};

static inline void
lmi_vpu_mb(void)
{
#if defined(__aarch64__)
	__asm__ volatile ("dsb sy" : : : "memory");
#else
	__sync_synchronize();
#endif
}

static inline void
lmi_hfi_init_queues(void *uc_va, uint32_t uc_iova,
    struct lmi_hfi_queue_view views[LMI_HFI_NUM_QUEUES])
{
	volatile struct hfi_queue_table_header *tbl =
	    (volatile struct hfi_queue_table_header *)uc_va;
	volatile struct hfi_queue_header *hdrs =
	    (volatile struct hfi_queue_header *)((uint8_t *)uc_va + LMI_HFI_QTBL_HDR_SIZE);

	static const uint32_t q_offs[LMI_HFI_NUM_QUEUES] = {
		LMI_HFI_CMDQ_OFF,
		LMI_HFI_MSGQ_OFF,
		LMI_HFI_DBGQ_OFF,
	};
	static const uint32_t q_ids[LMI_HFI_NUM_QUEUES] = {
		LMI_HFI_Q_ID_CMD,
		LMI_HFI_Q_ID_MSG,
		LMI_HFI_Q_ID_DBG,
	};

	memset(uc_va, 0, LMI_HFI_QMEM_ALLOC_SIZE);

	tbl->qtbl_version = 0;
	tbl->qtbl_size = LMI_HFI_TABLE_SIZE;
	tbl->qtbl_qhdr0_offset = LMI_HFI_QTBL_HDR_SIZE;
	tbl->qtbl_qhdr_size = LMI_HFI_QHDR_SIZE;
	tbl->qtbl_num_q = LMI_HFI_NUM_QUEUES;
	tbl->qtbl_num_active_q = LMI_HFI_NUM_QUEUES;
	tbl->device_addr = (uint64_t)(uintptr_t)uc_va;
	const char *qname = "msm_v4l2_vidc";
	for (uint32_t k = 0; qname[k] && k < sizeof(tbl->name) - 1; k++)
		tbl->name[k] = qname[k];

	for (uint32_t i = 0; i < LMI_HFI_NUM_QUEUES; i++) {
		volatile struct hfi_queue_header *qh = &hdrs[i];
		qh->qhdr_status = 1U;
		qh->qhdr_start_addr = uc_iova + q_offs[i];
		qh->qhdr_type = LMI_HFI_DFLT_QHDR | q_ids[i];
		qh->qhdr_q_size = LMI_HFI_QUEUE_DWORDS;
		qh->qhdr_pkt_size = 0;
		qh->qhdr_pkt_drop_cnt = 0;
		qh->qhdr_rx_wm = 1U;
		qh->qhdr_tx_wm = 1U;
		qh->qhdr_rx_req = (i == LMI_HFI_DBGQ_IDX) ? 0U : 1U;
		qh->qhdr_tx_req = 0U;
		qh->qhdr_rx_irq_status = 0U;
		qh->qhdr_tx_irq_status = 0U;
		qh->qhdr_read_idx = 0U;
		qh->qhdr_write_idx = 0U;

		if (views) {
			views[i].hdr = qh;
			views[i].ring = (volatile uint8_t *)uc_va + q_offs[i];
			views[i].ring_bytes = LMI_HFI_QUEUE_SIZE;
		}
	}
	lmi_vpu_mb();
}

static inline int
lmi_hfi_write_queue(struct lmi_hfi_queue_view *q, const void *pkt, bool *rx_req_out)
{
	if (!q || !q->hdr || !q->ring || !pkt)
		return -EINVAL;

	uint32_t pkt_bytes = *(const uint32_t *)pkt;
	if (pkt_bytes == 0 || (pkt_bytes & 3U) != 0)
		return -EINVAL;

	uint32_t words = pkt_bytes >> 2;
	uint32_t size_dw = q->ring_bytes >> 2;
	if (words >= size_dw)
		return -EINVAL;

	lmi_vpu_mb();
	uint32_t rd = q->hdr->qhdr_read_idx;
	uint32_t wr = q->hdr->qhdr_write_idx;
	if (rd >= size_dw || wr >= size_dw)
		return -EIO;

	uint32_t free_dw = (wr >= rd) ? (size_dw - (wr - rd)) : (rd - wr);
	if (free_dw <= words) {
		q->hdr->qhdr_tx_req = 1U;
		lmi_vpu_mb();
		return -ENOTEMPTY;
	}

	q->hdr->qhdr_tx_req = 0U;

	const uint8_t *src = (const uint8_t *)pkt;
	uint32_t new_wr = wr + words;
	uint8_t *dst = (uint8_t *)(uintptr_t)q->ring + (wr << 2);
	if (new_wr < size_dw) {
		memcpy(dst, src, words << 2);
	} else {
		new_wr -= size_dw;
		uint32_t first_bytes = (words - new_wr) << 2;
		memcpy(dst, src, first_bytes);
		if (new_wr > 0)
			memcpy((void *)(uintptr_t)q->ring, src + first_bytes, new_wr << 2);
	}

	lmi_vpu_mb();
	q->hdr->qhdr_write_idx = new_wr;
	if (rx_req_out)
		*rx_req_out = (q->hdr->qhdr_rx_req == 1U);
	lmi_vpu_mb();
	return 0;
}

static inline int
lmi_hfi_read_queue(struct lmi_hfi_queue_view *q, void *pkt_out, uint32_t max_bytes, bool *tx_req_out)
{
	if (!q || !q->hdr || !q->ring || !pkt_out)
		return -EINVAL;

	lmi_vpu_mb();
	uint32_t size_dw = q->ring_bytes >> 2;
	uint32_t is_msgq = ((q->hdr->qhdr_type & 0xFFU) == LMI_HFI_Q_ID_MSG) ? 1U : 0U;
	uint32_t rd = q->hdr->qhdr_read_idx;
	uint32_t wr = q->hdr->qhdr_write_idx;
	if (rd >= size_dw || wr >= size_dw)
		return -EIO;

	if (rd == wr) {
		q->hdr->qhdr_rx_req = is_msgq;
		lmi_vpu_mb();
		if (tx_req_out)
			*tx_req_out = false;
		return -ENODATA;
	}

	uint32_t pkt_bytes = *(volatile uint32_t *)(uintptr_t)(q->ring + (rd << 2));
	uint32_t words = pkt_bytes >> 2;
	if (words == 0 || (pkt_bytes & 3U) != 0 || pkt_bytes > LMI_HFI_VAR_HUGE_PKT_SIZE || pkt_bytes > max_bytes) {
		q->hdr->qhdr_read_idx = wr;
		q->hdr->qhdr_rx_req = is_msgq;
		lmi_vpu_mb();
		return -EIO;
	}

	uint32_t new_rd = rd + words;
	uint8_t *dst = (uint8_t *)pkt_out;
	const uint8_t *src = (const uint8_t *)(uintptr_t)q->ring + (rd << 2);
	if (new_rd < size_dw) {
		memcpy(dst, src, words << 2);
	} else {
		new_rd -= size_dw;
		uint32_t first_bytes = (words - new_rd) << 2;
		memcpy(dst, src, first_bytes);
		if (new_rd > 0)
			memcpy(dst + first_bytes, (const void *)(uintptr_t)q->ring, new_rd << 2);
	}

	q->hdr->qhdr_rx_req = (new_rd != wr) ? 0U : is_msgq;
	q->hdr->qhdr_read_idx = new_rd;
	lmi_vpu_mb();
	if (tx_req_out)
		*tx_req_out = (q->hdr->qhdr_tx_req == 1U);
	return (int)pkt_bytes;
}

/* ============================================================================
 * Packet Builders (4XX Packetization)
 * ============================================================================ */

static inline void
lmi_hfi_pkt_sys_init(struct hfi_cmd_sys_init_packet *p)
{
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SYS_INIT;
	p->arch_type = HFI_VIDEO_ARCH_OX;
}

static inline void
lmi_hfi_pkt_sys_debug_config(void *buf, uint32_t msg_mask, uint32_t debug_mode)
{
	struct hfi_cmd_sys_set_property_packet *p = (struct hfi_cmd_sys_set_property_packet *)buf;
	size_t total = sizeof(*p) + sizeof(struct hfi_debug_config) + sizeof(uint32_t);
	memset(p, 0, total);
	p->size = (uint32_t)total;
	p->packet_type = HFI_CMD_SYS_SET_PROPERTY;
	p->num_properties = 1U;
	p->rg_property_data[0] = HFI_PROPERTY_SYS_DEBUG_CONFIG;
	struct hfi_debug_config *d = (struct hfi_debug_config *)&p->rg_property_data[1];
	d->debug_config = msg_mask;
	d->debug_mode = debug_mode;
}

static inline void
lmi_hfi_pkt_sys_ubwc_config(void *buf, uint32_t highest_bank_bit)
{
	struct hfi_cmd_sys_set_property_packet *p = (struct hfi_cmd_sys_set_property_packet *)buf;
	size_t total = sizeof(*p) + sizeof(struct hfi_cmd_sys_set_ubwc_config_packet_type) + sizeof(uint32_t);
	memset(p, 0, total);
	p->size = (uint32_t)total;
	p->packet_type = HFI_CMD_SYS_SET_PROPERTY;
	p->num_properties = 1U;
	p->rg_property_data[0] = HFI_PROPERTY_SYS_UBWC_CONFIG;
	struct hfi_cmd_sys_set_ubwc_config_packet_type *u =
	    (struct hfi_cmd_sys_set_ubwc_config_packet_type *)&p->rg_property_data[1];
	u->max_channels = 8U;
	u->override_bit_info.max_channel_override = 1U;
	u->mal_length = 32U;
	u->override_bit_info.mal_length_override = 1U;
	u->highest_bank_bit = highest_bank_bit;
	u->override_bit_info.hb_override = 1U;
}

static inline void
lmi_hfi_pkt_session_init(struct hfi_cmd_sys_session_init_packet *p, uint32_t sid, uint32_t codec)
{
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SYS_SESSION_INIT;
	p->sid = sid;
	p->session_domain = HFI_VIDEO_DOMAIN_DECODER;
	p->session_codec = codec;
}

static inline void
lmi_hfi_pkt_session_simple(struct hfi_session_packet_header *p, uint32_t pkt_type, uint32_t sid)
{
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = pkt_type;
	p->sid = sid;
}

static inline void
lmi_hfi_pkt_session_end(struct hfi_cmd_sys_session_end_packet *p, uint32_t sid)
{
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SYS_SESSION_END;
	p->sid = sid;
}

static inline void
lmi_hfi_pkt_session_start(struct hfi_cmd_session_start_packet *p, uint32_t sid)
{
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SESSION_START;
	p->sid = sid;
}

static inline void
lmi_hfi_pkt_session_stop(struct hfi_cmd_session_stop_packet *p, uint32_t sid)
{
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SESSION_STOP;
	p->sid = sid;
}

static inline void
lmi_hfi_pkt_session_flush(struct hfi_cmd_session_flush_packet *p, uint32_t sid, uint32_t flush_type)
{
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SESSION_FLUSH;
	p->sid = sid;
	p->flush_type = flush_type;
}

static inline void
lmi_hfi_pkt_session_resume(struct hfi_cmd_session_resume_packet *p, uint32_t sid)
{
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SESSION_RESUME;
	p->sid = sid;
}

static inline void
lmi_hfi_pkt_session_continue(struct hfi_cmd_session_continue_packet *p, uint32_t sid)
{
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SESSION_CONTINUE;
	p->sid = sid;
}

static inline void
lmi_hfi_pkt_session_abort(struct hfi_cmd_sys_session_abort_packet *p, uint32_t sid)
{
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SYS_SESSION_ABORT;
	p->sid = sid;
}

static inline void
lmi_hfi_pkt_session_get_buf_req(struct hfi_cmd_session_get_property_packet *p, uint32_t sid)
{
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SESSION_GET_PROPERTY;
	p->sid = sid;
	p->num_properties = 1U;
	p->rg_property_data[0] = HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS;
}

static inline void
lmi_hfi_pkt_session_set_property(void *buf, uint32_t sid, uint32_t prop_id,
    const void *pdata, uint32_t pdata_size)
{
	struct hfi_cmd_session_set_property_packet *p = (struct hfi_cmd_session_set_property_packet *)buf;
	p->size = (uint32_t)sizeof(*p) + pdata_size;
	p->packet_type = HFI_CMD_SESSION_SET_PROPERTY;
	p->sid = sid;
	p->num_properties = 1U;
	p->rg_property_data[0] = prop_id;
	if (pdata_size && pdata)
		memcpy(&p->rg_property_data[1], pdata, pdata_size);
}

static inline void
lmi_hfi_pkt_session_set_buffers(void *buf, uint32_t sid, uint32_t buffer_type,
    uint32_t buffer_size, uint32_t num_buffers, const uint32_t *iova_addrs)
{
	struct hfi_cmd_session_set_buffers_packet *p = (struct hfi_cmd_session_set_buffers_packet *)buf;
	p->packet_type = HFI_CMD_SESSION_SET_BUFFERS;
	p->sid = sid;
	p->buffer_type = buffer_type;
	p->buffer_size = buffer_size;
	p->extra_data_size = 0;
	p->min_buffer_size = buffer_size;
	p->num_buffers = num_buffers;

	if (buffer_type == HFI_BUFFER_OUTPUT || buffer_type == HFI_BUFFER_OUTPUT2) {
		p->size = (uint32_t)sizeof(*p) - (uint32_t)sizeof(uint32_t) +
		    num_buffers * (uint32_t)sizeof(struct hfi_buffer_info);
		struct hfi_buffer_info *bi = (struct hfi_buffer_info *)p->rg_buffer_info;
		for (uint32_t i = 0; i < num_buffers; i++) {
			bi[i].buffer_addr = iova_addrs[i];
			bi[i].extra_data_addr = 0;
		}
	} else {
		p->size = (uint32_t)sizeof(*p) + (num_buffers - 1U) * (uint32_t)sizeof(uint32_t);
		for (uint32_t i = 0; i < num_buffers; i++)
			p->rg_buffer_info[i] = iova_addrs[i];
	}
}

static inline void
lmi_hfi_pkt_session_release_buffers(void *buf, uint32_t sid, uint32_t buffer_type,
    uint32_t buffer_size, uint32_t num_buffers, const uint32_t *iova_addrs, int32_t response_req)
{
	struct hfi_cmd_session_release_buffer_packet *p = (struct hfi_cmd_session_release_buffer_packet *)buf;
	p->packet_type = HFI_CMD_SESSION_RELEASE_BUFFERS;
	p->sid = sid;
	p->buffer_type = buffer_type;
	p->buffer_size = buffer_size;
	p->extra_data_size = 0;
	p->response_req = response_req;
	p->num_buffers = num_buffers;

	if (buffer_type == HFI_BUFFER_OUTPUT || buffer_type == HFI_BUFFER_OUTPUT2) {
		p->size = (uint32_t)sizeof(*p) - (uint32_t)sizeof(uint32_t) +
		    num_buffers * (uint32_t)sizeof(struct hfi_buffer_info);
		struct hfi_buffer_info *bi = (struct hfi_buffer_info *)p->rg_buffer_info;
		for (uint32_t i = 0; i < num_buffers; i++) {
			bi[i].buffer_addr = iova_addrs[i];
			bi[i].extra_data_addr = 0;
		}
	} else {
		p->size = (uint32_t)sizeof(*p) + (num_buffers - 1U) * (uint32_t)sizeof(uint32_t);
		for (uint32_t i = 0; i < num_buffers; i++)
			p->rg_buffer_info[i] = iova_addrs[i];
	}
}

static inline void
lmi_hfi_pkt_session_etb(struct hfi_cmd_session_empty_buffer_compressed_packet *p,
    uint32_t sid, uint64_t timestamp, uint32_t flags, uint32_t offset,
    uint32_t alloc_len, uint32_t filled_len, uint32_t input_tag, uint32_t iova)
{
	memset(p, 0, sizeof(*p));
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SESSION_EMPTY_BUFFER;
	p->sid = sid;
	p->time_stamp_hi = (uint32_t)(timestamp >> 32);
	p->time_stamp_lo = (uint32_t)(timestamp & 0xffffffffU);
	p->flags = flags;
	p->offset = offset;
	p->alloc_len = alloc_len;
	p->filled_len = filled_len;
	p->input_tag = input_tag;
	p->packet_buffer = iova;
}

static inline void
lmi_hfi_pkt_session_ftb_stream(struct hfi_cmd_session_fill_buffer_packet *p,
    uint32_t sid, uint32_t stream_id, uint32_t offset, uint32_t alloc_len,
    uint32_t output_tag, uint32_t iova)
{
	memset(p, 0, sizeof(*p));
	p->size = (uint32_t)sizeof(*p);
	p->packet_type = HFI_CMD_SESSION_FILL_BUFFER;
	p->sid = sid;
	p->stream_id = stream_id;
	p->offset = offset;
	p->alloc_len = alloc_len;
	p->filled_len = 0;
	p->output_tag = output_tag;
	p->packet_buffer = iova;
}

static inline void
lmi_hfi_pkt_session_ftb(struct hfi_cmd_session_fill_buffer_packet *p,
    uint32_t sid, uint32_t offset, uint32_t alloc_len, uint32_t output_tag, uint32_t iova)
{
	lmi_hfi_pkt_session_ftb_stream(p, sid, 0, offset, alloc_len, output_tag, iova);
}

#endif /* _HAKIOS_LMI_VPU_HFI_H_ */
