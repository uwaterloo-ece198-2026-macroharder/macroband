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
- USB Serial/JTAG console for logs and telemetry

It currently boots, shows a live UI, reads the sensors, and runs the buttons on
interrupts. The 5 s frame builder, transport, server commands, and HR-zone logic
are still to come.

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

---

## Build and flash

Requires **ESP-IDF v6.1** and an ESP32-C3 Super Mini.

```bash
# ESP-IDF must be active (idf.py --version should report v6.1).
idf.py build
idf.py -p <port> flash monitor
```

On macOS the board usually enumerates as `/dev/cu.usbmodem*`.

The first build resolves the component-manager dependencies into
`managed_components/` (gitignored). `main/idf_component.yml` and
`dependencies.lock` are the committed inputs.

---

## Controls

| Button | Action |
| --- | --- |
| SW1 / GPIO7 | BNO055 / IMU screen |
| SW2 / GPIO5 | Oximeter screen |
| SW3 / GPIO6 | LED-test screen; tap again to cycle patterns |
| Long press | RPE hook (reserved) |

Each mode switch gives one short LED/buzzer pulse.

---

## Docs

Technical detail lives in `docs/`, not here:

- [`docs/REPO_STATUS.md`](docs/REPO_STATUS.md) — what works today, build status,
  known risks, and next steps.
- [`docs/BAND_ISR_ARCHITECTURE.md`](docs/BAND_ISR_ARCHITECTURE.md) — IRQ/event
  design, task layout, per-source behaviour, and the BNO055 interrupt selector.
- [`docs/BAND_PIN_DEFINITIONS.md`](docs/BAND_PIN_DEFINITIONS.md) — pin map and
  Super Mini board notes.
- [`docs/IRQ_BUS_INVESTIGATION.md`](docs/IRQ_BUS_INVESTIGATION.md) — the IRQ
  bring-up story, the watchdog failure, and the restoration checklist.

---

## Status, briefly

| Area | State |
| --- | --- |
| Boot, console, OLED/LVGL | ✅ |
| Buttons (edge IRQ) | ✅ |
| MAX30102 (`PPG_RDY` IRQ) | ✅ |
| BNO055 data | ✅ polled; any-motion IRQ on SW 3.8 |
| Heart rate | ⚠️ needs sustained skin contact |
| Frame builder / transport | ❌ not yet |
| Server commands / zones / RPE value | ❌ not yet |

See `docs/REPO_STATUS.md` for the full picture.

---

Last update: Oct. 31, 2026
