/* UMI PM8150A L1 ACTIVE vote through the SM8250 RPMh apps DRV.
 * Adapted from the validated older UMI project; bounded waits, no recovery
 * or sleep/wake programming. Used by the gated UMI touch and PCIe clients. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <machine/machine_routines.h>

/* Preserve hardware diagnostics in the USB log even in quiet UI boots. */
extern void hakios_tl(const char *, ...) __printflike(1, 2);
#define printf hakios_tl
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern lck_mtx_t hakios_rsc_lock;
int umi_rpmh_vreg_enable(const char *res, unsigned mv);
int umi_rpmh_wifi_power(void);
int umi_rpmh_bluetooth_power(void);
int umi_rpmh_camera_vreg(unsigned rail, bool enable);

/* Live downstream DT has two positional reg entries, no reg-names. */
#define RH_RSC_PA       0x18220000u
#define RH_TCS_PA       0x18220d00u
#define RH_TCS_SIZE     0x3000u
#define RH_DICT_PA      0x0c3f000cu
#define RH_DRV          2u
#define RH_ACTIVE_N     2u       /* DT order: ACTIVE 2, SLEEP 3, WAKE 3 */
#define RH_NORMAL_N     8u       /* hidden CONTROL TCS is not in this bank */
#define RH_TCS_STRIDE   0x2a0u
#define RH_CMD_STRIDE   0x14u
#define RH_IRQ_EN       0x00u
#define RH_IRQ_STATUS   0x04u
#define RH_IRQ_CLEAR    0x08u
#define RH_WAIT         0x10u
#define RH_CONTROL      0x14u
#define RH_STATUS       0x18u
#define RH_ENABLE       0x1cu
#define RH_MSGID        0x30u
#define RH_ADDR         0x34u
#define RH_DATA         0x38u
#define RH_CMD_STATUS   0x3cu
#define RH_AMC_EN       (1u << 16)
#define RH_TRIGGER      (1u << 24)
#define RH_ISSUED       (1u << 8)
#define RH_COMPLETE     (1u << 16)
#define RH_WRITE_ACK    (8u | (1u << 8) | (1u << 16))
#define RH_DB_MAGIC     0x0c0330dbu
#define RH_DB_HEADER    144u
#define RH_DB_ENTRY     24u
#define RH_DB_MAX       0x100000u /* policy bound, not a DT size */
#define RH_VRM          4u
#define RH_TIMEOUT_US   100000u

static vm_offset_t rh_rsc, rh_tcs, rh_db, rh_gic;
static uint32_t rh_db_size;
static unsigned rh_ncpt;
static bool rh_poisoned;
static uint32_t rh_uncertain_irq;

/* Share hakios_rsc_lock with ADSP/MPSS across all TCS0..7 and ARC callers. */
static bool
rh_lock_acquire(void)
{
	if (ml_get_interrupts_enabled()) {
		lck_mtx_lock(&hakios_rsc_lock);
		return true;
	}
	return lck_mtx_try_lock(&hakios_rsc_lock);
}

static void
rh_lock_release(void)
{
	lck_mtx_unlock(&hakios_rsc_lock);
}

