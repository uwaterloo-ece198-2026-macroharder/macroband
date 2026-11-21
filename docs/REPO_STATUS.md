# Repository Status — MacroBand

**As of:** 2026-11-09
**Branch:** `main`
**HEAD:** `90edf30` (plus uncommitted local overrides — see §13)
**Target:** ESP32-C3 Super Mini (ESP32-C3FN4, 4 MB flash, native USB)
**Framework:** ESP-IDF v6.1

---

## 1. Summary

The repository contains a **working bring-up firmware** for the band subsystem. It boots on the connected ESP32-C3 Super Mini, initializes the SSD1306, BNO055, and MAX30102, runs an LVGL UI, reads three edge-triggered buttons, reads sensor data, and streams mode-specific telemetry over USB Serial/JTAG.

The deferred-interrupt/event bus is **active**. Buttons use `GPIO_INTR_ANYEDGE` and were verified on-target (`isr=13 dispatch=13`, no watchdog). The MAX30102 uses a falling-edge `PPG_RDY` interrupt and was verified at ~25 Hz over a 20 s soak (`isr=224 dispatch=224`, no drops). The BNO055 on this board reports SW 3.8, which lacks the data-ready interrupt (needs 3.14+). The driver enables the **any-motion** interrupt instead (verified on-target); IMU data is still polled at 25 Hz because any-motion is not a per-sample source.

The 5 s frame builder, BLE transport, server commands (`set_zone`,
`set_exercise`, `set_block`, `cue`), HR-zone logic, the RPE/call/resting UI
state machines, per-window activity aggregation (ENMO intensity, active
fraction, worn gate, reps with the exercise-name period gate, three quality
subscores against a per-exercise NVS baseline) and the explicit window cut are
in place: every frame carries exactly one window cut at frame-assembly time,
and Menu → Diagnostics → Activity peeks the last closed window without cutting
one. The Azrust server now understands the additive `activity.resting` /
`activity.request` fields (latched call/urgent, resting suppresses the idle
penalty). There is still no frame ring buffer: the server `ack` confirms the
current frame but does not free stored frames. WebSocket and frame persistence
remain outstanding. `ts` is still sampled at send time rather than aligned to a
`dur` boundary of the synced clock.

---

## 2. Status at a glance

| Area | State | Notes |
| --- | --- | --- |
| ESP-IDF project / CMake | ✅ | Builds for `esp32c3` with IDF v6.1 |
| Firmware boot | ✅ | Boots on the connected board |
| USB Serial/JTAG console | ✅ | Telemetry visible |
| SSD1306 + LVGL UI | ✅ boot / ⚠️ visual | Four-region frame (status/body/task/hint); Home pager plus Menu, About, Connection, Settings and the Diagnostics pager are composed from `BandUiState`; not yet confirmed on the panel |
| Buttons | ✅ IRQ verified | 3 active-high buttons, `ANYEDGE`, 25 ms debounce, 1.5 s long press, 250 ms chord window |
| LEDs / buzzer / cues | ✅ | Active-high LEDs; passive 2.7 kHz buzzer |
| BNO055 | ✅ init / ✅ motion IRQ | Auto-detect 0x28/0x29, NDOF; SW 3.8 uses any-motion IRQ, IMU data polled at 25 Hz |
| MAX30102 | ✅ init / ✅ data | SpO2 FIFO, raw red/IR visible; `PPG_RDY` IRQ verified at ~25 Hz |
| Heart-rate algorithm | ⚠️ | Needs ~8–10 s of continuous skin contact |
| Battery abstraction | ✅ | Unknown default for the power bank |
| IRQ/event bus | ✅ active | Buttons verified; sensor INTs registered, 25 Hz fallback |
| Shared sensor state | ✅ | `SensorStore`: per-group locks, value snapshots, staleness |
| Time / `boot_id` | ✅ | Monotonic→epoch clock, 63-bit boot id, slew/step; host-tested |
| 5 s frame emission | ✅ BLE relay | One protocol-shaped frame per window, cut explicitly at frame-assembly time (§6.6); `ts` still sampled at send time, not `dur`-aligned |
| BLE relay transport | ✅ verified | Starts after Wi-Fi resolves (connected or 3 failed attempts), then Wi-Fi retries every 5 min; GATT + host relay: connect, time-status read, conditional time+offset write, frames notified. The relay now uses the 128-bit string form of the same `0xFFF0`–`0xFFF5` base UUIDs and identifies itself as `macroband-relay/0.1` (working tree; the firmware still defines the 16-bit values) |
| Wi-Fi station | ✅ enterprise verified | PEAP/MSCHAPv2 to `eduroam`: associated, DHCP, SNTP; STA TX capped at 8.5 dBm for the Super Mini rail; see `docs/WIFI_ENTERPRISE_BRINGUP.md` |
| WebSocket transport | ❌ | Not implemented |
| Buffer / ack / resume | ⚠️ ack parsed | `ack` updates status and confirms the request frame; no retransmit ring yet |
| Server commands | ✅ applied | BLE `command` parses `set_zone`, `set_exercise`, `set_block`, `cue`; replies over a new `command_ack` notification |
| Session block | ✅ stored + shown | `set_block` stores the session phase; the Status page third line shows `BLK <block>` once pushed |
| HR zone / over-zone cue | ✅ | `set_zone` drives the Home zone word/arrow, local over-zone alert and rate-limited cue |
| RPE / call / resting | ✅ UI + upload + server | RPE 1–10, 5 s undo, call/urgent state machine; `activity.rpe` + additive `resting`/`request` fields ride `frames`, and the current Azrust server latches `request` and renders `resting` |
| Reps / quality / intensity | ✅ on the wire + diagnostics | `main/core/activity.*` per-window aggregation with the exercise-name period gate and NVS per-exercise baseline; emitted as `reps`/`intensity`/`quality`/`alg` on every worn window and readable under Menu → Diagnostics → Activity. Home page 3 still shows placeholders |
| Frame persistence | ❌ | Design note only |
| Host tests | ✅ clock + ui_model + activity + plot + ppg_signal | `test/clock_test.cpp`, `test/ui_model_test.cpp`, `test/activity_test.cpp`, `test/plot_test.cpp`, `test/ppg_signal_test.cpp` run on the host |
| Hardware bring-up | ⚠️ partial | Sensors init and buttons verified; OLED visual and HR contact still to confirm |

---

## 3. Repository layout

