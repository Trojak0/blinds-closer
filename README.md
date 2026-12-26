<p align="left">
  <img src="assets/icon.svg" width="64" height="64" alt="Blinds Closer icon">
</p>

# Blinds Closer

Smart motorized window blinds controller built on a **Wemos LOLIN S2 Mini (ESP32-S2)**, an **HW-134 (A4988)** stepper driver, a **NEMA 17** bipolar stepper motor, and an offline **433/315 MHz RF remote**.

Upgrades a standalone RF-only stepper blinds opener with power-outage position memory, a local Web UI, a JSON REST API, Web OTA firmware updates, a USB Serial CLI, and remote access over Tailscale — while keeping the original physical RF remote working 100% offline.

---

## Features

- **Power-Outage Position Persistence (NVS):** Tracks position internally in `1/16`-full-step ticks (`pos16`) stored in ESP32 NVS (`Preferences`, namespace `blinds`), with **500 ms mid-move checkpointing** and a dirty `moving` flag. If power drops mid-stroke, the controller boots with the last saved position and displays an interruption notice so you can nudge/re-zero if needed.
- **Web Dashboard & Selectable Themes:** Lightweight single-file web UI served directly from ESP32-S2 flash (`http://blinds.local`). The active **`Theme A — OBSBOT Terminal`** (`BLINDS terminal`) features a **vertical-slat** monochrome visualizer, collapsible **`[z] calibration`** submenu (with inline help explaining nudge, origin calibration, microstepping, step count, step delay, and direction inversion), collapsible **`[w] wifi & firmware`** submenu, touchscreen-friendly controls for iPhone/mobile, and pure `-` ASCII formatting. Additional theme previews live in [`docs/themes/`](docs/themes/) (and the classic dark card UI is archived in [`backups/v2_card_ui/`](backups/v2_card_ui/)).
- **Offline Debounced RF Remote:** 50 ms debounced rising-edge detection on `GPIO33` works with zero Wi-Fi (even during boot Wi-Fi association). Pressing the remote while idle toggles open/close; pressing it **mid-move immediately stops** the blinds.
- **Fixed Microstepping & High-Torque Defaults:** Fixes the original firmware's `pinMode(3/5/7, HIGH)` bug so A4988 microstepping (`1/1`, `1/2`, `1/4`, `1/8`, `1/16`) works reliably, while preserving **1/1 full-step @ 2000 µs/step (500 Hz)** as the default for maximum torque on heavy blinds.
- **Resilient 2.4 GHz Wi-Fi (`AP_STA` + 15 dBm TX Cap):** Connects to 2.4 GHz Wi-Fi with mDNS (`http://blinds.local`). If the router is unreachable, falls back to `Blinds-Setup` (`http://192.168.4.1`) in `WIFI_AP_STA` mode while retrying home Wi-Fi every 20 s in the background and shutting down the AP automatically once reconnected. TX power is capped at **15 dBm** to prevent brownouts on the 5 V buck converter.
- **JSON REST API & Home Automation Ready:** Open, close, toggle, stop, move to percentage, nudge by full steps, calibrate endpoints, and configure motor/Wi-Fi settings over HTTP with CORS enabled.
- **Web OTA (`/update`) & USB Serial CLI:** Flash new `.bin` builds from a browser or `curl` without touching the hardware, or debug/provision over native ESP32-S2 USB CDC at `115200` baud.
- **Zero-Exposure Remote Control via Tailscale:** Reach `http://192.168.0.x` from anywhere using a Tailscale subnet router (`192.168.0.0/24`) on a Windows 11 VM or HexOS host — no port forwarding or cloud accounts required.
- **Verified Backups:** Includes a full 4 MB stock flash dump ([`backups/s2mini_flash_4MB_original.bin`](backups/README.md)) and the archived v2 card UI firmware ([`backups/v2_card_ui/`](backups/v2_card_ui/)).

---

## Terminal UI Themes

Standalone interactive previews for all three terminal-inspired web UIs are available in [`docs/themes/`](docs/themes/) (the archived classic card UI is preserved in [`backups/v2_card_ui/`](backups/v2_card_ui/)).

### Theme A — OBSBOT Terminal *(Active Default)*

The active **`BLINDS terminal`** UI embedded in [`firmware/blinds_closer/blinds_closer.ino`](firmware/blinds_closer/blinds_closer.ino) uses a monochrome **vertical-slat** visualizer, pure `-` ASCII formatting, and touchscreen-friendly controls tuned for iPhone/mobile alongside desktop keyboard shortcuts. Advanced tools stay neatly tucked into two collapsible submenus:

- **`[z] calibration`:** Nudge (`-50`, `-10`, `+10`, `+50` full steps), origin calibration (`set-closed` / `set-open`), microstepping (`1/1`–`1/16`), step count, step delay, and direction inversion — with inline help explaining every setting.
- **`[w] wifi & firmware`:** 2.4 GHz Wi-Fi credential provisioning and direct access to Web OTA (`/update`).

[![Theme A — OBSBOT Terminal](docs/themes/theme_a_obsbot.png)](docs/themes/theme_a_obsbot.html)

### Alternate Themes

| Theme B — Telemetry TUI | Theme C — Amber VT100 |
| :---: | :---: |
| [![Theme B — Telemetry TUI](docs/themes/theme_b_tui.png)](docs/themes/theme_b_tui.html) | [![Theme C — Amber VT100](docs/themes/theme_c_amber.png)](docs/themes/theme_c_amber.html) |
| Split telemetry dashboard, live event log, and tabbed motor/Wi-Fi/OTA panels ([`theme_b_tui.html`](docs/themes/theme_b_tui.html)) | Amber phosphor VT100 terminal with CRT scanlines, interactive prompt, and config drawers ([`theme_c_amber.html`](docs/themes/theme_c_amber.html)) |

---

## System Architecture

### Power & Control Flow

```mermaid
flowchart LR
  USBC["USB-C PD Board (USBC)<br/>~12V Inferred"] --> S2["Splice S2 (+VMOT Bus)"]
  S2 --> DRV_PWR["HW-134 / A4988<br/>VMOT & GND(mot)"]
  S2 --> BOX_PWR["RF Relay Receiver (BOX)<br/>433/315 MHz"]
  S2 -. "Inferred Tap" .-> HID["Taped DC-DC Buck (HID)<br/>~12V to 5V Inferred"]

  HID -- "+5V (Teal)" --> MCU["Wemos LOLIN S2 Mini<br/>ESP32-S2FNR2 (2.4 GHz Wi-Fi)"]
  MCU -- "+5V VBUS (Red)" --> DRV_LOG["A4988 Logic VDD/GND"]
  MCU -- "3V3 (Teal)" --> BOX_COM["RF Relay COM"]
  BOX_COM -- "Active-HIGH + S4 Pull-Down" --> MCU_IN["MCU GPIO33 (RF Trigger)"]

  MCU -- "EN(16), SLP/RST(35), STEP(37), DIR(39)<br/>MS1(7), MS2(5), MS3(3)" --> DRV_PWR
  DRV_PWR -- "2B/2A/1A/1B" --> MOTOR["NEMA 17 Bipolar Stepper<br/>6-pin JST-PH (1/3/4/6)"]

  CLIENT["Browser / REST Client / Tailscale"] -- "HTTP / mDNS / OTA" --> MCU
  REMOTE["1-Button RF Remote"] -. "433/315 MHz" .-> BOX_PWR
```

### Wiring Schematic

![Wiring Schematic](docs/wiring_schematic.svg)

For complete pin-by-pin wiring tables, splice (`S1`–`S5`) and connector (`J1`–`J6`) maps, verification status (`[SEEN]` vs `[INFERRED]`), and hardware quirks, see **[`docs/HARDWARE.md`](docs/HARDWARE.md)**.

---

## Quick Start

### 1. First-Time Wi-Fi Setup

If no Wi-Fi credentials are stored in NVS (or the configured router is unavailable):

