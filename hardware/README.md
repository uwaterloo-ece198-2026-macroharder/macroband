# MacroBand Hardware

PCB design sources for the MacroBand band. The firmware that runs on this
board lives in the repository root under `main/`.

## Boards

| Board | Status | Use |
| --- | --- | --- |
| **Board1** | **Current** | Fabricate and assemble this board. The firmware pin map targets it. |
| **Board1_noled** | Previous design | Reference only. Do not fabricate or use for new builds. |

Both boards live in the same EasyEDA Pro project so the shared schematic and
footprint library stay together. Select **Board1** in the project before
exporting fabrication data.

## Project file

- `MacroBand_PCB_2026-11-01.epro` — latest design archive (2026-11-01).
- EDA tool: EasyEDA Pro, project editor version `2.2.40.8`.
- Contents: two schematics and two PCB documents (`Board1`, `Board1_noled`),
  plus the project symbol/footprint library.

The `.epro` file is the EasyEDA Pro project container. Open it directly in
EasyEDA Pro (newer versions may also import the archive).

## Board views

Board1 top and bottom views:

| Top | Bottom |
| --- | --- |
| ![Board1 top](board1-top-2026-11-01.png) | ![Board1 bottom](board1-bottom-2026-11-01.png) |

## Key hardware

- ESP32-C3 Super Mini module
- BNO055 9-axis IMU
- GY-MAX30102 PPG / heart-rate sensor
- SSD1306 128×64 OLED
- Three tactile switches
- Buzzer
- 2.54 mm headers/connectors
- 5 V input

## Firmware compatibility

The firmware in this repository targets **Board1**. Before changing the board,
check:

- [`docs/BAND_PIN_DEFINITIONS.md`](../docs/BAND_PIN_DEFINITIONS.md) — pin map,
  strapping pins, and board caveats.
- [`docs/BAND_ISR_ARCHITECTURE.md`](../docs/BAND_ISR_ARCHITECTURE.md) — sensor
  INT wiring and event behavior.
- [`docs/REPO_STATUS.md`](../docs/REPO_STATUS.md) — current verified state.

Critical board notes to preserve in future revisions:

- GPIO9/SCL is also the BOOT button; pressing BOOT during operation shorts SCL.
- GPIO8/SDA drives the onboard LED; it may flicker with I2C traffic.
- GPIO2/LED1 is a strapping pin.
- Fit the BNO055 RST pull-up on GPIO10 and a pull-up on the MAX30102 INT line
  if the sensor module does not provide one.

## Fabrication

This folder contains design sources, not manufacturing outputs. Before ordering:

1. Open the project and select **Board1** (not `Board1_noled`).
2. Run DRC and review the board outline.
3. Export Gerbers, drill files, BOM, and pick-and-place from EasyEDA Pro.
4. Archive the exported outputs with the matching design revision.

## Revision history

| Date | Board | Change |
| --- | --- | --- |
| 2026-11-01 | Board1 | Current design. |
| — | Board1_noled | Previous design; retained for reference. |

When adding a revision, add a dated archive (do not overwrite this one), record
the change here, and update the firmware pin map if the wiring changed.

## To document for each revision

- Board dimensions and layer stackup.
- Connector pinout and cable orientation.
- Assembly notes (panelization, finish, thickness).
- Known errata and rework.
- Matching firmware commit or tag.