```text
MacroBand/
├── AGENTS.md                      # agent build/flash/monitor commands
├── README.md                      # project overview
├── CMakeLists.txt                 # ESP-IDF project boilerplate
├── sdkconfig                      # C3, USB Serial/JTAG, GPIO IRAM, LVGL
├── dependencies.lock              # component-manager lock
├── docs/
│   ├── BAND_PIN_DEFINITIONS.md    # pin map + Super Mini board notes
│   ├── BAND_ISR_ARCHITECTURE.md   # interrupt/event design + implementation map
│   ├── IRQ_BUS_INVESTIGATION.md   # IRQ failure history + restoration record
│   ├── MAX30102_OVF_INVESTIGATION.md  # PPG FIFO overflow + task-priority findings
│   ├── WIFI_ENTERPRISE_BRINGUP.md # eduroam/WPA2-Enterprise bring-up record
│   ├── CPP_GUIDELINES.md          # C++ subset and concurrency rules
│   ├── ACTIVITY_SCORING.md          # ENMO/rep/quality definitions, gates, tuning
│   ├── UI_ALIGNMENT_PLAN.md       # UI spec gap analysis, screens, placeholders
│   └── REPO_STATUS.md             # this file
├── hardware/
│   ├── README.md                  # board variants + fabrication notes
│   ├── MacroBand_PCB_2026-11-01.epro
│   ├── board1-top-2026-11-01.png      # Board1 top view
│   ├── board1-bottom-2026-11-01.png   # Board1 bottom view
│   └── enclosure/                 # 3D-printable shell (STL + renders, Git LFS)
│       ├── MacroHarder-Base.STL
│       ├── MacroHarder-Lid-Ultra.STL
│       ├── MacroHarder-Cap-Ultra.STL
│       └── *.STL.png              # rendered view per part
├── main/
│   ├── CMakeLists.txt
│   ├── app_main.cpp               # boot order and task creation
│   ├── idf_component.yml          # BNO055, esp_health, LVGL dependencies
│   ├── config/band_config.hpp     # pins, addresses, timings, thresholds
│   ├── config/net_config.hpp      # Wi-Fi/HTTP time-sync settings
│   ├── config/secrets.hpp.example # template; secrets.hpp is gitignored
│   ├── core/
│   │   ├── clock.*                # monotonic→epoch mapping, boot_id, slew/step
│   │   ├── activity.*             # per-window ENMO/reps/quality aggregator (host-tested)
│   │   ├── plot.*                 # IR-trace normalisation for the Home HR plot
│   │   └── ui_model.*             # pure UI state machine (screens, lists, lock, sleep)
│   ├── irq/
│   │   ├── irq.hpp/.cpp           # deferred IRQ bus (active)
│   │   └── app_event.hpp/.cpp     # button-to-app event queue
│   ├── drivers/
│   │   ├── button.*               # edge-IRQ 3-button debounce/chord/long-press
│   │   ├── led.*                  # active-high LED1/LED2
│   │   ├── buzzer.*               # passive LEDC buzzer
│   │   ├── cue.*                  # non-blocking cue patterns
│   │   ├── i2c_bus.*              # IDF v6 I2C master + mutex
│   │   ├── bno055.*               # reset/config/read + INT config
│   │   ├── max30102.*             # reset/FIFO config + INT config
│   │   ├── ssd1306.*              # esp_lcd panel + raw text helpers
│   │   ├── display_ui.*           # LVGL 9.2 display + I1 flush
│   │   ├── heart_rate.*           # esp_health HR wrapper
│   │   ├── battery.hpp            # battery interface + unknown default
│   │   └── font8x8_basic.hpp      # public-domain 8×8 font
│   ├── app/
│   │   ├── activity_service.*       # aggregator glue: 25 Hz feed, explicit cut, NVS baseline, peek
│   │   ├── band_ui.hpp            # UI snapshot shared with the composer
│   │   ├── band_app.*             # app task, buttons, alerts, cues, UI mirror
│   │   ├── band_protocol.*        # command/ack parsing, frame assembly, uploads
│   │   ├── ble_service.*          # BLE peripheral + framed GATT relay
│   │   ├── boot_logo.hpp          # 64×64 1 bpp boot mark
│   │   ├── fitness_zone.hpp       # local below/in/above classification
│   │   ├── ui_status.*            # BT/Wi-Fi link, assignment, zone, block, ack mirror
│   │   ├── net_task.*             # Wi-Fi lifecycle, backoff, time sync
│       ├── screen.*               # DisplayUi composer (formats, no drivers)
│       ├── sensor_hub.*           # sensor task: drivers, HR, publishes state
│       ├── sensor_state.*         # SensorStore (per-group locks) + snapshot
│       ├── time_zone.*            # IP-geolocation UTC-offset store
│       └── time_base.*            # ESP glue: esp_timer, boot_id, system clock
├── partitions.csv                 # 4 MB layout: 24 KB NVS, 2 MB app factory
├── test/
│   ├── clock_test.cpp             # host test for core/clock (no board)
│   ├── activity_test.cpp          # host test for core/activity (no board)
│   ├── plot_test.cpp              # host test for core/plot (no board)
│   ├── ppg_signal_test.cpp        # host test for core/ppg_signal (no board)
│   └── ui_model_test.cpp          # host test for core/ui_model (no board)
├── tools/
│   ├── README.md                  # host tool usage (uv)
│   ├── pyproject.toml             # bleak dependency; own uv workspace root
│   ├── uv.lock                    # committed lockfile
│   ├── ble_scan.py                # list nearby BLE peripherals (bleak)
│   └── ble_relay.py               # host relay: BLE frames -> server ingest
└── managed_components/            # generated (gitignored)
```

---

## 4. Build status

**Command:**

```bash
source ~/.espressif/tools/activate_idf_v6.1.sh
idf.py build
```

**Result:** success.

**Image size (`idf.py size`, Wi-Fi + BLE fallback):**

| Region | Used | Notes |
| --- | ---: | --- |
| Total image | 1,801,776 bytes | `.bin` 0x1b7e30; 14% of the 2 MB app partition free |
| Flash code (`.text`) | 1,437,406 bytes | LVGL + NimBLE + cJSON |
| Flash data (`.rodata` + appdesc + init) | 230,960 bytes | |
| DRAM | 189,231 bytes (58.9%) | 132,065 bytes remain of 321,296 |
| RTC slow | 60 bytes | |

The app partition is 2 MB and both transports are linked: the image is ~1.80 MB,
leaving ~14% free. Flash is configured for 4 MB (the module has 4 MB) with the
custom `partitions.csv`.

**Build configuration of note:**

