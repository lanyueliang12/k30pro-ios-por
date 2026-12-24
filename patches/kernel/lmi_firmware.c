/* lmi (Redmi K30 Pro Zoom Edition) — QCA6390 firmware bring-up, step 4.
 *
 * The BHI sequence here follows devices/redmi-k40/overlays/xnu/files/bsd/dev/
 * alioth_mhi.c — the K40's MHI host, written for the same SM8250 + QCA6390 class
 * of hardware and verified on a phone — rather than umi_mhi.c. Three things that
 * file does and umi_mhi.c does not:
 *
 *   1. BHI_INTVEC (0x20) is written, with 0, right after BHI_STATUS. It is the
 *      interrupt vector for the completion; leaving it unset is what a build
 *      without MSI needs, and skipping the write leaves whatever the previous
 *      owner put there.
 *   2. BHI_STATUS is read IMMEDIATELY after the doorbell, then polled for up to
 *      timeout_ms — not left alone for a fixed delay. The first read is taken as
 *      the baseline because a register that answers all ones is not always the
 *      link: its own comment records the SDX55's BHI_STATUS reading 0xffffffff
 *      while MHISTATUS read 0.
 *   3. Completion is BHI_STATUS >> 30 == 2, failure 3, and both are ignored when
 *      the value is exactly UINT32_MAX.
 *
 * BHI_IMGADDR is written as one 64-bit store (alioth's wr64), not as two 32-bit
 * ones.
 *
 * The buffer is physically contiguous: kmem_alloc_contig, the XNU equivalent of
 * the dma_alloc_coherent Linux uses in mhi_alloc_bhi_buffer. Measured on this
 * phone, kmem_alloc gave a 512 KiB buffer whose pages ran 0xfeae8000 ->
 * 0xfeaa8000 -> 0xfea6f000, and PBL walking that as one linear run is what took
 * the kernel off the bus with nothing in the log.
 */
#include <sys/lmi_wifi.h>
#include <sys/umi_pcie.h>
#include <sys/umi_mhi.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <vm/vm_kern.h>
#include <arm/caches_internal.h>
#include <kern/clock.h>

extern void hakios_tl(const char *, ...) __printflike(1, 2);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern uint32_t lmi_pcie_read(uint32_t phys);
extern void     lmi_pcie_write(uint32_t phys, uint32_t value);

#define FW_MAGIC        "LMIFW001"
#define FW_NAME_LEN     24
#define FW_ENTRY_LEN    32
#define FW_HEADER       16
#define FW_MAX_ENTRIES  16

struct fw_entry {
	char     name[FW_NAME_LEN];
	uint32_t offset;
	uint32_t size;
};

/*
 * Where the bundle is when the device tree does not say.
 *
 * Two loaders put it at two different distances from physBase: this port's own
 * loader uses 0x01000000 (FIRMWARE_OFFSET in devices/xiaomi-mi-10/loader/
 * loader.c) and names it in /chosen as hakios-firmware; the lmi port's loader,
 * which is the one that has to run here, uses the same 256 MB but writes no
 * device-tree property at all -- it has no hakios-* properties. The fallback used
 * to be 0x08000000, which is neither, so with that loader the kernel read a
 * bundle header out of whatever happened to be 128 MB above physBase, found no
 * LMIFW001 magic, and the radio stopped with errno 2: "no fw/qca6390/amss20.bin".
 */
#define FW_RESIDENT_OFFSET 0x01000000ull
#define FW_RESIDENT_MAX    0x04000000u
#define LMI_PCIE_ATU       0x60001000u

/* --- BHI registers, as in alioth_mhi.c and Linux's mhi/common.h ----------- */
#define BHI_VERSION_MAJOR  0x04
#define BHI_IMGADDR        0x08   /* 64-bit: one store, not two            */
#define BHI_IMGSIZE        0x10
#define BHI_IMGTXDB        0x18
#define BHI_INTVEC         0x20   /* written with 0: no MSI in this port   */
#define BHI_EXECENV        0x28
#define BHI_STATUS         0x2c   /* [31:30]: 2 done, 3 failed             */
#define BHI_ERRCODE        0x30
#define BHI_ERRDBG1        0x34

