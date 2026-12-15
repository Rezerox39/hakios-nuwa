#!/usr/bin/env bash
set -euo pipefail

UEFI_IMG="$HOME/hakios-nuwa/nuwa-uefi/nuwa-xnu-usb.img"
PAYLOAD_BIN="$HOME/hakios-nuwa/nuwa-uefi/payload-dsu.bin"
LOG_OUT="$HOME/hakios-nuwa/logs/ios27-last.log"

mkdir -p "$HOME/hakios-nuwa/logs"

for f in "$UEFI_IMG" "$PAYLOAD_BIN"; do
    if [ ! -f "$f" ]; then
        echo "Error: $f not found!" >&2
        exit 1
    fi
done

echo "=== Checking device state ==="
if fastboot devices | grep -q "xnuloader"; then
    echo "Phone is already in xnuloader (usb: started)!"
else
    if adb devices 2>/dev/null | grep -q "device$"; then
        echo "Rebooting from Android to fastboot..."
        adb reboot bootloader
    fi
    for i in $(seq 1 45); do
        if fastboot devices | grep -q "fastboot"; then break; fi
        sleep 1
    done
    SLOT=$(fastboot getvar current-slot 2>&1 | awk -F': ' '/current-slot:/ {print $2}' | tr -d '\r\n ')
    if [[ "$SLOT" != "a" && "$SLOT" != "b" ]]; then
        echo "ABORT: unexpected current-slot '$SLOT'." >&2
        exit 1
    fi
    echo "Keeping current-slot untouched: $SLOT"
    echo "Booting Mu-Silicium + xnuloader..."
    fastboot boot "$UEFI_IMG"
    for i in $(seq 1 45); do
        if fastboot devices | grep -q "xnuloader"; then break; fi
        sleep 1
    done
fi

echo "=== Staging 26 MB payload-dsu.bin (phone_look + ufs=2 + bootcpu=7 + stage0dsu) ==="
fastboot -s xnuloader stage "$PAYLOAD_BIN"

echo "=== Launching XNU (mounting unpruned system26.apfs from DSU /dev/ufs_dsu) ==="
fastboot -s xnuloader oem run

echo "=== Waiting for run result / fetching full kernel log ==="
for i in $(seq 1 65); do
    RES=$(fastboot -s xnuloader getvar result 2>&1 | grep '^result:' || true)
    case "$RES" in
        ""|*running*) sleep 2 ;;
        *) echo "$RES"; break ;;
    esac
done
rm -f "$LOG_OUT"
fastboot -s xnuloader oem log >/dev/null 2>&1 || true
fastboot -s xnuloader get_staged "$LOG_OUT" >/dev/null 2>&1 || true
if [ -s "$LOG_OUT" ]; then
    tr -d '\0' < "$LOG_OUT" > "$LOG_OUT.tmp" && mv "$LOG_OUT.tmp" "$LOG_OUT"
    echo "Saved full log to $LOG_OUT (readable tail + panic summary):"
    python3 -c '
data = open("'"$LOG_OUT"'", "rb").read()
idx = data.find(b"CPU event history")
lines = data[:idx if idx != -1 else len(data)].decode("utf-8", errors="replace").splitlines()
for l in lines[-60:]:
    print(l)
'
else
    echo "No log staged (phone may have panicked/reset before returning to loader)."
fi
