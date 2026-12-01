/* lmi (Redmi K30 Pro Zoom Edition) — the Wi-Fi stream in the applications SMMU.
 *
 * QCA6390 gets its addresses from here. Until a stream has a match register, a
 * translation context and page tables, everything the radio is handed must be a
 * CPU physical address and DMA has to stay off; umi_mhi.c is written for the
 * translated case (struct umi_mhi_dma.address is an IOVA), so the firmware load
 * needs this layer first.
 *
 * The implementation is the one HakiOS already ships for the same SoC in
 * bsd/dev/hakios.wifi.c (radio_space_find / radio_enter / radio_space_on,
 * written for the DSP's stream). Two things differ here and are called out
 * where they matter:
 *
 *   - the stream is the Wi-Fi function's, SID 0x1c01, not the DSP's 0x1c00;
 *   - nothing is put back. The DSP driver restores what it wrote when it stops;
 *     this port leaves the context in place, because the endpoint stays powered
 *     across checkpoints and a torn-down context between two calls would throw
 *     away translations the radio is still using.
 *
 * What the SMMU is, from the same source: global registers at 0x15000000, two
 * megabyte-halves (the first holds stream match registers and the two-level
 * stream-to-context table, the second one page of context bank registers per
 * context). A stream nobody matches passes untranslated unless SCR0 bit 10 says
 * otherwise, so leaving the SMMU untouched is a valid state -- it is just not
 * one that lets the radio DMA.
 */
#include <sys/lmi_wifi.h>
#include <sys/umi_mhi.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern uint64_t kvtophys(vm_offset_t);
extern void delay(int);
extern void hakios_tl(const char *, ...) __printflike(1, 2);

/* --- the SMMU's registers ------------------------------------------------- */

#define SMMU_PHYS            0x15000000u
#define SMMU_WIN             0x00200000u        /* two halves of 1 MiB        */

#define SMMU_SCR0            0x000
#define SMMU_IDR0            0x020
#define SMMU_IDR1            0x024
#define SMMU_SGFSR           0x048
#define SMMU_SGFSYNR0        0x050
#define SMMU_SGFSYNR1        0x054
#define SMMU_SMR(n)          (0x800 + 4 * (n))
#define SMMU_S2CR(n)         (0xc00 + 4 * (n))

#define SMMU_CBAR(n)         (4 * (n))          /* in the second half         */
#define SMMU_CBA2R(n)        (0x800 + 4 * (n))

#define SMMU_CB_SCTLR        0x00
#define SMMU_CB_TCR2         0x10
#define SMMU_CB_TTBR0        0x20
#define SMMU_CB_TTBR1        0x28
#define SMMU_CB_TCR          0x30
#define SMMU_CB_MAIR0        0x38
#define SMMU_CB_MAIR1        0x3c
#define SMMU_CB_FSR          0x58
#define SMMU_CB_FAR          0x60
#define SMMU_CB_FSYNR0       0x68
#define SMMU_CB_TLBIASID     0x610
#define SMMU_CB_TLBSYNC      0x7f0
#define SMMU_CB_TLBSTATUS    0x7f4

/* the context's own switches: translation on, faults recorded, no interrupt,
 * and a fault does not hold up the requests that follow it (HakiOS's values) */
#define SMMU_SCTLR_ON        (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_CBAR_STAGE_1    (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R_64_BIT    1u
#define SMMU_TCR_39_BITS     (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2_36_BIT     (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0           0xf404ff44u         /* 0 uncached, 1 cached, 2 device */
#define SMMU_FSR_ALL         0xc00001feu

/* --- the radio's side ------------------------------------------------------ */

/* 256 MiB from 0xa0000000: where Android's device tree puts the Wi-Fi IOVA pool
 * (qcom,iommu-dma-addr-pool of the wcn6855/wcn6750 node). The DSP driver uses
 * the same base for its own pool, and they do not overlap because each is
 * mapped in its own context. */
#define LMI_IOVA_BASE        0xa0000000ull
#define LMI_IOVA_SIZE        0x10000000ull

#define LMI_TABLES           64                 /* 4 KiB pages: root, level 2, level 3 */
#define PTE_ADDRESS          0x0000fffffffff000ull
/* A page for a device: shared, accessed, not global; valid at every level. */
#define LMI_PTE              (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)

bool lmi_smmu_force_physical;   /* experiment: physical addresses despite a live context */

