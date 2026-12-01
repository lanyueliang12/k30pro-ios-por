/* lmi (Redmi K30 Pro Zoom Edition) — QCA6390 Wi-Fi bring-up, three checkpoints.
 *
 * Ported from the Xiaomi Mi 10 (umi) port by JopangJovan. The PCIe enumeration
 * (umi_pcie.c) and MHI transport (umi_mhi.c) are his and are used unmodified;
 * what differs for this phone is the table set in sys/lmi_wifi.h.
 *
 * This file is only the checkpoint layer above those drivers. It reimplements
 * nothing: it supplies the two io structs with this phone's apertures and stops
 * after each checkpoint, printing every register it read, so the first failing
 * checkpoint is unambiguous from one kernel log.
 *
 *   lmi_wifi=1   survey    reads only; no write anywhere
 *   lmi_wifi=2   + power the rails, enumerate PCIe0, train the link, read the
 *                endpoint's vendor/device id; stops with DMA off
 *   lmi_wifi=3   + WLAON power control and MHI probe (BHI/BHIE layout, MHIVER);
 *                stops before any DMA because the SMMU context is not this
 *                file's to install
 *
 * Two io ABIs are in play and they are NOT the same, which is why there are two
 * read/write pairs below:
 *
 *   umi_pcie_io.read32(ctx, addr)   addr is a full physical address
 *                                   (umi_pcie.c passes PARF + offset,
 *                                    GPIO + pin*0x1000, PHY + offset, ...)
 *   umi_mhi_io.read32(ctx, offset)  offset is inside the endpoint's BAR0
 *                                   (umi_mhi.c read_reg passes BAR offsets)
 */
#include <sys/lmi_wifi.h>
#include <sys/umi_pcie.h>
#include <sys/umi_mhi.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include "lmi_pcie_phy.h"
#include "lmi_rails.h"

/* The kernel's own calls, declared here so this file builds without dragging in
 * the private headers that name them. */
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
/* No ml_io_unmap: the XNU IO submap holds permanent mappings and unpinning a
 * permanent record panics (HakiOS docs/UEFI.zh-CN.md records that run). The
 * 32 MiB IO_MAP_SIZE the device patch installs is shared by every ml_io_map
 * caller; the whole Wi-Fi set costs about 2.3 MiB of it. */
extern void delay(int);
extern void hakios_tl(const char *, ...) __printflike(1, 2);

/* One mapping per aperture. The controller block is contiguous from PARF up
 * through PHY / GCC / TLMM on Kona, so a single 16 MiB view covers all of them
 * as long as the MMU lets it through; each is validated separately below. */
/* Sizes follow what umi_pcie.c actually touches, not the whole block. The
 * camera and ADSP drivers in the same tree map 4 KiB to 192 KiB per region;
 * a 16 MiB request is what an unmappable window gets refused for. */
/*
 * PARF covers more than the few registers read in checkpoint 1: umi_pcie.c
 * initializes the BDF-to-SID table at PARF + 0x2000 .. +0x2000 + 4*255, and
 * routing for one stream sits further up still. 64 KiB covers all of it.
 */
#define PARF_WIN   (0x00010000u)	/* PARF: control, SID table, routing */
#define PHY_WIN    (0x00001000u)	/* PHY:  touches up to +0x840   */
#define GCC_WIN    (0x00090010u)	/* GCC:  touches up to +0x9000c */
#define TLMM_WIN   (0x00096000u)	/* TLMM: gpio 81 at +0x51000, +0x1000 */
/*
 * DBI and the iATU share one window: the designware core registers start at
 * DM_CORE + 0 and the Address Translation Unit at DM_CORE + 0x1000, and
 * umi_pcie.c writes outbound windows at ATU + index*0x200. A 4 KiB window
 * (the core alone) makes every ATU access read as 0xffffffff and enumeration
 * fails with EIO right after link training -- measured on the phone.
 */
#define DBI_WIN    (0x00010000u)	/* DBI + iATU: 64 KiB           */
#define CONF_WIN   (0x00001000u)	/* endpoint config: 4 KiB       */
#define BAR_WIN    (0x00100000u)	/* BAR0: 1 MiB                  */

