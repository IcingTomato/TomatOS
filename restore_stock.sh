#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BACKUP="${1:-$ROOT/../byok_stock_flash_16MB.bin}"
PORT="${2:-$(ls /dev/cu.usbmodem* /dev/ttyACM* /dev/ttyUSB* 2>/dev/null | head -n 1 || true)}"

if [ ! -f "$BACKUP" ]; then
  echo "Stock backup not found: $BACKUP"
  echo "Usage: $0 <path/to/byok_stock_flash_16MB.bin> [serial_port]"
  exit 1
fi

if [ -z "$PORT" ]; then
  echo "No serial port found. Enter Settings -> USB ROM Download Mode (or plug in BYOK)."
  exit 1
fi

if [ -x "$ROOT/../.venv/bin/esptool" ]; then
  ESPTOOL="$ROOT/../.venv/bin/esptool"
elif command -v esptool >/dev/null 2>&1; then
  ESPTOOL="esptool"
elif command -v esptool.py >/dev/null 2>&1; then
  ESPTOOL="esptool.py"
else
  ESPTOOL="python3 -m esptool"
fi

echo "Restoring original stock BYOK 16MB flash from $BACKUP to $PORT ..."
$ESPTOOL --chip esp32s3 --port "$PORT" write-flash -z --flash-mode dio --flash-freq 80m --flash-size 16MB 0x0 "$BACKUP"
echo "Done! Stock BYOK restored."
