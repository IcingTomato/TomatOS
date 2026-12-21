# TomatOS for BYOK (ESP32-S3)

A custom open-source ESP-IDF firmware suite for the **BYOK ("Bring Your Own Keyboard") B01** handheld writer — turning it into a dual-bootable **LovyanLauncher-style SD App Launcher**, **Portable SSH-2 VT100 Terminal**, **On-device File Manager & Text Editor**, and **Wireless Web / WebDAV File Server**, while keeping **seamless 1-combo switching with the original BYOK stock firmware (`Origin FW`)**.

> 专为 **BYOK (ESP32-S3, 240×80 单色 UC1611s 屏)** 打造的开源自定义固件套件：SD 卡多应用启动器、便携 SSH-2 终端、本机文件管理器与文本编辑器、无线 Web/WebDAV 传文件，以及与原生固件（`Origin FW`）的无缝双向秒切。

---

## Features

- **1 MHz Hardware I2C UC1611s Display Driver & Smooth UI Animations (`components/byok_bsp`, `launcher/main/ui_anim.h`)**
  - Exact 1/80-duty monochrome panel initialization (`0xF1 0x4F`, N-line inversion, 1-bit B&W, calibrated NVS contrast `VBIAS`) over **1 MHz ESP32-S3 hardware `i2c_master`** with tight dirty-rect burst transfers (~30 ms full frame / ~4–10 ms partial).
  - Smooth `OLED_UI`-style physics engine: spring-damped XOR inverted rounded selection pill (auto-morphing width), inertial pixel-level list scrolling, gliding vertical scrollbar, slide-in menu transitions, and elastic pop-open toasts.
  - Crisp 5px/6px proportional UI font, pixel-art Wi-Fi / BLE / Battery icons, factory-calibrated 21-point LiPo battery LUT, and persistent **Wi-Fi & Bluetooth ON/OFF toggles** in `Settings`.
- **Chrome 404 T-Rex Dino Boot Animation**
  - Parallel CPU0 init (microSD, Wi-Fi auto-connect, BLE HID keyboard reconnect) while the Dino jumps over cacti across the 240×80 screen.
- **SD Card App Loader (`Apps`)**
  - Scans `/sdcard/apps/*.bin`, validates ESP32-S3 headers, caches the active app in `ota_0` (`FAST` instant re-launch in <1s), and lets you add any ESP32-S3 `.bin` (≤ 3 MB) with an optional sidecar `.json`.
  - **Hardware Escape Hatch**: Custom bootloader checks **`LIGHT` (GPIO 11)** held for 2s at boot to erase `otadata` and force-boot TomatOS (`factory`), preserving NVS and `assets`.
- **On-Device File Manager, Text Editor & Wireless Web/WebDAV (`Files`)**
  - Browse `/sdcard`, create/delete files & folders, and edit configs directly on BYOK in a 48×9 PSRAM text editor (BLE/USB keyboard or 5-button fallback, `Ctrl+S` to save).
  - **Wi-Fi Share**: Built-in HTTP Web File Manager + Online Editor (`http://<IP>/`) and full Read-Write **WebDAV** (`http://<IP>/dav/`, mountable natively in macOS Finder / Windows Explorer).
- **USB Disk Mode (`Disk Mode`)**
  - Exposes the microSD card over USB-C Mass Storage (TinyUSB) with one key press.
- **NTP Mechanical Flip Clock & ESP32 Weather Station (`apps/flip_weather`)**
  - Three live views (`UP`/`DOWN`): **Desk Flip Clock + Live Weather**, **Full-Screen `HH:MM:SS` Mechanical Flip Clock** (3D fold-down flip animation @ 35 FPS over 1 MHz HW I2C), and **3-Day Forecast Station** with 24×24 pixel-art weather icons.
  - Reads/writes BYOK's onboard **PCF8563 hardware RTC** for instant offline time; wakes Wi-Fi periodically (default 30 min, configurable via `/sdcard/config/weather.json`) to sync SNTP + Open-Meteo weather (zero API key), then powers down Wi-Fi to maximize battery life.