- `CONFIG_IDF_TARGET="esp32c3"`
- `CONFIG_ESPTOOLPY_FLASHSIZE="4MB"`
- `CONFIG_PARTITION_TABLE_CUSTOM=y` (`partitions.csv`: 24 KB NVS, 2 MB app)
- `CONFIG_BT_ENABLED=y`, `CONFIG_BT_NIMBLE_ENABLED=y`
- `CONFIG_GPIO_CTRL_FUNC_IN_IRAM=y`
- `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` (UART console disabled)
- `CONFIG_ESP_SYSTEM_USE_FRAME_POINTER=y` (diagnostics)
- `CONFIG_LV_MEM_SIZE_KILOBYTES=32`
- C++ exceptions and RTTI disabled

---

## 5. Dependencies

`main/idf_component.yml`:

| Dependency | Version | Source | Use |
| --- | --- | --- | --- |
| `adithya-187326/bno055` | 1.0.1 | ESP Component Registry | BNO055 init/read; MIT |
| `espressif/esp_health` | 0.1.0 | ESP Component Registry | HR algorithm; prebuilt C3 library |
| `espressif/cjson` | 1.7.19~2 | ESP Component Registry | JSON parse for `GET /api/time` |
| `lvgl/lvgl` | 9.2.0 | ESP Component Registry | UI rendering |
| `esp_lcd` | IDF v6.1 built-in | ESP-IDF | SSD1306 panel driver |
| `font8x8_basic` | in-tree | Public domain | 8×8 text helper (optional path) |

The MAX30102 driver is in-tree, using the register configuration proven by the working Arduino demo. `managed_components/` is generated and gitignored; `main/idf_component.yml` and `dependencies.lock` are the dependency inputs.

---

## 6. Current behavior

### 6.1 Boot

- USB Serial/JTAG console at 115200.
- Initializes event bus, LEDs, buzzer, buttons, I2C, SSD1306, LVGL, BNO055, MAX30102.
- The SSD1306 shows the 64×64 boot mark (`main/app/boot_logo.hpp`) as soon as it is
  initialised, inverted: white background, black mark. The splash is drawn
  straight into the panel and held for at least `kBootSplashMs` (1200 ms) while
  the sensor hub comes up; the LVGL task takes the panel over afterwards and the
  normal mode screen replaces it.
- Starts `sensor_task`, `app_task`, and the LVGL task.
- Bring-up log observed:

```text
MAIN: MacroBand boot
IRQ: IRQ bus initialized (queue=32, idle=100 ms/10 ticks)
IRQ: registered pin 7 as irq 0 (level=0 coalesce=0)
IRQ: registered pin 5 as irq 1 (level=0 coalesce=0)
IRQ: registered pin 6 as irq 2 (level=0 coalesce=0)
BUTTON: 3 buttons initialized on GPIO 7/5/6 levels=0/0/0 (edge irq)
LVGL_UI: LVGL display ready (128x64, I1)
BNO055_WRAP: BNO055 SW rev 3.8 (raw 0x0308)
BNO055_WRAP: BNO055 page1 INT_EN=0x40 INT_MSK=0x40 (any-motion)
BNO055_WRAP: BNO055 ready at 0x28 (irq) INT=0
MAX30102: MAX30102 ready at 0x57 (irq) INTR_EN1=0xC0 FIFO_CFG=0x58 INT=1
IRQ: registered pin 0 as irq 3 (level=0 coalesce=1)
IRQ: registered pin 1 as irq 4 (level=0 coalesce=1)
SENSOR_HUB: sensor task started (irq)
IRQ: dispatcher task started (priority=5 stack=4096)
MAIN: MacroBand ready
OXIMETER: RAW_IR: ... RAW_RED: ... BPM: 0 FINGER:NO
```

### 6.2 I/O

| Driver | Behavior |
| --- | --- |
| Buttons | GPIO 7/5/6 (Btn0/1/2), active-high, `ANYEDGE` IRQ, 25 ms debounce, 1.5 s long press, 250 ms chord window; exposes hold progress |
| LEDs | GPIO 2/3, **active-high** |
| Buzzer | GPIO 4, **passive piezo**, LEDC 2700 Hz |
| Cue engine | Over-zone, assignment, ease-off, low-battery patterns, plus a 20 ms long-press/chord tick |
| BNO055 | GPIO 10 reset, NDOF, auto-detect `0x28`/`0x29`, external crystal left off; rising-edge INT on GPIO0 uses any-motion on SW 3.8; Euler/accel/gyro/temp/calibration are read at 25 Hz |
| MAX30102 | `0x57`, SpO2 mode, 100 sps / 4-sample average (~25 Hz), LED drive `0x1F`; falling-edge `PPG_RDY` IRQ on GPIO1, verified at ~25 Hz |
| SSD1306 | `0x3C`, 128×64, `esp_lcd` panel mirrored 180°, LVGL I1 flush with UNSCII 8 (Montserrat disabled). A 64×64 1 bpp boot mark is blitted at `(32, 0)` on a white background before LVGL starts. The LVGL task composes each screen from a `SensorStore` snapshot; the sensor task never formats text or touches LVGL. |
| Heart rate | `core/ppg_signal`'s `HrTracker` over a 7.2 s IR-PPG window at ~25 Hz (scaled by measured SPS), processed once per second: step-absorbing DC blocker + 0.65–4.5 Hz Butterworth bandpass, 3-axis IMU NLMS adaptive motion cancellation, movement-onset down-weighting, 512-point FFT with IMU spectral masking, harmonic/subharmonic comb scoring, and slew-limited tracking with coasting. `esp_health` still runs alongside for `ALG_BPM` serial telemetry comparison. The perfusion index is the pulse strength of the drift-removed IR (1 s moving average subtracted) over 3 s and is reported as the contact state. |
| Battery | Unknown (`-1`); protocol `battery` can be omitted |
| Time | `core::Clock` maps the monotonic counter to epoch ms. The system clock is bootstrapped from the build timestamp so TLS can validate before the first server sync. |

### 6.3 UI

The participant UI follows [`MacroBand UI & Interaction Design.md`](MacroBand%20UI%20&%20Interaction%20Design.md);
the staged alignment is tracked in [`UI_ALIGNMENT_PLAN.md`](UI_ALIGNMENT_PLAN.md).

