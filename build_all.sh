#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
IDF_EXPORT="${IDF_PATH:-$HOME/esp/esp-idf}/export.sh"
if [ -f "$IDF_EXPORT" ]; then
    # shellcheck disable=SC1090
    source "$IDF_EXPORT"
fi

echo "=== [1/7] Building TomatOS Launcher (factory) ==="
cd "$ROOT/launcher"
[ -f sdkconfig ] || idf.py set-target esp32s3
idf.py build

echo "=== [2/7] Building SSH_Terminal (SD app) ==="
cd "$ROOT/apps/ssh_terminal"
[ -f sdkconfig ] || idf.py set-target esp32s3
idf.py build
cp "$ROOT/apps/ssh_terminal/build/SSH_Terminal.bin" "$ROOT/sdcard_files/apps/01_SSH_Terminal.bin"

echo "=== [3/7] Building Flip_Weather (SD app) ==="
cd "$ROOT/apps/flip_weather"
[ -f sdkconfig ] || idf.py set-target esp32s3
idf.py build
cp "$ROOT/apps/flip_weather/build/Flip_Weather.bin" "$ROOT/sdcard_files/apps/02_Flip_Weather.bin"

echo "=== [4/7] Building WiFi_Analyzer (SD app) ==="
cd "$ROOT/apps/wifi_analyzer"
[ -f sdkconfig ] || idf.py set-target esp32s3
idf.py build
cp "$ROOT/apps/wifi_analyzer/build/WiFi_Analyzer.bin" "$ROOT/sdcard_files/apps/04_WiFi_Analyzer.bin"

echo "=== [5/7] Building Viz1090 (SD app) ==="
cd "$ROOT/apps/viz1090"
[ -f sdkconfig ] || idf.py set-target esp32s3
idf.py build
cp "$ROOT/apps/viz1090/build/Viz1090.bin" "$ROOT/sdcard_files/apps/05_Viz1090.bin"

echo "=== [6/7] Building Stock_Ticker (SD app) ==="
cd "$ROOT/apps/stock_ticker"
[ -f sdkconfig ] || idf.py set-target esp32s3
idf.py build
cp "$ROOT/apps/stock_ticker/build/Stock_Ticker.bin" "$ROOT/sdcard_files/apps/06_Stock_Ticker.bin"

echo "=== [7/7] Building Ebook_Reader (SD app) ==="
cd "$ROOT/apps/ebook_reader"
[ -f sdkconfig ] || idf.py set-target esp32s3
idf.py build
cp "$ROOT/apps/ebook_reader/build/Ebook_Reader.bin" "$ROOT/sdcard_files/apps/07_Ebook_Reader.bin"

if [ -f "$ROOT/../extracted/factory.bin" ] && [ -f "$ROOT/patch_origin_fw.py" ]; then
    echo "=== [+] Generating patched Origin FW (LIGHT+EXEC -> TomatOS) ==="
    python3 "$ROOT/patch_origin_fw.py"
fi

echo ""
echo "=== BUILD COMPLETE ==="
ls -lh "$ROOT/launcher/build/BYOK_Launcher.bin" \
       "$ROOT/launcher/build/bootloader/bootloader.bin" \
       "$ROOT/launcher/build/partition_table/partition-table.bin" \
       "$ROOT/sdcard_files/apps/"*.bin