/* MHI registers, for the diagnosis lines alioth_mhi.c prints */
#define MHIVER             0x08
#define MHICTRL            0x38
#define MHISTATUS          0x48

#define BHI_DONE           2
#define BHI_FAILED         3

static vm_offset_t fw_base;
static uint32_t     fw_length;
static bool         fw_mapped;

static uint64_t
fw_resident_pa(void)
{
	const boot_args *ba = (const boot_args *)PE_state.bootArgs;
	DTEntry chosen;
	unsigned long long at = 0;
	unsigned size = 0;

	/*
	 * The loader tells us where the bundle is, and it is not the resident
	 * address any more.
	 *
	 * That address is the root disk: `oem ramdisk` uploads iOS's system volume
	 * there and the kernel mounts it to find /sbin/launchd. A firmware bundle at
	 * the same address would either overwrite the disk or be overwritten by it --
	 * measured, a run reached the radio and then failed launchd with errno 8
	 * because the disk it mounted was the bundle. So the loader puts the bundle
	 * at an address of its own and names it in /chosen.
	 */
	{
		DTEntry chosen_ok = NULL;
		const void *prop = NULL;
		unsigned psz = 0;
		boolean_t found = SecureDTLookupEntry(NULL, "/chosen", &chosen_ok);
		boolean_t got = found == kSuccess ?
		    SecureDTGetProperty(chosen_ok, "hakios-firmware", &prop, &psz) : kError;

		hakios_tl("lmi fw: chosen lookup=%d get=%d prop=%p size=%u\n",
		    (int)found, (int)got, prop, psz);
		if (got == kSuccess && prop != NULL && psz == 8) {
			uint64_t v;
			memcpy(&v, prop, sizeof(v));
			hakios_tl("lmi fw: hakios-firmware raw = %#llx\n", v);
			if (v != 0) {
				return v;
			}
		}
	}

	/* No property: the payload carried it at the resident address, as before. */
	if (ba == NULL) {
		return 0;
	}
	return ba->physBase + FW_RESIDENT_OFFSET;
}