static uint32_t
rh_read(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
rh_write(vm_offset_t base, uint32_t off, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

static bool
rh_sync(uint32_t off, uint32_t value)
{
	rh_write(rh_tcs, off, value);
	for (unsigned i = 0; i < 1000; ++i) {
		if (rh_read(rh_tcs, off) == value) {
			return true;
		}
		delay(1);
	}
	printf("UMI RPMH: readback timeout off=%#x want=%#x got=%#x\n",
	    off, value, rh_read(rh_tcs, off));
	return false;
}

/* DB is little endian; avoid packed structs and unaligned Device loads. */
static uint16_t
rh_db16(uint32_t off)
{
	uint32_t v = rh_read(rh_db, off & ~3u);
	return (uint16_t)(v >> (8u * (off & 3u)));
}

static bool
rh_range(uint32_t off, uint32_t size)
{
	return off <= rh_db_size && size <= rh_db_size - off;
}

static int
rh_map(void)
{
	if (!rh_gic) rh_gic = ml_io_map(0x17a00000, 0x10000);
	if (!rh_rsc) {
		rh_rsc = ml_io_map(RH_RSC_PA, 0x100);
	}
	if (!rh_tcs) {
		rh_tcs = ml_io_map(RH_TCS_PA, RH_TCS_SIZE);
	}
	if (!rh_rsc || !rh_tcs) {
		printf("UMI RPMH: RSC/locator mapping failed\n");
		return ENOMEM;
	}
	uint32_t id = rh_read(rh_rsc, 0);
	uint32_t solver = rh_read(rh_rsc, 4);
	uint32_t config = rh_read(rh_rsc, 0x0c);
	unsigned major = (id >> 16) & 0xffu;
	unsigned count = (config >> (6u * RH_DRV)) & 0x3fu;
	rh_ncpt = (config >> 27) & 0x1fu;
	printf("UMI RPMH: rsc=%#x tcs=%#x DRV=%u id=%#x solver=%#x config=%#x TCS=%u ncpt=%u\n",
	    RH_RSC_PA, RH_TCS_PA, RH_DRV, id, solver, config, count, rh_ncpt);
	/* This client implements the pre-v3 layout only; do not guess v3 offsets. */
	if ((major != 1 && major != 2) || config == 0xffffffffu ||
	    solver == 0xffffffffu || count < RH_NORMAL_N ||
	    count > RH_TCS_SIZE / RH_TCS_STRIDE || rh_ncpt < 3 || rh_ncpt > 16) {
		printf("UMI RPMH: unsupported RSC geometry/revision\n");
		return ENODEV;
	}
	if (!rh_db) {
		/* umi live DT reserved-memory/cmd_db, not sweet's IMEM locator. */
		uint32_t pa = 0x80860000u;
		uint32_t size = 0x20000u;
		printf("UMI RPMH: cmd-db locator=%#x pa=%#x size=%#x\n", RH_DICT_PA, pa, size);
		/* Firmware supplies the reserved RAM address; never scan physical RAM. */
		if (pa < 0x80000000u || (pa & 3u) || (size & 3u) ||
		    size < RH_DB_HEADER || size > RH_DB_MAX ||
		    (uint64_t)pa + size > 0x100000000ULL) {
			printf("UMI RPMH: invalid cmd-db locator\n");
			return EINVAL;
		}
		rh_db = ml_io_map(pa, size);
		if (!rh_db) {
			return ENOMEM;
		}
		rh_db_size = size;
	}
	uint32_t db_version = rh_read(rh_db, 0);
	uint32_t magic = rh_read(rh_db, 4);
	uint32_t flags = rh_read(rh_db, 140);
	printf("UMI RPMH: cmd-db version=%#x magic=%#x checksum=%#x flags=%#x\n",
	    db_version, magic, rh_read(rh_db, 136), flags);
	/* Linux only checks magic; version 1 is an intentionally stricter policy. */
	if (magic != RH_DB_MAGIC || db_version != 1 || (flags & 1u)) {
		printf("UMI RPMH: unsupported/standalone cmd-db\n");
		return EINVAL;
	}
	return 0;
}

static int
rh_lookup(const char *res, uint32_t *address)
{
	uint32_t key[2] = {0, 0};
	for (unsigned i = 0; i < 8 && res[i]; ++i) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	unsigned matches = 0;
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		uint32_t aux = RH_DB_HEADER + rh_db16(h + 4);
		unsigned count = rh_db16(h + 6);
		if (slave < 3 || slave > 5 || (entries & 3u) ||
		    !rh_range(entries, count * RH_DB_ENTRY) || !rh_range(aux, 0)) {
			printf("UMI RPMH: malformed cmd-db slave header %u\n", i);
			return EINVAL;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			if (rh_read(rh_db, e) != key[0] || rh_read(rh_db, e + 4) != key[1]) {
				continue;
			}
			uint32_t addr = rh_read(rh_db, e + 16);
			if (slave != RH_VRM || (addr >> 16) != RH_VRM || (addr & 15u) ||
			    !rh_range(aux + rh_db16(e + 22), rh_db16(e + 20))) {
				printf("UMI RPMH: invalid VRM entry for %s\n", res);
				return EINVAL;
			}
			/* UMI's firmware repeats some VRM entries across slave headers.
			 * An alias is harmless only when it resolves to the same register. */
			if (matches && *address != addr) {
				printf("UMI RPMH: conflicting addresses for %s: %#x / %#x\n", res, *address, addr);
				return EINVAL;
			}
			*address = addr;
			++matches;
			printf("UMI RPMH: %s addr=%#x slave=%u aux-version=%#x priority=%#x:%#x\n",
			    res, addr, slave, rh_db16(h + 8),
			    rh_read(rh_db, e + 8), rh_read(rh_db, e + 12));
		}
	}
	if (matches == 0) {
		printf("UMI RPMH: %s lookup matches=%u; refusing\n", res, matches);
		return ENODEV;
	}
	return 0;
}

/* Command DB identifiers are fixed-width keys, not seven-character C strings. */
int umi_rpmh_camera_arc_lookup(const char *res, uint32_t level, uint32_t *addr, uint32_t *selector);
static int rh_arc_lookup_locked(const char *res, uint32_t level, uint32_t *addr, uint32_t *selector);
int
umi_rpmh_camera_arc_lookup(const char *res, uint32_t level, uint32_t *addr, uint32_t *selector)
{
	int rc;

	if (!res || !addr || !selector) {
		return EINVAL;
	}
	*addr = *selector = 0;
	if (!rh_lock_acquire()) {
		return EBUSY;
	}
	rc = rh_arc_lookup_locked(res, level, addr, selector);
	rh_lock_release();
	return rc;
}

static int
rh_arc_lookup_locked(const char *res, uint32_t level, uint32_t *addr, uint32_t *selector)
{
	uint32_t key[2] = {0};
	unsigned len = 0, matches = 0;
	if (!res || !addr || !selector) return EINVAL;
	*addr = *selector = 0;
	while (len < 8 && res[len]) {
		key[len >> 2] |= (uint32_t)(uint8_t)res[len] << (8 * (len & 3));
		++len;
	}
	if (!len || res[len]) return EINVAL;
	int rc = rh_map();
	if (rc) goto out;
	for (unsigned s = 0; s < 8; ++s) {
		uint32_t h = 8 + 16*s;
		uint32_t base = RH_DB_HEADER + rh_db16(h+2), aux = RH_DB_HEADER + rh_db16(h+4);
		unsigned count = rh_db16(h+6);
		if (rh_db16(h) != 3) continue;
		if ((base & 3) || !rh_range(base, RH_DB_ENTRY * count)) { rc = EINVAL; goto out; }
		for (unsigned i = 0; i < count; ++i) {
			uint32_t e = base + RH_DB_ENTRY*i;
			if (rh_read(rh_db,e) != key[0] || rh_read(rh_db,e+4) != key[1]) continue;
			uint32_t address = rh_read(rh_db,e+16), a = aux + rh_db16(e+22);
			unsigned n = rh_db16(e+20), pos = ~0u, prev = 0;
			if ((address >> 16) != 3 || (address & 3) || (a & 1) || (n & 1) || n < 2 || n > 64 || !rh_range(a,n)) { rc = EINVAL; goto out; }
			for (unsigned j = 0; j < n/2; ++j) {
				unsigned v = rh_db16(a+2*j);
				if (j && !v) break;
				if ((!j && v) || v < prev) { rc = EINVAL; goto out; }
				if (pos == ~0u && v >= level) pos = j;
				prev = v;
			}
			if (pos == ~0u) { rc = ERANGE; goto out; }
			if (matches && (*addr != address || *selector != pos)) { rc = EINVAL; goto out; }
			++matches; *addr = address; *selector = pos;
		}
	}
	rc = matches ? 0 : ENOENT;
out:
	if (rc) *addr = *selector = 0;
	return rc;
}

/* Diagnostics: every ARC command-db entry with its address and level table.
 * Read-only; the level tables are what the RSC accepts for ARC rails. */
void
umi_rpmh_camera_arc_dump(void)
{
	if (!rh_lock_acquire()) {
		return;
	}
	if (rh_map()) {
		goto out;
	}
	for (unsigned s = 0; s < 8; ++s) {
		uint32_t h = 8 + 16 * s;
		uint32_t base = RH_DB_HEADER + rh_db16(h + 2), aux = RH_DB_HEADER + rh_db16(h + 4);
		unsigned count = rh_db16(h + 6);

		if (rh_db16(h) != 3) {
			continue;
		}
		if ((base & 3) || !rh_range(base, RH_DB_ENTRY * count)) {
			continue;
		}
		for (unsigned i = 0; i < count; ++i) {
			uint32_t e = base + RH_DB_ENTRY * i;
			uint32_t k0 = rh_read(rh_db, e), k1 = rh_read(rh_db, e + 4);
			char key[9];
			uint32_t address = rh_read(rh_db, e + 16);
			uint32_t a = aux + rh_db16(e + 22);
			unsigned n = rh_db16(e + 20);

			for (unsigned b = 0; b < 4; ++b) {
				key[b] = (char)((k0 >> (8 * b)) & 0xff);
				key[4 + b] = (char)((k1 >> (8 * b)) & 0xff);
			}
			key[8] = 0;
			for (unsigned b = 0; b < 8; ++b) {
				if (key[b] < 32 || key[b] > 126) key[b] = '?';
			}
			printf("UMI RPMH: arc s%u/%u key='%s' addr=%#x aux=%u n=%u\n",
			    s, i, key, address, rh_db16(e + 22), n);
			if ((a & 1) || (n & 1) || !rh_range(a, n)) {
				continue;
			}
			printf("UMI RPMH: arc s%u/%u levels:", s, i);
			for (unsigned j = 0; j < n / 2 && j < 14; ++j) {
				printf(" %u", rh_db16(a + 2 * j));
			}
			printf("\n");
		}
	}
out:
	rh_lock_release();
}

static bool
rh_free(unsigned t)
{
	uint32_t b = t * RH_TCS_STRIDE;
	/* UEFI leaves AMC_EN set on an empty idle ACTIVE slot. No trigger,
	 * commands, wait mask or pending completion may remain. */
	return rh_read(rh_tcs, b + RH_STATUS) != 0 &&
	    rh_read(rh_tcs, b + RH_STATUS) != 0xffffffffu &&
	    (rh_read(rh_tcs, b + RH_CONTROL) & ~RH_AMC_EN) == 0 &&
	    rh_read(rh_tcs, b + RH_ENABLE) == 0 &&
	    rh_read(rh_tcs, b + RH_WAIT) == 0 &&
	    !(rh_read(rh_tcs, RH_IRQ_STATUS) & (1u << t));
}

static int
rh_send_state_locked(uint32_t address, unsigned mv, bool set_ldo_mode, bool enable)
{
	int chosen = -1;
	for (unsigned t = 0; t < RH_ACTIVE_N; ++t) {
		uint32_t b = t * RH_TCS_STRIDE;
		uint32_t enabled = rh_read(rh_tcs, b + RH_ENABLE);
		printf("UMI RPMH: ACTIVE TCS%u idle=%#x control=%#x enable=%#x wait=%#x\n",
		    t, rh_read(rh_tcs, b + RH_STATUS), rh_read(rh_tcs, b + RH_CONTROL),
		    enabled, rh_read(rh_tcs, b + RH_WAIT));
		if (enabled & ~((1u << rh_ncpt) - 1u)) {
			return EIO;
		}
		for (unsigned c = 0; c < rh_ncpt; ++c) {
			if ((enabled & (1u << c)) &&
			    (rh_read(rh_tcs, b + RH_ADDR + c * RH_CMD_STRIDE) & ~15u) == address) {
				printf("UMI RPMH: conflicting inherited VRM request in TCS%u\n", t);
				return EBUSY;
			}
		}
		if (chosen < 0 && rh_free(t)) {
			chosen = (int)t;
		}
	}
	if (chosen < 0) {
		printf("UMI RPMH: no empty idle ACTIVE TCS; leaving inherited state intact\n");
		return EBUSY;
	}
	unsigned t = (unsigned)chosen;
	uint32_t b = t * RH_TCS_STRIDE, bit = 1u << t;
	uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
	uint32_t inherited_control = rh_read(rh_tcs, b + RH_CONTROL);
	if (irq_en == 0xffffffffu || !rh_free(t)) {
		return EBUSY;
	}
	rh_uncertain_irq = bit;
	/* Only this TCS's source is masked. Other sources/CPU IRQs remain intact. */
	if (!rh_sync(RH_IRQ_EN, irq_en & ~bit)) {
		rh_poisoned = true;
		return EIO;
	}
	if (!rh_free(t)) {
		/* No payload was touched. Do not acknowledge somebody else's IRQ. */
		if (!rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
			rh_poisoned = true;
		}
		return EBUSY;
	}
	/* From here an uncertain write/timeout quarantines our slot for this boot. */
	rh_poisoned = true;
	/* Touch's PMIC5 LDO needs HPM. Wi-Fi's shared SMPS/LDO rails retain
	 * their inherited mode; a PMIC5 LDO mode must not be applied to an SMPS. */
	const uint32_t offsets[3] = {0, set_ldo_mode ? 8u : 4u, 4};
	const uint32_t values[3] = {mv, set_ldo_mode ? 7u : (uint32_t)enable, (uint32_t)enable};
	unsigned commands = set_ldo_mode ? 3 : 2;
	uint32_t command_mask = (1u << commands) - 1;
	printf("UMI RPMH: TCS%u ACTIVE %u mV commands=%u enable=%u irq-enable=%#x\n",
	    t, mv, commands, enable, irq_en);
	for (unsigned c = 0; c < commands; ++c) {
		uint32_t cmd = b + c * RH_CMD_STRIDE;
		if (!rh_sync(cmd + RH_MSGID, RH_WRITE_ACK) ||
		    !rh_sync(cmd + RH_ADDR, address + offsets[c]) ||
		    !rh_sync(cmd + RH_DATA, values[c])) {
			return EIO;
		}
	}
	if (!rh_sync(b + RH_WAIT, command_mask) || !rh_sync(b + RH_ENABLE, command_mask) ||
	    !rh_sync(b + RH_CONTROL, 0) || !rh_sync(b + RH_CONTROL, RH_AMC_EN)) {
		return EIO;
	}
	/* The live DT's DRV2 interrupt is SPI5 (GIC INTID37), level high.
	 * Latch a completion IRQ only while that line is masked at the GIC and
	 * belongs to nonsecure Group1. No GIC state is changed. Without this
	 * latch, a fast transaction can finish before the first busy sample and
	 * leave only CMD_STATUS values identical to the previous transaction.
	 */
	bool latch_irq = rh_gic && (rh_read(rh_gic, 0x84) & (1u << 5)) &&
	    !(rh_read(rh_gic, 0x104) & (1u << 5)) && !(rh_read(rh_gic, 0xc08) & (2u << 10));
	if (latch_irq && !rh_sync(RH_IRQ_EN, rh_read(rh_tcs, RH_IRQ_EN) | bit)) return EIO;
	rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
	uint32_t irq = 0, idle = 0, status[3] = {0, 0, 0};
	bool done = false, progress = false;
	for (unsigned us = 0; us < RH_TIMEOUT_US; ++us) {
		irq = rh_read(rh_tcs, RH_IRQ_STATUS);
		idle = rh_read(rh_tcs, b + RH_STATUS);
		bool complete = true;
		for (unsigned c = 0; c < commands; ++c) {
			status[c] = rh_read(rh_tcs, b + RH_CMD_STATUS + c * RH_CMD_STRIDE);
			complete &= status[c] != 0xffffffffu &&
			    (status[c] & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE);
		}
		/* A fresh IRQ or observed execution transition excludes stale CMD_STATUS. */
		progress |= idle == 0 || !complete;
		if (idle && idle != 0xffffffffu && irq != 0xffffffffu &&
		    ((irq & bit) || progress) && complete) {
			done = true;
			break;
		}
		delay(1);
	}
	printf("UMI RPMH: TCS%u done=%d latch=%d irq=%#x idle=%#x control=%#x cmd-status=%#x/%#x/%#x\n",
	    t, done, latch_irq, irq, idle, rh_read(rh_tcs, b + RH_CONTROL), status[0], status[1], status[2]);
	if (!done) {
		printf("UMI RPMH: timeout; TCS quarantined, IRQ remains masked; no reset/retry\n");
		return ETIMEDOUT;
	}
	/* Proven completion: clear trigger before mode, then free only our commands. */
	if (!rh_sync(RH_IRQ_EN, rh_read(rh_tcs, RH_IRQ_EN) & ~bit) ||
	    !rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, inherited_control) ||
	    !rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		return EIO;
	}
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit); /* W1C: never clear other TCS bits */
	if ((rh_read(rh_tcs, RH_IRQ_STATUS) & bit) ||
	    !rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
		return EIO;
	}
	rh_poisoned = false;
	printf("UMI RPMH: ACTIVE vote complete (rail voltage requires hardware verification)\n");
	return 0;
}

