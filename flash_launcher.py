#!/usr/bin/env python3
"""
Flashes TomatOS Launcher (bootloader + partition table + otadata + factory app) to BYOK.
Preserves `nvs` (0x9000) and `assets` (0x912000) untouched so original Stock BYOK still runs from SD!
Supports high-frequency catching of BYOK's brief stock boot serial window.
"""

import gc
import glob
import os
import platform
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(ROOT, "launcher", "build")
TIMEOUT_SECONDS = 180

FLASH_IMAGES = [
    ("0x0",      os.path.join(BUILD, "bootloader", "bootloader.bin")),
    ("0x8000",   os.path.join(BUILD, "partition_table", "partition-table.bin")),
    ("0x10000",  os.path.join(BUILD, "BYOK_Launcher.bin")),
    ("0x910000", os.path.join(BUILD, "ota_data_initial.bin")),
]


def notify(sound: str, title: str | None = None, msg: str | None = None):
    if platform.system() != "Darwin":
        return
    try:
        subprocess.Popen(["afplay", f"/System/Library/Sounds/{sound}.aiff"],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except Exception:
        pass
    if title and msg:
        try:
            subprocess.Popen(["osascript", "-e", f'display notification "{msg}" with title "{title}"'],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except Exception:
            pass


def find_ports():
    ports = []
    for pat in ("/dev/cu.usbmodem*", "/dev/cu.usbserial*", "/dev/ttyACM*", "/dev/ttyUSB*"):
        ports.extend(sorted(glob.glob(pat)))
    return ports


def main():
    for addr, path in FLASH_IMAGES:
        if not os.path.exists(path):
            print(f"[ERROR] Missing build artifact: {path} (addr {addr})", flush=True)
            print("Run ./build_all.sh first.", flush=True)
            sys.exit(1)
        print(f"  {addr:10s} -> {path} ({os.path.getsize(path)} bytes)", flush=True)

    import esptool.cmds as cmds

    print(f"\n[LISTEN] Watching for BYOK serial port for {TIMEOUT_SECONDS}s...", flush=True)
    deadline = time.monotonic() + TIMEOUT_SECONDS
    caught_port = None
    esp = None
    attempt = 0

    while time.monotonic() < deadline:
        ports = find_ports()
        if not ports:
            time.sleep(0.01)
            continue
        for port in ports:
            attempt += 1
            print(f"[TRY #{attempt}] Catching bootloader on {port}...", flush=True)
            try:
                esp = cmds.detect_chip(port=port, baud=115200, connect_mode="default-reset", connect_attempts=2)
                caught_port = port
                break
            except Exception as e:
                print(f"[MISS #{attempt}] {type(e).__name__}: {e}", flush=True)
                gc.collect()
                time.sleep(0.05)
        if esp is not None:
            break

    if esp is None:
        print("[TIMEOUT] No ESP32-S3 bootloader caught.", flush=True)
        sys.exit(2)

    print(f"[CAUGHT] Connected to {esp.CHIP_NAME} on {caught_port}! Starting flash...", flush=True)
    notify("Ping", "TomatOS", "Flashing TomatOS Launcher...")

    try:
        esp = cmds.run_stub(esp)
        cmds.attach_flash(esp)
        addr_data = []
        opened = []
        for addr_str, path in FLASH_IMAGES:
            f = open(path, "rb")
            opened.append(f)
            addr_data.append((int(addr_str, 16), f))

        cmds.write_flash(
            esp,
            addr_data,
            flash_freq="80m",
            flash_mode="dio",
            flash_size="16MB",
            compress=True,
        )
        for f in opened:
            f.close()

        print("\n[DONE] TomatOS Launcher flashed cleanly! Resetting...", flush=True)
        notify("Glass", "TomatOS", "Flash complete! Rebooting into TomatOS.")
        cmds.reset_chip(esp, "hard-reset")
    except Exception:
        import traceback
        traceback.print_exc()
        notify("Basso", "TomatOS", "Flash failed — check terminal output.")
        sys.exit(4)
    finally:
        try:
            esp._port.close()
        except Exception:
            pass


if __name__ == "__main__":
    main()