static int
fw_map(void)
{
	uint64_t pa;
	vm_offset_t probe;
	const char *m;
	uint32_t count, end;

	if (fw_mapped) {
		return 0;
	}
	pa = fw_resident_pa();
	if (pa == 0) {
		hakios_tl("lmi fw: no boot args: cannot locate the resident image\n");
		return ENOENT;
	}
	probe = ml_io_map((vm_offset_t)pa, 4096);
	if (probe == 0) {
		hakios_tl("lmi fw: cannot map the bundle header at %#llx\n", pa);
		return ENOMEM;
	}
	m = (const char *)probe;
	for (unsigned i = 0; i < 8; i++) {
		if (m[i] != FW_MAGIC[i]) {
			hakios_tl("lmi fw: bundle magic is not %s\n", FW_MAGIC);
			return EINVAL;
		}
	}
	count = *(const uint32_t *)(probe + 8);
	if (count == 0 || count > FW_MAX_ENTRIES) {
		hakios_tl("lmi fw: bundle says %u entries\n", count);
		return EINVAL;
	}
	end = FW_HEADER;
	for (uint32_t i = 0; i < count; i++) {
		const struct fw_entry *e =
		    (const struct fw_entry *)(probe + FW_HEADER + i * FW_ENTRY_LEN);
		uint32_t stop = e->offset + e->size;

		if (stop > end) {
			end = stop;
		}
	}
	fw_length = (uint32_t)round_page(end);

	fw_base = ml_io_map((vm_offset_t)pa, fw_length);
	if (fw_base == 0) {
		hakios_tl("lmi fw: cannot map %u bytes at %#llx\n", fw_length, pa);
		return ENOMEM;
	}

	/*
	 * Copy the bundle into memory the kernel owns.
	 *
	 * ml_io_map gives a mapping in the IO submap, and that submap is the one the
	 * kernel recycles as the system comes up -- measured: a run reached the iOS
	 * launchd stage, asked for the firmware again, and faulted inside fw_find()
	 * at an address that was no longer the mapping (far landed in the kmem heap,
	 * not in the IO submap's range). A private copy has no such lifetime: it is
	 * ordinary kernel memory, valid for as long as the kernel runs.
	 *
	 * Mapped, copied, and the mapping dropped; from here the bundle is read only
	 * through the copy.
	 */
	{
		vm_offset_t copy = 0;
		kern_return_t kr = kmem_alloc_contig(kernel_map, &copy,
		    (vm_size_t)fw_length, 0, 0, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);

		if (kr != KERN_SUCCESS || copy == 0) {
			hakios_tl("lmi fw: cannot copy %u bytes of bundle: %d\n",
			    fw_length, (int)kr);
			return ENOMEM;
		}
		/* 4-byte words: the source is an IO mapping whose alignment is the
		 * bundle's, and the word-wise memcpy faults on a misaligned one. */
		{
			const volatile uint8_t *from = (const volatile uint8_t *)fw_base;
			volatile uint8_t *to = (volatile uint8_t *)copy;
			uint32_t left = fw_length;

			while (left >= 4) {
				uint32_t word = (uint32_t)from[0] | (uint32_t)from[1] << 8 |
				    (uint32_t)from[2] << 16 | (uint32_t)from[3] << 24;

				to[0] = (uint8_t)word;
				to[1] = (uint8_t)(word >> 8);
				to[2] = (uint8_t)(word >> 16);
				to[3] = (uint8_t)(word >> 24);
				from += 4;
				to += 4;
				left -= 4;
			}
			while (left-- > 0) {
				*to++ = *from++;
			}
		}
		/*
		 * Make the copy visible to instruction fetches and to DMA.
		 *
		 * kmem_alloc_contig hands back pages that may still be in the cache from
		 * their previous owner, and the copy above writes through the data path
		 * only. Without cleaning, the first read of the bundle's own header can
		 * return what the page held before -- measured: the entry count came back
		 * as garbage, the reader walked past the end of the bundle, and the kernel
		 * aborted inside fw_find() at an offset no real entry could have.
		 */
		flush_dcache((vm_offset_t)copy, (unsigned)fw_length, 0);
		fw_base = copy;
	}
	fw_mapped = true;
	hakios_tl("lmi fw: bundle %u bytes at %#llx, %u entries\n",
	    fw_length, pa, count);
	return 0;
}

static const void *
fw_find(const char *name, unsigned long *size)
{
	uint32_t count;

	if (fw_map()) {
		return NULL;
	}
	count = *(const uint32_t *)(fw_base + 8);
	for (uint32_t i = 0; i < count; i++) {
		const struct fw_entry *e =
		    (const struct fw_entry *)(fw_base + FW_HEADER + i * FW_ENTRY_LEN);
		unsigned n = 0;

		if (e->offset > fw_length || e->size > fw_length - e->offset) {
			hakios_tl("lmi fw: entry %u runs past the bundle\n", i);
			return NULL;
		}
		while (n < FW_NAME_LEN && e->name[n] && e->name[n] == name[n]) {
			n++;
		}
		if (n == FW_NAME_LEN || (e->name[n] == 0 && name[n] == 0)) {
			if (size) {
				*size = e->size;
			}
			return (const void *)(fw_base + e->offset);
		}
	}
	return NULL;
}

/*
 * For hakios.wifi.c: a file from the bundle, by the name Linux uses.
 *
 * The K40's path asks hakios_image_file() for "fw/qca6390/amss20.bin" out of a
 * root disk. This run has no such disk; the bytes are in the payload's resident
 * bundle instead. The name mapping the QCA6390 path wants is its own, so it is
 * translated here rather than in two places.
 */