- **2.4 GHz Wi-Fi Channel Analyzer (`apps/wifi_analyzer`)**
  - Pure read-only passive diagnostic utility inspired by classic ESP32 Wi-Fi Analyzer (standard `esp_wifi_scan_start` AP scanning only — no packet injection or promiscuous sniffing).
  - Four live views: **Spectrum** (channels 1–13 20/40 MHz RSSI trapezoid curves + cleanest `{1, 6, 11}` recommendation), **Channel Load** (co-channel & adjacent-channel congestion bar chart), **AP List** (SSID, channel, RSSI, security & signal bars), and **RSSI Tracker** (fast single-channel live waveform with Hi/Lo stats for router placement).
- **Viz1090 Live ADS-B Flight Radar (`apps/viz1090`)**
  - Cyberdeck ATC radar scope inspired by `nmatsuda/viz1090`, with 20 FPS dead-reckoning motion, rotating radar sweep beam, range rings, breadcrumb flight trails, heading vectors, and non-overlapping callsign/FL tags.
  - Four live views: **Split-Screen Radar Scope + Telemetry Strip**, **240×70 Wide Panoramic Map**, **Traffic Board (`view1090` style)**, and **Altitude Vertical Situation Display (VSD)**.
  - Works zero-config over Wi-Fi via free open ADS-B feeds (`opendata.adsb.fi` primary + `api.adsb.lol` fallback, 10 built-in global airspace sectors + auto IP geo), or points to your own local LAN `dump1090` / `readsb` / `tar1090` `aircraft.json` via `/sdcard/config/viz1090.json`.
- **Pocket Bloomberg Stock & Crypto Ticker (`apps/stock_ticker`)**
  - Four live market views: **Ticker Desk** (bold 9×14 price card, gain/loss pill & dither-filled sparkline), **Full-Screen OHLC K-Line** (hollow bullish / solid bearish candlesticks + MA5), **Watchlist Board** (5-row list with inline mini sparklines), and **Quad + Wall Street Tape** (2×2 live matrix + smooth 25 FPS inverted scrolling ticker tape).
  - Supports US stocks, Hong Kong stocks, China A-shares, global indices, gold, and crypto across `1D / 5D / 1M / 6M` via Yahoo Finance v8 (with automatic Tencent `qt.gtimg.cn` fallback) and custom watchlists in `/sdcard/config/stocks.json`.
- **Native EPUB / MOBI / TXT E-Book Reader (`apps/ebook_reader`)**
  - Reads DRM-free `.epub` (native ZIP + ESP32-S3 ROM `tinfl` DEFLATE decompression, OPF spine & NCX chapter TOC), `.mobi`/`.prc` (native PalmDOC LZ77 decompression), and `.txt`/`.md` directly from `/sdcard/books/`.
  - Full Chinese (21,265 Simplified/Traditional Hanzi + fullwidth punctuation via `/sdcard/fonts/cjk12.bin` & `cjk14.bin` cached in PSRAM) + English word-wrap across 3 font densities (`12px CJK`, `14px Big`, `5×7 Dense`), Dark/Light theme toggle, chapter jump, auto page-turn, and per-book bookmark persistence (`/sdcard/config/reader_state.json`).
- **Portable SSH-2 VT100 Terminal (`apps/ssh_terminal`)**
  - Full SSH-2 (`libssh2` + mbedTLS in PSRAM) with password, keyboard-interactive, and RSA/ECDSA key auth (`/sdcard/keys/...`), saved profiles (`/sdcard/config/ssh_hosts.json`), and interactive Quick Connect (`user@host:port`).
  - 200-line PSRAM scrollback (`UP`/`DOWN`), 3 live font densities (**`48×11`** default → **`60×13`** → **`40×10`** via `LIGHT` or `Ctrl+]`, auto-sending PTY resize).
  - Tuned Wi-Fi + BLE coexistence (main/SSH/LCD loop on CPU1, BT priority while keyboard connected, 6s supervision timeout) so BLE keyboards stay rock-solid during active SSH sessions.
