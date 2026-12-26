# Hardware Reference & Wiring Specification

This document records the verified physical wiring of the `blinds-closer` assembly, distinguishing directly inspected connections (**`[SEEN]`**) from connections hidden inside heat-shrink or electrical tape (**`[INFERRED]`**).

![Wiring Schematic](wiring_schematic.svg)

---

## Bill of Materials (BOM)

| Ref | Component | Specifications & Notes | Verification |
| --- | --- | --- | --- |
| **MCU** | Wemos LOLIN S2 Mini | `ESP32-S2FNR2`, 240 MHz single-core, 4 MB Flash, 2 MB PSRAM, native USB CDC, **2.4 GHz Wi-Fi only (no Bluetooth/BLE)** | `[SEEN]` |
| **DRV** | HW-134 (`A4988`) Stepper Driver | Carrier board with current-limit pot `VR1` and a **top-side solder bridge across `RST ↔ SLP`** | `[SEEN]` |
| **MOTOR** | NEMA 17 Bipolar Stepper | 6-pin JST-PH connector using pins `1 / 3 / 4 / 6` joined via a blue-taped 4-pin splice to the A4988 harness | `[SEEN]` |
| **BOX** | 433/315 MHz RF Relay Receiver + 1-Button Remote | 1-channel relay module powered from the `VMOT` rail; relay switches MCU `3V3` onto `GPIO33` | `[SEEN]` |
| **USBC** | USB-C PD Trigger / Power Board | Supplies main motor/receiver rail (`~12 V` nominal) via `USBC-white` (+) and `USBC-black` (GND) | `[INFERRED]` voltage (`~12 V`) / `[SEEN]` leads |
| **HID** | Taped DC-DC Buck Converter | Steps `~12 V` motor rail down to `+5 V` (`HID-top-L` teal `+5 V`, `HID-top-R` dark blue `GND`) to power MCU `VBUS` | `[INFERRED]` internals / `[SEEN]` output leads |

---

## MCU Pinout — Wemos LOLIN S2 Mini

### Left Outer Header (USB-C top → PCB antenna bottom)

| Header Pin | Signal / GPIO | Wire Color | Destination / Path | Firmware Constant | Status |
| --- | --- | --- | --- | --- | --- |
| `L1` | `VBUS` (+5 V) | Teal + Red | `+5 V` input from `HID-top-L` (Teal) + `+5 V` feed out (Red) to `DRV VDD` | *(Power)* | `[SEEN]` |
| `L2` | `GND` | Black + Dark Blue | Solder-blobbed to `L-Inner #2 (GND)`; Black via `J2` → `S1` → `DRV GND(log)`; Dark Blue from `HID-top-R` routed under PCB | *(Ground)* | `[SEEN]` |
| `L3` | `GPIO16` | White | `DRV EN` (active-LOW output enable) | `PIN_ENABLE = 16` | `[SEEN]` |
| `L4` | `GPIO18` | Purple | `DRV RST` — **unused in firmware (left high-Z input)** because `DRV RST` is solder-bridged to `DRV SLP` (`GPIO35`) | *(Unconfigured)* | `[SEEN]` |
| `L5` | `GPIO33` | Blue | Via `J3` → `S5` → `BOX-blue` (RF relay output, active-HIGH 3.3 V) + `S4` pull-down resistor to `S1` | `PIN_RELAY = 33` | `[SEEN]` |
| `L6` | `GPIO35` | Green | `DRV SLP` (drives both `SLP` and top-side bridged `RST`) | `PIN_SLEEP = 35` | `[SEEN]` |
| `L7` | `GPIO37` | Yellow | `DRV STEP` (rising-edge step pulse) | `PIN_STEP = 37` | `[SEEN]` |
| `L8` | `GPIO39` | Orange | `DRV DIR` (direction select) | `PIN_DIR = 39` | `[SEEN]` |

### Right Outer Header

| Header Pin | Signal / GPIO | Wire Color | Destination / Path | Firmware Constant | Status |
| --- | --- | --- | --- | --- | --- |
| `R1` | `3V3` | Teal | `BOX-green` — supplies 3.3 V to RF relay `COM` contact | *(3.3 V Ref)* | `[SEEN]` |
| `R5` | `GPIO7` | Purple | `DRV MS1` | `PIN_MS1 = 7` | `[SEEN]` |
| `R6` | `GPIO5` | Light Grey | `DRV MS2` | `PIN_MS2 = 5` | `[SEEN]` |
| `R7` | `GPIO3` | White | `DRV MS3` | `PIN_MS3 = 3` | `[SEEN]` |