1. Power on the controller. It creates an open AP named **`Blinds-Setup`**.
2. Connect your phone or laptop to **`Blinds-Setup`** and open **`http://192.168.4.1`**.
3. Open the collapsible **`[w] wifi & firmware`** submenu, enter your **2.4 GHz** Wi-Fi SSID and password (ESP32-S2 does not support 5 GHz Wi-Fi or Bluetooth), and save & reboot.
4. Once connected to your LAN, open **`http://blinds.local`** (or the device's LAN IP, e.g. `http://192.168.0.x`).

Alternatively, provision Wi-Fi over USB Serial (`115200` baud):

```text
wifi YourWiFi YourPassword
```

### 2. Calibrate Open & Closed Endpoints

1. Expand the collapsible **`[z] calibration`** submenu (which includes inline help for each control) and use the **Nudge** controls (`-50`, `-10`, `+10`, `+50` full steps) to move the blinds to the fully closed position.
2. Mark the closed origin (`set-closed` / `POST /api/calibrate?set=closed`).
3. Click **Open** (or adjust **Full Steps**, default `850`) and nudge until the blinds reach the exact fully open stop.
4. Mark the open origin (`set-open` / `POST /api/calibrate?set=open`) and save **Full Steps** if changed.

---

## Building & Flashing

### Prerequisites

- [Arduino CLI](https://arduino.github.io/arduino-cli/) with the `esp32:esp32` board package installed
- `esptool` (for raw flash backup/restore)

### Board FQBN

```text
esp32:esp32:esp32s2:CDCOnBoot=cdc,UploadMode=cdc,PSRAM=enabled,FlashSize=4M,PartitionScheme=default,CPUFreq=240,FlashFreq=80,FlashMode=qio
```

### Compile with Arduino CLI

```powershell
arduino-cli compile `
  --fqbn "esp32:esp32:esp32s2:CDCOnBoot=cdc,UploadMode=cdc,PSRAM=enabled,FlashSize=4M,PartitionScheme=default,CPUFreq=240,FlashFreq=80,FlashMode=qio" `
  --export-binaries `
  firmware/blinds_closer
```

The compiled application binary is written to:
`firmware/blinds_closer/build/esp32.esp32.esp32s2/blinds_closer.ino.bin`

### Flash Over Web OTA (Recommended Once Installed)

Upload `blinds_closer.ino.bin` in a browser at **`http://blinds.local/update`**, or from the command line:

```bash
curl -F "firmware=@firmware/blinds_closer/build/esp32.esp32.esp32s2/blinds_closer.ino.bin" \
  http://blinds.local/update
```

> Use the application `.bin` (`blinds_closer.ino.bin`, ~1.05 MB) for Web OTA — **never** upload the 4 MB `*.merged.bin` to `/update`.

### Flash Over USB (Initial Install or Recovery)

Put the LOLIN S2 Mini into ROM download mode: **hold `0` (BOOT)**, **tap `RST`**, then **release `0`**.

```powershell
# Upload via Arduino CLI (replace COM3 with your port)
arduino-cli upload `
  -p COM3 `
  --fqbn "esp32:esp32:esp32s2:CDCOnBoot=cdc,UploadMode=cdc,PSRAM=enabled,FlashSize=4M,PartitionScheme=default,CPUFreq=240,FlashFreq=80,FlashMode=qio" `
  --input-dir firmware/blinds_closer/build/esp32.esp32.esp32s2
```

Or flash the merged 4 MB image directly with `esptool`:

```powershell
esptool --chip esp32s2 --port COM3 --baud 921600 --before no-reset write-flash 0x0 `
  firmware/blinds_closer/build/esp32.esp32.esp32s2/blinds_closer.ino.merged.bin
```

### Restore Stock Original Firmware

To revert the board back to the exact factory/original 4 MB flash contents (see [`backups/README.md`](backups/README.md)):

```powershell
esptool --chip esp32s2 --port COM3 --baud 921600 --before no-reset write-flash 0x0 `
  backups/s2mini_flash_4MB_original.bin
```

---

## Repository Structure

```text
blinds-closer/
├── assets/
│   └── icon.svg                              # Project icon
├── backups/
│   ├── README.md                             # Original 4 MB flash dump metadata & restore instructions
│   ├── s2mini_flash_4MB_original.bin         # Full 4 MB backup of the original ESP32-S2 flash
│   └── v2_card_ui/                           # Archived classic card-style v2 UI (.ino + .bin)
├── docs/
│   ├── API_AND_TAILSCALE.md                  # REST API reference, Serial CLI, OTA, & Tailscale subnet routing
│   ├── HARDWARE.md                           # Verified pinout, splices S1-S5, plugs J1-J6, & hardware quirks
│   ├── wiring_schematic.svg                  # Full visual wiring diagram
│   └── themes/                               # Selectable web UI theme options & previews
├── firmware/
│   └── blinds_closer/
│       └── blinds_closer.ino                 # Main ESP32-S2 Arduino firmware
├── AGENTS.md                                 # Developer & AI agent workspace instructions
└── README.md                                 # Project overview (this file)
```

---

## Documentation

| Document | Contents |
| --- | --- |
| [`docs/HARDWARE.md`](docs/HARDWARE.md) | Complete BOM, verified MCU/A4988/motor pinouts, splice (`S1`–`S5`) & plug (`J1`–`J6`) inventory (`[SEEN]` vs `[INFERRED]`), and known hardware/firmware quirks |
| [`docs/API_AND_TAILSCALE.md`](docs/API_AND_TAILSCALE.md) | Full REST API specification, `curl` examples, USB Serial CLI commands, Web OTA workflow, and Tailscale subnet routing (`192.168.0.0/24`) |
| [`backups/README.md`](backups/README.md) | Stock 4 MB flash dump details, checksum, and `esptool` recovery command |
| [`AGENTS.md`](AGENTS.md) | Local tooling rules (WSL for `gh`/`git`), build/OTA commands, and hardware safety invariants |