static void
rh_clear_uncertain_locked(void)
{
	if (rh_poisoned && rh_uncertain_irq) {
		uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
		if (irq_en != 0xffffffffu) {
			(void)rh_sync(RH_IRQ_EN, irq_en & ~rh_uncertain_irq);
		}
	}
	if (!rh_poisoned) {
		rh_uncertain_irq = 0;
	}
}

static int
rh_send_locked(uint32_t address, unsigned mv, bool set_ldo_mode, bool enable)
{
	int error = rh_send_state_locked(address, mv, set_ldo_mode, enable);
	rh_clear_uncertain_locked();
	return error;
}

/* Camera owns these three PM8009 supplies. Wi-Fi, Bluetooth and touch use
 * other resources. Drop only votes successfully established by this client.
 * Values are the actual Android rear-1x startup requests, including L1's
 * PMIC voltage-step rounding to 1104 mV.
 */
/*
 * The MMCX rail, as a level: the camera's power domain (titan-top) cannot be switched on until
 * this rail is up, and writing its GDSCR before the rail answers is a fault that takes the phone
 * down. The Mi 10 port votes level 64 (its lowest) before it touches the domain.
 */
/*
 * The boot loader's own list of what RPMh can switch (the device tree's reserved-memory
 * cmd_db@80860000). The resource lookup this file grew up with does not find mmcx.lvl on this
 * board, while the GPU driver's parse of the same table does find cx.lvl -- so that parse is used
 * here as well, and the level vote has an address to send to.
 */