- Layout is four regions: status bar, body, task line, and hint bar. The status
  bar is local `HH:MM`, then `BT` and `Wi` badges, and the battery percentage
  right-aligned when a gauge exists (absent otherwise; the Diagnostics Sys
  page reports it as unknown). Each badge also shows its transport state:
  strikethrough when the transport has no path this boot (disabled),
  blinking underline at 1 Hz while it works towards a link (loading), solid
  underline while initialised and idle (standby), and the existing inverted
  band while connected. The clock follows a smaller language: strikethrough
  without a clock, blinking underline until the first sync, then plain — there
  is no clock standby, since synced time is the steady state. The hint bar has one slot per
  button, positioned to match the hardware: `V` on the left, `O` in the centre,
  `<` on the right. All text uses the UNSCII 8 font (16 characters per line).
- Screens form a small fixed stack in `main/core/ui_model.cpp`: Home is the
  root, `O` on Home pushes the Menu, a Menu row pushes its sub-screen, and `<`
  pops one level. Long `<` clears the stack and returns Home.
- Home has four pages: heart rate (value + zone word/arrow plus a 4 s IR-trace
  plot, min-max normalised, so signal presence is glanceable), assignment, reps,
  status. `V` and `<` both
  advance the page because Home has nothing to scroll. A short press resolves
  on release; pressing both to form a chord therefore never pages on the way in. Home
  page 3 (reps/quality) still shows placeholders — the numbers live on the wire
  and on Menu → Diagnostics → Activity, not on Home yet.
- Lists (Menu, Connection, Settings, each Diagnostics page) show three rows at
  a time, one label per row. `V` moves the selection down and wraps, scrolling
  the window to keep it visible; the selected row is drawn as an inverted band
  (white background, black text) instead of a text marker, so rows keep the
  full 16 characters. `O` activates the row; `<` pops back. Each screen keeps
  its own cursor, so leaving a sub-screen and returning restores the row.
  Scrollable lists (more than three rows) draw a 4 px scrollbar on the right
  edge over the four middle text lines (rows 12–53): a 1 px border, a 2 px thumb
  that is `max(4, 40 × 3 / rows)` px tall and moves with `list_top`, and a 1 px
  black gutter before it so a selected band never touches the track. It stays
  hidden when every row fits. The task line carries the screen title (and, on
  Diagnostics, the page).
- Menu rows: rate effort (opens the RPE screen), I'm resting (`+`/`-` state in
  the row), call instructor (confirmation, then send), Connection, Settings,
  About, Diagnostics.
- RPE: 1–10 with a short word. `V` adds, `<` subtracts, `O` saves and returns to
  the menu, long `<` leaves without saving. Saving queues `activity.rpe` for the
  next frame.
- Call / urgent: the menu path asks for confirmation; long `O` sends a call and
  `O`+`V` sends an urgent request immediately. `Sent` can be undone for 5 s
  with `<`; an unacknowledged request fails after 10 s and `O` retries. A server
  `ack` for the carrying frame shows `Delivered` for 3 s. The copy says
  `Delivered`, not `Instructor notified`, because the protocol has no instructor
  acknowledgement event yet.
- Alerts are full-screen inverted: new assignment (highest priority), above
  zone, link lost, low battery, signal weak. `O` dismisses the current alert; a
  dismissed condition stays quiet until it clears. Above-zone has to persist for
  2 s and is re-evaluated with 1 s hysteresis; link-lost and signal-weak use
  longer holds.
- Dim and sleep: after 20 s without input the SSD1306 contrast drops; after 30 s
  the panel turns off. Any input wakes it. An active alert wakes the panel and
  keeps it on; a live request also keeps it on, and clearing either restarts the
  idle timer.
- About is fixed: firmware version from the app description plus the band
  number; only `<` leaves it.
- Diagnostics is a pager of five list pages — IMU (yaw/roll/pitch/temp/calib),
  Oximeter (BPM/IR/contact/perfusion), LED test, System (battery, BT, Wi,
  clock, time source, `TZ` offset, last ack seq), and Activity (the last closed
  window: worn, intensity, active fraction, reps, quality subscores, rep gate).
  The Activity page peeks the last window instead of cutting one, so opening it
  never steals a window from the frame builder. Key/value rows right-align
  their values against the last list column. `O` advances the page (wrapping),
  `V` scrolls the rows, and `<` backs out to the Menu; the screen always reopens
  on the IMU page. The LED page has no confirm step: the cursor is the running
  pattern, so `V` selects and applies in one go (Alt/Strobe/Solid/Off) and
  `app_task` drives the LEDs while the page is open and no cue owns them.
- Settings: the buzzer row really mutes operation sounds (`CueEngine` gates the
  buzzer; over-zone and low-battery cues stay audible). Brightness has no
  backlight control on this board, so the row reads `Brightness N/A`. The
  setting is not persisted yet: a reboot restores the buzzer.
- Input engine (M1): 25 ms debounce, **1.5 s** long press, 250 ms chord window.
  A second button pressed inside the window joins the chord: one `Combo` event
  is emitted at 1.5 s and the individual `Long` events are suppressed. A button
  pressed after the window keeps its own 1.5 s long press. Short presses resolve
  on release, so a `V`+`<` chord cannot turn a page before it locks.
- Gestures, resolved by the pure state machine in `main/core/ui_model.cpp`:

  | Gesture | Effect |
  | --- | --- |
  | Short `V` / `<` | Home: next page, wrapping 1→4. Lists: `V` moves the cursor down, `<` pops back. RPE: `V` adds, `<` subtracts |
  | Short `O` | Home: open the Menu. Lists: activate the selected row. Alert: dismiss. RPE: save. Call: confirm/retry |
  | Long `V` | Toggle "I'm resting" (uploaded as `activity.resting`) |
  | Long `O` | Send a call request (ignored while an alert is up or a request is live) |
  | Long `<` | Cancel: clear the stack and return to Home. RPE: leave without saving |
  | `V`+`<` | Toggle lock; navigation and the Menu are ignored while locked |
  | `O`+`V` | Urgent help; always starts a fresh urgent request, even during an alert |
  | `O`+`<`, all three | Logged placeholders (force-disconnect / factory reset) |

- Wake-only first press: after 30 s without input the frame blanks and the
  first press only wakes the screen. A long press or a chord from that same
  hold still acts, and a second button of the waking hold does not page. The
  screen stack survives sleeping.
- Hold progress: the longest held button drives a 128×8 bar over the hint bar
  (0–100 %); the three hint slots return on release. A 20 ms buzzer tick fires
  once when a long-press or chord threshold is reached.
- Blanking is two-stage: dim at 20 s, panel off at 30 s. The composer sets
  `UiFrame.dim`/`asleep`, and `DisplayUi` applies contrast 24 then
  `disp_on_off(false)` only on a transition. Automatic locking during exercise
  is still not implemented; only the explicit `V`+`<` gesture locks.