static struct {
	bool     ready;                 /* the stream is translated by us         */
	bool     physical;              /* SMMUEN is clear: addresses are physical */
	bool     found;
	uint32_t page, pages;           /* size of one register page, count before the contexts */
	uint32_t match, context;
	uint32_t old_smr, old_s2cr;
	vm_offset_t smmu;               /* the 2 MiB registers                    */
	vm_offset_t tables;             /* LMI_TABLES pages of 4 KiB, root first   */
	uint32_t table_count;
	uint64_t next;                  /* next IOVA to hand out                  */
} lmi_smmu;

static uint64_t *
lmi_table(uint32_t n)
{
	return (uint64_t *)(lmi_smmu.tables + 4096 * n);
}

static uint32_t
smmu_rd(uint32_t off)
{
	return *(volatile uint32_t *)(lmi_smmu.smmu + off);
}

static void
smmu_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(lmi_smmu.smmu + off) = v;
}

/* The table a higher-level entry leads to, made if the entry is still empty. */
static uint64_t *
lmi_next_table(uint64_t *entry)
{
	if (*entry & 1) {
		for (uint32_t i = 0; i < lmi_smmu.table_count; i++) {
			if (kvtophys((vm_offset_t)lmi_table(i)) == (*entry & PTE_ADDRESS)) {
				return lmi_table(i);
			}
		}
		return NULL;
	}
	if (lmi_smmu.table_count == LMI_TABLES) {
		return NULL;
	}
	uint64_t *t = lmi_table(lmi_smmu.table_count++);
	*entry = kvtophys((vm_offset_t)t) | 3;
	return t;
}