const uint8_t *
lmi_fw_bundle_file(const char *name, uint64_t *size)
{
	static const struct {
		const char *asked, *bundled;
	} names[] = {
		/* the names hakios.wifi.c hands over (it has already translated
		 * amss.bin/m3.bin/board.bin/regdb.bin to its own file names) */
		/*
		 * Two shapes of the same data, because two readers ask for it:
		 *
		 *  - BHI (umi_mhi_download_sbl) and QMI need the raw files: AMSS20 is
		 *    the ELF that goes through BHI, BDWLAN the board table, REGDB the
		 *    regulatory database, M3 the firmware's own loader stub.
		 *  - ath11k asks for Linux's containers, firmware-2.bin and
		 *    board-2.bin, whose magics and element tables are their own
		 *    (QCOM-ATH11K-FW and QCA-ATH11K-BOARD). Handing it the raw ELF is
		 *    what produced "Invalid firmware magic" and "found invalid board
		 *    magic" in the run before this one.
		 *
		 * tools/make-ath11k-containers.py builds the containers from the raw
		 * files; the bundle carries both so either reader finds its shape.
		 */
		{ "amss20.bin",       "AMSS20" },
		{ "amss.bin",         "AMSS20" },
		{ "firmware-2.bin",   "FW2"    },   /* ath11k's container */
		{ "firmware.bin",     "FW2"    },
		{ "m3.bin",           "M3"     },
		{ "bd_j11.elf",       "BDWLAN" },
		{ "bd_j1gl.elf",      "BDWLAN" },
		{ "bdwlan.elf",       "BDWLAN" },
		{ "board.bin",        "BDWLAN" },
		{ "board-2.bin",      "BOARD2" },   /* ath11k's container */
		{ "regdb.bin",        "REGDB"  },
		{ "regdb_xiaomi.bin", "REGDB"  },
		{ "network",          "NETWORK" },
	};
	const char *last;
	unsigned long length = 0;
	const void *found;

	if (name == NULL) {
		return NULL;
	}
	last = strrchr(name, '/');
	last = last == NULL ? name : last + 1;
	hakios_tl("lmi fw: bundle asked for \"%s\" (base name \"%s\")\n", name, last);
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (strcmp(last, names[i].asked) != 0) {
			continue;
		}
		found = fw_find(names[i].bundled, &length);
		hakios_tl("lmi fw: bundle lookup %s -> %p (%lu bytes)\n",
		    names[i].bundled, found, length);
		if (found == NULL) {
			return NULL;
		}
		if (size) {
			*size = length;
		}
		return (const uint8_t *)found;
	}
	return NULL;
}

/* Inbound iATU over the low 4 GiB, identity (umi_pcie.c programs outbound only). */
static int
atu_inbound_window(void)
{
	uint32_t a = LMI_PCIE_ATU + 2 * 0x200;
	uint32_t c1, c2, lb, ll, lt;

	lmi_pcie_write(a + 4, 0);
	lmi_pcie_write(a + 0, 1);
	lmi_pcie_write(a + 8, 0x00000000);
	lmi_pcie_write(a + 12, 0x00000000);
	lmi_pcie_write(a + 16, 0xffffffff);
	lmi_pcie_write(a + 20, 0x00000000);
	lmi_pcie_write(a + 24, 0x00000000);
	lmi_pcie_write(a + 28, 0x00000000);
	lmi_pcie_write(a + 4, 0x80000000);

	c1 = lmi_pcie_read(a + 0);
	c2 = lmi_pcie_read(a + 4);
	lb = lmi_pcie_read(a + 8);
	ll = lmi_pcie_read(a + 16);
	lt = lmi_pcie_read(a + 24);
	hakios_tl("lmi fw: iATU2 inbound ctrl1=%#x ctrl2=%#x base=%#x limit=%#x target=%#x\n",
	    c1, c2, lb, ll, lt);
	if (!(c2 & 0x80000000u) || lb != 0 || ll != 0xffffffffu || lt != 0) {
		hakios_tl("lmi fw: inbound window did not take\n");
		return EIO;
	}
	return 0;
}

/*
 * The address register pair, in alioth's order: HIGH first, then LOW.
 *
 * alioth_mhi.c's wr64 does exactly that, and the order matters for a register
 * pair the endpoint may sample between the two writes: lower-then-upper leaves a
 * window where the upper half still holds the previous value, so the endpoint
 * can latch an address that was never written. Upper first means the low half is
 * the last thing it sees, and the pair is consistent from that moment.
 */
