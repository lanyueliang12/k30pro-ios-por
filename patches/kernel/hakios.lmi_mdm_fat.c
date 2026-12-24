/*
 * The modem's firmware, read out of the phone's own `modem` partition.
 *
 * Why not the system image: the SDX55's images are 88.6 MB (qdsp6sw.mbn alone is 84 MB), and a RAM
 * image that carries them is 148 MB -- too big for the loader to take (fastboot refused it, 2026-12-07),
 * and 88 MB of RAM spent before the modem has done anything. The phone already has them: its `modem`
 * partition is a FAT16 volume whose `image/sdx55m/` holds exactly what Sahara asks for, and Android
 * boots the modem from it. The OnePlus 8 Pro port reads its modem_b LUN the same way
 * (docs/research/modem-sdx55.md, step 3).
 *
 * So this file is the read side of FAT16, enough of it for one directory and the files in it: the boot
 * sector's geometry, the root directory's 32-byte entries, the FAT's cluster chain, and 8.3 names with
 * the long-name entries before them (the partition has both: `sbl1.mbn` is short, `multi_image_qti.mbn`
 * is not). Nothing is written, ever: the partition is read through hakios_ufs_read_partition(), which
 * refuses writes already.
 *
 * The firmware stays out of every shared image, which is also what its licence wants: the EFS copies in
 * that partition hold this phone's IMEI and calibration.
 */
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/systm.h>
#include <sys/types.h>
#include <stdint.h>
#include <string.h>

extern void hakios_tl(const char *format, ...) __printflike(1, 2);

extern int hakios_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst, uint64_t len, uint64_t *bytes);

#define MDM_FAT_SECTOR  512u
#define MDM_FAT_DIRMAX  64              /* (entries read at a time: a directory here has a few dozen) */

struct mdm_fat {
	bool        mounted;
	uint64_t    partition_bytes;
	uint32_t    bytes_per_sector;
	uint32_t    sectors_per_cluster;
	uint32_t    reserved_sectors;
	uint32_t    fat_count;
	uint32_t    root_entries;
	uint32_t    total_sectors;
	uint32_t    fat_sectors;
	uint32_t    root_dir_sector;        /* first sector of the root directory */
	uint32_t    data_sector;            /* first sector of cluster 2 */
	uint32_t    root_cluster;           /* (FAT32: where the root directory's chain starts) */
	uint32_t    clusters;
};

static struct mdm_fat fat;

/* (libkern has no strcasecmp; a FAT name's case is not to be trusted either way) */
static bool
name_is(const char *a, const char *b)
{
	for (; *a != 0 && *b != 0; a++, b++) {
		unsigned char ca = (unsigned char)*a, cb = (unsigned char)*b;

		if (ca >= 'A' && ca <= 'Z') {
			ca = (unsigned char)(ca - 'A' + 'a');
		}
		if (cb >= 'A' && cb <= 'Z') {
			cb = (unsigned char)(cb - 'A' + 'a');
		}
		if (ca != cb) {
			return false;
		}
	}
	return *a == 0 && *b == 0;
}

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* `len` bytes of the partition at `offset`; false when the partition refuses it */
static bool
fat_read(uint64_t offset, void *dst, uint64_t len)
{
	return hakios_ufs_read_partition("modem", offset, dst, len, NULL) == 0;
}

