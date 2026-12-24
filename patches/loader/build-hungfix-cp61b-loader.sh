#!/usr/bin/env bash
# I0 work-copy build: patched lmi loader -> work Mu-Silicium -> new lmi UEFI FD -> new boot image.
# Adapted from /root/work/build_cam_loud.sh (read-only original) with all paths under
# /root/work/usb-serial-work/. Unlike the template, this script does NOT restore the tree's
# loader.efi / LmiUsbProbe.h on exit: the updated files are the deliverable in the work copy.
set -euo pipefail

W=/root/work/usb-serial-work
ROOT=$W/hackios
DEV=$ROOT/devices/xiaomi-mi-10
OUT=$ROOT/out/xiaomi-mi-10
ART=$W/artifacts
WORK=$W/i0-loader/build-hungfix-cp61b
LOG=$W/i0-loader/logs/build-hungfix-cp61b-cp61b.log
IMG_OUT=$ART/boot-lmi-usbhandover-hungfix-cp61b.img
HDR=$OUT/Mu-Silicium/Silicon/Silicium/SiliciumPkg/Library/BootManagerLib/LmiUsbProbe.h
FD=$OUT/Mu-Silicium/Build/lmiPkg/RELEASE_CLANGPDB/FV/SILICIUM_UEFI.fd

exec > >(tee "$LOG") 2>&1
mkdir -p "$WORK" "$ART" "$(dirname "$LOG")"

echo "=== [$(date -Is)] compiling the patched loader (I0 + HUNG resume) ==="
clang --target=aarch64-unknown-windows -ffreestanding -fno-builtin -fno-stack-protector -fshort-wchar \
  -mgeneral-regs-only -O1 -Wall -Wextra -Wno-unused-parameter \
  -DLOADER_UMI \
  -I"$OUT" -I"$DEV/loader" -c "$DEV/loader/loader.c" -o "$WORK/loader.obj"
lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib /base:0xA1000000 \
  /out:"$WORK/loader.efi" "$WORK/loader.obj"
cp -f "$WORK/loader.efi" "$OUT/loader.efi"
cp -f "$WORK/loader.obj" "$OUT/loader.obj"
ls -l "$OUT/loader.efi"

strings "$OUT/loader.efi" > "$WORK/loader.strings"
if grep -qF "usb handover: UEFI USB stopped; core 0 polling off; kernel owns DWC3" "$WORK/loader.strings"; then
  echo "OK: loader.efi carries the I0 handover marker"
else
  echo "FAIL: I0 handover marker is not in loader.efi"
  exit 1
fi
if grep -qF "the kernel is hung; giving UEFI USB back so its log can be read" "$WORK/loader.strings"; then
  echo "OK: loader.efi carries the HUNG-resume marker"
else
  echo "FAIL: HUNG-resume marker is not in loader.efi"
  exit 1
fi
if grep -qxF "usbserial" "$WORK/loader.strings"; then
  echo "OK: loader.efi carries the usbserial payload-entry name"
else
  echo "FAIL: usbserial is not in loader.efi"
  exit 1
fi

echo "=== [$(date -Is)] embedding loader.efi into the work Mu-Silicium LmiUsbProbe.h (zz-work.py) ==="
python3 "$W/i0-loader/zz-work.py"
sha256sum "$OUT/loader.efi" "$HDR"

echo "=== [$(date -Is)] building the lmi UEFI image (work Mu-Silicium) ==="
cd "$OUT/Mu-Silicium"
export WORKSPACE=$PWD
/root/work/venv-edk/bin/python build_uefi.py -d lmi -r RELEASE 2>&1 | tail -n 12
ls -l --time-style=full-iso "$FD"
sha256sum "$FD"

echo "=== [$(date -Is)] packing a NEW boot image (never overwrites an existing image) ==="
if [ -e "$IMG_OUT" ]; then
  echo "FAIL: $IMG_OUT already exists"; exit 1
fi
cd "$ROOT"
export UEFI_TARGET=lmi
export UEFI_FD="$FD"
export DTB=/root/work/extract/dtb.bin
export FD_BASE=0x9FC00000 FD_SIZE=0x300000 PAYLOAD_BASE=0xF0000000
python3 devices/xiaomi-mi-10/tools/mkimage.py -p /root/work/usb-log.bin -o "$IMG_OUT"
ls -l "$IMG_OUT"
sha256sum "$IMG_OUT" "$OUT/loader.efi" "$HDR" "$FD"
echo "=== [$(date -Is)] done ==="
