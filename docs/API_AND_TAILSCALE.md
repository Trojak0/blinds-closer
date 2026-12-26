# REST API, USB Serial CLI, OTA & Tailscale Guide

This guide covers every programmatic interface on the `blinds-closer` ESP32-S2 controller and how to reach it securely from outside your home LAN using Tailscale subnet routing.

---

## Base URLs

| Mode | URL | Notes |
| --- | --- | --- |
| **LAN (mDNS)** | `http://blinds.local` | Works automatically on macOS, Linux (Avahi), iOS, and modern Windows 10/11 |
| **LAN (Direct IP)** | `http://192.168.0.x` | Replace with your router's DHCP lease / static reservation for the ESP32-S2 |
| **AP Setup Fallback** | `http://192.168.4.1` | Active when connected to the `Blinds-Setup` open AP |

All `/api/*` endpoints return JSON with `Access-Control-Allow-Origin: *`.

---

## REST API Reference

### Endpoints Summary

| Method | Endpoint | Parameters (Query or `application/x-www-form-urlencoded`) | Description |
| :---: | --- | --- | --- |
| `GET` | `/` | — | Serves the Web Dashboard HTML |
| `GET` | `/api/status` | — | Returns current state, position, config, and Wi-Fi telemetry |
| `POST` | `/api/open` | — | Moves blinds to `100%` (`maxPos16`) |
| `POST` | `/api/close` | — | Moves blinds to `0%` (`pos16 = 0`) |
| `POST` | `/api/toggle` | — | Stops if moving; otherwise closes if `≥50%` or opens if `<50%` |
| `POST` | `/api/stop` | — | Immediately stops motion, holds for 250 ms settle, saves NVS, and sleeps driver |
| `POST` | `/api/goto` | `percent` (`0`–`100`) | Moves to the requested open percentage (snapped to nearest microstep) |
| `POST` | `/api/nudge` | `steps` (`-2000`..`2000`) | Moves relative by `steps` full steps (allows nudging past `0`/`max` for calibration) |
| `POST` | `/api/calibrate` | `set` (`closed` \| `open`) | Marks current physical position as `0%` or `100%` without moving; clears `interrupted` |
| `POST` | `/api/config` | `fullSteps` (`10`–`20000`), `microstep` (`1\|2\|4\|8\|16`), `delayUs` (`150`–`5000`), `invertDir` (`0\|1\|true\|false`) | Updates one or more motor settings and persists them to NVS |
| `POST` | `/api/wifi` | `ssid` (required), `pass` (optional) | Saves 2.4 GHz Wi-Fi credentials to NVS and reboots |
| `GET` | `/update` | — | Browser OTA firmware upload page |
| `POST` | `/update` | Multipart form field `firmware` (`.bin`) | Streams a new ESP32-S2 application binary to the inactive OTA partition and reboots |

### `/api/status` Response Schema

```json
{
  "state": "closed",
  "percent": 0,
  "pos16": 0,
  "maxPos16": 13600,
  "fullSteps": 850,
  "microstep": 1,
  "stepDelayUs": 2000,
  "invertDir": false,
  "moving": false,
  "interrupted": false,
  "apMode": false,
  "ip": "192.168.0.x",
  "rssi": -58,
  "uptimeSec": 14230
}
```

| Field | Type | Meaning |
| --- | --- | --- |
| `state` | string | One of `"closed"`, `"open"`, `"partial"`, `"opening"`, `"closing"` |
| `percent` | int | Rounded open percentage (`0`–`100`) |
| `pos16` | int | Current position in internal `1/16`-full-step ticks (invariant across microstep changes) |
| `maxPos16` | int | `fullSteps * 16` |
| `fullSteps` | int | Configured total full steps from Closed to Open (default `850`) |
| `microstep` | int | Active A4988 microstep divisor (`1`, `2`, `4`, `8`, or `16`; default `1`) |
| `stepDelayUs` | int | Delay between step pulses in microseconds (default `2000` = 500 Hz) |
| `invertDir` | bool | Whether physical direction polarity is inverted |
| `moving` | bool | `true` while actively stepping or during the 250 ms post-move hold settle |
| `interrupted` | bool | `true` if power was lost during the previous move (recovered from 500 ms NVS checkpoint) |
| `apMode` | bool | `true` when `Blinds-Setup` fallback AP is active |
| `ip` | string | Current STA IP (or `192.168.4.1` in AP mode) |
| `rssi` | int | Wi-Fi RSSI in dBm (`0` in AP mode) |
| `uptimeSec` | int | Seconds since last boot |

### `curl` Examples

```bash
# Check status
curl -s http://blinds.local/api/status

# Open, close, toggle, or stop
curl -X POST http://blinds.local/api/open
curl -X POST http://blinds.local/api/close
curl -X POST http://blinds.local/api/toggle
curl -X POST http://blinds.local/api/stop

# Move to 40% open
curl -X POST "http://blinds.local/api/goto?percent=40"

# Nudge +25 full steps (for calibration)
curl -X POST "http://blinds.local/api/nudge?steps=25"

# Mark current position as closed (0%)
curl -X POST "http://blinds.local/api/calibrate?set=closed"

# Update motor settings (partial updates supported)
curl -X POST http://blinds.local/api/config \
  -d "fullSteps=850&microstep=1&delayUs=2000&invertDir=0"

# Save 2.4 GHz Wi-Fi credentials & reboot
curl -X POST http://blinds.local/api/wifi \
  -d "ssid=YourWiFi&pass=YourPassword"
```