### Left Inner Header (Relevant Pins)

| Header Pin | Signal / GPIO | Function / Connection | Firmware Constant | Status |
| --- | --- | --- | --- | --- |
| `L-Inner #1` | `GPIO15` | Onboard blue status LED (active-HIGH; lit while motor is energized) | `PIN_LED = 15` | `[SEEN]` |
| `L-Inner #2` | `GND` | Solder-blobbed directly to `L2 GND` | *(Ground)* | `[SEEN]` |

---

## Stepper Driver Pinout — HW-134 (`A4988`)

### Power & Motor Row (Decoupling Cap End → `VR1` Potentiometer End)

| Pin | Rail / Coil | Wire Color | Connection | Status |
| --- | --- | --- | --- | --- |
| `VMOT` | Motor Supply (`~12 V`) | Red | `DRV VMOT` → `S2` → `J4` (`USBC-white`) & `J1` (`BOX-red`) (+ inferred tap to `HID` VIN+) | `[SEEN]` (`HID` tap `[INFERRED]`) |
| `GND(mot)` | Motor Ground | Black | `DRV GND(mot)` → `S3` → `J5` (`USBC-black`, behind `S1`) & `J6` (`BOX-black`) (+ inferred tap to `HID` VIN-) | `[SEEN]` (`HID` tap `[INFERRED]`) |
| `2B` | Coil 2B | Blue | Blue-taped 4-pin motor joint → Motor `Blk#1` (yellow tag) | `[SEEN]` |
| `2A` | Coil 2A | Green | Blue-taped 4-pin motor joint → Motor `Blk#2` | `[SEEN]` |
| `1A` | Coil 1A | Yellow | Blue-taped 4-pin motor joint → Motor `Blk#3` | `[SEEN]` |
| `1B` | Coil 1B | Orange | Blue-taped 4-pin motor joint → Motor `Blk#4` | `[SEEN]` |
| `VDD` | Logic Supply (`+5 V`) | Red | Direct to `MCU L1 VBUS` | `[SEEN]` |
| `GND(log)` | Logic Ground | Black | Direct to `S1` (shared logic ground node) | `[SEEN]` |

### Logic Control Row (Matching Opposite Side of HW-134)

| Pin | Wire Color | MCU Pin | Notes |
| --- | --- | --- | --- |
| `EN` | White | `L3 GPIO16` | Active-LOW (`LOW` = outputs enabled, `HIGH` = outputs disabled) |
| `MS1` | Purple | `R5 GPIO7` | Microstep bit 0 |
| `MS2` | Light Grey | `R6 GPIO5` | Microstep bit 1 |
| `MS3` | White | `R7 GPIO3` | Microstep bit 2 |
| `RST` | Purple | `L4 GPIO18` | **Solder-bridged to `SLP` on top of DRV**; `GPIO18` left high-Z |
| `SLP` | Green | `L6 GPIO35` | Active-HIGH wake (`HIGH` = awake, `LOW` = sleep); wait ≥1 ms (`5 ms` in firmware) before stepping |
| `STEP` | Yellow | `L7 GPIO37` | Rising edge advances motor one step/microstep |
| `DIR` | Orange | `L8 GPIO39` | Direction select (`invertDir` flips polarity in software) |

### A4988 Microstepping Truth Table

| Mode | `MS1` (`GPIO7`) | `MS2` (`GPIO5`) | `MS3` (`GPIO3`) | Steps / Rev (1.8° NEMA 17) |
| --- | :---: | :---: | :---: | :---: |
| **1/1 Full (Default)** | `LOW` | `LOW` | `LOW` | 200 |
| 1/2 Half | `HIGH` | `LOW` | `LOW` | 400 |
| 1/4 Quarter | `LOW` | `HIGH` | `LOW` | 800 |
| 1/8 Eighth | `HIGH` | `HIGH` | `LOW` | 1600 |
| 1/16 Sixteenth | `HIGH` | `HIGH` | `HIGH` | 3200 |

