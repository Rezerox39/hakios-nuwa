#!/bin/bash
set -euo pipefail

LEGACY_DIR="/home/abhi/hakios-nuwa/hackios-legacy"
UEFI_IMG="/home/abhi/hakios-nuwa/nuwa-uefi/nuwa-xnu-usb.img"

cd "$LEGACY_DIR"

echo "=== Step 1: Checking device state ==="
if [ "$(adb get-state 2>/dev/null || true)" = "device" ]; then
    echo "Rebooting phone from Android to fastboot..."
    adb reboot bootloader
    sleep 4
fi

if fastboot devices 2>/dev/null | grep -q fastboot; then
    PROD=$(fastboot getvar product 2>&1 || true)
    if ! echo "$PROD" | grep -q "product: xnuloader"; then
        echo "=== Step 2: Verifying Slot B (safety check) ==="
        SLOT=$(fastboot getvar current-slot 2>&1 | grep "current-slot:" || true)
        echo "$SLOT"
        if ! echo "$SLOT" | grep -q "current-slot: b"; then
            echo "ERROR: current-slot is not b! Aborting for safety."
            exit 1
        fi
        echo "=== Step 3: Booting Mu-Silicium + XnuLoader into RAM ==="
        fastboot boot "$UEFI_IMG"
        sleep 6
    else
        echo "Phone is already in xnuloader!"
    fi
else
    echo "ERROR: No device in adb or fastboot."
    exit 1
fi

echo "=== Step 4: Waiting for xnuloader ==="
for i in $(seq 1 15); do
    if fastboot getvar product 2>&1 | grep -q "product: xnuloader"; then
        break
    fi
    sleep 2
done
fastboot getvar product 2>&1 | grep "product: xnuloader" || { echo "ERROR: xnuloader did not come up"; exit 1; }

echo "=== Step 5: Staging iOS 16.5 system.apfs (2.4 GB) into RAM ==="
./xl ramdisk userland/system.apfs

echo "=== Step 6: Running XNU 8796 + iOS 16.5 (RAM only) ==="
XL_SB_DELAY="${XL_SB_DELAY:-8}" \
XL_SECS="${XL_SECS:-120}" \
XL_CMDLINE="${XL_CMDLINE:--v cpus=1 nuwa_touch=1}" \
./xl run
