# MACROBAND

> **The holy MACROBAND.**

The firmware for the wearable that goes with MacroBand. It is a real,
working (about to work) ESP32-C3 band — but please do not confuse it with a medical device, a shipping product, or a serious company.

---

## What it is

A small fitness band firmware for the **ESP32-C3 Super Mini**:

- 128×64 SSD1306 OLED with an LVGL UI
- Three push buttons (`V` scroll/next, `O` select, `<` back/next)
- BNO055 9-axis IMU
- MAX30102 heart-rate / SpO₂ sensor
- Two status LEDs and a passive piezo buzzer
- Deferred GPIO interrupt bus for buttons and sensors
- BLE relay transport (protocol §5), started when Wi-Fi resolves (connected or 3 failed attempts)
- USB Serial/JTAG console for logs and telemetry

It boots, starts the LVGL UI, reads the sensors, and runs the buttons on
interrupts. It tries Wi-Fi first (3 attempts), then brings up the BLE relay
whether the station associated or gave up; when Wi-Fi failed, it retries every
5 minutes. Wi-Fi supplies time; frames go over BLE to a host relay every 5 s.
The M3–M5 UI (RPE, call/urgent/resting, alerts, dim/sleep), server commands,
HR-zone logic and the relay command/ack path are implemented. The 5 s window
aggregation (reps, quality) is implemented too and readable on the band under
Menu → Diagnostics → Activity; the frame ring buffer and the WebSocket
transport are still to come.

---

## Hardware

| Front | Back |
| :---: | :---: |
| ![MacroBand assembled enclosure — front](hardware/enclosure/enclosure-front.jpg) | ![MacroBand assembled enclosure — back](hardware/enclosure/enclosure-back.jpg) |

*Assembled 3D-printed prototype housing **Board1**: front cutouts for the 128×64 OLED, three tactile buttons, dual status LEDs, and piezo buzzer grille; wrist-facing cutouts for the MAX30102 PPG sensor and BNO055 IMU.*

| Part | Role |
| --- | --- |
| ESP32-C3 Super Mini | MCU, native USB |
| SSD1306 128×64 | Display, I²C `0x3C` |
| BNO055 | IMU, I²C `0x28`/`0x29` |
| MAX30102 | PPG / HR, I²C `0x57` |
| 3× push buttons | GPIO 7 / 5 / 6, active-high |
| 2× LEDs | GPIO 2 / 3, active-high |
| Passive piezo | GPIO 4, LEDC 2.7 kHz |

- Pin map and board caveats: [`docs/BAND_PIN_DEFINITIONS.md`](docs/BAND_PIN_DEFINITIONS.md)
- PCB sources, board variants, enclosure notes, and fabrication guide: [`hardware/README.md`](hardware/README.md)
- 3D-printable enclosure STLs, renders, and photos: [`hardware/enclosure/`](hardware/enclosure/)

---

## Build and flash

