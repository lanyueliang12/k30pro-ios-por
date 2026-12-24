#!/bin/bash
# Build boot-lmi-gpt-write.img: a loader variant whose checkpoint 61 writes a GPT
# packet into unit 0 and nothing else.
#
# The geometry is read from the block device at run time. An earlier revision of
# this script pinned it to the development phone (a 256 GB lmi: 62175232 blocks
# of 4096), so on a 128 GB phone the writer aborted with
#   GPT_ABORT: unit0 (62175232x4096) not found
# even though the packet itself was built for that phone. The three places that
# carried the constant -- the disk test, the tail read, the tail write -- are now
# derived from media->last_block.
set -euo pipefail
LOADER_C=/root/work/hackios/devices/xiaomi-mi-10/loader/loader.c
cp -p "$LOADER_C" "${LOADER_C}.bak-gptw"
trap 'mv -f "${LOADER_C}.bak-gptw" "$LOADER_C"' EXIT

python3 - << 'PY'
p = '/root/work/hackios/devices/xiaomi-mi-10/loader/loader.c'
txt = open(p).read()

fn = '''
static uint8_t gpt_io_buf[32768] __attribute__((aligned(64)));

static void lmi_write_gpt(void) {
    static const efi_guid blk_guid = EFI_BLOCK_IO_GUID;
    const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)PAYLOAD_BASE;
    print("=== LMI GPT WRITE ===\\n");
    if (p[0] != 'G' || p[1] != 'P' || p[2] != 'T' || p[3] != 'W') {
        print("GPT_ABORT: bad magic\\n");
        return;
    }
    uint32_t len = *(const volatile uint32_t *)(p + 4);
    if (len != 131072u) {
        print("GPT_ABORT: bad len=%d\\n", (uint64_t)len);
        return;
    }
    uint32_t want_crc = *(const volatile uint32_t *)(p + 8 + 131072);
    uint32_t got_crc = ufs_crc32((const uint8_t *)(uintptr_t)(PAYLOAD_BASE + 8), 131072);
    if (got_crc != want_crc) {
        print("GPT_ABORT: crc mismatch got=%x want=%x\\n", (uint64_t)got_crc, (uint64_t)want_crc);
        return;
    }
    const uint8_t *old_head = (const uint8_t *)(uintptr_t)(PAYLOAD_BASE + 8);
    const uint8_t *old_tail = old_head + 32768;
    const uint8_t *new_head = old_tail + 32768;
    const uint8_t *new_tail = new_head + 32768;

    efi_handle *handles = NULL;
    uint64_t count = 0;
    efi_status st = BS->locate_handle_buffer(ByProtocol, &blk_guid, NULL, &count, &handles);
    if (EFI_ERROR(st)) {
        print("GPT_ABORT: locate blk_guid st=%x\\n", st);
        return;
    }
    /* Unit 0 of the UFS is the whole disk: partition handles on it all report
     * logical, and none of them is 4096-byte while the disk itself is. Take the
     * largest such handle rather than testing against one phone's block count,
     * so a 128 GB, 256 GB and 512 GB lmi all find the same thing. */
    efi_block_io *unit0 = NULL;
    uint64_t unit0_blocks = 0;
    for (uint64_t i = 0; i < count; i++) {
        efi_block_io *bio = NULL;
        if (!EFI_ERROR(BS->handle_protocol(handles[i], &blk_guid, (void **)&bio)) &&
            bio && bio->media && !bio->media->logical && bio->media->block_size == 4096) {
            uint64_t n = (uint64_t)bio->media->last_block + 1;
            if (n > unit0_blocks) {
                unit0 = bio;
                unit0_blocks = n;
            }
        }
    }
    if (!unit0 || unit0_blocks < 16) {
        print("GPT_ABORT: no 4096-byte disk unit found (%d handles)\\n", count);
        return;
    }
    /* The last 8 blocks hold the backup GPT: its entry array, then its header. */
    uint64_t tail_read_lba  = unit0_blocks - 8;
    uint64_t tail_write_lba = unit0_blocks - 4;
    print("gpt write: unit0 is %d blocks of 4096 (%d GiB); backup at %d, write at %d\\n",
          unit0_blocks, unit0_blocks / 262144, tail_read_lba, tail_write_lba);

    uint32_t mid = unit0->media->media_id;
    uint64_t buf_pa = (uint64_t)(uintptr_t)gpt_io_buf;

    memset(gpt_io_buf, 0, sizeof(gpt_io_buf));
    flush_dcache(buf_pa, buf_pa + 32768);
    st = unit0->read_blocks(unit0, mid, 0, 32768, gpt_io_buf);
    flush_dcache(buf_pa, buf_pa + 32768);
    if (EFI_ERROR(st) || memcmp(gpt_io_buf, old_head, 32768) != 0) {
        print("GPT_ABORT: pre-check old_head mismatch st=%x\\n", st);
        return;
    }

    memset(gpt_io_buf, 0, sizeof(gpt_io_buf));
    flush_dcache(buf_pa, buf_pa + 32768);
    st = unit0->read_blocks(unit0, mid, tail_read_lba, 32768, gpt_io_buf);
    flush_dcache(buf_pa, buf_pa + 32768);
    if (EFI_ERROR(st) || memcmp(gpt_io_buf, old_tail, 32768) != 0) {
        print("GPT_ABORT: pre-check old_tail mismatch st=%x\\n", st);
        return;
    }
    print("pre-check old_head & old_tail MATCH! writing...\\n");

    /* 1. Primary table: the 8192 bytes after the primary header. */
    memcpy(gpt_io_buf, new_head + 2 * 4096, 8192);
    flush_dcache(buf_pa, buf_pa + 8192);
    st = unit0->write_blocks(unit0, mid, 2, 8192, gpt_io_buf);
    efi_status fl1 = unit0->flush_blocks ? unit0->flush_blocks(unit0) : 0;
    print("write LBA 2..3 st=%x fl=%x\\n", st, fl1);
    if (EFI_ERROR(st)) { print("GPT_FAIL: write primary table\\n"); return; }

    /* 2. Primary header, last: a write cut short then leaves the old header. */
    memcpy(gpt_io_buf, new_head + 1 * 4096, 4096);
    flush_dcache(buf_pa, buf_pa + 4096);
    st = unit0->write_blocks(unit0, mid, 1, 4096, gpt_io_buf);
    efi_status fl2 = unit0->flush_blocks ? unit0->flush_blocks(unit0) : 0;
    print("write LBA 1 st=%x fl=%x\\n", st, fl2);
    if (EFI_ERROR(st)) { print("GPT_FAIL: write primary header\\n"); return; }

    /* 3. Backup table + header: the last 4 blocks, table first. */
    memcpy(gpt_io_buf, new_tail + 4 * 4096, 16384);
    flush_dcache(buf_pa, buf_pa + 16384);
    st = unit0->write_blocks(unit0, mid, tail_write_lba, 16384, gpt_io_buf);
    efi_status fl3 = unit0->flush_blocks ? unit0->flush_blocks(unit0) : 0;
    print("write LBA %d..%d st=%x fl=%x\\n", tail_write_lba, unit0_blocks - 1, st, fl3);
    if (EFI_ERROR(st)) { print("GPT_FAIL: write backup GPT\\n"); return; }

    /* 4. Read back and compare byte for byte. */
    memset(gpt_io_buf, 0, sizeof(gpt_io_buf));
    flush_dcache(buf_pa, buf_pa + 32768);
    st = unit0->read_blocks(unit0, mid, 0, 32768, gpt_io_buf);
    flush_dcache(buf_pa, buf_pa + 32768);
    if (EFI_ERROR(st) || memcmp(gpt_io_buf, new_head, 32768) != 0) {
        print("GPT_FAIL: readback head mismatch st=%x\\n", st);
        return;
    }
    memset(gpt_io_buf, 0, sizeof(gpt_io_buf));
    flush_dcache(buf_pa, buf_pa + 32768);
    st = unit0->read_blocks(unit0, mid, tail_read_lba, 32768, gpt_io_buf);
    flush_dcache(buf_pa, buf_pa + 32768);
    if (EFI_ERROR(st) || memcmp(gpt_io_buf, new_tail, 32768) != 0) {
        print("GPT_FAIL: readback tail mismatch st=%x\\n", st);
        return;
    }
    print("GPT_WRITE_VERIFY_OK\\n");
}
'''