static void
lmi_tables_flush(void)
{
	for (vm_offset_t line = lmi_smmu.tables;
	    line < lmi_smmu.tables + 4096 * LMI_TABLES; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" : : : "memory");
}

/* Make `size` bytes at CPU physical `physical` reachable at IOVA `address`. */
static int
lmi_map(uint64_t address, vm_offset_t va, uint64_t size)
{
	/* (lmi_smmu_start() makes the tables; this is the belt-and-braces path) */
	if (lmi_smmu.tables == 0 || va == 0) {
		return EINVAL;
	}
	for (uint64_t offset = 0; offset < size; offset += 4096) {
		uint64_t at = address + offset;
		uint64_t *l2 = lmi_next_table(&lmi_table(0)[at >> 30 & 0x1ff]);
		uint64_t *l3 = l2 ? lmi_next_table(&l2[at >> 21 & 0x1ff]) : NULL;
		/*
		 * The physical address of THIS page, not the first page plus the
		 * offset. The buffer comes from kmem_alloc, which is virtually
		 * contiguous and physically scattered: assuming physical + offset is
		 * what makes the endpoint read whatever else lives at that number once
		 * the run passes the first discontinuity.
		 */
		uint64_t pa = kvtophys(va + offset);

		if (l3 == NULL) {
			hakios_tl("lmi smmu: no page table left for %#llx\n", at);
			return ENOMEM;
		}
		if (pa == 0) {
			hakios_tl("lmi smmu: no physical page for va %p (iova %#llx)\n",
			    (void *)(va + offset), at);
			return EFAULT;
		}
		l3[at >> 12 & 0x1ff] = pa | LMI_PTE;
	}
	lmi_tables_flush();

	/*
	 * Invalidate the context's TLB, as HakiOS's radio_map() does after every
	 * mapping (tlbiasid, tlbsync, then poll TLBSTATUS). The context is already
	 * switched on by the time allocations arrive, so a translation cached from
	 * before this mapping would still be in effect: the endpoint would walk to
	 * whatever used to be at that IOVA. A walk that lands on nothing is what an
	 * endpoint reporting unreadable status with our own address in its debug
	 * registers looks like.
	 */
	if (lmi_smmu.ready) {
		uint32_t ctx = (lmi_smmu.pages + lmi_smmu.context) * lmi_smmu.page;

		smmu_wr(ctx + SMMU_CB_TLBIASID, lmi_smmu.context);
		smmu_wr(ctx + SMMU_CB_TLBSYNC, 1);
		for (unsigned ms = 0; smmu_rd(ctx + SMMU_CB_TLBSTATUS) & 1; ms++) {
			if (ms == 100) {
				hakios_tl("lmi smmu: TLB sync after mapping never finished\n");
				return ETIMEDOUT;
			}
			delay(1);
		}
	}
	return 0;
}

/* Find a free match register and a free context; nothing is written. */
static int
lmi_smmu_find(void)
{
	bool used[256] = { false };
	uint32_t scr0, idr0, idr1, matches, contexts;

	scr0 = smmu_rd(SMMU_SCR0);
	idr0 = smmu_rd(SMMU_IDR0);
	idr1 = smmu_rd(SMMU_IDR1);
	matches = idr0 & 0xff;
	contexts = idr1 & 0xff;

	hakios_tl("lmi smmu: scr0=%#x idr0=%#x idr1=%#x (%u matches, %u contexts)\n",
	    scr0, idr0, idr1, matches, contexts);

	if (scr0 & 1u << 3) {
		hakios_tl("lmi smmu: 16-bit stream numbers, not written for\n");
		return ENOTSUP;
	}
	lmi_smmu.page = (idr1 >> 31) ? 0x10000 : 0x1000;
	lmi_smmu.pages = 2u << (idr1 >> 28 & 7);
	if (2 * lmi_smmu.pages * lmi_smmu.page != 0x100000) {
		hakios_tl("lmi smmu: %u x %#x pages is not the 1 MiB the DT gives\n",
		    lmi_smmu.pages, lmi_smmu.page);
		return ENOTSUP;
	}
	lmi_smmu.match = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = smmu_rd(SMMU_SMR(n));
		uint32_t s2cr = smmu_rd(SMMU_S2CR(n));

		if (smr >> 31) {
			hakios_tl("lmi smmu: match %u busy: stream %#x mask %#x s2cr %#x\n",
			    n, smr & 0x7fff, smr >> 16 & 0x7fff, s2cr);
			used[s2cr & 0xff] = true;
		} else if (lmi_smmu.match == ~0u) {
			lmi_smmu.match = n;
			lmi_smmu.old_smr = smr;
			lmi_smmu.old_s2cr = s2cr;
		}
	}
	for (lmi_smmu.context = 0;
	    lmi_smmu.context < contexts && used[lmi_smmu.context];
	    lmi_smmu.context++) {
	}
	if (lmi_smmu.match == ~0u || lmi_smmu.context >= contexts) {
		hakios_tl("lmi smmu: no match register or no context left\n");
		return ENOSPC;
	}
	hakios_tl("lmi smmu: free: match %u (smr %#x s2cr %#x), context %u at %#x\n",
	    lmi_smmu.match, lmi_smmu.old_smr, lmi_smmu.old_s2cr, lmi_smmu.context,
	    SMMU_PHYS + (lmi_smmu.pages + lmi_smmu.context) * lmi_smmu.page);
	lmi_smmu.found = true;
	return 0;
}

/*
 * Point the Wi-Fi stream at our context and switch that context on. The context
 * registers sit at SMMU base + (pages + context) * page, which with the values
 * SM8250 reports is 0x15000000 + (2 + n) * 0x10000.
 */