- Placeholders stand in for values without producers: Home page 3 (reps/quality),
  the band/participant identifiers (`Band ----`, `P ----`), the BLE peer,
  re-pair (`Re-pair N/A`) and brightness. The zone word, assignment, RPE and
  alerts now have real producers.
- The previous debug screens (IMU, raw oximeter, LED test) are no longer bound to
  buttons; they live under Menu → Diagnostics.

### 6.4 Polling rates

- `irq_task`: blocks on the IRQ queue with a 100 ms idle timeout; button edges wake it on the next tick.
- `sensor_task`: 40 ms notification timeout with a 30 ms per-sensor fallback (~25 Hz effective); sensor INTs preempt the fallback when usable.
- `app_task`: 10 ms loop for debounce/long-press, app events, and cues.
- `lvgl_task`: 10–20 ms `lv_timer_handler` loop.
- Serial telemetry: once per second.

### 6.5 Time and session identity

- `TimeBase::init()` runs before every other subsystem. It derives the 63-bit
  `boot_id` from the hardware RNG and logs it once.
- The system clock (used by TLS and log timestamps) is set from the build
  timestamp at boot, so certificate validation works before any network is up.
  That value is only a lower bound on "now"; the first server sample replaces it.
- `core::Clock` keeps frames on a monotonic timeline: `epochMs()` returns 0 until
  synced, corrections below 1 s are slewed at 20 ms/s, and larger jumps step the
  timeline (reported to the caller so the frame builder can restart its window).
- Two clock writers exist: the Wi-Fi path (`GET /api/time`, with SNTP as the
  fallback) and the BLE `time` characteristic. The first accepted sample owns
  the clock for the boot (`TimeSource::Wifi` or `TimeSource::Ble`), and a sample
  from the other transport is rejected, so neither can override the other. The
  owning transport may still refresh its own clock. `test/clock_test.cpp` covers
  the mapping, slew, step, and boot-id rules on the host.
- Local time comes from IP geolocation (`http://ip-api.com/json/?fields=33615871`)
  once the station is online: the returned `offset` (seconds from UTC) is kept in
  `app/time_zone.*` and shifts the status-bar clock and the Diagnostics `TZ`
  row. Fetched once per association, refreshed every 6 h so a DST transition is
  picked up eventually. Best-effort: on failure the clock stays on UTC and the
  lookup retries every 15 s. If the BLE relay set the clock, its `time` write
  carries the offset and the Wi-Fi path skips both the time sync and the
  geolocation lookup, so one source sets the clock and its zone once.

### 6.6 BLE relay path (bring-up, verified)

The band can act as the BLE peripheral from protocol §5, with a laptop relay
playing the phone-app role. Verified on-target: connect, MTU 247, host writes
the `time` characteristic, and the band notifies one protocol-shaped frame
every 5 s.

```bash
cd tools && uv sync
cd tools && uv run ble_relay.py --seconds 30
```

| Characteristic | UUID (bring-up) | Direction |
| --- | --- | --- |
| service | `0xFFF0` | — |
| `frames` | `0xFFF1` | band → host (notify) |
| `ack` | `0xFFF2` | host → band; parses `acked_seq`, updates status and confirms the request frame |
| `time` | `0xFFF3` | host → band: 8-byte BE epoch ms + 4-byte BE signed UTC offset (s); band → host: 1-byte "already synced" flag |
| `command` | `0xFFF4` | host → band: `set_zone` / `set_exercise` / `set_block` / `cue` |
| `command_ack` | `0xFFF5` | band → host (notify): applied/ignored result |

Messages are framed with the 2-byte big-endian length prefix from protocol
§5.2 and sliced at MTU-3 in both directions. The relay and the band both
reassemble the slices; an unframed write is rejected. A notify failure after a
partial message drops the link so both reassemblers restart cleanly.

`net_cfg::kEnableBleRelay` makes the relay a separate transport that always
comes up once the station's boot outcome is settled: Wi-Fi gets
`kWifiMaxConnectAttempts` (3) timed attempts; the relay starts as soon as the
station either associates (success) or exhausts those attempts (failure), after
a `kBleStartDelayMs` (2 s) settle. A build with no Wi-Fi path at all (disabled,
no credentials, init failure, or the boot chord) waits the same settle.

Once the boot attempts are exhausted, `NetTask` retries Wi-Fi every
`kWifiRetryAfterBleMs` (5 min) instead of backing off indefinitely. Because the
NimBLE host task outranks the WPA2 supplicant and the radio is shared, each
attempt pauses BLE advertising (or, if a relay is connected, frame
notifications) for the seconds the handshake is in flight; everything resumes
on `connected`/`disconnected`. Both stacks are linked, so the image is ~1.78 MB
with ~15% of the 2 MB app partition free.

**Runtime Wi-Fi escape hatch:** holding SW1 (GPIO7) and SW2 (GPIO5) together for
800 ms while the boot logo is on screen disables Wi-Fi for that boot only and
shows `WI-FI OFF`; nothing is persisted. The splash samples the GPIOs directly
because the IRQ dispatcher has not started yet, and `ButtonManager` swallows the
resulting hold so it does not page the UI afterwards. SW1+SW2 is also the
runtime lock chord, but the two contexts do not overlap.

The relay reads the `time` status byte first. A non-zero byte means the band
already has a clock (Wi-Fi/SNTP got there first), so the relay skips the write;
otherwise it writes the 12-byte payload and the band sets both the clock and its
UTC offset. A write that arrives after another transport already owns the clock
is ignored in `TimeBase::syncToServer`, so the two paths cannot fight.

Verified end-to-end with Wi-Fi unavailable: `ble_scan.py` finds
`MacroBand-BLE`, `ble_relay.py` connects, reads the status (0), writes time +
offset, and receives frames. With a local Azrust server on port 3000 the relay
forwards frames to `POST /api/ingest`, writes the returned `ack`, drains
`GET /api/device/commands` into the `command` characteristic, and forwards
`command_ack` to `POST /api/device/command_ack`. The relay reconnects after a
link drop (the band terminates after a partial notify) and resets its
reassemblers on each connection.

Known gaps: `ts` is sampled at send time rather than aligned to a 5000 ms
boundary (the window itself is cut explicitly at frame-assembly time, so every
frame still carries exactly one window — see `activityServiceSnapshot`), `seq`
is not backed by a ring buffer, and `ack` confirms the current frame but does
not free or retransmit stored frames. The 16-bit UUIDs are a
bring-up shortcut; production uses the 128-bit values the protocol specifies.
(The host relay already speaks the same base UUIDs in 128-bit string form.)