bool
mdm_fat_mount(void)
{
	uint8_t boot[MDM_FAT_SECTOR];
	uint64_t bytes = 0;

	int error;

	if (fat.mounted) {
		return true;
	}
	memset(&fat, 0, sizeof(fat));
	error = hakios_ufs_read_partition("modem", 0, boot, sizeof(boot), &bytes);
	if (error != 0 || bytes < sizeof(boot)) {
		hakios_tl("mdm-fat: the modem partition would not be read: %d (bytes %llu)\n", error,
		    (unsigned long long)bytes);
		return false;
	}
	hakios_tl("mdm-fat: boot sector: %02x %02x %02x %02x ... signature %02x %02x, type %c%c%c\n",
	    boot[0], boot[1], boot[2], boot[3], boot[510], boot[511], boot[54], boot[55], boot[56]);
	if (boot[510] != 0x55 || boot[511] != 0xaa) {
		hakios_tl("mdm-fat: no boot sector signature\n");
		return false;
	}
	if (memcmp(boot + 54, "FAT", 3) != 0) {         /* (FAT12/16: 54; FAT32 says FAT32 at 82) */
		if (memcmp(boot + 82, "FAT32", 5) != 0) {
			hakios_tl("mdm-fat: not FAT at 54 (%c%c%c) nor FAT32 at 82\n", boot[54], boot[55], boot[56]);
			return false;
		}
	}
	fat.bytes_per_sector = le16(boot + 11);
	fat.sectors_per_cluster = boot[13];
	fat.reserved_sectors = le16(boot + 14);
	fat.fat_count = boot[16];
	fat.root_entries = le16(boot + 17);
	fat.total_sectors = le16(boot + 19) != 0 ? le16(boot + 19) : le32(boot + 32);
	fat.fat_sectors = le16(boot + 22) != 0 ? le16(boot + 22) : le32(boot + 36);
	/*
	 * The sector size is the BPB's, not 512: this partition's is 4096 (its first sector holds the boot
	 * sector and the rest is padding, which is why the boot sector's own fields stay inside the first 512
	 * bytes). Everything below is in bytes, so a 4096-byte sector needs no other care.
	 */
	if (fat.bytes_per_sector < 512 || fat.bytes_per_sector > 4096 ||
	    (fat.bytes_per_sector & (fat.bytes_per_sector - 1)) != 0 ||
	    fat.sectors_per_cluster == 0 || fat.fat_sectors == 0) {
		hakios_tl("mdm-fat: %u bytes a sector, %u a cluster: not a volume this reads\n",
		    fat.bytes_per_sector, fat.sectors_per_cluster);
		return false;
	}
	fat.root_dir_sector = fat.reserved_sectors + fat.fat_count * fat.fat_sectors;
	fat.data_sector = fat.root_dir_sector + (fat.root_entries * 32 + fat.bytes_per_sector - 1) / fat.bytes_per_sector;
	if (fat.total_sectors > fat.data_sector) {
		fat.clusters = (fat.total_sectors - fat.data_sector) / fat.sectors_per_cluster;
	}
	fat.root_cluster = le32(boot + 44);             /* (FAT32 only; 0 in FAT16) */
	fat.partition_bytes = bytes;
	fat.mounted = true;
	hakios_tl("mdm-fat: the modem partition: %u bytes a sector, %u a cluster, %u FATs of %u, %u clusters, "
	    "root at sector %u, data at %u\n", fat.bytes_per_sector, fat.sectors_per_cluster, fat.fat_count,
	    fat.fat_sectors, fat.clusters, fat.root_dir_sector, fat.data_sector);
	return true;
}

/* the FAT's next cluster in a chain; 0 or 0xffff/0xffffffff at the end */
static uint32_t
fat_next(uint32_t cluster)
{
	uint8_t entry[4];
	uint64_t at;

	if (!fat.mounted) {
		return 0;
	}
	if (fat.root_entries != 0) {                    /* FAT12/16 */
		at = ((uint64_t)fat.reserved_sectors * fat.bytes_per_sector) + (uint64_t)cluster * 2;
		if (!fat_read(at, entry, 2)) {
			return 0;
		}
		{
			uint16_t v = le16(entry);

			return v >= 0xfff8 ? 0 : v;
		}
	}
	at = ((uint64_t)fat.reserved_sectors * fat.bytes_per_sector) + (uint64_t)cluster * 4;
	if (!fat_read(at, entry, 4)) {
		return 0;
	}
	{
		uint32_t v = le32(entry) & 0x0fffffffu;

		return v >= 0x0ffffff8 ? 0 : v;
	}
}

static uint64_t
cluster_offset(uint32_t cluster)
{
	return ((uint64_t)fat.data_sector + (uint64_t)(cluster - 2) * fat.sectors_per_cluster) * fat.bytes_per_sector;
}

/* the file's size and first cluster, by name, in the root's `image/sdx55m` */
struct mdm_fat_file {
	uint32_t    first_cluster;
	uint32_t    size;
};

static void
fat_name_83(const uint8_t *e, char *out, size_t room)
{
	size_t n = 0;

	for (int i = 0; i < 8 && e[i] != ' '; i++) {
		if (n + 1 < room) {
			out[n++] = (char)(e[i] >= 'A' && e[i] <= 'Z' ? e[i] + 32 : e[i]);
		}
	}
	if (e[8] != ' ') {
		if (n + 1 < room) {
			out[n++] = '.';
		}
		for (int i = 8; i < 11 && e[i] != ' '; i++) {
			if (n + 1 < room) {
				out[n++] = (char)(e[i] >= 'A' && e[i] <= 'Z' ? e[i] + 32 : e[i]);
			}
		}
	}
	out[n] = 0;
}

/*
 * A long name's entries: 0x0f entries precede the 8.3 entry they belong to, and carry the name in
 * UTF-16, 13 characters each, last entry first.
 */