---

## NEMA 17 Motor Harness Mapping

The NEMA 17 uses a standard **6-pin JST-PH** connector populated on pins **`1, 3, 4, 6`** (4 black leads), joined to the color-coded A4988 motor wires at a **blue-taped 4-pin joint**:

| Motor Lead | Identification | Blue-Taped Joint → DRV Wire | A4988 Pin | Verification |
| --- | --- | --- | --- | --- |
| `Blk#1` | Yellow tag | Blue | `2B` | `[SEEN]` |
| `Blk#2` | Plain black | Green | `2A` | `[SEEN]` |
| `Blk#3` | Plain black | Yellow | `1A` | `[SEEN]` |
| `Blk#4` | Plain black | Orange | `1B` | `[SEEN]` |

---

## Splices (`S1`–`S5`) & Taped Dupont Plug Pairs (`J1`–`J6`)

### Splice Inventory (`S1`–`S5`)

| ID | Net / Function | Connected Branches | Verification & Notes |
| --- | --- | --- | --- |
| **`S1`** | Logic Ground Hub | `MCU L2 GND` (via `J2`), `DRV GND(log)` (Black), `S4` pull-down return | `[SEEN]` — common logic-side ground junction. Shared ground continuity to `S3`/`HID` ground is `[INFERRED]` via `HID` common-ground buck topology. |
| **`S2`** | Positive Motor/RF Supply (`VMOT`, `~12 V`) | `DRV VMOT` (Red), `J4` (`USBC-white`), `J1` (`BOX-red`), plus `HID` buck `VIN+` | `[SEEN]` for `DRV`, `J4`, `J1`; `HID` `VIN+` tap and `~12 V` PD negotiation `[INFERRED]` (under tape). |
| **`S3`** | Power Ground Return (`GND(mot)`) | `DRV GND(mot)` (Black), `J5` (`USBC-black`, positioned behind `S1`), `J6` (`BOX-black`), plus `HID` buck `VIN-` | `[SEEN]` for `DRV`, `J5`, `J6`; `HID` `VIN-` tap `[INFERRED]` (under tape). |
| **`S4`** | `GPIO33` External Pull-Down Resistor | Connects `S5` / `GPIO33` signal line to `S1` (logic `GND`) | `[SEEN]` inline taped resistor body & endpoints; exact resistance value (typically 10 kΩ) `[INFERRED]` (covered by tape). Keeps `GPIO33` cleanly `LOW` when the RF relay is open. |
| **`S5`** | RF Relay Signal Splice | `J3` (from `MCU L5 GPIO33` Blue), `BOX-blue` (RF relay `NO` output), and top of `S4` pull-down | `[SEEN]` — delivers active-HIGH `3.3 V` pulse from `BOX` to `GPIO33`. |

### Taped Dupont Plug Pairs (`J1`–`J6`)

| ID | Signal / Rail | Harness Side A | Harness Side B | Verification |
| --- | --- | --- | --- | --- |
| **`J1`** | `+VMOT` to RF Receiver | `S2` (`VMOT` bus) | `BOX-red` (`VCC`) | `[SEEN]` |
| **`J2`** | MCU Logic Ground | `MCU L2 GND` (Black) | `S1` (Logic GND hub) | `[SEEN]` |
| **`J3`** | RF Trigger Signal | `MCU L5 GPIO33` (Blue) | `S5` (`BOX-blue` + `S4` pull-down) | `[SEEN]` |
| **`J4`** | Main Power Supply `+` | `USBC-white` (`~12 V` inferred) | `S2` (`VMOT` bus) | `[SEEN]` plug / `[INFERRED]` voltage |
| **`J5`** | Main Power Ground `-` | `USBC-black` (`GND`) | `S3` (`GND(mot)`, located behind `S1`) | `[SEEN]` |
| **`J6`** | RF Receiver Ground | `S3` (`GND(mot)`) | `BOX-black` (`GND`) | `[SEEN]` |

---

## Known Hardware & Firmware Quirks