Requires **ESP-IDF v6.1** and an ESP32-C3 Super Mini. The exact activation, build, flash, and monitor commands live in [`AGENTS.md`](AGENTS.md#2-environment-and-commands).

---

## Controls

The band follows the interaction spec ([`docs/MacroBand UI & Interaction Design.md`](docs/MacroBand%20UI%20&%20Interaction%20Design.md));
the alignment status is in [`docs/UI_ALIGNMENT_PLAN.md`](docs/UI_ALIGNMENT_PLAN.md).

| Button | Action |
| --- | --- |
| SW1 / GPIO7 (`V`) | Scroll down; on Home, next page |
| SW2 / GPIO5 (`<`) | Back/cancel; next page on Home |
| SW3 / GPIO6 (`O`) | OK; opens the menu |
| SW1 + SW2 during boot | Hold for 800 ms on the splash logo to disable Wi-Fi for this boot |

Home has four pages: heart rate (value + zone word plus a 4 s IR-trace plot),
assignment, reps, status. The assignment, zone word, RPE and alerts have real
producers now; Home page 3 (reps/quality) still shows placeholders — the live
numbers are on the wire and under Menu → Diagnostics → Activity. The band and
participant identifiers, BLE peer, re-pair and brightness remain placeholders
until their producers exist. The
previous debug screens move under Menu → Diagnostics in M2.

---

## Reading the activity screen

`Menu → Diagnostics`, then `O` four times, opens `# Act`. It shows the **last
closed 5 s window** — the same numbers the frame builder just shipped, so it
answers "what did the server get", not "what is the filter doing right now".
A new window lands every 5 s, and opening the page copies the closed window
instead of cutting one, so it can never shorten the window the frame carries.

```
# Act 5/5
 Worn          +
 Int        0.62
 Active     0.45
 Reps          7
 Qual   80/55/78
 Gate      Lower
```

| Row | Meaning | Scale |
| --- | --- | --- |
| `Worn` | The window passed the off-body test (enough motion, gyro above ~10 °/s, or HR contact). `-` means the band is on a table or in a bag, and the frame omits every metric below | `+` / `-` |
| `Int` | Intensity: mean ENMO over the window, deadbanded by the quiet baseline and squashed as `(ENMO − 0.010 g) / 0.12`, clamped | 0 = still, 1 ≈ 0.13 g ENMO |
| `Active` | Active fraction: share of samples moving above the strap-adaptive floor. Deliberately not derived from ENMO, so it keeps answering "was there movement at all" | 0.00–1.00 |
| `Reps` | Reps that **completed inside this window**, after the period gate. Per window, never cumulative — the server sums | count |
| `Qual` | Consistency / RoM / Smoothness, in the frame's order. Each 0–1 rendered as 0–99 (1.00 reads `99`) | 0–99 each |
| `Gate` | The rep gate the assignment resolved to: lower-body names accept a 1.2–6.0 s period, upper-body 0.8–5.0 s, anything else 0.8–6.0 s, `Off` never counts | `Off` / `Lower` / `Upper` / `Gen` |

The three quality subscores are not the same question:

- **Consistency** — rep-to-rep steadiness in amplitude, tempo and waveform
  shape; the weakest of the three dimensions decides the score. Needs no
  calibration, because "similar to the last rep" is self-referential.
- **RoM** — median rep amplitude against the participant's own stored baseline
  `A0`: 1.00 is their full range, 0.50 is about three-quarters of it, 0.00 is
  about half.
- **Smoothness** — waveform curvature against the stored baseline `R0`; jerky
  reps score low, a smooth sine scores near 1.

The band sends **no aggregate**: the server takes the geometric mean of the
three for the dashboard's single quality meter, so a window reading
`80/55/78` shows about `0.70` there.

`Qual` only appears when every gate passes — an exercise assigned, a baseline
for it, at least 3 reps in the last 20 s, both rep counters agreeing, and the
window worn. So a blank `Qual` beside real reps almost always means "no
baseline yet", not a broken sensor. The rows read `--` until the first window
closes after an assignment change.

Definitions and tuning: [`docs/ACTIVITY_SCORING.md`](docs/ACTIVITY_SCORING.md)
(§4 volume, §5 reps and gate, §6 quality, §6.4 gates).

---

## Host tools

Python tools for the BLE relay live in `tools/` and are managed with `uv`:

```bash
cd tools && uv sync
cd tools && uv run ble_scan.py MacroBand   # is the band advertising?
cd tools && uv run ble_relay.py            # band frames <-> local server
```

See [`tools/README.md`](tools/README.md).

---

## Third-party services

The band calls these external services at runtime. Every call is best-effort: a
failure never blocks sensing or the UI.

| Service | Endpoint | Protocol | Used for | On failure |
| --- | --- | --- | --- | --- |
| ip-api (geolocation) | `http://ip-api.com/json/?fields=33615871` | HTTP GET | Local time-zone offset for the status clock and the Diagnostics `TZ` row | Clock stays on UTC; retried every 15 s |

### ip-api

- Looked up after `IP_EVENT_STA_GOT_IP`, then refreshed every 6 h so a DST
  change is picked up while the band stays online.
- Only `offset` (seconds from UTC) and `timezone` (IANA name) are used. The
  request carries no device identifier or credentials; the provider sees the
  egress IP of the network the band is on (a campus NAT resolves to the campus
  location).
- The free tier is HTTP-only and rate-limited to ~45 requests/minute; the
  firmware makes one request per association plus one every 6 h.
- Configured in `main/config/net_config.hpp` (`kIpInfoUrl`, `kIpInfoRetryMs`,
  `kIpInfoRefreshMs`); the offset is stored in `main/app/time_zone.*`.
- A boot with no Wi-Fi path (no credentials or the SW1+SW2 splash chord) makes
  no lookup; its clock stays on UTC. If the BLE relay supplied the clock and
  offset, the lookup is skipped as well.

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
- [`docs/WIFI_ENTERPRISE_BRINGUP.md`](docs/WIFI_ENTERPRISE_BRINGUP.md) — the
  eduroam/WPA2-Enterprise bring-up and the CA-chain requirement.
- [`docs/MAX30102_OVF_INVESTIGATION.md`](docs/MAX30102_OVF_INVESTIGATION.md) —
  the PPG FIFO overflow, the `OVF_COUNTER` errata, and the task-priority fix.
- [`docs/MacroBand UI & Interaction Design.md`](docs/MacroBand%20UI%20&%20Interaction%20Design.md)
  — the on-band UI specification.
- [`docs/UI_ALIGNMENT_PLAN.md`](docs/UI_ALIGNMENT_PLAN.md) — how the firmware
  aligns with that spec, including placeholders for missing producers.
- [`docs/ACTIVITY_SCORING.md`](docs/ACTIVITY_SCORING.md) — per-window ENMO
  intensity, rep detection, quality subscores, gates, and validation criteria.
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
| Wi-Fi (eduroam) | ✅ association, DHCP, SNTP, local time zone |
| BLE relay | ✅ starts after Wi-Fi resolves; Wi-Fi retried every 5 min |
| 5 s frame emission | ✅ over BLE (Wi-Fi frame transport pending) |
| Frame ring buffer / acks | ⚠️ ack parsed; no retransmit ring |
| Server commands / zones / RPE value | ✅ `set_zone`, `set_exercise`, `set_block`, `cue`, `command_ack` |
| Activity scoring (reps / quality) | ✅ on the wire; readable under Menu → Diagnostics → Act |

See `docs/REPO_STATUS.md` for the full picture.

---

## License

MacroBand is released under the **GNU General Public License v3.0** (GPL-3.0).
The full text is in [`LICENSE`](LICENSE).

In short: you may use, study, modify, and redistribute this firmware, including
commercially, as long as derivative works carry the same license and ship their
source. It comes with no warranty, which fits a prototype that is not a medical
device.

---

Last update: Dec. 2, 2026