#define RP_CMD_DB_PHYS  0x80860000UL
#define RP_CMD_DB_SIZE  0x20000UL

struct rp_cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct rp_cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct rp_cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct rp_cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, int);

static uint32_t
rp_cmd_db_address(const char *name)
{
	const struct rp_cmd_db_header *db = (const struct rp_cmd_db_header *)ml_io_map_unmappable(RP_CMD_DB_PHYS,
	    RP_CMD_DB_SIZE, 0);
	char id[8] = { 0 };

	if (db == NULL) {
		return 0;
	}
	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		printf("UMI RPMH: cmd-db magic is not the one expected\n");
		return 0;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned sl = 0; sl < 8; sl++) {
		const struct rp_cmd_db_slave *slave = &db->slave[sl];
		const struct rp_cmd_db_entry *entry;

		if (slave->id == 0 || slave->count > 512) {
			continue;
		}
		entry = (const struct rp_cmd_db_entry *)(db->data + slave->header_offset);
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) == 0) {
				return entry[i].address;
			}
		}
	}
	return 0;
}

/*
 * A level resource (mmcx.lvl, cx.lvl, gfx.lvl): one command, the level index at the resource's own
 * address. Unlike a vreg there is no enable register after it -- writing one, which the vreg path
 * does, lands on somebody else's word.
 */
