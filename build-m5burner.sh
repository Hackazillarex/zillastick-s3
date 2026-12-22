#!/usr/bin/env bash
# ─────────────────────────────────────────────────────────────
#  build-m5burner.sh
#  Builds ZILLASTICK S3 and merges all flash parts into one
#  binary ready for M5Burner submission.
#
#  Your web flasher and docs/ are NOT touched.
#
#  Usage: bash build-m5burner.sh
# ─────────────────────────────────────────────────────────────

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$SCRIPT_DIR/.pio/build/pingequa"
OUT="$SCRIPT_DIR/zillastick-s3-merged.bin"
PIO_HOME="${PLATFORMIO_HOME_DIR:-$HOME/.platformio}"

echo ""
echo "╔══════════════════════════════════════════╗"
echo "║   ZILLASTICK S3  —  M5Burner Build       ║"
echo "╚══════════════════════════════════════════╝"
echo ""

# ── Step 1: Build ─────────────────────────────────────────────
echo "[1/2] Building firmware (pio run -e pingequa)..."
echo ""
pio run -e pingequa
echo ""

# ── Step 2: Locate boot_app0.bin ──────────────────────────────
BOOT_APP0=""
while IFS= read -r -d '' f; do
    BOOT_APP0="$f"
    break
done < <(find "$PIO_HOME/packages" -name "boot_app0.bin" -print0 2>/dev/null)

if [ -z "$BOOT_APP0" ]; then
    echo "ERROR: Could not find boot_app0.bin under $PIO_HOME/packages"
    echo "       Run:  find ~/.platformio -name boot_app0.bin"
    exit 1
fi

# ── Step 3: Merge ─────────────────────────────────────────────
echo "[2/2] Merging flash parts..."
echo "      0x00000  bootloader : $BUILD_DIR/bootloader.bin"
echo "      0x08000  partitions : $BUILD_DIR/partitions.bin"
echo "      0x0e000  boot_app0  : $BOOT_APP0"
echo "      0x10000  firmware   : $BUILD_DIR/firmware.bin"
echo ""

python3 -m esptool \
    --chip esp32s3 \
    merge_bin \
    --flash_mode qio \
    --flash_size  8MB \
    -o "$OUT" \
    0x00000 "$BUILD_DIR/bootloader.bin" \
    0x08000 "$BUILD_DIR/partitions.bin" \
    0x0e000 "$BOOT_APP0" \
    0x10000 "$BUILD_DIR/firmware.bin"

SIZE=$(du -sh "$OUT" | cut -f1)

echo "✓  Merged binary ready  ($SIZE)"
echo "   $OUT"
echo ""
echo "   Upload this file to M5Burner → My Firmware → New Version."
echo "   Your web flasher and docs/ folder are untouched."
echo ""