static int
lmi_smmu_on(void)
{
	uint32_t ctx_off = (lmi_smmu.pages + lmi_smmu.context) * lmi_smmu.page;
	uint32_t second_off = lmi_smmu.page;
	uint64_t root = kvtophys(lmi_smmu.tables) |
	    (uint64_t)lmi_smmu.context << 48;
	uint32_t sees = 1u << 31 | LMI_SMMU_STREAM_MASK << 16 | LMI_SMMU_STREAM;

	hakios_tl("lmi smmu: context %u <- root %#llx, match %u <- stream %#x mask %#x\n",
	    lmi_smmu.context, root & PTE_ADDRESS, lmi_smmu.match,
	    LMI_SMMU_STREAM, LMI_SMMU_STREAM_MASK);

	smmu_wr(ctx_off + SMMU_CB_SCTLR, 0);
	smmu_wr(second_off + SMMU_CBA2R(lmi_smmu.context), SMMU_CBA2R_64_BIT);
	smmu_wr(second_off + SMMU_CBAR(lmi_smmu.context), SMMU_CBAR_STAGE_1);
	smmu_wr(ctx_off + SMMU_CB_TCR2, SMMU_TCR2_36_BIT);
	smmu_wr(ctx_off + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	smmu_wr(ctx_off + SMMU_CB_TTBR0, (uint32_t)root);
	smmu_wr(ctx_off + SMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32));
	smmu_wr(ctx_off + SMMU_CB_TTBR1, 0);
	smmu_wr(ctx_off + SMMU_CB_TTBR1 + 4, 0);
	smmu_wr(ctx_off + SMMU_CB_MAIR0, SMMU_MAIR0);
	smmu_wr(ctx_off + SMMU_CB_MAIR1, 0);
	smmu_wr(ctx_off + SMMU_CB_FSR, SMMU_FSR_ALL);
	smmu_wr(ctx_off + SMMU_CB_TLBIASID, lmi_smmu.context);
	smmu_wr(ctx_off + SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; smmu_rd(ctx_off + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			hakios_tl("lmi smmu: TLB sync never finished\n");
			return ETIMEDOUT;
		}
		delay(1);
	}
	smmu_wr(ctx_off + SMMU_CB_SCTLR, SMMU_SCTLR_ON);

	/* the stream last: it must not reach a context that is still off */
	/*
	 * Clear the match register before pointing it at anything: a stream that
	 * is still matched while S2CR is rewritten would be translated by a
	 * context mid-change. The phone's SMMU already had match 2 configured by
	 * the boot chain (smr 0x4e0, disabled), which is why this is not a
	 * from-scratch write.
	 */
	/*
	 * SMMUEN before any match register. The phone comes up with SCR0 bit 0
	 * clear (SMMUEN = 0): reads of SMR/S2CR answer, but a write to a match
	 * register is dropped while the SMMU is off. Measured on lmi -- clearing
	 * SMR 2 to 0 took effect, writing 0x80011c01 back did not, and the
	 * readback stayed 0 -- which is exactly the shape of "the block is not
	 * running yet", not of a hypervisor refusal.
	 */
	uint32_t scr0 = smmu_rd(SMMU_SCR0);
	if (!(scr0 & 1)) {
		smmu_wr(SMMU_SCR0, scr0 | 1);
		uint32_t after = smmu_rd(SMMU_SCR0);
		hakios_tl("lmi smmu: SCR0 %#x -> %#x (SMMUEN %s)\n", scr0, after,
		    (after & 1) ? "on" : "STILL OFF");
	}
	smmu_wr(SMMU_SMR(lmi_smmu.match), 0);
	hakios_tl("lmi smmu: smr after clear = %#x\n", smmu_rd(SMMU_SMR(lmi_smmu.match)));
	smmu_wr(SMMU_S2CR(lmi_smmu.match), lmi_smmu.context);
	hakios_tl("lmi smmu: s2cr = %#x (wanted %#x)\n",
	    smmu_rd(SMMU_S2CR(lmi_smmu.match)), lmi_smmu.context);
	smmu_wr(SMMU_SMR(lmi_smmu.match), sees);
	hakios_tl("lmi smmu: smr = %#x (wanted %#x)\n",
	    smmu_rd(SMMU_SMR(lmi_smmu.match)), sees);

	if (smmu_rd(SMMU_SMR(lmi_smmu.match)) != sees ||
	    (smmu_rd(SMMU_S2CR(lmi_smmu.match)) & 0x300ff) != lmi_smmu.context ||
	    !(smmu_rd(ctx_off + SMMU_CB_SCTLR) & 1)) {
		hakios_tl("lmi smmu: the SMMU did not take it: smr=%#x s2cr=%#x sctlr=%#x\n",
		    smmu_rd(SMMU_SMR(lmi_smmu.match)),
		    smmu_rd(SMMU_S2CR(lmi_smmu.match)),
		    smmu_rd(ctx_off + SMMU_CB_SCTLR));
		return EIO;
	}
	lmi_smmu.ready = true;
	hakios_tl("lmi smmu: stream %#x translated by context %u\n",
	    LMI_SMMU_STREAM, lmi_smmu.context);
	return 0;
}

