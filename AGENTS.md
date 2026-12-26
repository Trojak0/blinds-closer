# AGENTS.md — Workspace & Engineering Guide

This file provides repository context, host-tooling conventions, hardware safety invariants, and exact build/flash commands for AI agents and developers working on `blinds-closer`.

---

## Host Environment Rules (CRITICAL)

- **ALWAYS use WSL for GitHub and Linux CLI tooling on this Windows host:**
  - Run GitHub CLI via **`wsl gh ...`** (e.g., `wsl gh pr list`, `wsl gh repo view`, `wsl gh issue list`).
  - Run Git/Linux utilities via **`wsl git ...`** when interacting with GitHub auth or Linux tooling.
  - **NEVER install Windows GitHub CLI (`gh.exe`)** or duplicate credentials into Windows when WSL already has authenticated `gh` and Linux tooling configured.
- **Hardware flashing (`arduino-cli`, `esptool`, COM ports):** Run natively on Windows PowerShell where USB COM ports (`COM3`, etc.) are attached, unless USBIPD is explicitly configured.
- **Never commit secrets:** Do not place real Wi-Fi SSIDs/passwords, personal emails, router passwords, or private Tailscale IPs in any tracked file. Use generic placeholders (`YourWiFi`, `YourPassword`, `192.168.0.x`, `http://blinds.local`).
- **Protect backups:** Never overwrite or delete `backups/s2mini_flash_4MB_original.bin` or `backups/v2_card_ui/`.

---

## Repository Structure

```text
blinds-closer/
├── assets/
│   └── icon.svg                              # Project icon
├── backups/
│   ├── README.md                             # Original 4 MB flash backup metadata & restore command
│   ├── s2mini_flash_4MB_original.bin         # Full 4 MB dump of stock ESP32-S2 flash (DO NOT MODIFY)
│   └── v2_card_ui/                           # Preserved classic v2 card UI (.ino + .bin)
├── docs/
│   ├── API_AND_TAILSCALE.md                  # REST API, Serial CLI, OTA, and Tailscale subnet routing
│   ├── HARDWARE.md                           # Verified wiring, splices S1-S5, plugs J1-J6, and quirks
│   ├── wiring_schematic.svg                  # Visual schematic SVG
│   └── themes/                               # Selectable web UI theme previews/variants
├── firmware/
│   └── blinds_closer/
│       ├── blinds_closer.ino                 # Active ESP32-S2 firmware source
│       └── build/                            # Arduino CLI exported binaries (ignored/rebuilt as needed)
├── AGENTS.md                                 # This file
└── README.md                                 # Main GitHub README
```

---

## Hardware Quick Reference & Safety Invariants

- **MCU:** Wemos LOLIN S2 Mini (`ESP32-S2FNR2`, 4 MB flash, 2 MB PSRAM, **2.4 GHz Wi-Fi only — no Bluetooth/BLE**).
- **Driver:** HW-134 (`A4988`) with top-side `RST ↔ SLP` solder bridge.
- **Motor:** NEMA 17 bipolar stepper (JST-PH pins `1/3/4/6` → blue-taped 4-pin joint: `Blk#1(yellow-tag)↔Blue/2B`, `Blk#2↔Green/2A`, `Blk#3↔Yellow/1A`, `Blk#4↔Orange/1B`).
- **RF Input:** 433/315 MHz relay receiver (`BOX`) switching `3V3` onto `GPIO33` with external pull-down (`S4`).

### Verified GPIO Map

| GPIO | MCU Header | Signal | Wire Color | Notes |
| :---: | --- | --- | --- | --- |
| `3` | `R7` | `DRV MS3` | White | `OUTPUT`; must use `pinMode(OUTPUT)` + `digitalWrite` |
| `5` | `R6` | `DRV MS2` | Light Grey | `OUTPUT` |
| `7` | `R5` | `DRV MS1` | Purple | `OUTPUT` |
| `15` | `L-Inner #1` | Onboard Blue LED | *(PCB)* | Active-HIGH |
| `16` | `L3` | `DRV EN` | White | Active-LOW (`LOW` = enabled) |
| `18` | `L4` | `DRV RST` | Purple | **DO NOT CONFIGURE AS OUTPUT** — bridged to `SLP`/`GPIO35` on DRV |
| `33` | `L5` | RF Relay Input | Blue | `INPUT` (external pull-down `S4` to `S1`), active-HIGH 3.3 V |
| `35` | `L6` | `DRV SLP` (+`RST`) | Green | Active-HIGH wake; wait ≥5 ms before enabling outputs/stepping |
| `37` | `L7` | `DRV STEP` | Yellow | Rising-edge step pulse |
| `39` | `L8` | `DRV DIR` | Orange | Direction pin |