/* One raw command in a dedicated ACTIVE TCS, with the same completion and drain
 * protocol as rh_send_state_locked(). ARC level resources (cx.lvl, mmcx.lvl) take
 * the level itself as command data and have no PMIC5 voltage offsets. */
static int
rh_send_level_locked(uint32_t address, uint32_t level)
{
	int chosen = -1;

	for (unsigned t = 0; t < RH_ACTIVE_N; ++t) {
		if (rh_free(t)) {
			chosen = (int)t;
			break;
		}
	}
	if (chosen < 0) {
		printf("UMI RPMH: level %#x: no empty idle ACTIVE TCS\n", address);
		return EBUSY;
	}
	unsigned t = (unsigned)chosen;
	uint32_t b = t * RH_TCS_STRIDE, bit = 1u << t;
	uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
	uint32_t inherited_control = rh_read(rh_tcs, b + RH_CONTROL);

	if (irq_en == 0xffffffffu || !rh_free(t)) {
		return EBUSY;
	}
	rh_uncertain_irq = bit;
	if (!rh_sync(RH_IRQ_EN, irq_en & ~bit)) {
		rh_poisoned = true;
		return EIO;
	}
	if (!rh_free(t)) {
		(void)rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit));
		return EBUSY;
	}
	rh_poisoned = true;
	if (!rh_sync(b + RH_MSGID, RH_WRITE_ACK) || !rh_sync(b + RH_ADDR, address) ||
	    !rh_sync(b + RH_DATA, level) || !rh_sync(b + RH_WAIT, 1u) ||
	    !rh_sync(b + RH_ENABLE, 1u) || !rh_sync(b + RH_CONTROL, 0)) {
		return EIO;
	}
	bool latch_irq = rh_gic && (rh_read(rh_gic, 0x84) & (1u << 5)) &&
	    !(rh_read(rh_gic, 0x104) & (1u << 5)) && !(rh_read(rh_gic, 0xc08) & (2u << 10));
	if (latch_irq && !rh_sync(RH_IRQ_EN, rh_read(rh_tcs, RH_IRQ_EN) | bit)) {
		return EIO;
	}
	rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
	uint32_t irq = 0, idle = 0, status = 0;
	bool done = false, progress = false;
	for (unsigned us = 0; us < RH_TIMEOUT_US; ++us) {
		irq = rh_read(rh_tcs, RH_IRQ_STATUS);
		idle = rh_read(rh_tcs, b + RH_STATUS);
		status = rh_read(rh_tcs, b + RH_CMD_STATUS);
		bool complete = status != 0xffffffffu &&
		    (status & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE);
		progress |= idle == 0 || !complete;
		if (idle && idle != 0xffffffffu && irq != 0xffffffffu &&
		    ((irq & bit) || progress) && complete) {
			done = true;
			break;
		}
		delay(1);
	}
	printf("UMI RPMH: level TCS%u addr=%#x data=%#x done=%d idle=%#x status=%#x progress=%d\n",
	    t, address, level, done, idle, status, progress);
	if (!done) {
		printf("UMI RPMH: level timeout; TCS quarantined, IRQ remains masked; no retry\n");
		return ETIMEDOUT;
	}
	if (!rh_sync(RH_IRQ_EN, rh_read(rh_tcs, RH_IRQ_EN) & ~bit) ||
	    !rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, inherited_control) ||
	    !rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		return EIO;
	}
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit);
	if (rh_read(rh_tcs, RH_IRQ_STATUS) & bit) {
		return EIO;
	}
	rh_poisoned = false;
	rh_uncertain_irq = 0;
	return 0;
}

