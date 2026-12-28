#!/usr/bin/env bash
# Sync all TomatOS Paper SD Apps, 16-28px Songti CJK Fonts, configs, and optional books
# onto the mounted PaperMono-Lite MicroSD card (via USB Disk Mode).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
SD_VOL="${1:-}"

if [ -z "$SD_VOL" ]; then
    for d in /Volumes/*; do
        base="$(basename "$d")"
        [ "$base" = "Macintosh HD" ] && continue
        [ -d "$d" ] && SD_VOL="$d" && break
    done
fi

if [ -z "$SD_VOL" ] || [ ! -d "$SD_VOL" ]; then
    echo "Usage: $0 /Volumes/<SD_CARD_NAME>"
    echo "Tip: Tap 'DISK' at bottom-right of TomatOS Paper to mount the MicroSD over USB-C!"
    exit 1
fi

echo "Syncing TomatOS Paper SD files -> $SD_VOL ..."
mkdir -p "$SD_VOL/apps" "$SD_VOL/fonts" "$SD_VOL/config" "$SD_VOL/books" "$SD_VOL/keys"

cp -v "$ROOT/sdcard_files/apps/"*.bin "$SD_VOL/apps/"
cp -v "$ROOT/sdcard_files/apps/"*.json "$SD_VOL/apps/"
cp -v "$ROOT/sdcard_files/fonts/cjk16.bin" \
      "$ROOT/sdcard_files/fonts/cjk20.bin" \
      "$ROOT/sdcard_files/fonts/cjk24.bin" \
      "$ROOT/sdcard_files/fonts/cjk28.bin" "$SD_VOL/fonts/"

for cfg in "$ROOT/sdcard_files/config/"*.json; do
    base="$(basename "$cfg")"
    if [ ! -f "$SD_VOL/config/$base" ]; then
        cp -v "$cfg" "$SD_VOL/config/$base"
    else
        echo "Keeping existing config: $SD_VOL/config/$base"
    fi
done

# Optional: copy user's local Archives/Books EPUB library if present
if [ -d "$ROOT/../Archives/Books" ]; then
    echo "Syncing EPUB books from ../Archives/Books -> $SD_VOL/books/ ..."
    rsync -ah --ignore-existing --exclude='.DS_Store' --exclude='._*' \
          "$ROOT/../Archives/Books/" "$SD_VOL/books/"
fi

# Clean macOS AppleDouble junk files before eject
dot_clean -m "$SD_VOL" 2>/dev/null || true
sync
echo ""
echo "=== SYNC COMPLETE ==="
ls -lh "$SD_VOL/apps" "$SD_VOL/fonts"
echo "You can now safely eject $SD_VOL and tap EXIT & REBOOT on PaperMono-Lite!"
