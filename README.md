# hakios-nuwa

HakiOS (XNU `xnu-8796.121.2` + Mu-Silicium UEFI + `XnuLoader`) bring-up port for the **Xiaomi 13 Pro (`nuwa` / Qualcomm Snapdragon 8 Gen 2 / `SM8550`)**, booting **iOS 16.5** (`20F66`) SpringBoard completely in RAM via `fastboot boot` without touching internal UFS partitions or Android Slot B (`_b`).

## Status
- **UEFI + `XnuLoader` (`nuwaPkg`):** Boots on `nuwa` via `fastboot boot`, initializes `1440x3200` framebuffer (`0xB0000000`), disables Qualcomm watchdog, and starts USB fastboot staging (`usb: started`).
- **XNU `8796.121.2` + iOS 16.5:** Stages `system.apfs` (`2.4 GB`) and `root.apfs` (`4.0 MB`) into RAM over USB and boots all the way to the **iOS 16.5 SpringBoard Home Screen**.
- **Touchscreen (`nuwa_fts.c`):** Added STMicroelectronics FingerTip S (`st,spi`, `GPIO 44-47` bit-banged SPI, `GPIO 24` reset, `GPIO 25` IRQ, `ldob12`/`ldom6` RPMh power) driver enabled via `nuwa_touch=1`.

## Repository Layout
- `port/uefi/Platforms/Xiaomi/nuwaPkg/` — Mu-Silicium platform package for Xiaomi 13 Pro (`nuwa`)
- `port/uefi/Resources/Configs/nuwa.toml` — Android boot image v4 config
- `port/xnu/files/bsd/dev/nuwa_fts.c` — STMicroelectronics FTS5 SPI touchscreen driver (`nuwa_touch=1`)
- `port/xnu/nuwa-touch.patch` — XNU `8796.121.2` registration patch (`bsd/conf/files`, `hakios.input.c`, `hakios.input.h`)
- `devices/xiaomi-13-pro/soc.args` — SM8550 SoC addresses generated from `nuwa`'s device tree
- `run-nuwa-ios165.sh` — Safety-checked RAM-only boot script (verifies `current-slot: b`, never flashes UFS)

## Hardware Safety
This port is strictly **RAM-only** (`fastboot boot` + `./xl ramdisk`). Never run `fastboot flash` or `fastboot erase` on a daily-driver device.

## Quick Start
1. Build `system.apfs` and `root.apfs` in `hackios-legacy`:
   ```bash
   KEEP=1 bash sysimage/fetch.sh
   REST=1 PREBUILT=1 bash userland/build.sh
   ```
2. Apply `port/xnu/nuwa-touch.patch` and copy `port/xnu/files/bsd/dev/nuwa_fts.c` into `xnu-src/xnu-8796.121.2/`, then build XNU:
   ```bash
   ./xnu-build.sh -j4 -k
   ```
3. Boot into iOS 16.5 in RAM:
   ```bash
   bash run-nuwa-ios165.sh
   ```