### 6.7 Wi-Fi enterprise path (verified)

With Wi-Fi enabled the station connects to `eduroam` using
PEAP/MSCHAPv2: association, DHCP, and SNTP are confirmed on-target. Two
non-obvious requirements are documented in
[`WIFI_ENTERPRISE_BRINGUP.md`](WIFI_ENTERPRISE_BRINGUP.md):

- `esp_wifi_sta_enterprise_enable()` must run between `esp_wifi_set_config()`
  and `esp_wifi_start()`; without it an enterprise AP is rejected with
  `reason=210` before association.
- `kEnterpriseCaPem` must hold a CA chain, not the RADIUS server's leaf
  certificate.

The intermediate + root chain lives in the gitignored `config/secrets.hpp`;
the tracked config only selects enterprise mode and the EAP method.

---

## 7. Bring-up findings and the IRQ restoration

The original IRQ bring-up caused a **task watchdog** once the GPIO ISR fired:

- The RISC-V port entered `vPortYield` → `esp_crosscore_int_send_yield` and hung in its crosscore wait loop.
- The IRQ path was parked and buttons/sensors were polled.

The bus is now restored with three changes that removed the hang:

1. The GPIO ISR no longer calls `portYIELD_FROM_ISR()`; the next 100 Hz tick schedules the dispatcher.
2. The GPIO ISR no longer takes a FreeRTOS critical section (on the single-core C3 it aliases the task nesting counter). It only touches ISR-visible words.
3. The dispatcher runs at priority 5 and blocks on the queue with a 100 ms timeout.

On-target results:

- **Buttons:** verified. A press sequence produced `IRQ: isr=13 dispatch=13` with correct down/up/long events and no watchdog.
- **BNO055:** the module is **SW 3.8**, so `ACC_BSX_DRDY` (needs 3.14+) is unavailable. The driver enables **any-motion** (`INT_EN=INT_MSK=0x40`, `ACC_AM_THRES=0x14`, `ACC_INT_SETTINGS=0x1D`) and verified it on-target: `isr=245 dispatch=245` while moving, no drops. IMU data is read on the 25 Hz fallback; a 3.14+ module switches to data-ready automatically.
- **BNO055 app hook:** `Bno055::setIrqCallback()` → `onImuIrq()` → `AppEventType::SensorIrq`. Moving the module produced `APP: sensor irq any-motion at …` with `isr=242 dispatch=242`, no drops. `BandApp::handle()` is the extension point for wake/activity/impact logic.
- **MAX30102:** verified. `INTR_EN1=0xC0`, `FIFO_CFG=0x58` read back correctly; a 20 s soak showed `isr=224 dispatch=224 drop=0 retry=0` at ~25 Hz. `A_FULL` did not assert even with 13 samples queued, but `PPG_RDY` does and is the wake source.

Full notes and the staged verification checklist are in `docs/IRQ_BUS_INVESTIGATION.md`.

---

## 8. Not implemented yet

1. **5 s window aggregation** — done: ENMO intensity, active fraction, worn gate,
   reps with the exercise-name period gate, and three quality subscores against
   a per-exercise NVS baseline (`main/core/activity.*`, `app/activity_service.*`,
   explicit cut at frame-assembly time). Remaining sensing work is validation
   against labelled band data plus Home page 3 (still placeholders). Zone state
   and `location` are still open.
2. **Exact window boundaries** — half done: the window cut is explicit (one
   frame, one window; the Diagnostics page peeks instead of cutting), but `ts`
   is still sampled at send time rather than aligned to a `dur` boundary of the
   synced clock; a clock step restarts the window.
3. **WebSocket `/ws/device`** — `hello`/`welcome`, `ack`, resume, keepalive, reconnect/backoff. The `GET /api/time` half of the Wi-Fi path exists and is unverified against a server.
4. **HTTP `POST /api/ingest`** — implemented in the host relay only, not on the band.
5. **Buffer / ack / dedupe** — at least 1 hour (720 frames), compact binary ring buffer. The BLE `ack` is parsed and confirms the current frame, but there is no retransmit ring and frames are dropped while Wi-Fi pauses notifications.
6. **Server commands** — `set_zone`, `set_exercise`, `set_block`, `cue` and `command_ack` are implemented over BLE. WebSocket command pushes are not.
7. **HR zone logic** — below/in/above classification, local over-zone cue and alert are implemented from `set_zone`; the server can still derive the zone if the band omits it.
8. **Reps / quality / intensity** — done end to end, host-tested where it can be: `main/core/activity.{hpp,cpp}` computes the window (ENMO intensity, active fraction, worn, reps with the exercise-name period gate and confidence, three quality subscores against a personal baseline), `app/activity_service.cpp` feeds it from `sensor_task`, locks it for the frame builder, and persists the baseline per exercise in NVS, and `band_protocol.cpp` emits `reps`/`intensity`/`quality`/`alg` on every frame. **Home page 3 still shows placeholders** — the numbers exist on the wire, in the dashboard, and on Menu → Diagnostics → Activity, but not yet on Home page 3. Design: [`ACTIVITY_SCORING.md`](ACTIVITY_SCORING.md).
9. **RPE value path** — implemented (`activity.rpe` in the next frame). Call/urgent and resting upload as additive `activity.request` / `activity.resting` fields, and the current Azrust server latches `request` and renders `resting` (see `Azrust/src/live.rs`, `Azrust/src/dashboard.rs`).
10. **Persistence** — NVS persists the per-exercise quality baseline; unacked-frame persistence (LittleFS/NVS) is still open, if required.
11. **Battery sensing** — unknown-only today; ADC divider or INA219 optional.
12. **Tests** — `test/clock_test.cpp`, `test/activity_test.cpp`, `test/plot_test.cpp` and `test/ui_model_test.cpp` run on the host; no fake device, server, or button driver harness yet.
13. **Provisioning/OTA** — not implemented; credentials are compiled from a gitignored header.
14. **BLE security** — no bonding, no encrypted `info` characteristic, 16-bit bring-up UUIDs.

---

## 9. Known risks and caveats

### Hardware / board