### Firmware Invariants to Preserve

1. **Leave `GPIO18` unconfigured (high-Z input):** Driving `GPIO18` risks shorting against `GPIO35` through the top-side `RST ↔ SLP` solder bridge on the A4988 board.
2. **Keep `pos16` internal units (`1/16` full step):** Position is stored in `pos16` inside NVS namespace `"blinds"` so changing microstep mode never corrupts saved calibration.
3. **Preserve 500 ms mid-move NVS checkpointing:** Keeps power-outage recovery accurate without excessive flash wear.
4. **Keep default `1/1` full-step @ `2000 µs/step`:** Provides maximum torque matching the original motor behavior (`CFG_VERSION = 2`).
5. **Keep `WIFI_POWER_15dBm` TX cap & `WIFI_AP_STA` fallback:** Prevents brownouts on the taped 5 V buck (`HID`) and guarantees offline/fallback recovery while retrying LAN Wi-Fi every 20 s.
6. **Keep RF remote responsive at all times:** `updateRelayInput()` must continue running during Wi-Fi connection and during motion (mid-move press = immediate `stopMove()`).

---

## ESP32-S2 Build, Flash & OTA Commands

### Exact FQBN

```text
esp32:esp32:esp32s2:CDCOnBoot=cdc,UploadMode=cdc,PSRAM=enabled,FlashSize=4M,PartitionScheme=default,CPUFreq=240,FlashFreq=80,FlashMode=qio
```

### 1. Compile Firmware (Arduino CLI)

```powershell
arduino-cli compile `
  --fqbn "esp32:esp32:esp32s2:CDCOnBoot=cdc,UploadMode=cdc,PSRAM=enabled,FlashSize=4M,PartitionScheme=default,CPUFreq=240,FlashFreq=80,FlashMode=qio" `
  --export-binaries `
  firmware/blinds_closer
```

Output binaries:
- App image (for **Web OTA**): `firmware/blinds_closer/build/esp32.esp32.esp32s2/blinds_closer.ino.bin`
- Full merged flash image (for **USB `esptool`**): `firmware/blinds_closer/build/esp32.esp32.esp32s2/blinds_closer.ino.merged.bin`

### 2. Flash via Web OTA (Preferred When Online)

```bash
# Using mDNS on LAN
curl -F "firmware=@firmware/blinds_closer/build/esp32.esp32.esp32s2/blinds_closer.ino.bin" \
  http://blinds.local/update

# Or via static LAN IP (also works over Tailscale subnet route 192.168.0.0/24)
curl -F "firmware=@firmware/blinds_closer/build/esp32.esp32.esp32s2/blinds_closer.ino.bin" \
  http://192.168.0.x/update
```

### 3. Flash via USB (Initial Flash or Recovery)

Enter ESP32-S2 ROM download mode: **hold `0` (BOOT)**, **tap `RST`**, **release `0`**.

```powershell
# Arduino CLI upload (adjust COM port as needed)
arduino-cli upload `
  -p COM3 `
  --fqbn "esp32:esp32:esp32s2:CDCOnBoot=cdc,UploadMode=cdc,PSRAM=enabled,FlashSize=4M,PartitionScheme=default,CPUFreq=240,FlashFreq=80,FlashMode=qio" `
  --input-dir firmware/blinds_closer/build/esp32.esp32.esp32s2
```

Or restore the stock 4 MB backup with `esptool`:

```powershell
esptool --chip esp32s2 --port COM3 --baud 921600 --before no-reset write-flash 0x0 `
  backups/s2mini_flash_4MB_original.bin
```

### 4. Quick Verification After Flash

```bash
curl -s http://blinds.local/api/status
```
