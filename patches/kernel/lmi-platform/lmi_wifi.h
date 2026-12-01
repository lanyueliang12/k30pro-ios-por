/* lmi (Redmi K30 Pro Zoom Edition) — QCA6390 PCIe0 / MHI Wi-Fi port.
 *
 * Derived from the Xiaomi Mi 10 (umi) port by JopangJovan:
 *   devices/xiaomi-mi-10/overlays/{xnu/files/bsd/{dev,sys}/umi_{pcie,mhi}.*,
 *                                  wifi/lx/src/*}
 *
 * Everything that is SoC-level was measured identical between umi and lmi:
 *   PCIe regs      parf 0x01c00000  phy 0x01c06000  dm_core 0x60000000
 *   PHY status     0x814 bit 6      PHY version 0x44e
 *   PHY sequence   99 entries, offset and value byte-for-byte identical
 *   GPIO           PERST 79, wlan-en 20, CLKREQ 80, WAKE 81
 *   SMMU           sid-base 0x1c00, iommu-map 0x1c00/0x1c01
 *   DMA pool       0xa0000000 length 0x10000000
 *   IPCR           channels 20 (TX) / 21 (RX), 3 event rings
 *   Firmware       amss20.bin / m3.bin / bdwlan.elf / regdb.bin
 *
 * What differs, and is changed here:
 *   MHI channels   128 -> 30           (DT mhi,max-channels)
 *   IPA buffer     8192 -> 32768       (DT mhi,buffer-len)
 *   Rail voltages  see lmi_rail_*      (DT qcom,init-voltage)
 *
 * Sources of every number, measured 2026-11-12 on a lmipro device:
 *   /sys/firmware/fdt (pulled, 908,808 bytes)
 *   /sys/class/regulator/regulator.N/{name,microvolts,state}
 *   /vendor/firmware_mnt/image/qca6390/*
 */
#ifndef _SYS_LMI_WIFI_H_
#define _SYS_LMI_WIFI_H_

#include <stdbool.h>
#include <stdint.h>

/* ---- PCIe aperture (DT: /soc/qcom,pcie@1c00000 reg-names) ------------------ */
#define LMI_PCIE_PARF        0x01c00000u
#define LMI_PCIE_PHY         0x01c06000u
#define LMI_PCIE_DM_CORE     0x60000000u
/* ATU / CONF / BAR are the windows umi_pcie.c chooses to map the endpoint
 * through, not the addresses in this phone's DT reg property. They have to
 * match umi's values or its iATU programming lands somewhere else.
 * DT reg for PCIe0 is parf/phy/dm_core/elbi/iatu/conf =
 *   0x01c00000 / 0x01c06000 / 0x60000000 / 0x0f1d6000 / 0x0f200000 / 0x00a86000
 * and is recorded here for reference only. */
#define LMI_PCIE_ELBI        0x0f1d6000u   /* from DT, unused by umi_pcie.c */
#define LMI_PCIE_ATU         0x60001000u   /* umi_pcie.c ATU  */
#define LMI_PCIE_CONF        0x60100000u   /* umi_pcie.c CONF */
#define LMI_PCIE_BAR_BASE    0x60300000u   /* umi_pcie.c BAR  */

/* ---- GPIO (DT: perst-gpio / wake-gpio / cnss wlan-en-gpio) ----------------- */
#define LMI_GPIO_TLMM        0x0f900000u   /* Kona NORTH tile */
#define LMI_GPIO_PERST       79u
#define LMI_GPIO_WLAN_EN     20u
#define LMI_GPIO_BT_EN       21u
#define LMI_GPIO_CLKREQ      80u
#define LMI_GPIO_WAKE        81u

/* ---- GCC (DT clocks under /soc/qcom,pcie@1c00000) ------------------------- */
#define LMI_GCC              0x00100000u

/* ---- SMMU (DT: qcom,smmu-sid-base, cnss_pci_iommu_group) ------------------ */
#define LMI_SMMU_SID_BASE    0x1c00u
#define LMI_SMMU_SID_WIFI    0x1c01u

/* What the SMMU layer (lmi_smmu.c) matches on. PCIe0 supplies the 0x1c00 base
 * and the stream number carries the function: 0x1c01 is the Wi-Fi function, so
 * that is the stream to translate -- not the DSP's 0x1c00, which HakiOS's own
 * radio_space_* code was written for. The mask of 1 means "this stream and the
 * one bit next to it", which is how SM8250's own device tree describes it. */