int
umi_rpmh_level(const char *resource, uint32_t level)
{
	uint32_t address = 0;
	int error = 0;

	if (!rh_lock_acquire()) {
		return EBUSY;
	}
	if (rh_poisoned) {
		error = EIO;
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(resource, &address);
	}
	if (error || address == 0) {
		address = rp_cmd_db_address(resource);
		error = address != 0 ? 0 : EINVAL;
		printf("UMI RPMH: level %s looked up in cmd-db -> %#x error=%d\n", resource, address, error);
	}
	if (error || address == 0) {
		uint32_t arc_sel = 0;

		/* mmcx.lvl exists only as an ARC entry, not as a VRM resource. */
		error = rh_arc_lookup_locked(resource, level, &address, &arc_sel);
		printf("UMI RPMH: level %s looked up in cmd-db arc -> %#x selector=%u error=%d\n",
		    resource, address, arc_sel, error);
		if (error) {
			goto out;
		}
	}
	if (error) {
		goto out;
	}
	error = rh_send_level_locked(address, level);
	if (!error) {
		printf("UMI RPMH: level %s = %u sent (addr %#x)\n", resource, level, address);
	}
out:
	rh_lock_release();
	if (error) {
		printf("UMI RPMH: level %s = %u refused errno=%d poisoned=%u\n", resource, level, error, rh_poisoned);
	}
	return error;
}

