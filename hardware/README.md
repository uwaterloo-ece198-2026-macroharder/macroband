# MacroBand Hardware

PCB design sources and 3D-printable enclosure models for the MacroBand band.
The firmware that runs on this board lives in the repository root under `main/`.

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

## Enclosure (3D-printed)

The printable shell for Board1 lives in [`enclosure/`](enclosure/). It is three
STL parts:

| Part | File | Size, X × Y × Z (mm) | Role |
| --- | --- | --- | --- |
| Case / base | `enclosure/MacroHarder-Base.STL` | 60.0 × 65.0 × 15.0 | Main body; carries Board1 and closes with the lid |
| Lid | `enclosure/MacroHarder-Lid-Ultra.STL` | 60.0 × 65.0 × 6.0 | covers the case |
| Cap | `enclosure/MacroHarder-Cap-Ultra.STL` | 5.5 × 9.5 × 6.0 | small cap for push buttons |

Rendered views, one per part:

| Base | Lid | Cap |
| --- | --- | --- |
| ![Base render](enclosure/MacroHarder-Base.STL.png) | ![Lid render](enclosure/MacroHarder-Lid-Ultra.STL.png) | ![Cap render](enclosure/MacroHarder-Cap-Ultra.STL.png) |

Each render sits beside its STL as `<part>.STL.png`. The base is the open-top
tray with two openings in its floor; the lid carries the display window, the
button cutouts, and the buzzer grille; the cap is a single button cap with
retention tabs on two sides.

All three are modelled in print orientation: Z is up and the lowest face sits on
Z = 0, so import them at 100% and slice without rotating. Sizes are millimetres;
STL carries no unit metadata, so do not apply an inch scale on import.

Before printing:

- Run your slicer's mesh check. The lid is a closed mesh; the base and the cap
  export with open boundary edges. Repair them in the slicer if it reports
  non-manifold walls or holes.
- The STLs, renders, and photos live in Git LFS (see [`.gitattributes`](.gitattributes)).
  Run `git lfs install` once per clone, otherwise the files check out as pointer
  text and will not open in a slicer or image viewer.

Filament and layer height are not documented yet; record them here once a
printed set has been test-fitted to Board1.

### Fit and tolerance

The cap is the tight joint: its retention tabs have to pass the lid's button
cutout. Whether it seats depends on your printer's dimensional accuracy, and
caps often need light sanding on the tabs before they go in. Take off a little
material at a time rather than forcing the fit, and dry-fit a single cap before
printing the full set.

### Assembled prototype

Printed and assembled enclosure housing **Board1**:

| Front (display, buttons, LEDs & buzzer) | Back (MAX30102 PPG & BNO055 IMU) |
| :---: | :---: |
| ![Assembled enclosure front](enclosure/enclosure-front.jpg) | ![Assembled enclosure back](enclosure/enclosure-back.jpg) |

- **Front**: cutouts for the 128×64 SSD1306 OLED, three tactile button caps (`SW1`/`SW3`/`SW2`), two status LED windows (`LED1`/`LED2`), and a 7-hole passive piezo buzzer grille, with top and bottom strap slots.
- **Back (wrist-facing)**: centered skin-contact opening for the GY-MAX30102 optical PPG sensor and a recessed cutout for the BNO055 9-axis IMU breakout.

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

The enclosure parts are ready-to-print STLs, not fabrication outputs; see
[Enclosure](#enclosure-3d-printed) for orientation and mesh notes.

## Revision history

| Date | Item | Change |
| --- | --- | --- |
| 2026-11-20 | Enclosure | Added case, lid, and cap STLs and assembled prototype photos under `enclosure/`. |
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