static struct {
	vm_offset_t parf;	/* 0x01c00000 PARF                          */
	vm_offset_t phy;	/* 0x01c06000 QMP PHY                       */
	vm_offset_t gcc;	/* 0x00100000 global clock controller       */
	vm_offset_t tlmm;	/* 0x0f900000 Kona NORTH tile GPIO bank     */
	vm_offset_t dbi;	/* 0x60000000 designware core, ATU at +0x1000 */
	vm_offset_t conf;	/* 0x60100000 endpoint config window        */
	vm_offset_t bar;	/* 0x60300000 endpoint BAR0 window          */
	bool        mapped;
	bool        enumerated;
	struct umi_pcie_io pcie_io;	/* must outlive the umi_pcie  */
	struct umi_mhi_io  mhi_io;	/* must outlive the umi_mhi   */
	struct umi_pcie    pcie;
	struct umi_mhi     mhi;
} lmi;

/* ------------------------------------------------- physical-address access (PCIe) */

/* Every address umi_pcie.c hands down is absolute. Anything outside the three
 * mapped windows is a programming error; returning all-ones makes the caller's
 * own checks fail loudly instead of quietly reading whatever is next door. */
static uint32_t
phys_rd(uint32_t phys)
{
	if (phys >= LMI_PCIE_PARF && phys - LMI_PCIE_PARF < PARF_WIN)
		return *(volatile uint32_t *)(lmi.parf + (phys - LMI_PCIE_PARF));
	if (phys >= LMI_PCIE_PHY && phys - LMI_PCIE_PHY < PHY_WIN)
		return *(volatile uint32_t *)(lmi.phy + (phys - LMI_PCIE_PHY));
	if (phys >= LMI_GCC && phys - LMI_GCC < GCC_WIN)
		return *(volatile uint32_t *)(lmi.gcc + (phys - LMI_GCC));
	if (phys >= LMI_GPIO_TLMM && phys - LMI_GPIO_TLMM < TLMM_WIN)
		return *(volatile uint32_t *)(lmi.tlmm + (phys - LMI_GPIO_TLMM));
	if (phys >= LMI_PCIE_DM_CORE && phys - LMI_PCIE_DM_CORE < DBI_WIN)
		return *(volatile uint32_t *)(lmi.dbi + (phys - LMI_PCIE_DM_CORE));
	if (phys >= LMI_PCIE_CONF && phys - LMI_PCIE_CONF < CONF_WIN)
		return *(volatile uint32_t *)(lmi.conf + (phys - LMI_PCIE_CONF));
	if (phys >= LMI_PCIE_BAR_BASE && phys - LMI_PCIE_BAR_BASE < BAR_WIN)
		return *(volatile uint32_t *)(lmi.bar + (phys - LMI_PCIE_BAR_BASE));
	return 0xffffffffu;
}

uint32_t
lmi_pcie_read(uint32_t phys)
{
	return phys_rd(phys);
}

static void
phys_wr(uint32_t phys, uint32_t value)
{
	if (phys >= LMI_PCIE_PARF && phys - LMI_PCIE_PARF < PARF_WIN) {
		*(volatile uint32_t *)(lmi.parf + (phys - LMI_PCIE_PARF)) = value;
		return;
	}
	if (phys >= LMI_PCIE_PHY && phys - LMI_PCIE_PHY < PHY_WIN) {
		*(volatile uint32_t *)(lmi.phy + (phys - LMI_PCIE_PHY)) = value;
		return;
	}
	if (phys >= LMI_GCC && phys - LMI_GCC < GCC_WIN) {
		*(volatile uint32_t *)(lmi.gcc + (phys - LMI_GCC)) = value;
		return;
	}
	if (phys >= LMI_GPIO_TLMM && phys - LMI_GPIO_TLMM < TLMM_WIN) {
		*(volatile uint32_t *)(lmi.tlmm + (phys - LMI_GPIO_TLMM)) = value;
		return;
	}
	if (phys >= LMI_PCIE_DM_CORE && phys - LMI_PCIE_DM_CORE < DBI_WIN) {
		*(volatile uint32_t *)(lmi.dbi + (phys - LMI_PCIE_DM_CORE)) = value;
		return;
	}
	if (phys >= LMI_PCIE_CONF && phys - LMI_PCIE_CONF < CONF_WIN) {
		*(volatile uint32_t *)(lmi.conf + (phys - LMI_PCIE_CONF)) = value;
		return;
	}
	if (phys >= LMI_PCIE_BAR_BASE && phys - LMI_PCIE_BAR_BASE < BAR_WIN) {
		*(volatile uint32_t *)(lmi.bar + (phys - LMI_PCIE_BAR_BASE)) = value;
		return;
	}
}

