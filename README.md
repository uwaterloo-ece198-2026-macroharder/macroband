# MACROBAND

> **The holy MACROBAND.**

The firmware for the wearable that goes with MacroBand. It is a real,
working (about to work) ESP32-C3 band — but please do not confuse it with a medical device, a shipping product, or a serious company.

---

## What it is

A small fitness band firmware for the **ESP32-C3 Super Mini**:

- 128×64 SSD1306 OLED with an LVGL UI
- Three push buttons (mode switch, LED test)
- BNO055 9-axis IMU
- MAX30102 heart-rate / SpO₂ sensor
- Two status LEDs and a passive piezo buzzer
- Deferred GPIO interrupt bus for buttons and sensors
- BLE relay transport (protocol §5) next to the Wi-Fi path
- USB Serial/JTAG console for logs and telemetry

It boots, starts the LVGL UI, reads the sensors, and runs the buttons on
interrupts. It emits one protocol-shaped frame every 5 s, either over BLE to a
host relay or over Wi-Fi once that path is working. The 5 s aggregation (reps,
quality), the frame ring buffer and acks, server commands, and HR-zone logic are
still to come.

---

## Hardware

| Part | Role |
| --- | --- |
| ESP32-C3 Super Mini | MCU, native USB |
| SSD1306 128×64 | Display, I²C `0x3C` |
| BNO055 | IMU, I²C `0x28`/`0x29` |
| MAX30102 | PPG / HR, I²C `0x57` |
| 3× push buttons | GPIO 7 / 5 / 6, active-high |
| 2× LEDs | GPIO 2 / 3, active-high |
| Passive piezo | GPIO 4, LEDC 2.7 kHz |

Full pin map and board caveats: [`docs/BAND_PIN_DEFINITIONS.md`](docs/BAND_PIN_DEFINITIONS.md).
PCB sources, board variants, and fabrication notes: [`hardware/README.md`](hardware/README.md).

---

## Build and flash

Requires **ESP-IDF v6.1** and an ESP32-C3 Super Mini. The exact activation, build, flash, and monitor commands live in [`AGENTS.md`](AGENTS.md#2-environment-and-commands).

---

## Controls (for the current demo)

| Button | Action |
| --- | --- |
| SW1 / GPIO7 | BNO055 / IMU screen |
| SW2 / GPIO5 | Oximeter screen |
| SW3 / GPIO6 | LED-test screen; tap again to cycle patterns |
| Long press | RPE hook (reserved) |

Each mode switch gives one short LED/buzzer pulse.

---

## Host tools

Python tools for the BLE relay live in `tools/` and are managed with `uv`:

```bash
cd tools && uv sync
cd tools && uv run ble_scan.py MacroBand   # is the band advertising?
cd tools && uv run ble_relay.py            # band frames -> host
```

See [`tools/README.md`](tools/README.md).

---

## Docs

Technical detail lives in `docs/`, not here:

- [`AGENTS.md`](AGENTS.md) — environment, build, flash, monitor, and working
  rules for LLM coding agents.
- [`docs/CPP_GUIDELINES.md`](docs/CPP_GUIDELINES.md) — the C++ subset, naming,
  error handling, ISR, memory, and logging rules used in `main/`.
- [`docs/REPO_STATUS.md`](docs/REPO_STATUS.md) — what works today, build status,
  known risks, and next steps.
- [`docs/BAND_ISR_ARCHITECTURE.md`](docs/BAND_ISR_ARCHITECTURE.md) — IRQ/event
  design, task layout, per-source behaviour, and the BNO055 interrupt selector.
- [`docs/BAND_PIN_DEFINITIONS.md`](docs/BAND_PIN_DEFINITIONS.md) — pin map and
  Super Mini board notes.
- [`docs/IRQ_BUS_INVESTIGATION.md`](docs/IRQ_BUS_INVESTIGATION.md) — the IRQ
  bring-up story, the watchdog failure, and the restoration checklist.
- [`docs/MacroBand UI & Interaction Design.md`](docs/MacroBand%20UI%20&%20Interaction%20Design.md)
  — the on-band UI specification.
- [`docs/UI_ALIGNMENT_PLAN.md`](docs/UI_ALIGNMENT_PLAN.md) — how the firmware
  will align with that spec, including placeholders for missing producers.
- [`tools/README.md`](tools/README.md) — host BLE scan and relay tools.

---

## Status, briefly

| Area | State |
| --- | --- |
| Boot, console, LVGL task | ✅ |
| Buttons (edge IRQ) | ✅ |
| MAX30102 (`PPG_RDY` IRQ) | ✅ |
| BNO055 data | ✅ 25 Hz fallback; any-motion IRQ on SW 3.8 |
| Heart rate | ✅ |
| 5 s frame emission | ✅ BLE relay path (Wi-Fi transport pending) |
| Frame ring buffer / acks | ❌ not yet |
| Server commands / zones / RPE value | ❌ not yet |

See `docs/REPO_STATUS.md` for the full picture.

---

Last update: Nov. 6, 2026