/* What the SMMU has refused the radio so far; called between steps. */
void
lmi_smmu_report_faults(void)
{
	uint32_t ctx_off, fsr, sgfsr, far_l, far_h;

	if (!lmi_smmu.ready) {
		return;
	}
	ctx_off = (lmi_smmu.pages + lmi_smmu.context) * lmi_smmu.page;
	fsr = smmu_rd(ctx_off + SMMU_CB_FSR);
	far_l = smmu_rd(ctx_off + SMMU_CB_FAR);
	far_h = smmu_rd(ctx_off + SMMU_CB_FAR + 4);
	sgfsr = smmu_rd(SMMU_SGFSR);
	if ((fsr & SMMU_FSR_ALL) == 0 && sgfsr == 0) {
		hakios_tl("lmi smmu: no fault recorded\n");
		return;
	}
	hakios_tl("lmi smmu: REFUSED: context fsr=%#x far=%#llx fsynr0=%#x; global %#x %#x/%#x\n",
	    fsr, ((uint64_t)far_h << 32) | far_l, smmu_rd(ctx_off + SMMU_CB_FSYNR0),
	    sgfsr, smmu_rd(SMMU_SGFSYNR0), smmu_rd(SMMU_SGFSYNR1));
}

/*
 * Bring the stream up: map the SMMU's registers, take a free match register and
 * context, then switch the stream over. Idempotent -- the second call returns 0
 * without touching anything.
 */
