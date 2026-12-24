# NOTICE & Licensing

This repository contains source patches, standalone helper utilities, flashing tools, and technical documentation for running HakiOS (`xnu-8796.121.2` + iOS 16.5) on Redmi K30 Pro / Zoom (`lmi` / `lmipro`).

## License Split

- **MIT License (`LICENSE`)**:
  - `flasher/`
  - `tools/`
  - `patches/loader/`
  - `patches/userland/`
  - `docs/`
  - `README.md`
- **BSD-2-Clause-Patent / MIT (upstream Mu-Silicium terms)**:
  - `patches/uefi/lmiPkg/`
- **Apple Public Source License 2.0 (`LICENSE.APSL`)**:
  - `patches/kernel/` (XNU/IOKit/BSD drivers and compatibility code derived from Apple OSS `xnu` / `hfs-627.100.6`, including `hakios_hfs_*` and FileProvider ioctl snippets).

## Upstream Credits & References

- **OOSEXGANG / HakiOS** (`hakios-xnu-kernel`)
- **JopangJovan** (`hackios-xnu-kernel-umi`), **Liquidation0619** (`hakios-thyme-mi10s`), **Fsasdddd** (`lmi-uefi-touch-gpu`), **dekefake** (`hackios-op8pro`), **Evsio0n** (`instantnoodle-xnu`)
- **Project-Silicium / Mu-Silicium** (`BSD-2-Clause-Patent` / `MIT`)
- **Mesa / Turnip & Freedreno**, **metal2vulkan** (`MIT`)
- **Linux `ath11k`** (`BSD-3-Clause-Clear`), **`i2c-qcom-geni`**, **Qualcomm `venus/iris`**
- **Apple Open Source (`xnu`, `hfs`)** (`APSL 2.0`)

## Compliance Boundary

This repository intentionally excludes:
- Apple OS images (`system.apfs`, IPSWs), `dyld_shared_cache`
- Closed-source Qualcomm / Xiaomi firmware blobs (`*.mbn`, `*.elf`, `*.bin`, `aw8697_haptic.bin`, `board-2.bin`, `umi_bt_firmware.inc`, `hakios.focaltech_fw.h`, DXE binaries)
- Third-party `.ipa` files
- Personal device backups, serial numbers, IMEIs, real phone numbers, or raw personal logs
