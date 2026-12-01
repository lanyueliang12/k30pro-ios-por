#!/bin/bash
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
    efi_block_io *unit0 = NULL;
    for (uint64_t i = 0; i < count; i++) {
        efi_block_io *bio = NULL;
        if (!EFI_ERROR(BS->handle_protocol(handles[i], &blk_guid, (void **)&bio)) && bio && bio->media) {
            if (!bio->media->logical && bio->media->block_size == 4096 && bio->media->last_block + 1 == 62175232ULL) {
                unit0 = bio;
                break;
            }
        }
    }
    if (!unit0) {
        print("GPT_ABORT: unit0 (62175232x4096) not found\\n");
        return;
    }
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
    st = unit0->read_blocks(unit0, mid, 62175224ULL, 32768, gpt_io_buf);
    flush_dcache(buf_pa, buf_pa + 32768);
    if (EFI_ERROR(st) || memcmp(gpt_io_buf, old_tail, 32768) != 0) {
        print("GPT_ABORT: pre-check old_tail mismatch st=%x\\n", st);
        return;
    }
    print("pre-check old_head & old_tail MATCH! writing...\\n");

    /* 1. Primary table LBA 2..3 (8192 B) */
    memcpy(gpt_io_buf, new_head + 2 * 4096, 8192);
    flush_dcache(buf_pa, buf_pa + 8192);
    st = unit0->write_blocks(unit0, mid, 2, 8192, gpt_io_buf);
    efi_status fl1 = unit0->flush_blocks ? unit0->flush_blocks(unit0) : 0;
    print("write LBA 2..3 st=%x fl=%x\\n", st, fl1);
    if (EFI_ERROR(st)) { print("GPT_FAIL: write primary table\\n"); return; }

    /* 2. Primary header LBA 1 (4096 B) */
    memcpy(gpt_io_buf, new_head + 1 * 4096, 4096);
    flush_dcache(buf_pa, buf_pa + 4096);
    st = unit0->write_blocks(unit0, mid, 1, 4096, gpt_io_buf);
    efi_status fl2 = unit0->flush_blocks ? unit0->flush_blocks(unit0) : 0;
    print("write LBA 1 st=%x fl=%x\\n", st, fl2);
    if (EFI_ERROR(st)) { print("GPT_FAIL: write primary header\\n"); return; }

    /* 3. Backup table + header LBA 62175228..62175231 (16384 B) */
    memcpy(gpt_io_buf, new_tail + 4 * 4096, 16384);
    flush_dcache(buf_pa, buf_pa + 16384);
    st = unit0->write_blocks(unit0, mid, 62175228ULL, 16384, gpt_io_buf);
    efi_status fl3 = unit0->flush_blocks ? unit0->flush_blocks(unit0) : 0;
    print("write LBA 62175228..62175231 st=%x fl=%x\\n", st, fl3);
    if (EFI_ERROR(st)) { print("GPT_FAIL: write backup GPT\\n"); return; }

    /* 4. Read back and verify byte-for-byte */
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
    st = unit0->read_blocks(unit0, mid, 62175224ULL, 32768, gpt_io_buf);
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