int
lmi_smmu_start(void)
{
	int error;

	if (lmi_smmu.ready) {
		return 0;
	}
	if (lmi_smmu.smmu == 0) {
		lmi_smmu.smmu = ml_io_map(SMMU_PHYS, SMMU_WIN);
		if (lmi_smmu.smmu == 0) {
			hakios_tl("lmi smmu: cannot map %#x\n", SMMU_PHYS);
			return ENOMEM;
		}
		hakios_tl("lmi smmu: mapped %#x (+%#x)\n", SMMU_PHYS, SMMU_WIN);
	}
	/*
	 * The page tables exist before the context is switched on, not when the
	 * first allocation arrives: TTBR0 has to point at a real root, and the
	 * readback of a context whose TTBR0 is 0 is what a refused write looks
	 * like. Measured on the phone: starting with no tables wrote TTBR0 = 0,
	 * the SMR write then had nothing to point at, and the whole setup failed.
	 */
	if (lmi_smmu.tables == 0) {
		kern_return_t kr = kmem_alloc(kernel_map, &lmi_smmu.tables,
		    round_page(4096 * LMI_TABLES),
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
		if (kr != KERN_SUCCESS) {
			hakios_tl("lmi smmu: kmem_alloc for the tables failed %d\n", (int)kr);
			return ENOMEM;
		}
		lmi_smmu.table_count = 1;
		hakios_tl("lmi smmu: root table at %#llx (%u pages)\n",
		    kvtophys(lmi_smmu.tables), LMI_TABLES);
	}
	if (!lmi_smmu.found) {
		error = lmi_smmu_find();
		if (error) {
			return error;
		}
	}
	return lmi_smmu_on();
}

/*
 * Whether the SMMU can be left in bypass and the radio given physical addresses.
 *
 * True only when SCR0 bit 0 (SMMUEN) is clear and the hypervisor will not let it
 * be set: with the SMMU off every request passes untranslated, which is exactly
 * the behaviour physical addresses need. When SMMUEN is on, bypass is not on
 * offer -- a stream nobody matches faults, so an untranslated address would be
 * refused rather than forwarded, and the caller has to make the context work.
 */
bool
lmi_smmu_bypass_allowed(void)
{
	uint32_t scr0;

	if (lmi_smmu.smmu == 0) {
		return false;
	}
	scr0 = smmu_rd(SMMU_SCR0);
	return (scr0 & 1) == 0;
}

/*
 * Hand out CPU physical addresses instead of IOVAs. Nothing else changes: the
 * same pages, the same rings, only dma->address means something different.
 */
void
lmi_smmu_use_physical(void)
{
	lmi_smmu.physical = true;
	hakios_tl("lmi smmu: bypass mode: DMA addresses are physical\n");
}

/*
 * Coherent memory for the radio, reachable at an IOVA it can use. This is the
 * allocate() callback umi_mhi_io wants: it maps the kernel pages it hands out,
 * so the caller only ever sees dma->address.
 *
 * Allocated once and never returned: the rings live as long as the endpoint is
 * powered, and the firmware stays resident for the whole session.
 */
int
lmi_smmu_allocate(void *ctx, unsigned long size, struct umi_mhi_dma *dma)
{
	vm_offset_t va = 0;
	uint64_t iova;
	kern_return_t kr;
	int error;

	(void)ctx;
	hakios_tl("lmi smmu: allocate(%lu) called\n", size);
	if (dma == NULL || size == 0) {
		return EINVAL;
	}
	if (!lmi_smmu.ready && !lmi_smmu.physical) {
		error = lmi_smmu_start();
		if (error) {
			return error;
		}
	}
	size = round_page(size);

	/*
	 * Bypass: allocate and hand back the physical address. The endpoint sees
	 * the same memory it would through a context, without a translation.
	 */
	/*
	 * EXPERIMENT: hand out CPU physical addresses even though the context came
	 * up. BHI has never completed on this phone with IOVAs -- the status
	 * register answers all ones while the address/length registers provably took
	 * our values (errdbg echoes them) -- so the next question is whether PBL on
	 * this chip walks the SMMU at all for the boot image.
	 */
	if (lmi_smmu_force_physical) {
		kr = kmem_alloc_contig(kernel_map, &va, size, 0, 0, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
		if (kr != KERN_SUCCESS) {
			hakios_tl("lmi smmu: contig alloc failed %d\n", (int)kr);
			return ENOMEM;
		}
		memset((void *)va, 0, size);
		dma->bytes = (void *)va;
		dma->address = kvtophys(va);
		dma->size = size;
		hakios_tl("lmi smmu: FORCED PHYSICAL %u bytes pa=%#llx\n",
		    (unsigned)size, dma->address);
		return 0;
	}

	if (lmi_smmu.physical) {
		/*
		 * Physically contiguous, not just virtually so.
		 *
		 * The endpoint reads the segment as one linear run from the address it
		 * is given. kmem_alloc returns pages that are virtually contiguous and
		 * physically scattered -- measured on this phone, a 512 KiB buffer came
		 * back as 0xfeae8000 / 0xfeaa8000 / 0xfea6f000, addresses that go
		 * *down*. PBL walking 512 KiB from the first of those reads whatever
		 * else lives there, which is why ringing the doorbell took the kernel
		 * off the bus with no way to report it.
		 *
		 * Linux uses dma_alloc_coherent for exactly this; in XNU the equivalent
		 * is kmem_alloc_contig.
		 */
		kr = kmem_alloc_contig(kernel_map, &va, size, 0 /* no alignment */,
		    0 /* any max pnum */, 0 /* no pnum alignment */,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
		if (kr != KERN_SUCCESS) {
			hakios_tl("lmi smmu: kmem_alloc_contig %u failed %d\n",
			    (unsigned)size, (int)kr);
			return ENOMEM;
		}
		uint64_t pa = kvtophys(va);
		hakios_tl("lmi smmu: contiguous %u bytes va=%p pa=%#llx\n",
		    (unsigned)size, (void *)va, pa);
		lmi_smmu_sync(NULL, &(struct umi_mhi_dma){ .bytes = (void *)va, .size = size });
		dma->bytes = (void *)va;
		dma->address = kvtophys(va);
		dma->size = size;
		hakios_tl("lmi smmu: allocate %u bytes: pa=%#llx va=%p\n",
		    (unsigned)size, dma->address, va);
		return 0;
	}
	iova = (lmi_smmu.next ? lmi_smmu.next : LMI_IOVA_BASE);
	if (iova + size > LMI_IOVA_BASE + LMI_IOVA_SIZE) {
		hakios_tl("lmi smmu: IOVA pool exhausted at %#llx\n", iova);
		return ENOMEM;
	}
	kr = kmem_alloc(kernel_map, &va, size,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
	if (kr != KERN_SUCCESS) {
		hakios_tl("lmi smmu: kmem_alloc %u failed %d\n", (unsigned)size, (int)kr);
		return ENOMEM;
	}
	error = lmi_map(iova, va, size);
	if (error) {
		kmem_free(kernel_map, va, size);
		return error;
	}
	lmi_smmu.next = iova + size;

	dma->bytes = (void *)va;
	dma->address = iova;
	dma->size = size;
	return 0;
}

/* After the CPU has written a buffer the radio will read, or before reading one
 * the radio wrote: the SMMU walks and the endpoint DMAs do not snoop. */
void
lmi_smmu_sync(void *ctx, const struct umi_mhi_dma *dma)
{
	(void)ctx;
	if (dma == NULL || dma->bytes == NULL) {
		return;
	}
	for (vm_offset_t line = (vm_offset_t)dma->bytes;
	    line < (vm_offset_t)dma->bytes + dma->size; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" : : : "memory");
}
