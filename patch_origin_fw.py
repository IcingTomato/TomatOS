#!/usr/bin/env python3
"""
Surgical Xtensa binary patcher for BYOK Origin FW (03_BYOK_Stock.bin).

Adds seamless LIGHT + EXECUTE combo return to TomatOS (factory partition)
directly inside app_main's button dispatcher, with clean BYOK shutdown
(file/SD/Disk Mode/LCD cleanup) before rebooting.

Usage:
    python3 patch_origin_fw.py [source_factory_bin] [output_bin]

Defaults:
    source_factory_bin: ../extracted/factory.bin (or a 16MB dump extracted at 0x10000)
    output_bin:         ./sdcard_files/apps/03_BYOK_Stock.bin

Never modifies the original stock backup. Assembles all instructions via
Espressif's official xtensa-esp32s3-elf-as/ld and recalculates & verifies
both the ESP32-S3 XOR checksum and SHA-256 hash.
"""

import argparse
import glob
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.abspath(__file__))
DEFAULT_SRC = os.path.normpath(os.path.join(ROOT, "..", "extracted", "factory.bin"))
DEFAULT_OUT = os.path.join(ROOT, "sdcard_files", "apps", "03_BYOK_Stock.bin")

# Verified virtual addresses in Origin FW (IROM seg3 vaddr=0x42000020 @ foff=0x0a0020)
IROM_BASE_DELTA = 0x41F60000  # vaddr - foff for seg3

SYM_GPIO_GET_LEVEL = 0x4209B8B4
SYM_ESP_PART_FIND_FIRST = 0x4209D4F8
SYM_ESP_OTA_SET_BOOT = 0x4209D100
SYM_BYOK_CLEAN_DEINIT = 0x42031364
SYM_ESP_RESTART = 0x42003064
SYM_ESP_EVENT_POST = 0x420A1898
SYM_GET_BATT_VOLT = 0x4204DD10
SYM_GET_BATT_PCT = 0x4204E228

# Patch site A: boot-time Battery Voltage / Percentage serial ESP_LOGI block (78 bytes)
SITE_A_VADDR = 0x42031C34
SITE_A_END = 0x42031C82
SITE_A_LEN = SITE_A_END - SITE_A_VADDR  # 78 bytes
HOOK_VADDR = 0x42031C40  # 4-byte aligned entry point for tomatos_btn_hook

# Patch site B: app_main BUTTON_EVENTS esp_event_post call site (6 bytes)
SITE_B_VADDR = 0x42031F8E
SITE_B_ORIG = bytes.fromhex("819740e00800")  # l32r a8, 0x420021ec; callx8 a8


def find_tool(name: str) -> str:
    on_path = shutil.which(f"xtensa-esp32s3-elf-{name}")
    if on_path:
        return on_path
    matches = sorted(glob.glob(os.path.expanduser(
        f"~/.espressif/tools/xtensa-esp-elf/*/xtensa-esp-elf/bin/xtensa-esp32s3-elf-{name}"
    )))
    if not matches:
        raise FileNotFoundError(
            f"Could not find xtensa-esp32s3-elf-{name}. Source ESP-IDF export.sh first."
        )
    return matches[0]


def find_esptool() -> list[str]:
    venv_tool = os.path.normpath(os.path.join(ROOT, "..", ".venv", "bin", "esptool"))
    if os.path.isfile(venv_tool):
        return [venv_tool]
    for cand in ("esptool", "esptool.py"):
        found = shutil.which(cand)
        if found:
            return [found]
    return [sys.executable, "-m", "esptool"]


def parse_esp32s3_image(raw: bytes):
    """Parse ESP32-S3 app image segments and return (trimmed_bytes, segments, checksum_off, has_sha256)."""
    # Also accept a full 16MB stock flash dump directly (factory app starts at 0x10000)
    if len(raw) == 16 * 1024 * 1024 and raw[0x10000] == 0xE9:
        print("Detected 16MB full flash dump; extracting factory partition @ 0x10000...")
        raw = raw[0x10000:0x310000]

    if len(raw) < 24 or raw[0] != 0xE9:
        raise ValueError("Not a valid ESP32 image (missing 0xE9 magic)")
    seg_count = raw[1]
    chip_id = struct.unpack_from("<H", raw, 12)[0]
    hash_appended = raw[23]
    if chip_id != 9:
        raise ValueError(f"Expected ESP32-S3 chip_id=9, got {chip_id}")

    off = 24
    segments = []
    for idx in range(seg_count):
        load_addr, seg_len = struct.unpack_from("<II", raw, off)
        data_off = off + 8
        segments.append((idx, load_addr, data_off, seg_len))
        off = data_off + seg_len

    # Pad to 16-byte boundary where final byte is XOR checksum
    pad_len = (16 - ((off + 1) % 16)) % 16
    checksum_off = off + pad_len
    img_end = checksum_off + 1 + (32 if hash_appended == 1 else 0)
    return bytearray(raw[:img_end]), segments, checksum_off, (hash_appended == 1)