### 1. Original Firmware's `pinMode(3/5/7, HIGH)` Bug & Why Full-Step Is Default
The original factory sketch attempted to configure microstepping on `GPIO7`, `GPIO5`, and `GPIO3` by calling `pinMode(pin, HIGH)` instead of `pinMode(pin, OUTPUT)` followed by `digitalWrite(pin, HIGH)`. On Arduino-ESP32, `HIGH` (`1`) equals `INPUT` (`0x01`), so `MS1`/`MS2`/`MS3` remained inputs pulled `LOW` by the A4988's internal 100 kΩ pull-downs — meaning the original blinds silently ran in **1/1 full-step mode** at **2000 µs/step** (`1 ms HIGH + 1 ms LOW = 500 Hz`).

- **v2.x Fix:** Properly configures `PIN_MS1`, `PIN_MS2`, `PIN_MS3` as `OUTPUT` and drives the exact A4988 truth table.
- **Why 1/1 Full-Step Remains Default:** Full-step delivers maximum holding/running torque for heavy window blinds. v2.x includes an automatic NVS migration (`CFG_VERSION = 2`) that defaults to `microstep = 1` and `stepDelayUs = 2000`, while letting users switch to `1/2`, `1/4`, `1/8`, or `1/16` in the Web UI if they want quieter motion and their blinds have sufficient torque margin.

### 2. `GPIO18` ↔ `GPIO35` Top-Side Solder Bridge (`RST ↔ SLP`)
The HW-134 carrier has a top-side solder blob bridging `RST` and `SLP`, while the wiring harness still connects `MCU L4 (GPIO18)` to `DRV RST` and `MCU L6 (GPIO35)` to `DRV SLP`.
- **Rule:** Firmware **must** leave `GPIO18` unconfigured (high-impedance input) and drive wake/sleep solely through `GPIO35` (`PIN_SLEEP`). Driving `GPIO18` as an output with a different logic level than `GPIO35` creates a direct GPIO-to-GPIO short.

### 3. `DRV VDD` at `+5 V` vs. `3.3 V` ESP32-S2 Logic
`DRV VDD` is currently wired to `MCU VBUS` (`+5 V` from `HID`). The A4988 datasheet specifies logic HIGH threshold `V_IH ≥ 0.7 × VDD` (`3.5 V` at `5.0 V` VDD), whereas ESP32-S2 GPIOs output `3.3 V`.
- **Observed Behavior:** Works reliably on this specific board (A4988 typical trigger threshold sits below the worst-case `0.7 × VDD` spec, and loaded `VBUS` is slightly under `5.0 V`).
- **Recommended Upgrade:** If missed steps or erratic direction changes ever appear under warm conditions, move the red `DRV VDD` wire from `MCU L1 VBUS` (`5 V`) to `MCU R1 3V3` (`3.3 V`). The A4988 logic rail is rated for `3.0 V – 5.5 V`, making `3.3 V` 100% in-spec for ESP32-S2 I/O.

### 4. Loose `DIR` and `1B` Orange Dupont Plugs
On the physical build, the orange Dupont plugs on **`DIR`** (`MCU L8` / `DRV DIR`) and **`1B`** (motor coil 1B) fit loosely and can walk loose from stepper vibration.
- **Symptom:** Motor only turns in one direction (loose `DIR`) or chatters/stalls in place without advancing (loose `1B` open coil).
- **Mitigation:** Re-seat and tape/strain-relieve both orange plugs before diagnosing firmware.

### 5. Recommended `47–100 µF` `VMOT` Bulk Electrolytic Capacitor
The HW-134 carrier lacks a large bulk decoupling capacitor across `VMOT` and `GND(mot)`. Hot-plugging the USB-C supply or abruptly stopping the NEMA 17 can induce inductive voltage spikes that damage the A4988.
- **Recommendation:** Add a **47–100 µF, ≥25 V (ideally 35 V) electrolytic capacitor** directly across `DRV VMOT` and `DRV GND(mot)` (observe polarity).

### 6. Wi-Fi Peak Current & `15 dBm` TX Cap
The ESP32-S2 radio draws sharp current bursts during 2.4 GHz TX at full power (20 dBm), which can dip the taped `HID` 5 V buck rail. Firmware caps radio power to `WIFI_POWER_15dBm` and disables Wi-Fi modem sleep (`WiFi.setSleep(false)`) for rock-solid local HTTP latency.