- **GPIO8/SDA** is the onboard active-low LED and a strapping pin. The LED may flicker with I2C traffic; accepted.
- **GPIO9/SCL** is the BOOT button and a strapping pin. Pressing BOOT during operation shorts SCL to GND.
- **GPIO2/LED1** is a strapping pin; the working hardware drives LED1 active-high.
- **MAX30102 INT** uses `PPG_RDY` at ~25 Hz; `A_FULL` did not assert on this part. Add a 10 kΩ pull-up to 3V3 if the module lacks one.
- **BNO055 data-ready INT** is unavailable on this module (SW 3.8; needs 3.14+). The any-motion interrupt is enabled and verified; IMU data is still polled at 25 Hz.
- **BNO055 RST** on GPIO10 needs a pull-up; the driver pulses it low for 30 ms and waits 700 ms. The pulse is issued **before** the I2C probe, with one retry: after an MCU-only reset the powered sensor can NAK every transaction, and gating the reset on a successful probe made that state recoverable only by a power cycle.
- **Buttons** must have external pull-downs; the firmware treats them as active-high.
- **Buzzer** is passive on the working hardware; `kBuzzerPassive=true`.
- **Power bank** has no fuel gauge; `battery` is unknown. Test for low-current auto-off.

### Firmware / integration

- **IRQ path is active** and verified for buttons, MAX30102 `PPG_RDY`, and BNO055 any-motion. IMU data still uses the 25 Hz fallback because any-motion is not a per-sample source.
- The BNO055 is read in separate I2C transactions (Euler, accel, gyro), so a sample is not one atomic burst.
- **WPA2-Enterprise** needs `esp_wifi_sta_enterprise_enable()` after the `esp_eap_client_*` setters and before `esp_wifi_start()`, plus a CA chain (not the server leaf) in `kEnterpriseCaPem`. See `docs/WIFI_ENTERPRISE_BRINGUP.md`.
- **MAX30102 `OVF_COUNTER` is unreliable** on this part: it reports a spurious 1–2 with a single sample in the FIFO and is not cleared by a read or a pointer reset. The driver ignores it and drains by the FIFO pointers; a long stall (e.g. the Wi-Fi/EAP association) can still drop samples, which just leaves a gap in the HR window. `sensor_task` runs at priority 8, above the WPA2 supplicant (7), so enterprise association no longer starves the PPG read. See `docs/MAX30102_OVF_INVESTIGATION.md`.
- LVGL + Wi-Fi + BLE are all linked; the image is ~1.80 MB with ~14% of the 2 MB app partition free (see §4). Watch RAM when adding features: DRAM is at 58.9%.
- The LVGL flush and sensor reads share the I2C bus; an `I2cBus` mutex serializes them.
- The display alone runs at `kDisplayI2cFreqHz` (1 MHz) because a full-frame
  flush is ~1 KB and sets the UI frame-rate ceiling; the BNO055 and MAX30102
  keep `kI2cFreqHz` (400 kHz) on the same bus, which the IDF master handles per
  device. 1 MHz is above the SSD1306 datasheet limit (400 kHz): measured
  ~11 ms/frame vs ~25 ms at 400 kHz with no NAKs over 50 consecutive flushes,
  but it is an overclock — drop to 400–700 kHz if the panel ever glitches.
- `esp_health` is a **static/low-motion** HR algorithm kept only for `ALG_BPM` comparison logging; live `BPM` now comes from `core/ppg_signal`'s IMU-assisted spectral `HrTracker`, which still needs on-arm exercise validation.
- The bicep contact threshold is currently `3000` (raw IR). The Arduino finger demo used `12000`; tune for the actual strap/site.
- HR needs ~8–10 s of continuous contact before BPM appears.
- The RPE screen queues `activity.rpe` for the next frame; a long `V` toggles the resting flag uploaded on every frame.
- The cue/mode mapping is demo behavior, not final product behavior.
- `activity` always carries the last explicitly cut window (`reps`/`intensity`/`quality`/`alg` when worn and gated); `hr`/`zone` still come from the latest `SensorStore` snapshot.
- The perfusion index is now the detrended 3 s pulse strength, but its
  threshold (`kPpgMinPerfusionPermille`) is a starting guess until tuned on
  the arm; treat the contact state as advisory until then.

---

## 10. Verification status

| Check | Result |
| --- | --- |
| `idf.py build` for esp32c3 | ✅ pass, no warnings |
| `idf.py size` | ✅ 1,801,776 bytes; DRAM 58.9%; 14% of the app partition free |
| Host test (`test/clock_test.cpp`) | ✅ mapping, slew, step, RTT reject, boot id |
| Host test (`test/activity_test.cpp`) | ✅ intensity, active fraction, worn gating, window cut, rep counting + period gate + confidence, quality subscores (30 cases) |
| Host test (`test/plot_test.cpp`) | ✅ IR-trace normalisation for the Home HR plot |
| Host test (`test/ui_model_test.cpp`) | ✅ pager/list/cursor, chord/lock/wake, dim/sleep, RPE, call confirm/send/ack/fail/undo, urgent replacement, alert priority/dismissal |
| Boot on connected C3 Super Mini | ✅ |
| USB Serial/JTAG telemetry | ✅ |
| `boot_id` + build-timestamp clock | ✅ observed (`boot_id=0x…`, plausible epoch) |
| SSD1306 init | ✅ `0x3C` |
| LVGL task | ✅ starts, no watchdog; composes from `SensorStore` |
| BNO055 init | ✅ `0x28` |
| MAX30102 init | ✅ `0x57` |
| MAX30102 raw red/IR data | ✅ visible in telemetry |
| MAX30102 skin-contact detection | ⚠️ perfusion gate works; the IR threshold is still tuned for a finger |
| Buttons / mode switching | ✅ IRQ verified: `isr=13 dispatch=13`, down/up/long events |
| OLED visual content | ❌ not yet confirmed |
| BNO055 any-motion IRQ | ✅ `isr=245 dispatch=245` while moving, no drops |
| BNO055 app hook | ✅ `APP: sensor irq any-motion` events, no drops |
| BNO055 live data in IMU mode | ⚠️ polled at 25 Hz; data-ready INT unavailable (SW 3.8) |
| MAX30102 INT | ✅ `PPG_RDY` at ~25 Hz (`isr=224` over 20 s, no drops) |
| MAX30102 FIFO drain | ✅ 25–26 samples/s sustained; `OVF_COUNTER` ignored; one-second telemetry stays continuous across an enterprise association (sensor task priority 8) |
| HR BPM | ⚠️ needs sustained contact; smoothed and restarted on contact jumps (host-tested), on-arm accuracy still to validate |
| Perfusion index | ⚠️ detrended 3 s pulse strength (host-tested); threshold not yet tuned on the arm |
| BLE advertising + GATT | ✅ `MacroBand-BLE`, MTU 247, value handle resolved |
| BLE relay frames | ✅ 4 frames / 20 s at `hr` values from the sensor |
| BLE fallback | ✅ starts after Wi-Fi resolves; host connect, time-status read, 12-byte time write (only when needed), 3 frames received |
| BLE command path | ⚠️ built, not yet hardware-tested: framed `command` (`set_zone`/`set_exercise`/`set_block`/`cue`), `command_ack` notification |
| Activity window cut + baseline | ⚠️ built, host-tested: explicit cut per frame, Diagnostics peek never cuts, NVS per-exercise baseline; on-target rep/quality accuracy still to validate against labelled data |
| Home IR plot | ⚠️ built (`core/plot`, 2.56 s pulse trace at 25 Hz with beat marks on Home 1), not yet visually confirmed on the panel |
| UI M3–M5 | ⚠️ built, not yet visually confirmed on the panel |
| Wi-Fi association | ✅ `eduroam` WPA2-Enterprise (PEAP/MSCHAPv2), DHCP + SNTP; occasional RF-driven retries at -70 to -84 dBm |
| Local time zone lookup | ✅ `NET: timezone: America/Toronto (UTC-05:00)`; status clock and `TZ` row are local |
| IRQ path | ✅ active; buttons and PPG verified, no task watchdog |
| Power bank runtime | ❌ not tested |
| Server/protocol integration | ⚠️ relay targets a local Azrust on port 3000; frames/commands/acks are wired, hardware run pending |