- **Seamless `Origin FW` Dual-Boot Patcher (`patch_origin_fw.py`)**
  - Non-destructively patches your own dumped BYOK stock firmware with a 56-byte Xtensa hook inside `app_main`'s button dispatcher so pressing **`LIGHT + EXECUTE`** anywhere in Origin FW cleanly saves/unmounts and reboots straight back into TomatOS.
  - **No proprietary BYOK firmware binaries are included in this repository** — dump your own device's flash and patch it locally.

---

## Hardware & Partition Layout

- **SoC**: ESP32-S3 (16 MB DIO 80 MHz Flash, 2 MB Quad PSRAM)
- **Display**: 240×80 monochrome UC1611s LCD + PWM backlight
- **Buttons**: `UP` (GPIO 15), `DOWN` (GPIO 7), `EXECUTE` (GPIO 16), `LIGHT` (GPIO 11), `POWER/WAKE` (GPIO 6)
- **Storage**: microSD card slot (SDMMC / FATFS)
- **Partition Table ([partitions.csv](partitions.csv))**:
  Matches stock BYOK flash layout so `nvs` (`0x9000`) and `assets` (`0x912000`) remain intact:
  - `factory` (`0x10000`, 3 MB) — TomatOS Launcher
  - `ota_0` (`0x310000`, 3 MB) — Dynamic SD App slot (`SSH Terminal`, `Origin FW`, custom apps)
  - `ota_1` (`0x610000`, 3 MB) — Secondary slot
  - `otadata` (`0x910000`, 8 KB) — Active boot selector
  - `assets` (`0x912000`, 256 KB) — Preserved for stock BYOK firmware

---

## Quick Start

