#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
IDF_EXPORT="${IDF_PATH:-$HOME/esp/esp-idf}/export.sh"
if [ -f "$IDF_EXPORT" ]; then
    # shellcheck disable=SC1090
    source "$IDF_EXPORT"
fi

build_one() {
    local dir="$1"
    local out_bin="$2"
    local dst="$3"
    cd "$dir"
    [ -f sdkconfig ] || idf.py set-target esp32s3
    idf.py build
    if [ -n "$dst" ]; then
        cp "$dir/build/$out_bin" "$dst"
    fi
}

echo "=== [1/7] Building TomatOS Paper Launcher (factory) ==="
build_one "$ROOT/launcher" "BYOK_Launcher.bin" ""

echo "=== [2/7] Building 01_SSH_Terminal (800x480 Landscape) ==="
build_one "$ROOT/apps/ssh_terminal" "SSH_Terminal.bin" "$ROOT/sdcard_files/apps/01_SSH_Terminal.bin"

echo "=== [3/7] Building 02_Flip_Weather (RX8130 RTC + E-Ink Desk Clock) ==="
build_one "$ROOT/apps/flip_weather" "Flip_Weather.bin" "$ROOT/sdcard_files/apps/02_Flip_Weather.bin"

echo "=== [4/7] Building 04_WiFi_Analyzer (480x800 Spectrum) ==="
build_one "$ROOT/apps/wifi_analyzer" "WiFi_Analyzer.bin" "$ROOT/sdcard_files/apps/04_WiFi_Analyzer.bin"

echo "=== [5/7] Building 05_Viz1090 (480x800 ADS-B Radar) ==="
build_one "$ROOT/apps/viz1090" "Viz1090.bin" "$ROOT/sdcard_files/apps/05_Viz1090.bin"

echo "=== [6/7] Building 06_Stock_Ticker (480x800 Watchlist & K-Line) ==="
build_one "$ROOT/apps/stock_ticker" "Stock_Ticker.bin" "$ROOT/sdcard_files/apps/06_Stock_Ticker.bin"

echo "=== [7/7] Building 07_Ebook_Reader (480x800 / 800x480 Songti Reader) ==="
build_one "$ROOT/apps/ebook_reader" "Ebook_Reader.bin" "$ROOT/sdcard_files/apps/07_Ebook_Reader.bin"

echo ""
echo "=== BUILD COMPLETE (TomatOS Paper Edition) ==="
ls -lh "$ROOT/launcher/build/BYOK_Launcher.bin" \
       "$ROOT/launcher/build/bootloader/bootloader.bin" \
       "$ROOT/launcher/build/partition_table/partition-table.bin" \
       "$ROOT/sdcard_files/apps/"*.bin