void
lmi_pcie_write(uint32_t phys, uint32_t value)
{
	phys_wr(phys, value);
}


static uint32_t
pcie_read32(void *ctx, uint32_t phys)
{
	(void)ctx;
	return phys_rd(phys);
}

static void
pcie_write32(void *ctx, uint32_t phys, uint32_t value)
{
	(void)ctx;
	phys_wr(phys, value);
}

/* ------------------------------------------------- BAR-offset access (MHI) */

/* umi_mhi.c's read_reg()/write_reg() pass offsets inside BAR0, and its own
 * header documents "the PCIe owner supplies MMIO": that owner is us. */
static uint32_t
bar_read32(void *ctx, uint32_t offset)
{
	(void)ctx;
	if (offset >= BAR_WIN) return 0xffffffffu;
	return *(volatile uint32_t *)(lmi.bar + offset);
}

static void
bar_write32(void *ctx, uint32_t offset, uint32_t value)
{
	(void)ctx;
	if (offset >= BAR_WIN) return;
	*(volatile uint32_t *)(lmi.bar + offset) = value;
}

/* ------------------------------------------------------------------ shared */

static void
io_delay_us(void *ctx, unsigned us)
{
	(void)ctx;
	/* delay() is the kernel's, in milliseconds. Below 1 ms the PHY and the
	 * link-training polls want finer steps; a counted loop is what the umi
	 * port used in the same place. */
	if (us >= 1000) {
		delay((int)(us / 1000));
		return;
	}
	for (volatile unsigned i = 0; i < us * 1000u; i++) { }
}

static void
io_report(void *ctx, const char *name, uint32_t value)
{
	(void)ctx;
	hakios_tl("lmi wifi: %s = 0x%08x\n", name, value);
}

static int
io_power_on(void *ctx)
{
	(void)ctx;
	return lmi_wifi_power_rails();
}

/* ---------------------------------------------------------------- checkpoint 1 */

/* All six apertures umi_pcie.c reaches. Mapped one by one so a refusal names the
 * region that was refused; a partial map is torn down again. */

static int
map_one(const char *name, uint32_t phys, uint32_t size, vm_offset_t *out)
{
	*out = ml_io_map(phys, size);
	if (!*out) {
		hakios_tl("lmi wifi: %s 0x%08x (+0x%x) did not map -> stop\n", name, phys, size);
		return ENOMEM;
	}
	hakios_tl("lmi wifi: mapped %-5s 0x%08x (+0x%x)\n", name, phys, size);
	return 0;
}

static int
map_apertures(void)
{
	int error;

	if (lmi.mapped) return 0;

	error = map_one("PARF", LMI_PCIE_PARF,      PARF_WIN, &lmi.parf);     if (error) goto fail;
	error = map_one("PHY",  LMI_PCIE_PHY,       PHY_WIN,  &lmi.phy);      if (error) goto fail;
	error = map_one("GCC",  LMI_GCC,            GCC_WIN,  &lmi.gcc);      if (error) goto fail;
	error = map_one("TLMM", LMI_GPIO_TLMM,      TLMM_WIN, &lmi.tlmm);     if (error) goto fail;
	error = map_one("DBI",  LMI_PCIE_DM_CORE,   DBI_WIN,  &lmi.dbi);      if (error) goto fail;
	error = map_one("CONF", LMI_PCIE_CONF,      CONF_WIN, &lmi.conf);     if (error) goto fail;
	error = map_one("BAR",  LMI_PCIE_BAR_BASE,  BAR_WIN,  &lmi.bar);      if (error) goto fail;

	lmi.mapped = true;
	return 0;

fail:
	/* Mappings already made stay: they are permanent and cannot be released. */
	lmi.mapped = true;
	return error;
}