static void
fat_long_name(const uint8_t *entries, unsigned n, char *out, size_t room)
{
	/*
	 * The parts are in the directory in REVERSE order (the one whose sequence byte has 0x40 is the last
	 * part and comes first), so they are put in sequence order first: sequence 1, 2, ... A name of up to
	 * 13 characters has one part, a longer one several.
	 */
	static const unsigned off[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
	size_t at = 0;
	unsigned parts = 0;

	out[0] = 0;
	for (unsigned i = 0; i < n; i++) {
		unsigned seq = entries[32 * i] & 0x1f;

		if (seq > parts) {
			parts = seq;
		}
	}
	for (unsigned want = 1; want <= parts; want++) {
		const uint8_t *e = NULL;

		for (unsigned i = 0; i < n; i++) {
			if ((entries[32 * i] & 0x1f) == want) {
				e = entries + 32 * i;
				break;
			}
		}
		if (e == NULL) {
			break;
		}
		for (unsigned k = 0; k < 13; k++) {
			uint16_t c = le16(e + off[k]);

			if (c == 0 || c == 0xffff) {
				out[at] = 0;
				return;
			}
			if (at + 2 < room) {
				out[at++] = c < 0x80 ? (char)c : '?';
			}
		}
	}
	out[at] = 0;
}


/*
 * Find `want` (a path inside the root, "image/sdx55m/name") and give its size and first cluster.
 * The root directory of this partition holds `image`, whose entry is a directory; then `sdx55m`.
 */
bool
mdm_fat_find(const char *want, struct mdm_fat_file *out)
{
	uint8_t buf[MDM_FAT_DIRMAX * 32];
	char name[64];
	char long_name[256];
	uint8_t long_entries[MDM_FAT_DIRMAX * 32];       /* (the 0x0f entries before a name, in order) */
	unsigned long_count = 0;
	uint32_t cluster = fat.root_entries != 0 ? 0 : fat.root_cluster;
	bool root = fat.root_entries != 0;
	const char *p = want;

	memset(out, 0, sizeof(*out));
	if (!fat.mounted) {
		return false;
	}
	while (*p != 0) {
		const char *slash = strchr(p, '/');
		size_t want_len = slash ? (size_t)(slash - p) : strlen(p);
		bool last = slash == NULL;
		uint32_t found = 0, found_size = 0;
		bool got = false;

		if (want_len >= sizeof(name)) {
			return false;
		}
		memcpy(name, p, want_len);
		name[want_len] = 0;
		long_count = 0;
		uint32_t remaining = fat.clusters;
		for (uint32_t c = root ? 0 : cluster; ; ) {
			if (!root && (c < 2 || c - 2 >= fat.clusters || !remaining--)) return false;
			uint64_t at;
			uint64_t bytes;
			unsigned n;

			if (root) {
				at = (uint64_t)fat.root_dir_sector * fat.bytes_per_sector;
				bytes = (uint64_t)fat.root_entries * 32;
			} else {
				at = cluster_offset(c);
				bytes = (uint64_t)fat.sectors_per_cluster * fat.bytes_per_sector;
			}
			for (uint64_t pos = 0; pos < bytes && !got; pos += sizeof(buf)) {
				uint64_t chunk = bytes - pos < sizeof(buf) ? bytes - pos : sizeof(buf);
				if (!fat_read(at + pos, buf, chunk)) return false;
				n = (unsigned)(chunk / 32);
				for (unsigned i = 0; i < n; i++) {
					const uint8_t *e = buf + 32 * i;
					char short_name[16];

					if (e[0] == 0x00) {
						goto not_found;
					}
					if (e[0] == 0xe5) {
						long_count = 0;
						continue;
					}
					if ((e[11] & 0x3f) == 0x0f) {
						/* a long name's part: keep it, the 8.3 entry it belongs to follows */
						if (long_count < MDM_FAT_DIRMAX) {
							memcpy(long_entries + 32 * long_count, e, 32);
							long_count++;
						}
						continue;
					}
					fat_name_83(e, short_name, sizeof(short_name));
					/*
					 * A name is matched against the long name when there is one -- the partition's own
					 * directories are `image` (long) whose 8.3 form is PCAFUI~2, so the short name alone
					 * would never find them -- and against the 8.3 name otherwise.
					 */
					bool match = false;

					if (long_count != 0) {
						fat_long_name(long_entries, long_count, long_name, sizeof(long_name));
						match = name_is(long_name, name);
					}
					if (!match) {
						match = name_is(short_name, name);
					}
					long_count = 0;
					if (match) {
						found = (uint32_t)le16(e + 26) | (uint32_t)le16(e + 20) << 16;
						found_size = le32(e + 28);
						got = true;
						break;
					}
				}
			}
			if (got) break;
			if (root || (c = fat_next(c)) == 0) goto not_found;
		}
		if (!got) {
not_found:
			hakios_tl("mdm-fat: %s: not in the modem partition\n", want);
			return false;
		}
		if (last) {
			out->first_cluster = found;
			out->size = found_size;
			return true;
		}
		cluster = found;
		root = false;
		p = slash + 1;
	}
	return false;
}

/*
 * Read `len` bytes of a file from `offset`, following its cluster chain. The chain is walked from the
 * start each time (a firmware read is a few calls, and the chain of an 84 MB file is 41,000 clusters --
 * a lookup table of those is not worth it for two calls).
 */
bool
mdm_fat_read(const struct mdm_fat_file *file, uint64_t offset, void *dst, uint64_t len)
{
	uint8_t *out = dst;
	uint32_t cluster = file->first_cluster;
	uint64_t skip = offset, at = 0;
	uint64_t cluster_bytes = (uint64_t)fat.sectors_per_cluster * fat.bytes_per_sector;

	if (!fat.mounted || cluster < 2) {
		return false;
	}
	if (offset + len > file->size) {
		return false;
	}
	while (skip >= cluster_bytes) {
		cluster = fat_next(cluster);
		if (cluster == 0) {
			return false;
		}
		skip -= cluster_bytes;
	}
	while (at < len) {
		uint64_t in_cluster = skip + (len - at) > cluster_bytes ? cluster_bytes - skip : len - at;

		if (!fat_read(cluster_offset(cluster) + skip, out + at, in_cluster)) {
			return false;
		}
		at += in_cluster;
		skip = 0;
		if (at < len) {
			cluster = fat_next(cluster);
			if (cluster == 0) {
				return false;
			}
		}
	}
	return true;
}

void mdm_fat_dump_dir(const char *dir);
void
mdm_fat_dump_dir(const char *dir)
{
	uint8_t buf[MDM_FAT_DIRMAX * 32];
	char long_name[256];
	uint8_t long_entries[MDM_FAT_DIRMAX * 32];
	uint32_t cluster = fat.root_entries != 0 ? 0 : fat.root_cluster;
	bool root = fat.root_entries != 0;

	if (!fat.mounted) {
		return;
	}
	if (dir != NULL && dir[0] != 0) {
		struct mdm_fat_file df;
		if (!mdm_fat_find(dir, &df) || df.first_cluster < 2) {
			hakios_tl("vpu-p0: mdm-fat dir '%s' not found\n", dir);
			return;
		}
		cluster = df.first_cluster;
		root = false;
	}
	hakios_tl("vpu-p0: mdm-fat list '%s':\n", dir && dir[0] ? dir : "/");
	unsigned long_count = 0;
	uint32_t remaining = fat.clusters;
	for (uint32_t c = root ? 0 : cluster; ; ) {
		if (!root && (c < 2 || c - 2 >= fat.clusters || !remaining--))
			break;
		uint64_t at = root ? (uint64_t)fat.root_dir_sector * fat.bytes_per_sector : cluster_offset(c);
		uint64_t bytes = root ? (uint64_t)fat.root_entries * 32 : (uint64_t)fat.sectors_per_cluster * fat.bytes_per_sector;
		for (uint64_t pos = 0; pos < bytes; pos += sizeof(buf)) {
			uint64_t chunk = bytes - pos < sizeof(buf) ? bytes - pos : sizeof(buf);
			if (!fat_read(at + pos, buf, chunk))
				return;
			unsigned n = (unsigned)(chunk / 32);
			for (unsigned i = 0; i < n; i++) {
				const uint8_t *e = buf + 32 * i;
				char short_name[16];
				if (e[0] == 0x00)
					return;
				if (e[0] == 0xe5) {
					long_count = 0;
					continue;
				}
				if ((e[11] & 0x3f) == 0x0f) {
					if (long_count < MDM_FAT_DIRMAX) {
						memcpy(long_entries + 32 * long_count, e, 32);
						long_count++;
					}
					continue;
				}
				fat_name_83(e, short_name, sizeof(short_name));
				const char *disp = short_name;
				if (long_count != 0) {
					fat_long_name(long_entries, long_count, long_name, sizeof(long_name));
					if (long_name[0] != 0)
						disp = long_name;
				}
				long_count = 0;
				if (e[11] & 0x08)
					continue; /* volume label */
				uint32_t sz = le32(e + 28);
				if ((e[11] & 0x10) || strnstr(disp, "venus", 256) || strnstr(disp, "VENUS", 256) || strnstr(disp, "vpu", 256) || strnstr(disp, "VPU", 256)) {
					hakios_tl("vpu-p0:   %s%s (%s, size=%u)\n",
					    disp, (e[11] & 0x10) ? "/" : "", short_name, sz);
				}
			}
		}
		if (root || (c = fat_next(c)) == 0)
			break;
	}
}