def assemble_at(asm_src: str, text_vaddr: int, extra_syms: dict) -> bytes:
    xt_as = find_tool("as")
    xt_ld = find_tool("ld")
    xt_objcopy = find_tool("objcopy")

    with tempfile.TemporaryDirectory() as td:
        s_path = os.path.join(td, "patch.S")
        o_path = os.path.join(td, "patch.o")
        elf_path = os.path.join(td, "patch.elf")
        bin_path = os.path.join(td, "patch.bin")

        with open(s_path, "w") as f:
            f.write(asm_src)

        subprocess.run([xt_as, "--no-transform", "-o", o_path, s_path], check=True)
        ld_cmd = [xt_ld, "-Ttext", f"0x{text_vaddr:x}", "-o", elf_path]
        for k, v in extra_syms.items():
            ld_cmd += ["--defsym", f"{k}=0x{v:x}"]
        ld_cmd.append(o_path)
        subprocess.run(ld_cmd, check=True)
        subprocess.run([xt_objcopy, "-O", "binary", elf_path, bin_path], check=True)
        return open(bin_path, "rb").read()


def disasm(chunk: bytes, vaddr: int) -> str:
    xt_objdump = find_tool("objdump")
    with tempfile.NamedTemporaryFile(delete=False) as f:
        f.write(chunk)
        p = f.name
    try:
        return subprocess.check_output(
            [xt_objdump, "-D", "-b", "binary", "-m", "xtensa", f"--adjust-vma=0x{vaddr:x}", p]
        ).decode()
    finally:
        os.unlink(p)