### Prerequisites
- [ESP-IDF v5.3+](https://docs.espressif.com/projects/esp-idf/en/v5.3.2/esp32s3/get-started/) installed (default path `~/esp/esp-idf`, or export `IDF_PATH`)
- Python 3 + `esptool`

### 1. Back Up Your Stock BYOK Flash First!
Always dump a full 16 MB backup before flashing anything:
```bash
esptool --chip esp32s3 --port /dev/cu.usbmodem* read-flash 0x0 0x1000000 ../byok_stock_flash_16MB.bin
```

### 2. Build TomatOS Launcher & SD Apps
```bash
./build_all.sh
```
This builds:
- `launcher/build/BYOK_Launcher.bin` (plus `bootloader.bin`, `partition-table.bin`, `ota_data_initial.bin`)
- `sdcard_files/apps/01_SSH_Terminal.bin`
- `sdcard_files/apps/02_Flip_Weather.bin`
- `sdcard_files/apps/04_WiFi_Analyzer.bin`
- `sdcard_files/apps/05_Viz1090.bin`
- `sdcard_files/apps/06_Stock_Ticker.bin`
- `sdcard_files/apps/07_Ebook_Reader.bin` (generate CJK SD font packs via `python3 apps/ebook_reader/gen_cjk_fonts.py`)

### 3. (Optional) Patch Your Own Stock Firmware for Seamless Switching
Generate a patched `Origin FW` image (`LIGHT + EXECUTE` → instant return to TomatOS) from your own 16 MB backup or extracted `factory.bin`:
```bash
python3 patch_origin_fw.py ../byok_stock_flash_16MB.bin sdcard_files/apps/03_BYOK_Stock.bin
```
The script verifies exact instruction bytes, assembles the Xtensa hook via `xtensa-esp32s3-elf-as`/`ld`, recalculates both the ESP32-S3 XOR checksum and SHA-256 hash, and validates the output with `esptool image-info`.

### 4. Flash TomatOS Launcher
```bash
python3 flash_launcher.py
```
`flash_launcher.py` writes only `bootloader`, `partition-table`, `factory`, and `otadata`, leaving `nvs` and `assets` completely untouched.

### 5. Copy SD Card Files
Mount the microSD card (via **TomatOS → `Disk Mode`** or **`Files → Wi-Fi Share`**) and copy:
- `sdcard_files/apps/` → `/apps/` (`01_SSH_Terminal.bin`, `01_SSH_Terminal.json`, and your locally patched `03_BYOK_Stock.bin` + `03_BYOK_Stock.json`)
- `sdcard_files/config/` → `/config/` (`wifi.json`, `ssh_hosts.json` — edit with your own Wi-Fi & SSH details, or edit directly on-device via `Files`!)

---

## Controls Cheat Sheet

| Context | Key / Combo | Action |
|---|---|---|
| **Any App / Origin FW** | **`LIGHT + EXECUTE`** | Instant return to TomatOS |
| **Hardware Failsafe** | Hold **`LIGHT`** 2s at power-on | Force-boot TomatOS from bootloader |
| **Launcher** | `UP` / `DOWN` / `EXECUTE` | Navigate & open item |
| **Launcher** | Hold `LIGHT` | Live LCD contrast calibrator |
| **Launcher** | `POWER` | Back / Sleep |
| **SSH Terminal** | `LIGHT` or `Ctrl+]` | Cycle font (`48×11` → `60×13` → `40×10`) |
| **SSH Terminal** | `UP` / `DOWN` | Scroll 200-line history |
| **SSH Terminal** | `EXECUTE` | Quick command menu |
| **SSH Terminal** | `Ctrl+Alt+Q` | Return to TomatOS |
| **Text Editor** | `Ctrl+S` / `Esc` | Save / Exit |
| **Flip Weather** | `UP` / `DOWN` / `EXECUTE` | Switch view / Force Wi-Fi sync |
| **Wi-Fi Analyzer** | `UP` / `DOWN` / `EXECUTE` / `POWER` | Spectrum ↔ Load / AP List → RSSI Tracker / Back |
| **Viz1090 Radar** | `UP` / `DOWN` / `EXECUTE` / `POWER` | Cycle locked flight / Quick Menu (View·Range·Sector) / Back |
| **Stock Ticker** | `UP` / `DOWN` / `EXECUTE` / `POWER` | Cycle symbol / Quick Menu (View·1D/5D/1M/6M·Auto Cycle) / Back |
| **E-Book Reader** | `UP` / `DOWN` / `EXECUTE` / `POWER` | Prev/Next page / Quick Menu (TOC·Font·Theme·Auto) / Bookshelf |

---

## Repository Structure

```text
.
├── apps/
│   ├── ssh_terminal/       # Portable SSH-2 VT100 terminal SD app
│   ├── flip_weather/       # NTP Mechanical Flip Clock + Weather Station SD app
│   ├── wifi_analyzer/      # Passive 2.4 GHz Wi-Fi Channel Spectrum & RSSI Analyzer SD app
│   ├── viz1090/            # Live ADS-B Flight Radar Scope (viz1090-style) SD app
│   ├── stock_ticker/       # Live Stock/Crypto Ticker, OHLC K-Line & Wall St Tape SD app
│   └── ebook_reader/       # Native EPUB / MOBI / TXT E-Book Reader (CJK + English) SD app
├── components/
│   └── byok_bsp/           # Shared BSP: UC1611s LCD, fonts, GFX, buttons, SD, Wi-Fi, BLE HID, OTA, USB-Serial
├── launcher/               # TomatOS factory launcher, Dino boot anim, File Manager, Web/WebDAV server, Disk Mode
├── sdcard_files/
│   ├── apps/               # App metadata (.json); .bin outputs are gitignored
│   └── config/             # Example wifi.json & ssh_hosts.json templates
├── partitions.csv          # Stock-compatible 16 MB partition table
├── sdkconfig.common        # Shared ESP-IDF settings (16 MB DIO, 2 MB PSRAM, CPU1 main task, BT+Wi-Fi coex)
├── build_all.sh            # Build Launcher + SSH Terminal (+ optional Origin FW patch)
├── flash_launcher.py       # Non-destructive TomatOS flasher (preserves NVS & assets)
├── patch_origin_fw.py      # Surgical Xtensa patcher for your own BYOK stock firmware
└── restore_stock.sh        # One-command full 16 MB stock backup restorer
```

---

## Restoring Original Stock BYOK

```bash
./restore_stock.sh ../byok_stock_flash_16MB.bin
```

## License

[MIT](LICENSE) — Note: This repository contains only original open-source TomatOS code and tooling; it does not distribute any proprietary BYOK firmware binaries or assets.