int
umi_rpmh_mmcx_vote(unsigned level)
{
	static bool owned;
	uint32_t address = 0;
	int error = 0;

	if (!rh_lock_acquire()) {
		return EBUSY;
	}
	if (rh_poisoned) {
		error = EIO;
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup("mmcx.lvl", &address);
	}
	if (!error) {
		error = rh_send_locked(address, level, false, true);
	}
	if (!error) {
		owned = true;
	}
	printf("UMI RPMH: mmcx.lvl level %u error=%d\n", level, error);
out:
	rh_lock_release();
	return error;
}

int
umi_rpmh_camera_vreg(unsigned rail, bool enable)
{
	static const struct { const char *resource; unsigned mv; } rails[] = {
		{ "ldof6", 2850 }, { "ldof7", 1800 }, { "ldof1", 1104 }, { "ldoc4", 2800 },
		{ "ldof2", 1200 }, { "ldof3", 1200 }, { "ldof4", 1104 },
	};
	static bool owned[7];
	if (rail >= sizeof(rails) / sizeof(rails[0])) return EINVAL;
	if (!rh_lock_acquire()) return EBUSY;
	int error = 0;
	uint32_t address = 0;
	if (owned[rail] == enable) goto out;
	if (rh_poisoned) { error = EIO; goto out; }
	error = rh_map();
	if (!error) error = rh_lookup(rails[rail].resource, &address);
	if (!error) error = rh_send_locked(address, rails[rail].mv, true, enable);
	if (!error) owned[rail] = enable;
	printf("UMI RPMH: camera %s %u mV enable=%u error=%d\n",
	    rails[rail].resource, rails[rail].mv, enable, error);
out:
	if (error) printf("UMI RPMH: camera supply %u enable=%u refused errno=%d poisoned=%u\n",
	    rail, enable, error, rh_poisoned);
	rh_lock_release();
	return error;
}