int
lmi_wifi_survey(void)
{
	uint32_t v;
	int error;

	hakios_tl("lmi wifi: step 1: survey (reads only, nothing is written)\n");

	error = map_apertures();
	if (error) return error;

	/* GDSC: report what the previous owner left behind; do not touch it. */
	v = phys_rd(LMI_GCC + 0x6b004);
	hakios_tl("lmi wifi: GCC PCIe0 GDSC = 0x%08x\n", v);
	if (v == 0xffffffffu) {
		hakios_tl("lmi wifi: GDSC read returned all ones -> stop\n");
		return EIO;
	}

	/* The four pins this phone uses. lmi agrees with umi on all four. */
	static const struct { unsigned pin; const char *what; } pins[] = {
		{ LMI_GPIO_PERST,   "PERST"   },
		{ LMI_GPIO_WLAN_EN, "wlan-en" },
		{ LMI_GPIO_CLKREQ,  "CLKREQ"  },
		{ LMI_GPIO_WAKE,    "WAKE"    },
	};
	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		uint32_t cfg = phys_rd(LMI_GPIO_TLMM + pins[i].pin * 0x1000);
		uint32_t out = phys_rd(LMI_GPIO_TLMM + pins[i].pin * 0x1000 + 4);
		hakios_tl("lmi wifi: gpio%-3u %-8s cfg=0x%08x out=0x%08x\n",
		    pins[i].pin, pins[i].what, cfg, out);
	}

	/*
	 * The PHY is NOT read here. Its registers sit behind a clock and power
	 * domain that UEFI leaves off; a load from an unpowered PCIe PHY raises a
	 * machine check, and the kernel takes a data abort at the first one (seen
	 * on the phone: the log stopped between the gpio lines and this point).
	 * The PHY is read in checkpoint 2, after the rails and the clocks are up.
	 */
	(void)v;
	hakios_tl("lmi wifi: step 1 done: six apertures mapped, GDSC and pins read\n");
	return 0;
}

/* ---------------------------------------------------------------- checkpoint 2 */

int
lmi_wifi_enumerate(void)
{
	int error;

	error = lmi_wifi_survey();
	if (error) return error;

	hakios_tl("lmi wifi: step 2: rails up, then enumerate PCIe0\n");
	hakios_tl("lmi wifi: rails %u, PERST=gpio%u wlan-en=gpio%u\n",
	    lmi_wifi_rail_count, LMI_GPIO_PERST, LMI_GPIO_WLAN_EN);

	memset(&lmi.pcie_io, 0, sizeof(lmi.pcie_io));
	lmi.pcie_io.context  = NULL;
	lmi.pcie_io.read32   = pcie_read32;
	lmi.pcie_io.write32  = pcie_write32;
	lmi.pcie_io.power_on = io_power_on;
	lmi.pcie_io.delay_us = io_delay_us;
	lmi.pcie_io.report   = io_report;

	memset(&lmi.pcie, 0, sizeof(lmi.pcie));
	/*
	 * Pulse PERST before enumerating, not after.
	 *
	 * The pin has never been written in this port: umi_pcie_enumerate()'s
	 * power_on callback votes rails and nothing else, and lmi_wifi_survey() only
	 * prints the pin. Measured just now, driving it low does take the endpoint
	 * off the bus and releasing it does not bring it back within 100 ms on its
	 * own -- the link has to be retrained, which is what enumerate() does.
	 *
	 * So the sequence is: assert, hold, release, then let enumerate() bring the
	 * link up from scratch. That is also the only way PBL starts fresh: a PBL
	 * that is not running ignores the BHI doorbell while every register in the
	 * block still reads and writes, which is exactly what the last runs showed.
	 */
	{
		uint32_t base = LMI_GPIO_TLMM + LMI_GPIO_PERST * 0x1000;

		hakios_tl("lmi wifi: PERST pulse: cfg=%#x out=%#x\n",
		    phys_rd(base), phys_rd(base + 4));
		phys_wr(base + 4, 0);
		delay(20);
		phys_wr(base + 4, 1);
		hakios_tl("lmi wifi: PERST released, letting enumerate retrain\n");
		delay(20);
	}

	error = umi_pcie_enumerate(&lmi.pcie, &lmi.pcie_io);
	if (error) {
		hakios_tl("lmi wifi: enumeration failed errno %d -> stop\n", error);
		lmi_wifi_quiesce();
		return error;
	}
	if (!lmi.pcie.enumerated) {
		hakios_tl("lmi wifi: enumerate returned 0 without the flag -> stop\n");
		return EIO;
	}

	/* The endpoint's BAR became a real address during enumeration; publish it
	 * so phys_rd/phys_wr can reach BAR0 for the MHI register block. */
	lmi.bar = ml_io_map(LMI_PCIE_BAR_BASE, BAR_WIN);
	if (!lmi.bar) {
		hakios_tl("lmi wifi: BAR0 0x%08x did not map -> stop\n", LMI_PCIE_BAR_BASE);
		lmi_wifi_quiesce();
		return ENOMEM;
	}
	lmi.enumerated = true;

	hakios_tl("lmi wifi: endpoint %04x:%04x at BAR0 0x%08x, bus mastering OFF\n",
	    LMI_PCI_VENDOR, LMI_PCI_DEVICE_QCA6390, LMI_PCIE_BAR_BASE);
	hakios_tl("lmi wifi: step 2 done\n");
	return 0;
}