#define LMI_SMMU_STREAM      LMI_SMMU_SID_WIFI
/*
 * Mask 0, not 1.
 *
 * HakiOS's own radio code has two modes and this is the one that belongs to a
 * PCIe client: RADIO_STREAM 0x1c01 with RADIO_STREAM_MASK 0 when
 * umi_smmu_client is set (umi_wifi.c does exactly that), and 0x1c00 with mask 1
 * for the DSP path. A mask of 0 matches the stream exactly; a mask of 1 covers
 * 0x1c00 and 0x1c01 both. The hypervisor takes one match register per stream
 * and is the thing that has to accept the write -- with mask 1 it refused
 * (SMR read back 0), and this is the value the working port uses.
 */
#define LMI_SMMU_STREAM_MASK 0x0000u

/* lmi_smmu.c */
struct umi_mhi_dma;                     /* sys/umi_mhi.h defines it */
int  lmi_smmu_start(void);
int  lmi_smmu_allocate(void *, unsigned long, struct umi_mhi_dma *);
void lmi_smmu_sync(void *, const struct umi_mhi_dma *);
void lmi_smmu_report_faults(void);
bool lmi_smmu_bypass_allowed(void);
void lmi_smmu_use_physical(void);

/* lmi_firmware.c: BHI + READY + BHIE, then mission mode. The caller hands over
 * the MHI host it already probed, so this module needs none of the driver's own
 * state. */
struct umi_mhi;
int  lmi_wifi_load_firmware(struct umi_mhi *);

/* ---- DMA pool (DT: qcom,iommu-dma-addr-pool = <0xa0000000 0x10000000>) ---- */
#define LMI_DMA_START        0xa0000000ull
#define LMI_DMA_END          0xb0000000ull

/* ---- MHI (DT: cnss-qca6390 node) ----------------------------------------- */
#define LMI_MHI_CHANNELS     30u          /* was 128 on umi */
#define LMI_MHI_IPCR_BUFFER  32768u       /* was 8192 on umi */
#define LMI_MHI_IPCR_TX_CH   20u
#define LMI_MHI_IPCR_RX_CH   21u
#define LMI_MHI_EVENT_RINGS  3u

/* ---- device identity ----------------------------------------------------- */
#define LMI_PCI_VENDOR       0x17cbu
#define LMI_PCI_DEVICE_QCA6390 0x1101u

/* ---- boot-arg steps (the three checkpoints) -------------------------------
 * lmi_wifi=1  read-only survey: GCC clock state, TLMM pin state, PHY regs.
 *             Nothing is written. Ends the sequence if the apertures do not map.
 * lmi_wifi=2  step 1 + power the rails and enumerate PCIe0. Stops with
 *             memory decoding enabled and bus mastering disabled.
 * lmi_wifi=3  step 2 + SMMU + MHI probe (BHI/BHIE layout, MHIVER).
 * Each step prints what it is about to touch and what it found after, reads
 * before writes, and a step that does not find what it needs ends the
 * sequence instead of going on blind.
 */
#define LMI_WIFI_STEP_SURVEY      1
#define LMI_WIFI_STEP_ENUMERATE   2
#define LMI_WIFI_STEP_MHI_PROBE   3

/* ---- rails (DT: cnss vdd-wlan-* + pcie vreg-*, measured live) -------------
 * resource names are the SM8250 command-database names; voltages are the
 * DT qcom,init-voltage for this phone, not the umi values.
 */
struct lmi_rail {
	const char *resource;
	unsigned    mv;
};

extern const struct lmi_rail lmi_wifi_rails[];
extern const unsigned        lmi_wifi_rail_count;

/* Entry points. Each returns 0 or a positive errno. */
int  lmi_wifi_survey(void);           /* step 1 */
int  lmi_wifi_enumerate(void);        /* step 2 (calls survey first) */
int  lmi_wifi_mhi_probe(void);        /* step 3 (calls enumerate first) */
int  lmi_wifi_power_rails(void);
void lmi_wifi_quiesce(void);

#endif /* _SYS_LMI_WIFI_H_ */