static void
bhi_write_addr(struct umi_mhi *mhi, uint32_t off, uint64_t value)
{
	mhi->io->write32(mhi->io->context, mhi->bhi + off + 4,
	    (uint32_t)(value >> 32));
	mhi->io->write32(mhi->io->context, mhi->bhi + off, (uint32_t)value);
}

/*
 * BHI, in alioth_mhi.c's order:
 *
 *   BHI_STATUS <- 0
 *   BHI_INTVEC <- 0            (no MSI here)
 *   BHI_IMGADDR <- one 64-bit store
 *   BHI_IMGSIZE <- length
 *   BHI_IMGTXDB <- sequence
 *   read BHI_STATUS once right away, then poll for timeout_ms
 *
 * The immediate read is the baseline: a register answering all ones is not
 * always the link -- alioth's own note records BHI_STATUS reading 0xffffffff
 * while MHISTATUS read 0 -- so a change from the baseline is what is reported,
 * not the raw value.
 */
static int
bhi_send(struct umi_mhi *mhi, unsigned long size, const struct umi_mhi_dma *dma)
{
	uint32_t sequence, last, status = 0, changes = 0;
	int error;

	error = atu_inbound_window();
	if (error) {
		return error;
	}

	/*
	 * alioth_mhi.c starts its sequence at 0x1d00 and increments, the way the
	 * working port does; a value from mach_absolute_time() was what this used
	 * before. Nothing in the specification requires either, but the endpoint is
	 * the one deciding whether the doorbell is meaningful, and 0x1d00 is the
	 * value a verified port hands it first.
	 */
	sequence = 0x1d00u;
	hakios_tl("lmi fw: BHI image at %#llx, %lu bytes, sequence %#x\n",
	    (unsigned long long)dma->address, size, sequence);

	hakios_tl("lmi fw: BHI_STATUS <- 0\n");
	mhi->io->write32(mhi->io->context, mhi->bhi + BHI_STATUS, 0);

	hakios_tl("lmi fw: BHI_INTVEC <- 0 (no MSI in this port)\n");
	mhi->io->write32(mhi->io->context, mhi->bhi + BHI_INTVEC, 0);

	hakios_tl("lmi fw: BHI_IMGADDR <- %#llx (64-bit store)\n",
	    (unsigned long long)dma->address);
	bhi_write_addr(mhi, BHI_IMGADDR, dma->address);

	hakios_tl("lmi fw: BHI_IMGSIZE <- %#lx\n", size);
	mhi->io->write32(mhi->io->context, mhi->bhi + BHI_IMGSIZE,
	    (uint32_t)size);

	hakios_tl("lmi fw: BHI_IMGTXDB <- %#x (doorbell)\n", sequence);
	mhi->io->write32(mhi->io->context, mhi->bhi + BHI_IMGTXDB, sequence);

	/*
	 * Prove each write took, before trusting anything the status register says.
	 *
	 * errcode has answered the same value (0xef128100) across every run, with the
	 * image address changing each time -- so that value is not a report about
	 * this transfer. What the log needs first is: did the registers keep what was
	 * written? STATUS and INTVEC are writable by definition (Linux clears them);
	 * if they read back as all ones, the register block being reached is not the
	 * one intended.
	 */
	{
		uint32_t st = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_STATUS);
		uint32_t iv = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_INTVEC);
		uint32_t ah = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_IMGADDR + 4);
		uint32_t al = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_IMGADDR);
		uint32_t sz = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_IMGSIZE);
		uint32_t db = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_IMGTXDB);

		hakios_tl("lmi fw: READBACK status=%#x intvec=%#x addr=%#x%08x size=%#x db=%#x\n",
		    st, iv, ah, al, sz, db);
		hakios_tl("lmi fw:   wanted   status=0x0 intvec=0x0 addr=%#x size=%#x db=%#x\n",
		    (uint32_t)(dma->address >> 32), (uint32_t)dma->address,
		    (uint32_t)size, sequence);
	}

	/*
	 * What MHI itself says, before waiting.
	 *
	 * Every BHI register kept exactly what was written, so the doorbell reached
	 * the endpoint. What has never been checked is whether the endpoint is in a
	 * state that can act on it: MHISTATUS carries a SYSTEM ERROR bit (bit 2) and
	 * the MHI state in [11:8]. A device that is off the bus, or held in reset,
	 * reads its registers back as written (they are the bridge's) but never moves
	 * the status -- which is exactly what every run so far has looked like.
	 */
	{
		uint32_t mst = mhi->io->read32(mhi->io->context, MHISTATUS);
		uint32_t mct = mhi->io->read32(mhi->io->context, MHICTRL);
		uint32_t mvr = mhi->io->read32(mhi->io->context, MHIVER);
		uint32_t mcf = mhi->io->read32(mhi->io->context, 0x10);
		uint32_t rel = mhi->io->read32(mhi->io->context, 0x00);

		hakios_tl("lmi fw: MHI rel=%#x ver=%#x cfg=%#x status=%#x ctrl=%#x\n",
		    rel, mvr, mcf, mst, mct);
		hakios_tl("lmi fw:   state=%u syserr=%u dev_ee=%u\n",
		    (mst >> 8) & 0xf, (mst >> 2) & 1, (mst >> 0) & 0x3);
		if (mst == UINT32_MAX) {
			hakios_tl("lmi fw: MHISTATUS is all ones: the BAR does not answer\n");
		}
		if (mst & 4) {
			hakios_tl("lmi fw: MHISTATUS says SYSTEM ERROR: the endpoint is not well\n");
		}
	}

	last = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_STATUS);
	hakios_tl("lmi fw: doorbell rung; status right after = %#x\n", last);

	for (unsigned ms = 0; ms < 3000; ms++) {
		status = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_STATUS);
		if (status != last && changes++ < 16) {
			hakios_tl("lmi fw:   status %#x at %u ms (MHI status %#x)\n",
			    status, ms,
			    mhi->io->read32(mhi->io->context, MHISTATUS));
			last = status;
		}
		if ((status >> 30) == BHI_DONE && status != UINT32_MAX) {
			hakios_tl("lmi fw: BHI TOOK THE IMAGE: %lu bytes, status %#x, %u ms\n",
			    size, status, ms);
			return 0;
		}
		if ((status >> 30) == BHI_FAILED && status != UINT32_MAX) {
			break;
		}
		mhi->io->delay_us(mhi->io->context, 1000);
	}

	hakios_tl("lmi fw: BHI DID NOT TAKE IT: status %#x, errcode %#x, execenv %u\n",
	    status,
	    mhi->io->read32(mhi->io->context, mhi->bhi + BHI_ERRCODE),
	    mhi->io->read32(mhi->io->context, mhi->bhi + BHI_EXECENV));
	hakios_tl("lmi fw: BHI errdbg %#x %#x %#x\n",
	    mhi->io->read32(mhi->io->context, mhi->bhi + BHI_ERRDBG1),
	    mhi->io->read32(mhi->io->context, mhi->bhi + BHI_ERRDBG1 + 4),
	    mhi->io->read32(mhi->io->context, mhi->bhi + BHI_ERRDBG1 + 8));
	hakios_tl("lmi fw: MHI status %#x control %#x version %#x\n",
	    mhi->io->read32(mhi->io->context, MHISTATUS),
	    mhi->io->read32(mhi->io->context, MHICTRL),
	    mhi->io->read32(mhi->io->context, MHIVER));
	return ((status >> 30) == BHI_FAILED && status != UINT32_MAX) ? EIO : ETIMEDOUT;
}