int
umi_rpmh_vreg_enable(const char *res, unsigned mv)
{
	/* Board-specific helper: do not apply PMIC5-LDO policy to arbitrary resources. */
	/* umi: st,fts vdd-supply -> PM8150A L1, resource ldoc1, exactly 1.8V. */
	if (!res || strcmp(res, "ldoc1") || mv != 1800) {
		printf("UMI RPMH: expected ldoc1 at 1800 mV\n");
		return EINVAL;
	}
	if (!rh_lock_acquire()) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t address = 0;
	if (rh_poisoned) {
		printf("UMI RPMH: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, &address);
	}
	if (!error) {
		error = rh_send_locked(address, mv, true, true);
	}
out:
	if (error) {
		printf("UMI RPMH: enable failed errno=%d\n", error);
	}
	rh_lock_release();
	return error;
}

/* Exact UMI supplies from the merged stock DT, not a generic regulator API.
 * ACTIVE votes are held until reset; no SLEEP/WAKE votes or shared-rail disable.
 * Called only by the explicit PCIe diagnostic, with the endpoint held in reset.
 */
/*
 * A rail table from the caller, voted the same way umi_rpmh_wifi_power() votes
 * umi's: every resource is looked up and validated before the first write, then
 * one ACTIVE vote per rail. The lmi port supplies its own table (lmi_rails.c),
 * because this phone's device tree wants different levels than umi's.
 *
 * struct umi_rpmh_rail must match what lmi_rails.c declares: a name and a
 * millivolt level.
 */
struct umi_rpmh_rail {
	const char *resource;
	unsigned    mv;
};

int
umi_rpmh_vote_table(const struct umi_rpmh_rail *rails, unsigned count)
{
	if (!rails || count == 0 || count > 16) {
		return EINVAL;
	}
	if (!rh_lock_acquire()) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t addresses[16];
	if (rh_poisoned) {
		goto out;
	}
	error = rh_map();
	/* Validate every resource before starting the first power transaction. */
	for (unsigned i = 0; !error && i < count; ++i) {
		error = rh_lookup(rails[i].resource, &addresses[i]);
	}
	for (unsigned i = 0; !error && i < count; ++i) {
		printf("RPMH: %s minimum=%u mV\n", rails[i].resource, rails[i].mv);
		error = rh_send_locked(addresses[i], rails[i].mv, false, true);
	}
out:
	rh_lock_release();
	return error;
}

int
umi_rpmh_wifi_power(void)
{
	static const struct { const char *resource; unsigned mv; } rails[] = {
		{ "smpa4", 1800 }, /* WLAN IO */
		{ "smpa6", 950 },  /* WLAN AON */
		{ "smpf2", 950 },  /* WLAN digital */
		{ "smpa5", 1900 }, /* WLAN RFA1 */
		{ "smpc8", 1350 }, /* WLAN RFA2 */
		{ "ldoa9", 1200 }, /* PCIe vreg-1p8: DT actually requests 1.2 V */
		{ "ldoa5", 880 },  /* PCIe vreg-0p9 */
	};
	if (!rh_lock_acquire()) return EBUSY;
	int error = EIO;
	uint32_t addresses[sizeof(rails) / sizeof(rails[0])];
	if (rh_poisoned) goto out;
	error = rh_map();
	/* Validate every resource before starting the first power transaction. */
	for (unsigned i = 0; !error && i < sizeof(rails) / sizeof(rails[0]); ++i)
		error = rh_lookup(rails[i].resource, &addresses[i]);
	for (unsigned i = 0; !error && i < sizeof(rails) / sizeof(rails[0]); ++i) {
		printf("UMI RPMH: Wi-Fi/PCIe %s minimum=%u mV\n", rails[i].resource, rails[i].mv);
		error = rh_send_locked(addresses[i], rails[i].mv, false, true);
	}
out:
	rh_lock_release();
	return error;
}

/* QCA6390 BT rails from the UMI stock DT; all are shared with WLAN. */
int
umi_rpmh_bluetooth_power(void)
{
	static const struct { const char *resource; unsigned mv; } rails[] = {
		{ "smpa6", 950 },  /* AON */
		{ "smpf2", 950 },  /* digital */
		{ "smpa5", 1900 }, /* RFA1 */
		{ "smpc8", 1350 }, /* RFA2 */
		{ "ldoa16", 3025 },/* ASD, minimum of stock 3025-3300 mV range */
	};
	if (!rh_lock_acquire()) return EBUSY;
	int error = EIO;
	uint32_t addresses[sizeof(rails) / sizeof(rails[0])];
	if (rh_poisoned) goto out;
	error = rh_map();
	for (unsigned i = 0; !error && i < sizeof(rails) / sizeof(rails[0]); ++i)
		error = rh_lookup(rails[i].resource, &addresses[i]);
	for (unsigned i = 0; !error && i < sizeof(rails) / sizeof(rails[0]); ++i) {
		printf("UMI RPMH: Bluetooth %s minimum=%u mV\n", rails[i].resource, rails[i].mv);
		error = rh_send_locked(addresses[i], rails[i].mv, false, true);
	}
out:
	rh_lock_release();
	return error;
}