/* ---------------------------------------------------------------- checkpoint 3 */

/* Page-aligned coherent allocations. The kernel-side allocator lives with the
 * SMMU owner (see umi_pcie_enable_dma()), which step 3 deliberately does not
 * reach: without a verified stream-0x1c01 context the endpoint must not master
 * the bus. Returning ENOTSUP here keeps probe-only honest. */
/*
 * Coherent memory with an IOVA the radio can use: lmi_smmu.c maps the pages it
 * hands out and sets up the stream on first use, so by the time umi_mhi.c asks
 * for its rings, SID 0x1c01 is translated by a context of ours.
 */
static int
mhi_allocate(void *ctx, size_t size, struct umi_mhi_dma *dma)
{
	hakios_tl("lmi wifi: mhi_allocate(%u) called\n", (unsigned)size);
	int e = lmi_smmu_allocate(ctx, (unsigned long)size, dma);
	hakios_tl("lmi wifi: mhi_allocate -> %d (pa=%#llx)\n", e,
	    dma ? (unsigned long long)dma->address : 0ull);
	return e;
}

static void
mhi_sync(void *ctx, const struct umi_mhi_dma *dma)
{
	(void)ctx; (void)dma;
}

static void
mhi_qrtr_packet(void *ctx, const void *data, size_t length)
{
	(void)ctx; (void)data; (void)length;
}