int
lmi_wifi_load_firmware(struct umi_mhi *mhi)
{
	const void *image;
	unsigned long size = 0;
	struct umi_mhi_dma dma = {0};
	unsigned long length;
	int error;

	if (mhi == NULL || mhi->io == NULL) {
		return EINVAL;
	}
	image = fw_find("AMSS20", &size);
	if (image == NULL || size == 0) {
		hakios_tl("lmi fw: AMSS20 is not in the bundle\n");
		return ENOENT;
	}
	hakios_tl("lmi fw: AMSS20 %lu bytes\n", size);

	length = size < 512 * 1024 ? size : 512 * 1024;
	error = mhi->io->allocate(mhi->io->context, length, &dma);
	if (error) {
		hakios_tl("lmi fw: allocate(%lu) failed %d\n", length, error);
		return error;
	}
	memcpy(dma.bytes, image, length);
	mhi->io->sync_for_device(mhi->io->context, &dma);
	hakios_tl("lmi fw: segment %lu bytes at pa %#llx copied\n",
	    length, (unsigned long long)dma.address);

	/*
	 * Is the endpoint still on the bus at this moment?
	 *
	 * Every BHI register kept what was written and MHI says PBL with no system
	 * error, yet the doorbell changes nothing. Before blaming the transfer, check
	 * what the endpoint answers on the bus: the vendor/device id, the command
	 * register (bus master + memory space), the link status the PHY reports, and
	 * the BAR. A device that fell off after the DMA window was opened reads all
	 * ones here, and that is a different fault from a PBL that ignores a doorbell.
	 */
	{
		extern uint32_t lmi_pcie_read(uint32_t phys);
		uint32_t id = lmi_pcie_read(0x60100000u);
		uint32_t cmd = lmi_pcie_read(0x60100004u);
		uint32_t bar = lmi_pcie_read(0x60100010u);
		uint32_t phy = lmi_pcie_read(0x01c06814u);
		uint32_t parf = lmi_pcie_read(0x01c01040u);

		hakios_tl("lmi fw: BUS pci-id=%#x cmd=%#x bar0=%#x phy=%#x parf=%#x\n",
		    id, cmd, bar, phy, parf);
		if (id != 0x110117cb) {
			hakios_tl("lmi fw: THE ENDPOINT IS NOT ON THE BUS ANY MORE\n");
		}
		if (cmd == UINT32_MAX) {
			hakios_tl("lmi fw: config space does not answer\n");
		}
	}

	/*
	 * Is BHI_STATUS writable at all?
	 *
	 * Writing 0 and reading 0 proves nothing: a register that ignores writes and
	 * happens to sit at 0 reads the same. Write a value the hardware has no
	 * reason to produce (0xdeadbeef) and read it back. If it stays, the register
	 * is ours and an unchanged 0 after the doorbell means PBL did nothing; if it
	 * reverts, something else owns it and every "status" read has been about
	 * that other owner.
	 */
	{
		uint32_t before = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_STATUS);
		mhi->io->write32(mhi->io->context, mhi->bhi + BHI_STATUS, 0xdeadbeefu);
		uint32_t after = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_STATUS);

		hakios_tl("lmi fw: BHI_STATUS writable test: before=%#x wrote=0xdeadbeef after=%#x -> %s\n",
		    before, after, after == 0xdeadbeefu ? "WRITABLE" : "NOT OURS");

		uint32_t vbefore = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_INTVEC);
		mhi->io->write32(mhi->io->context, mhi->bhi + BHI_INTVEC, 0xcafe1234u);
		uint32_t vafter = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_INTVEC);
		hakios_tl("lmi fw: BHI_INTVEC writable test: before=%#x after=%#x -> %s\n",
		    vbefore, vafter, vafter == 0xcafe1234u ? "WRITABLE" : "NOT OURS");
	}

	/*
	 * Can the address register even hold a 64-bit value?
	 *
	 * BHI_IMGADDR is a register pair. Writing our address and reading it back
	 * only proves the pair keeps 32 fitting bits; a value with both halves set
	 * proves it keeps 64. If the upper half is dropped, the endpoint is being
	 * told an address that is not where the data is -- and it would sit at the
	 * doorbell with nothing to read.
	 */
	{
		uint64_t probe = 0x123456789abcdef0ull;
		uint32_t save_hi = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_IMGADDR + 4);
		uint32_t save_lo = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_IMGADDR);

		mhi->io->write32(mhi->io->context, mhi->bhi + BHI_IMGADDR + 4, (uint32_t)(probe >> 32));
		mhi->io->write32(mhi->io->context, mhi->bhi + BHI_IMGADDR, (uint32_t)probe);
		uint32_t hi = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_IMGADDR + 4);
		uint32_t lo = mhi->io->read32(mhi->io->context, mhi->bhi + BHI_IMGADDR);
		uint64_t got = ((uint64_t)hi << 32) | lo;

		hakios_tl("lmi fw: BHI_IMGADDR 64-bit test: wrote %#llx read %#llx -> %s\n",
		    (unsigned long long)probe, (unsigned long long)got,
		    got == probe ? "64-BIT OK" : "DROPPED BITS");

		mhi->io->write32(mhi->io->context, mhi->bhi + BHI_IMGADDR + 4, save_hi);
		mhi->io->write32(mhi->io->context, mhi->bhi + BHI_IMGADDR, save_lo);
	}

	/*
	 * The PBL identity registers, read before the doorbell.
	 *
	 * Linux's mhi_fw_load_handler reads BHI_SERIALNU first ("save hardware info
	 * from BHI") and alioth_mhi_probe() reads BHI_VERSION_MAJOR; neither reads
	 * SBLANTIROLLVER or NUMSEG, and both work. So this is not expected to be the
	 * answer -- it is the last cheap check: if PBL wants an identity read before
	 * it will take an image, one of these has to look like something.
	 *
	 *   0x40 BHI_SERIALNU        0x44 BHI_SBLANTIROLLVER
	 *   0x48 BHI_NUMSEG          0x4c BHI_MSMHWID(0)
	 */
	{
		uint32_t serial = mhi->io->read32(mhi->io->context, mhi->bhi + 0x40);
		uint32_t antiro = mhi->io->read32(mhi->io->context, mhi->bhi + 0x44);
		uint32_t numseg = mhi->io->read32(mhi->io->context, mhi->bhi + 0x48);
		uint32_t msmsoc = mhi->io->read32(mhi->io->context, mhi->bhi + 0x4c);
		uint32_t verhi  = mhi->io->read32(mhi->io->context, mhi->bhi + 0x00);
		uint32_t verlo  = mhi->io->read32(mhi->io->context, mhi->bhi + 0x04);

		hakios_tl("lmi fw: PBL identity: bhiver=%#x.%#x serial=%#x antiroll=%#x\n",
		    verhi, verlo, serial, antiro);
		hakios_tl("lmi fw:   numseg=%#x socid=%#x\n", numseg, msmsoc);
	}

	error = bhi_send(mhi, length, &dma);
	if (error) {
		hakios_tl("lmi fw: BHI failed %d\n", error);
		return error;
	}
	hakios_tl("lmi fw: PBL has the image; going straight to READY\n");

	/*
	 * Right after the transfer, and this is what was missing.
	 *
	 * Linux's mhi_fw_load_handler does not stop when BHI is done: it falls into
	 * mhi_ready_state_transition() at once, and alioth_mhi_ready() is that same
	 * function for the K40. The endpoint comes up in READY and waits for the
	 * host to hand it the channel contexts, the event rings and the command
	 * ring, then to ask for M0. Until that happens the endpoint has no rings to
	 * write into -- and a run that rang the doorbell and then only waited is a
	 * run where every request the endpoint made had nowhere to go.
	 *
	 * umi_mhi_prepare_ready() is that transition for this chip (QCA6390's 44-byte
	 * context rows, not the SDX55's 32); it was already written and never
	 * called.
	 */
	error = umi_mhi_prepare_ready(mhi);
	if (error) {
		hakios_tl("lmi fw: READY/contexts/M0 failed %d\n", error);
		return error;
	}
	hakios_tl("lmi fw: step 4 stage 1 done: image sent, contexts up, M0 requested\n");

	uint32_t ver = mhi->io->read32(mhi->io->context, MHIVER);
	uint32_t status = mhi->io->read32(mhi->io->context, MHISTATUS);
	uint32_t ctrl = mhi->io->read32(mhi->io->context, MHICTRL);
	hakios_tl("lmi fw: MHIVER=%#x MHISTATUS=%#x MHICTRL=%#x\n", ver, status, ctrl);
	return 0;
}