anchor = 'static int\nrun_kernel(int have_checkpoint, uint64_t checkpoint)\n{\n'
i = txt.index(anchor)
txt = txt[:i] + fn + '\n' + txt[i:]
anchor2 = '\tif (!parse_payload(&pi, 1) || pi.kernel == NULL) {'
j = txt.index(anchor2)
txt = txt[:j] + '\tif (have_checkpoint && checkpoint == 61) { lmi_write_gpt(); return 0; }\n' + txt[j:]
open(p, 'w').write(txt)
PY

/root/work/hackios/devices/xiaomi-mi-10/build-loader.sh
python3 /root/work/zz.py
cd /root/work/hackios/out/xiaomi-mi-10/Mu-Silicium
/root/work/venv-edk/bin/python build_uefi.py -d lmi -r RELEASE
UEFI_TARGET=lmi FD_BASE=0x9FC00000 FD_SIZE=0x300000 PAYLOAD_BASE=0xF0000000 DTB=/root/work/extract/dtb.bin \
  python3 /root/work/hackios/devices/xiaomi-mi-10/tools/mkimage.py \
  -p /root/work/usb-log.bin \
  -o /mnt/e/dsh/k30pro/output/boot-lmi-gpt-write.img
ls -la /mnt/e/dsh/k30pro/output/boot-lmi-gpt-write.img

echo "--- verify: the geometry constants must be gone, the message must be dynamic ---"
python3 - << 'VERIFY'
import zlib, lzma, pathlib
raw = pathlib.Path('/mnt/e/dsh/k30pro/output/boot-lmi-gpt-write.img').read_bytes()
i = raw.find(b'\x1f\x8b\x08')
blob = zlib.decompressobj(16+zlib.MAX_WBITS).decompress(raw[i:i+8_000_000])
d = None
for j in range(len(blob)-64):
    if blob[j]==0x5d and blob[j+1]==0 and blob[j+2]==0:
        try: o = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE).decompress(blob[j:j+3_000_000])
        except Exception: continue
        if b'GPT_ABORT' in o: d = o; break
checks = {
    'GPT_ABORT present':        b'GPT_ABORT' in d,
    'GPT_WRITE_VERIFY_OK':      b'GPT_WRITE_VERIFY_OK' in d,
    'old hardcoded 62175232':   b'62175232' in d,
    'old hardcoded 62175228':   b'62175228' in d,
    'new dynamic message':      b'no 4096-byte disk unit found' in d,
    'new unit0 log line':       b'backup at %d, write at %d' in d,
}
for k,v in checks.items(): print('  %-24s %s' % (k, v))
bad = checks['old hardcoded 62175232'] or checks['old hardcoded 62175228']
ok = checks['GPT_WRITE_VERIFY_OK'] and checks['new dynamic message'] and checks['new unit0 log line'] and not bad
print('  RESULT:', 'OK' if ok else 'WRONG')
raise SystemExit(0 if ok else 1)
VERIFY