---

## 11. How to build and flash

```bash
source ~/.espressif/tools/activate_idf_v6.1.sh
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

The connected board currently enumerates as `/dev/cu.usbmodem1301` on this machine.

---

## 12. Recommended next steps

1. **Frame ring buffer + acks**
   - Fixed ring of 720 frames in RAM, `ack` frees `seq <= acked`, overflow drops
     oldest and leaves a gap. Shared by the BLE and Wi-Fi paths.
2. **Exact window boundaries**
   - The cut is explicit; align `ts` to a `dur` boundary of the synced clock
     instead of sampling at send time; a clock step restarts the window.
3. **Activity validation + Home page 3**
   - On-target rep-count agreement (±1 vs video labels), quality good/check
     agreement, half-ROM sensitivity, and the table-vs-body no-count cases from
     [`ACTIVITY_SCORING.md`](ACTIVITY_SCORING.md) §11. Then surface the live
     numbers on Home page 3 (today only the wire, dashboard, and Diagnostics
     Activity page show them).
4. **Server fields for call/rest**
   - Done: Azrust latches `activity.request` and renders `activity.resting`.
     Remaining: instructor ack loop on the band side if the protocol adds one.
5. **Wi-Fi hardening**
   - The eduroam association is verified (`docs/WIFI_ENTERPRISE_BRINGUP.md`).
     Remaining work: turn off `kScanOnBoot` after bring-up, add
     `esp_eap_client_set_domain_name()` hostname pinning, and re-test after
     GlobalSign rotates the RADIUS certificate chain. Raise
     `kWifiMaxTxPowerQdbm` to 10 dBm (40) only if range suffers.
6. **Perfusion index threshold**
   - The detrended 3 s pulse strength is in (`core/ppg_signal`); tune
     `kPpgMinPerfusionPermille` on the arm strap.
7. **Tests**
   - Host tests for `SensorStore` staleness, frame encoding, ring/ack, zone
     hysteresis; a fake server for the relay.

---

## 13. Git status

Run `git log -1 --oneline` and `git status` for the live state; this section is not a mirror of the index.

At the time of this revision the tree carries the activity work on top of M3–M5:
per-window ENMO/reps/quality aggregation with the exercise-name period gate,
the per-exercise NVS baseline, the explicit frame-time window cut, the
Diagnostics Activity page that peeks the last closed window, the Home IR plot,
and `set_block` handling — plus the M3–M5 RPE/call/resting state machines,
full-screen alerts with dim/sleep, protocol commands/acks and the framed BLE
relay. Earlier feature sets (sensor state store + display/task split,
clock/`boot_id`, the Wi-Fi station path, the BLE relay transport with its host
tools, and the 4 MB partition layout) are included in the same tree.

Live overrides in this checkout (uncommitted, local-only): `kEnterprise = false`
in `main/config/net_config.hpp` for non-enterprise testing, and in
`tools/ble_relay.py` the 128-bit string form of the `0xFFF0`–`0xFFF5` UUIDs plus
an explicit `macroband-relay/0.1` User-Agent for Cloudflare-fronted servers.

`build/`, `managed_components/`, `.venv/`, and `main/config/secrets.hpp` are
gitignored. `dependencies.lock` and `tools/uv.lock` must be committed with
`main/idf_component.yml` and `tools/pyproject.toml` respectively.

---

## 14. References

- `docs/BAND_PIN_DEFINITIONS.md` — pin map and Super Mini board notes.
- `docs/BAND_ISR_ARCHITECTURE.md` — interrupt/event design, decisions, implementation map.
- `docs/IRQ_BUS_INVESTIGATION.md` — parked IRQ-bus failure and restoration checklist.
- `docs/WIFI_ENTERPRISE_BRINGUP.md` — eduroam/WPA2-Enterprise bring-up, reason 210, CA-chain rules.
- `docs/MAX30102_OVF_INVESTIGATION.md` — PPG FIFO overflow, `OVF_COUNTER` errata, task priorities.
- `docs/ACTIVITY_SCORING.md` — ENMO intensity, rep detection, quality subscores, gates, validation criteria.
- `docs/MacroBand UI & Interaction Design.md` — the on-band UI specification.
- `docs/UI_ALIGNMENT_PLAN.md` — staged UI alignment, screens, placeholders.
- [Product Design](https://github.com/uwaterloo-ece198-2026-macroharder/azrust/blob/main/docs/Product%20Design.md) — product requirements.
- [Server Client Data Protocol](https://github.com/uwaterloo-ece198-2026-macroharder/azrust/blob/main/docs/Server%20Client%20Data%20Protocol.md) — frame/message/transport contract.
- [Data Protocol v3 Delta](https://github.com/uwaterloo-ece198-2026-macroharder/azrust/blob/main/docs/Data%20Protocol%20v3%20Delta.md) — `battery`, `activity.rpe`, `activity.resting`/`activity.request`.
- [Server API Specification](https://github.com/uwaterloo-ece198-2026-macroharder/azrust/blob/main/docs/Server%20API%20Specification.md) — device endpoints and commands.