def main():
    parser = argparse.ArgumentParser(
        description="Patch BYOK stock firmware with LIGHT+EXECUTE instant return to TomatOS."
    )
    parser.add_argument("src", nargs="?", default=DEFAULT_SRC,
                        help="Path to stock factory.bin or 16MB flash dump")
    parser.add_argument("out", nargs="?", default=DEFAULT_OUT,
                        help="Output path for patched 03_BYOK_Stock.bin")
    args = parser.parse_args()

    if not os.path.isfile(args.src):
        print(f"[ERROR] Source firmware not found: {args.src}", file=sys.stderr)
        sys.exit(1)

    raw = open(args.src, "rb").read()
    img, segments, checksum_off, has_sha256 = parse_esp32s3_image(raw)
    print(f"Parsed source image: {len(img)} bytes, {len(segments)} segments, sha256={has_sha256}")

    # Verify IROM segment mapping
    seg3 = segments[3]
    assert seg3[1] == 0x42000020 and seg3[2] == 0x0A0020, f"Unexpected seg3 layout: {seg3}"

    foff_a = SITE_A_VADDR - IROM_BASE_DELTA
    foff_b = SITE_B_VADDR - IROM_BASE_DELTA

    # Sanity-check original bytes before patching (ensures exact firmware version match)
    assert img[foff_a:foff_a + 6] == bytes.fromhex("810a39e00800"), (
        f"Unexpected bytes at SITE_A (unsupported stock firmware revision?): {img[foff_a:foff_a+6].hex()}"
    )
    assert img[foff_b:foff_b + 6] == SITE_B_ORIG, (
        f"Unexpected bytes at SITE_B (unsupported stock firmware revision?): {img[foff_b:foff_b+6].hex()}"
    )

    syms = {
        "gpio_get_level": SYM_GPIO_GET_LEVEL,
        "esp_partition_find_first": SYM_ESP_PART_FIND_FIRST,
        "esp_ota_set_boot_partition": SYM_ESP_OTA_SET_BOOT,
        "byok_clean_deinit": SYM_BYOK_CLEAN_DEINIT,
        "esp_restart": SYM_ESP_RESTART,
        "esp_event_post": SYM_ESP_EVENT_POST,
        "get_batt_volt": SYM_GET_BATT_VOLT,
        "get_batt_pct": SYM_GET_BATT_PCT,
        "site_a_end": SITE_A_END,
        "tomatos_btn_hook": HOOK_VADDR,
    }

    # Assemble Site A (0x42031c34 .. 0x42031c82):
    # - Keep the two battery getter calls, skip only their two ESP_LOGI printfs
    # - Host 4-byte-aligned tomatos_btn_hook at 0x42031c40
    asm_a = """
    .section .text
    .global _start
_start:
    call8   get_batt_volt
    call8   get_batt_pct
    j       site_a_end
    .byte   0x00, 0x00, 0x00

    /* 0x42031c40: tomatos_btn_hook(base, id, data, size, ticks) */
tomatos_hook_entry:
    entry   a1, 32
    movi.n  a10, 11                     /* GPIO 11 = LIGHT */
    call8   gpio_get_level
    bnez.n  a10, .Lforward_event
    movi.n  a10, 16                     /* GPIO 16 = EXECUTE */
    call8   gpio_get_level
    bnez.n  a10, .Lforward_event

    /* Both LIGHT and EXECUTE are held: switch boot partition to factory (TomatOS) */
    movi.n  a10, 0                      /* ESP_PARTITION_TYPE_APP */
    movi.n  a11, 0                      /* ESP_PARTITION_SUBTYPE_APP_FACTORY */
    movi.n  a12, 0                      /* label = NULL */
    call8   esp_partition_find_first
    beqz.n  a10, .Lforward_event
    call8   esp_ota_set_boot_partition
    bnez.n  a10, .Lforward_event
    call8   byok_clean_deinit           /* Clean save / unmount / MSC stop / LCD off */
    call8   esp_restart

.Lforward_event:
    mov.n   a10, a2
    mov.n   a11, a3
    mov.n   a12, a4
    mov.n   a13, a5
    mov.n   a14, a6
    call8   esp_event_post
    mov.n   a2, a10
    retw.n
"""
    patch_a = assemble_at(asm_a, SITE_A_VADDR, syms)
    print(f"Assembled Site A: {len(patch_a)} / {SITE_A_LEN} bytes")
    assert len(patch_a) <= SITE_A_LEN, f"Site A overflow: {len(patch_a)} > {SITE_A_LEN}"
    assert patch_a[12:15] == bytes.fromhex("364100"), (
        f"Expected entry a1, 32 at offset 12 (0x42031c40), got {patch_a[12:15].hex()}"
    )
    patch_a_padded = patch_a + b"\x00" * (SITE_A_LEN - len(patch_a))

    # Assemble Site B (0x42031f8e, 6 bytes): call8 tomatos_btn_hook; nop
    asm_b = """
    .section .text
    .global _start
_start:
    call8   tomatos_btn_hook
    nop
"""
    patch_b = assemble_at(asm_b, SITE_B_VADDR, syms)
    print(f"Assembled Site B: {len(patch_b)} bytes ({patch_b.hex()})")
    assert len(patch_b) == 6, f"Expected 6 bytes for Site B, got {len(patch_b)}"

    # Apply both patches
    img[foff_a:foff_a + SITE_A_LEN] = patch_a_padded
    img[foff_b:foff_b + 6] = patch_b

    # Recalculate ESP32-S3 XOR checksum over all segment data bytes
    xor_val = 0xEF
    for _, _, data_off, seg_len in segments:
        for b in img[data_off:data_off + seg_len]:
            xor_val ^= b
    old_ck = img[checksum_off]
    img[checksum_off] = xor_val
    print(f"Updated XOR checksum @ 0x{checksum_off:x}: 0x{old_ck:02x} -> 0x{xor_val:02x}")

    # Recalculate appended SHA-256 hash
    if has_sha256:
        new_sha = hashlib.sha256(img[:-32]).digest()
        img[-32:] = new_sha
        print(f"Updated SHA-256: {new_sha.hex()}")

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(img)
    print(f"Wrote patched Origin FW to {args.out} ({len(img)} bytes)")

    # Disassemble both patched regions from final binary for verification
    print("\n=== Verified Disassembly: Site A (0x42031c34..0x42031c40) ===")
    print(disasm(bytes(img[foff_a:foff_a + 12]), SITE_A_VADDR))
    print("=== Verified Disassembly: tomatos_btn_hook (0x42031c40) ===")
    print(disasm(bytes(img[foff_a + 12:foff_a + len(patch_a)]), HOOK_VADDR))
    print("=== Verified Disassembly: Site B (0x42031f82..0x42031f97) ===")
    foff_b_ctx = 0x42031F82 - IROM_BASE_DELTA
    print(disasm(bytes(img[foff_b_ctx:foff_b_ctx + 21]), 0x42031F82))

    # Validate final image with esptool image-info
    print("=== esptool image-info validation ===")
    esptool_cmd = find_esptool()
    info = subprocess.check_output(esptool_cmd + ["--chip", "esp32s3", "image-info", args.out]).decode()
    print(info)
    assert "(valid)" in info and "Checksum:" in info, "esptool checksum validation failed!"
    assert info.count("(valid)") >= 2, "Expected both Checksum and Validation Hash to be (valid)!"
    print("ALL VERIFICATIONS PASSED!")


if __name__ == "__main__":
    main()