---

## USB Serial CLI (`115200` baud)

Connect the LOLIN S2 Mini via USB-C and open its USB CDC serial port at **`115200` baud** (newline-terminated commands):

| Command | Action |
| --- | --- |
| `status` | Prints state, percent, `pos16/maxPos16`, microstep, `delayUs`, invert flag, interrupted flag, SSID, and IP |
| `open` | Moves blinds to `100%` |
| `close` | Moves blinds to `0%` |
| `toggle` | Toggles open/close (or stops if moving) |
| `stop` | Immediately stops motion |
| `microstep <1\|2\|4\|8\|16>` | Sets A4988 microstepping mode and saves to NVS |
| `steps <N>` | Sets `fullSteps` (`10`–`20000`) and saves to NVS |
| `wifi <SSID> <PASS>` | Saves 2.4 GHz Wi-Fi credentials to NVS and reboots |

> **Note:** The `wifi` CLI command splits on the first space after `wifi `, so SSIDs containing spaces should be provisioned via the Web UI or `POST /api/wifi` instead.

---

## Web OTA Firmware Updates

The ESP32-S2 uses the default dual-OTA partition layout (`app0` @ `0x10000` and `app1` @ `0x150000`, `1.25 MB` each), preserving your NVS calibration and Wi-Fi credentials (`nvs` @ `0x9000`) across updates.

1. Build the firmware with Arduino CLI (produces `blinds_closer.ino.bin`):
   ```powershell
   arduino-cli compile `
     --fqbn "esp32:esp32:esp32s2:CDCOnBoot=cdc,UploadMode=cdc,PSRAM=enabled,FlashSize=4M,PartitionScheme=default,CPUFreq=240,FlashFreq=80,FlashMode=qio" `
     --export-binaries `
     firmware/blinds_closer
   ```
2. Flash over Wi-Fi via browser (`http://blinds.local/update`) or `curl`:
   ```bash
   curl -F "firmware=@firmware/blinds_closer/build/esp32.esp32.esp32s2/blinds_closer.ino.bin" \
     http://blinds.local/update
   ```
3. The controller automatically stops any active move before writing, responds with `Update OK! Rebooting...`, and boots into the new firmware while keeping all NVS settings intact.

---

## Remote Access via Tailscale Subnet Routing

Because the ESP32-S2 cannot run a Tailscale client natively, the cleanest zero-port-forward way to control the blinds remotely from a phone or laptop is a **Tailscale Subnet Router** on your home LAN advertising **`192.168.0.0/24`**.

```mermaid
flowchart LR
  PHONE["Phone / Laptop on Cellular<br/>(Tailscale Client)"] -- "WireGuard Tunnel" --> ROUTER["Home Subnet Router<br/>(Windows 11 VM or HexOS)<br/>Advertises 192.168.0.0/24"]
  ROUTER -- "Local 2.4 GHz LAN" --> ESP["Blinds Closer ESP32-S2<br/>192.168.0.x"]
```

### Step 1: Assign a Static DHCP Lease to the ESP32-S2
In your home router's DHCP settings, reserve a fixed LAN IP (for example, `192.168.0.x`) for the LOLIN S2 Mini so its address never changes.

> **Important:** mDNS (`blinds.local`) does not traverse Tailscale Layer-3 subnet routes. Always bookmark the ESP32-S2's static LAN IP (`http://192.168.0.x`) when accessing over Tailscale.

### Step 2: Advertise `192.168.0.0/24` on Your Subnet Router

#### Option A: Windows 11 VM (or Always-On Windows Host)

Run in an elevated PowerShell prompt:

```powershell
tailscale up --advertise-routes=192.168.0.0/24
```

*(If already authenticated, `tailscale set --advertise-routes=192.168.0.0/24` updates routes without re-authenticating.)*

#### Option B: HexOS / TrueNAS / Linux Host

1. Enable IPv4 forwarding on the host (if not already enabled by the HexOS/TrueNAS Tailscale app):
   ```bash
   echo 'net.ipv4.ip_forward = 1' | sudo tee -a /etc/sysctl.d/99-tailscale.conf
   sudo sysctl -p /etc/sysctl.d/99-tailscale.conf
   ```
2. Advertise the home LAN subnet:
   ```bash
   sudo tailscale up --advertise-routes=192.168.0.0/24
   ```
   *(In the HexOS / TrueNAS Tailscale app UI, you can alternatively add `192.168.0.0/24` directly in the **Advertise Routes** field.)*

### Step 3: Approve the Route in the Tailscale Admin Console

1. Open the [Tailscale Admin Console](https://login.tailscale.com/admin/machines).
2. Locate your Windows 11 VM or HexOS host → click **Edit route settings**.
3. Toggle **`192.168.0.0/24`** ON and save.
4. On any Tailscale client (iOS, Android, macOS, Windows, Linux), verify **Use Tailscale subnets** is enabled (default on mobile; on Linux CLI pass `--accept-routes`).

### Step 4: Test Remote Control

From a device on cellular data with Tailscale connected:

- Open **`http://192.168.0.x`** in your browser for the full Web UI.
- Or trigger via iOS Shortcuts / Android HTTP Shortcuts / `curl`:
  ```bash
  curl -X POST http://192.168.0.x/api/toggle
  ```