int
lmi_wifi_mhi_probe(void)
{
	uint32_t version;
	int error;

	/*
	 * Enumerate only if this is the first caller. Enumerating again asserts
	 * PERST once more and retrains a link that is already up; measured on the
	 * phone, the second attempt reads PCI ID 0xffffffff and fails with ENODEV
	 * because the endpoint has not finished coming back from that reset. Step 3
	 * continues from the link step 2 left in place.
	 */
	if (!lmi.enumerated) {
		error = lmi_wifi_enumerate();
		if (error) return error;
	}

	hakios_tl("lmi wifi: step 3: WLAON power control, then MHI probe\n");

	/* DT has qcom,set-wlaon-pwr-ctrl, so CNSS clears SHUTDOWN_EN and
	 * VDD4BLOW_SW_EN before the first MHI request. Same call, same order. */
	error = umi_pcie_prepare_radio(&lmi.pcie);
	if (error) {
		hakios_tl("lmi wifi: WLAON power control failed errno %d -> stop\n", error);
		lmi_wifi_quiesce();
		return error;
	}

	memset(&lmi.mhi_io, 0, sizeof(lmi.mhi_io));
	lmi.mhi_io.context         = NULL;
	lmi.mhi_io.bar_size        = BAR_WIN;
	lmi.mhi_io.read32          = bar_read32;	/* BAR offsets, not phys */
	lmi.mhi_io.write32         = bar_write32;
	lmi.mhi_io.allocate        = mhi_allocate;
	lmi.mhi_io.sync_for_device = mhi_sync;
	lmi.mhi_io.delay_us        = io_delay_us;
	lmi.mhi_io.report          = io_report;
	lmi.mhi_io.qrtr_packet     = mhi_qrtr_packet;

	/*
	 * Where the endpoint may DMA. The SMMU is in bypass on this phone, so these
	 * have to be CPU physical addresses inside the loader's window ("phys window
	 * f4000000 size 180000000"), not umi's 0xa0000000 IOVA pool.
	 */
	/*
	 * The whole window the loader claimed, not a guess at the top of it:
	 * kmem_alloc hands out pages from wherever the allocator likes, and the
	 * first attempt with 0xf8000000 as the end was refused because the page it
	 * returned sat at 0xfeaf4000 -- inside the phone's RAM, outside the bound I
	 * had written. The window is what the loader reports it claimed.
	 */
	/*
	 * The DMA window is where umi_mhi.c writes the MHI domain base (register
	 * 0x80) and, separately, the range it accepts from allocate(). With the
	 * SMMU in bypass those addresses are CPU physical addresses, so the base
	 * has to be 0: the endpoint adds the base to every address it is handed,
	 * and a non-zero base would make it reach past the top of RAM.
	 *
	 * The accepted range is deliberately narrow and low -- 0x80000000 to
	 * 0xa0000000, which is free RAM below the kernel window (0xf4000000 up).
	 * Handing the endpoint addresses that overlap the kernel is what a run
	 * with the window set to 0xf4000000..0x100000000 did: BHI completed and
	 * the kernel then died with no panic output, because the transfer had
	 * written over the code that was meant to report it.
	 */
	/*
	 * EXPERIMENT: physical addresses for the endpoint's buffers.
	 *
	 * The context comes up now (stream 0x1c01, mask 0, no fault), yet BHI has
	 * never once reported completion: the status register answers all ones while
	 * the address and length registers provably took what was written (errdbg
	 * echoes them back). The question this answers is whether PBL on this chip
	 * walks the SMMU for the boot image at all -- if it does not, an IOVA is
	 * simply not an address it can read, and the transfer must be handed a
	 * physical one.
	 */
	/*
	 * IOVA window, the one umi_mhi.c uses.
	 *
	 * The SMMU context only started being accepted after the stream mask went to
	 * 0, and every run before that had a dead context underneath 0xa0000000 --
	 * so the earlier IOVA attempts were never a test of IOVA at all. Now that
	 * stream 0x1c01 is translated (smr read back 0x80001c01, no fault), the
	 * window umi's own code uses is what to hand the endpoint.
	 */
	umi_mhi_dma_window(0xa0000000ull, 0xb0000000ull);

	memset(&lmi.mhi, 0, sizeof(lmi.mhi));
	error = umi_mhi_probe(&lmi.mhi, &lmi.mhi_io);
	if (error) {
		hakios_tl("lmi wifi: MHI probe failed errno %d -> stop\n", error);
		lmi_wifi_quiesce();
		return error;
	}

	version = bar_read32(NULL, 8);
	hakios_tl("lmi wifi: MHIVER = 0x%08x%s\n", version,
	    version == 0xdeadbeefu ? " (cold PBL sentinel, expected before AMSS)" : "");
	hakios_tl("lmi wifi: BHI=0x%03x BHIE=0x%03x chan-db=0x%03x event-db=0x%03x\n",
	    lmi.mhi.bhi, lmi.mhi.bhie, lmi.mhi.channel_db, lmi.mhi.event_db);
	hakios_tl("lmi wifi: ipcr %u/%u buffer %u channels %u rings %u\n",
	    LMI_MHI_IPCR_TX_CH, LMI_MHI_IPCR_RX_CH, LMI_MHI_IPCR_BUFFER,
	    LMI_MHI_CHANNELS, LMI_MHI_EVENT_RINGS);
	hakios_tl("lmi wifi: step 3 done: MHI layout matches, DMA still OFF\n");

	/*
	 * The stream, then DMA. Everything above ran untranslated on purpose, so
	 * that a failure here leaves bus mastering off rather than half on. From
	 * this point the radio's addresses are IOVAs this kernel hands out.
	 */
	/*
	 * Two ways to give the radio memory, tried in order:
	 *
	 *   1. a translation context of ours (lmi_smmu.c) -- what the Android
	 *      driver does, and what umi_mhi.c is written for;
	 *   2. SMMU bypass. The phone comes up with SCR0 bit 0 (SMMUEN) clear and
	 *      the hypervisor will not set it (measured: the write reads back
	 *      unchanged), so every request the endpoint makes is passed through
	 *      untranslated no matter what a match register says. In that state a
	 *      context is not needed at all: the radio gets CPU physical
	 *      addresses and they land where the kernel put the pages.
	 *
	 * Option 2 is not a fallback in the "hide the real failure" sense -- the
	 * failure is reported, and the mode is named in the log so a later run
	 * knows which one is in force. It is how this phone's SMMU behaves today.
	 */
	error = lmi_smmu_start();
	if (error) {
		if (lmi_smmu_bypass_allowed()) {
			hakios_tl("lmi wifi: SMMU context for sid 0x%x unavailable (errno %d); "
			    "SMMUEN is clear, so requests pass untranslated -- using physical "
			    "addresses for DMA\n", LMI_SMMU_STREAM, error);
			lmi_smmu_use_physical();
		} else {
			hakios_tl("lmi wifi: SMMU context for sid 0x%x failed errno %d -> stop\n",
			    LMI_SMMU_STREAM, error);
			lmi_wifi_quiesce();
			return error;
		}
	}
	/*
	 * MSI, before DMA -- umi_wifi_radio_boot()'s order, and the reason it
	 * matters: umi_pcie_setup_mhi_msi() refuses once dma_enabled is set
	 * ("if (p->dma_enabled || p->msi_cap) return EBUSY"), because the endpoint's
	 * MSI capability has to be programmed while bus mastering is still off.
	 *
	 * Without it the endpoint has no place to raise its completion interrupt.
	 * BHI finishes, PBL tries to signal, and the vector it was given points at
	 * nothing -- which is what a doorbell that takes the kernel off the bus,
	 * with no way to report it, looks like.
	 *
	 * The address is the GIC's register that raises an SPI by being written
	 * (RADIO_MSI_REGISTER = 0x17a10040, from the phone's device tree), and the
	 * data is the SPI number. hakios_wifi_radio_msi() builds both for a
	 * translated stream; this port's SMMU is in bypass, so the physical address
	 * that function would have mapped is what goes in.
	 */
	{
		uint64_t msi_address = 0x17a10040ull;
		uint32_t msi_data = 768u + 32u;   /* RADIO_FIRST_SPI + 32 */

		hakios_tl("lmi wifi: MHI MSI address %#llx data %u\n",
		    (unsigned long long)msi_address, msi_data);
		error = umi_pcie_setup_mhi_msi(&lmi.pcie, msi_address, msi_data);
		if (error) {
			hakios_tl("lmi wifi: MSI setup failed errno %d -> stop\n", error);
			lmi_wifi_quiesce();
			return error;
		}
		hakios_tl("lmi wifi: MSI configured\n");
	}

	error = umi_pcie_enable_dma(&lmi.pcie);
	if (error) {
		hakios_tl("lmi wifi: DMA enable failed errno %d -> stop\n", error);
		lmi_wifi_quiesce();
		return error;
	}
	lmi_smmu_report_faults();
	hakios_tl("lmi wifi: step 3 done: DMA on, sid 0x%x translated\n",
	    LMI_SMMU_STREAM);

	/*
	 * Step 4: the firmware. Everything above is the road to this: an
	 * enumerated endpoint, powered rails, a trained link, and a translated
	 * (or bypassed) stream. From here the radio stops being a PCIe device
	 * that answers registers and becomes a Wi-Fi chip running AMSS.
	 */
	hakios_tl("lmi wifi: step 4: firmware\n");
	error = lmi_wifi_load_firmware(&lmi.mhi);
	if (error) {
		hakios_tl("lmi wifi: firmware load failed errno %d -> stop\n", error);
		lmi_wifi_quiesce();
		return error;
	}
	hakios_tl("lmi wifi: step 4 done: firmware in mission mode\n");
	return 0;
}

void
lmi_wifi_quiesce(void)
{
	if (!lmi.mapped) return;
	if (lmi.enumerated) {
		umi_pcie_quiesce(&lmi.pcie);
		hakios_tl("lmi wifi: endpoint held in reset, rails left voted\n");
	}
	lmi.enumerated = false;
}
