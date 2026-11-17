# MacroBand UI Alignment Plan

Source spec: [`MacroBand UI & Interaction Design.md`](MacroBand%20UI%20&%20Interaction%20Design.md) (draft v0.1)
Status: M0–M5 implemented; the band-side protocol hooks are live, and the
current Azrust server latches `activity.request` and renders
`activity.resting` (see `Azrust/src/live.rs`, `Azrust/src/dashboard.rs`,
`Azrust/docs/Data Protocol v3 Delta.md`).

This plan maps the current on-band UI to the interaction spec and marks every
feature that has no producer yet as an explicit placeholder. Sensing, the data
protocol, and the server/dashboard are out of scope.

---

## 1. Resolved decisions

| Item | Decision |
| --- | --- |
| Button map | `V` = SW1 (GPIO7, manager index 0), `O` = SW3 (GPIO6, index 2), `<` = SW2 (GPIO5, index 1) |
| Button semantics | `V` scrolls down (list position), `O` = OK / select / acknowledge, `<` = cancel/back and "next" on horizontal pagers |
| Home paging | Home has nothing to scroll, so both `V` and `<` advance to the next page |
| Long press | single threshold **1.5 s** for every long action and combo |
| Dev screens | reachable from the menu as **Diagnostics**; 5 pages (IMU, Oximeter, LED test, System, Activity), `O` advances the page (wrapping), `<` backs out, `V` scrolls rows, list-style |
| Font | unchanged: UNSCII 8, 16 characters per line |
| Battery | placeholder `--%` (no gauge in hardware) |
| Zone state | live from `set_zone`: zone word/arrow on Home 1, over-zone alert + cue; `--` only until the first zone arrives |
| Alerts | full-screen inverted: new assignment, above zone, link lost, low battery, signal weak — all with real producers |

### 1.1 Physical mapping

| Logical | Silkscreen | GPIO | `ButtonManager` index |
| --- | --- | --- | --- |
| `V` (down) | SW1 | GPIO7 | 0 |
| `<` (cancel / next) | SW2 | GPIO5 | 1 |
| `O` (OK) | SW3 | GPIO6 | 2 |

### 1.2 Gesture table (adopted)

| Gesture | Action | Notes |
| --- | --- | --- |
| Short `V` | Move down one row (wraps); on Home, advance to the next page | Home has no scrolling, so `V` pages |
| Short `O` | OK: select, acknowledge, open menu | |
| Short `<` | Cancel/back; on Home, advance to the next page | Direction matches the left-pointing icon; Diagnostics pages with `O` and uses `<` to leave |
| Long `V` | Toggle "I'm resting" | Uploaded as `activity.resting` on every frame; the server renders it and suppresses the idle penalty |
| Long `O` | Call instructor | State machine + upload on the carrying frame (`activity.request: "call"`); 5 s undo, 10 s retry, `Delivered` on the frame ack |
| Long `<` | Cancel pending request, return Home | |
| `O`+`<` held | Force-disconnect Bluetooth (with confirmation) | Blocked during a session (session state is a placeholder) |
| `O`+`V` held | Feeling unwell / urgent | Same states as call, different copy |
| `<`+`V` held | Lock / unlock the screen | |
| Hold `<` at power-on | Pairing/setup (staff) | Placeholder: logs only |
| All three 5 s | Clear pairing and reset settings (staff) | Placeholder: logs only, no-op |

Chord precedence: a single long press is not emitted while a second button joins
within the chord window; the chord resolves first, then the single-long
candidate is dropped. Without this, long `O` fires before `O`+`<` can exist.

---

## 2. Current state and gaps

| Spec area | Today | Plan |
| --- | --- | --- |
| Three buttons, short/long/combo | chord engine, 1.5 s threshold, wake-only press, 5 s undo on requests | done |
| Home pages (4) | pager + fixed layout | done |
| Status bar (clock / BT / Wi-Fi / battery) | HH:MM clock, inverted link badges, battery slot only when known | done |
| Heart rate screen (value + word, IR plot) | Line 1 is `<bpm> <zone word>` (`120 bpm OK`; `--` until the zone arrives); an `lv_canvas` polyline below plots the last 2.56 s of the smoothed pulse (every sample, inverted so beats point up), scaled with the extremes trimmed, with a tick above each detected beat, so signal presence is glanceable | done |
| Assignment / reps / quality | assignment + target from `set_exercise`; reps/quality/intensity live on the wire and on Diagnostics → Activity, Home page 3 still a placeholder | assignment done, Home 3 pending the composer binding |
| Menu (7 rows) | list with navigation; RPE/call/resting are real | done |
| RPE 1–10 | local selection, `activity.rpe` upload | done |
| Call / urgent / resting | local state machine, 5 s undo, retry; upload rides `frames` | band-side done; server interpretation pending |
| Alerts (inverted) | assignment, above zone, link lost, low battery, signal weak | done |
| Sleep / lock / wake-only press | dim 20 s, panel off 30 s, V+< lock | done |
| Press progress + threshold tick | held-button progress + 20 ms tick | done |
| Hint line | one slot per physical button on every screen | done |
| Icons | none | 4 bitmaps, text fallback |
| Buzzer patterns / rate limit | assignment 2 beeps, over-zone 30 s / 4 repeats, call-ack, send-failed | done |
| Dev screens | under Menu → Diagnostics | done |

---

## 3. Navigation model

Three navigation modes share the same three buttons:

- **Pager** (Home, Diagnostics): on Home `<` advances one page and `V` does the
  same because there is nothing to scroll; the hint bar reads, left to right,
  `V:Pg | O:Menu | <:Pg`. Diagnostics is a pager of lists: `O` advances the page
  (wrapping), `V` scrolls rows inside the current page, and `<` backs out to the
  Menu; hint `V:Dn | O:Pg | <:Bk`. Changing page resets the row cursor (the LED
  page opens on the running pattern), and the screen always reopens on page 1.
- **List** (Menu, Home page 4, each Diagnostics page): `V` moves the selection
  down (wrapping), `O` activates the selected row, `<` backs out.
- **Temporary** (RPE, call, alerts, settings sub-screens): explicit blocks with
  their own hint line.

### 3.1 Screen inventory

The hint bar has one slot per physical button (`V` left, `O` centre, `<` right),
so the text lines up with the keys:

| Screen | Type | Content | Hint bar: `V` / `O` / `<` |
| --- | --- | --- | --- |
| Home 1 | fixed | HR value + zone word/arrow, assignment line | `Pg` / `Menu` / `Pg` |
| Home 2 | fixed | assignment and target | `Pg` / `Menu` / `Pg` |
| Home 3 | fixed | reps and quality | `Pg` / `Menu` / `Pg` |
| Home 4 | fixed (M2) | band no., participant, BT, Wi-Fi, battery, HR quality | `Pg` / `Menu` / `Pg` |
| Menu | list | 7 rows (below) | `Dn` / `OK` / `Bk` |
| RPE | temporary | value 1–10 + word | `+` / `OK` / `-` |
| Call / Urgent | temporary | hold / sent / ack / failed states | per state |
| Connection | list | band no., BT state, peer | `Dn` / `OK` / `Bk` |
| Settings | list | buzzer on/off, brightness | `Dn` / `OK` / `Bk` |
| About | fixed | version, band number | — / — / `Bk` |
| Diagnostics | pager + lists | 5 pages (IMU, Oximeter, LED test, System, Activity) | `Dn` / `Pg` / `Bk` |
| Alert | inverted | assignment, above zone, link lost, low battery, signal weak | — / `OK` / — |

Slot widths are fixed (5 / 6 / 5 glyphs) so the three never collide; an empty
slot is simply blank (About has no `V` or `O` action).

Menu rows:

1. Rate effort
2. I'm resting (`+` = resting on, `-x` = off)
3. Call instructor
4. Connection
5. Settings
6. About
7. Diagnostics

Diagnostics pages (all list-style, `O` advances the page, `V` scrolls):

1. **IMU** — yaw, roll, pitch, temperature, calibration status
2. **Oximeter** — BPM, raw IR, contact state, perfusion index
3. **LED test** — pattern list (`Alt`, `Strobe`, `Solid`, `Off`); `V` selects
   and applies immediately (the cursor *is* the running pattern, no confirm step)
4. **System** — battery (including `--` when unknown), BT, Wi-Fi, clock, time source (`Wi-Fi`/`BLE`/`--`), UTC offset, last ack seq (`--` until the first ack)
5. **Activity** — the last closed 5 s window, i.e. the numbers the server just
   received: worn flag, intensity, active fraction, reps, quality
   (consistency/RoM/smoothness as `NN/NN/NN`), rep gate (`Off`/`Lower`/`Upper`/
   `Gen`). Rows read `--` until the first window closes after an assignment
   change, and `Qual` stays `--` while §6.4 withholds it (usually no baseline
   yet). The page copies the closed window; it never cuts one, so it cannot
   shorten the window the frame builder ships.

---

## 4. Placeholder catalogue

Placeholders are rendered, never blank, and never look like an error.

| Location | Missing feature | Shown |
| --- | --- | --- |
| Status bar | Wi-Fi absent in relay builds | `Wi` badge stays non-inverted |
| Status bar | battery gauge absent | battery slot hidden; Diagnostics Sys shows `BAT --` |
| Home 1 | zone configuration | `HR --` plus zone word `--`, no arrow |
| Home 1 / 2 | assignment source | `No assignment` |
| Home 3 | reps/quality aggregator | `-- reps`, `Not tracking` |
| Home 4 | band number / participant code | `Band ----`, `P ----` |
| Home 4 | Wi-Fi state | `Wi -` |
| Menu 3 | outbound request path | state machine runs; `activity.request` rides the carrying frame and the server latches it until an instructor acks |
| Menu 4 | pairing stack | row reads `Re-pair N/A`; activating it logs only |
| Menu 5 | brightness control | `Brightness N/A` (buzzer mute is real) |
| Menu 6 | band number | `Band ----` |
| Menu 4 → Connection | peer name | `Peer ----` |
| RPE | server submission | value stored and sent as `activity.rpe` (server ingests it) |
| Resting | upload | flag toggles and `activity.resting` rides every frame; `RESTING` in task line; server renders it |
| Alerts | low battery / signal weak producers | local battery/HR quality; no fuel gauge on the current board |
| Staff gestures | pairing / factory reset | log only |

Conventions: `--` for unknown numbers, `----` for unknown identifiers, `No link`
/ `N/A` / `Unset` for missing producers. Link marks: `+` up, `-` down or
absent, `?` unknown.

---

## 5. Architecture

New modules:

| File | Responsibility |
| --- | --- |
| `main/core/ui_model.hpp/.cpp` | Pure state machine, no ESP headers: screen stack, pager/list selection and scroll, RPE, call/resting/alert state, lock/sleep, undo window. `uiHandle(state, input, nowMs) -> UiAction`. Lives in `main/core` so the host test links it without ESP-IDF. M1 implements the Home pager, lock/unlock, long/combo mapping and sleep. |
| `main/app/band_protocol.hpp/.cpp` | Command/ack ingress, frame assembly, and the upload queue (resting, RPE, call/urgent). Uses cJSON; runs from the NimBLE host task and the frame task. |
| `main/app/fitness_zone.hpp` | Local below/in/above classification from `UiStatus` zone bounds and a fresh HR reading, shared by the composer and the frame builder. |
| `main/app/ui_status.hpp/.cpp` | `UiStatus`: BT/Wi-Fi link state from `ble_service`/`net_task`, plus the band number, participant code, assignment, target reps, zone bounds and last ack seq. Battery stays in `SensorStore`. |
| `main/app/ui_icons.hpp` | 8×8 1-bit BT, Wi-Fi, heart, warning bitmaps. |
| `main/config/ui_config.hpp` | Layout rows, timings (1.5 s long press, sleep/undo/alert dwell), button indices, hint copy, placeholder tokens. |

`UiFrame` is declared in `drivers/display_ui.hpp` so the driver never includes
an app header.

Modified modules:

| File | Change |
| --- | --- |
| `main/drivers/display_ui.*` | Composer fills `UiFrame`; four region labels plus one per list row (the selected row is an inverted band); hold bar; invert style; only changed regions are pushed; contrast for dim/off. |
| `main/irq/app_event.hpp`, `main/drivers/button.*` | `Combo` event with a button bitmask, hold progress, 1.5 s threshold, 250 ms chord window. There is no `Wake` event: the button driver cannot see sleep, so wake is a UI-model state. |
| `main/app/band_app.cpp` | Event router: `AppEvent -> UiInput -> UiModel`, sleep/dim tick, `UiAction` dispatch, `BandUiState` mirror, threshold tick cue, alert producers, protocol notices. |
| `main/app/ble_service.cpp` | GATT relay: framed `frames`/`command_ack` notifications, chunked `ack`/`command` writes, time characteristic. |
| `main/app/band_ui.hpp` | `BandUiState` stays as the one-way mirror the composer reads (`home_page`, `screen`, `list_index`, `list_top`, `diag_page`, `led_pattern`, `hold_percent`, `asleep`, `locked`, `buzzer_on`); the authoritative state is `UiState` in `main/core`. |
| `main/app/screen.cpp` | Compose the four regions per screen; keep it a pure formatter. |
| `main/drivers/cue.*` | Tick, call sent/failed, assignment (2 beeps), over-zone with 30 s limit, ~2 kHz pitch. |
| `main/app_main.cpp` | Construct and wire `UiModel`, `UiStatus`, new `BandApp` inputs. |
| `main/CMakeLists.txt`, `test/ui_model_test.cpp` | New source + host test. |
| `docs/REPO_STATUS.md`, `docs/BAND_ISR_ARCHITECTURE.md` | Status rows and implementation map. |

Data flow:

```
buttons -> AppEvent -> BandApp -> ui_model (pure) -> UiFrame -> DisplayUi
                                     |
                                     +-> UiAction -> cue / UiStatus / (future) BLE sender
sensors -> SensorStore ----------------^
ble/net -> UiStatus -------------------^
```

`ui_status` is one `LockedField` so the composer sees a consistent snapshot; the
sensor and UI paths stay decoupled as today.

---

## 6. Rendering

- Regions per spec: status bar rows 0–9, body 12–55, hint line 56–63.
- Nine LVGL labels: status, main, task, one hint slot per button (V left,
  O centre, `<` right) and one per list row; alerts use a white background with
  black text (inverted).
- Font stays UNSCII 8 → 16 characters per line. Assignment text is capped at
  16 characters and each hint slot at 5 / 6 / 5 glyphs; longer text is
  abbreviated, not wrapped.
- Heart-rate number uses UNSCII 8 for now; the layout reserves the main band so
  a larger face can be enabled later without moving regions.
- Icons: 8×8 bitmaps in flash once drawn; text tags (`BT`, `Wi`) are the
  fallback for the first milestone.
- Compose at 5 Hz, but only push regions that changed, so a static screen does
  not flush 1 KB over I²C every 200 ms.
- List screens show three rows at a time, each in its own label so the cursor
  is an inverted band (white background, black text) rather than a text marker.
  Row text therefore gets the full width up to the scrollbar column. The
  selected row is kept inside the window by scrolling `list_top`. The task line
  carries the screen title, and on Diagnostics it also shows the page number
  and, on the LED page, the applied pattern. The composer clamps a cursor/top
  mirrored from a different screen, so a torn read cannot blank the body;
  `UiFrame.selected_row` is `-1` when there is no cursor.
- Scrollable lists draw a 4 px scrollbar on the right edge of the body and task
  area (rows 12–53, the four middle text lines). The track has a 1 px border,
  leaving a 2 px thumb: its height is `max(4, 40 × visible / rows)` px inside the
  40 px inner track, and its offset maps the first visible row across the
  remaining travel. A 1 px black gutter separates it from the row bands, the bar
  is hidden when every row fits, and row labels stop at 123 px so a selected band
  cannot touch the track. `UiFrame.scroll_top` / `scroll_count` carry the input.
- Diagnostics key/value rows keep the key left-aligned and right-align the value
  against the last list column (15 glyphs, keeping the scrollbar gutter clear),
  so values line up even when the keys differ in width.
- Burn-in: dim (contrast) and blank after the sleep timeout, plus a small
  periodic offset of static text once the base UI is stable.

---

## 7. Input engine

- `kButtonLongPressMs` is 1500 (replacing 900); `kButtonChordWindowMs` is
  250.
- `ButtonManager` keeps debounce and emits `Down`/`Up`/`Long` plus `Combo`
  (button bitmask). It does **not** emit `Wake`: sleep is UI state, so the
  wake-only press is handled in `ui_model`. Hold progress is exposed as
  `holdPermille(i)` for the composer.
- Chord handling: on `Down`, start a chord window (250 ms). If a second button
  goes down inside it, suppress the single-long candidate and wait for the
  chord's 1.5 s threshold. Otherwise the single-long fires at 1.5 s.
- Short presses resolve on release (`pending_mask` in `UiState`), not on press,
  so a `V`+`<` chord cannot page before it locks. A `Long` or `Combo` consumes
  the pending short press.
- Wake behavior: the first press while asleep only wakes the screen; if the same
  button is still held, its long press (or chord) still counts, and a second
  button of that hold does not also turn the page.
- Sleep: `uiTick` blanks the frame after 30 s without input. M1 clears the frame
  only; dim and panel-off stay in M4.
- Threshold tick: one very short buzzer tick when a 1.5 s threshold is reached.
- Lock: navigation keys are ignored while locked; `<`+`V` held unlocks.
- Lists: `V` moves the cursor down and wraps, scrolling the window to keep it
  visible; `O` activates; `<` pops one level. Each screen keeps its own cursor,
  so returning to the Menu restores the row that opened the sub-screen. Opening
  a sub-screen starts it on row 0. On Diagnostics, `O` advances the page and
  `V` only moves the cursor; a page change resets that page's cursor, except
  the LED page, which opens on the pattern that is already running.

---

## 8. Cues

| Event | Pattern | Notes |
| --- | --- | --- |
| New assignment | two short beeps | producer is `set_exercise` / `cue assignment` |
| Above zone | three short beeps | at most once per 30 s, capped at 4 repeats, reset when in/below zone |
| Call acknowledged | one clear high beep | currently means the server acked the carrying frame (delivery), not a human ack |
| Send failed | one long low beep | used by request timeout and no-link failures |
| Long-press threshold | one very short tick | replaces haptics |
| Above zone / low battery | keep LED masks | LEDs remain a bring-up aid, not a spec signal |

Pitch is 2 kHz (spec proposal). The passive piezo has no volume control;
Settings exposes on/off only. Over-zone, low-battery and send-failed cues are
safety cues and stay audible when operation sounds are muted.

---

## 9. Milestones

| # | Scope | Acceptance |
| --- | --- | --- |
| M0 | `UiFrame` + 4 regions + status bar + hint line + Home pages 1–4 with placeholders + `V`/`<` paging; dev-mode buttons removed | screen matches the spec layout; `V` and `<` page through Home; static frame does not re-flush |
| M1 | Input engine: combos, 1.5 s, wake-only press, hold bar + tick, lock/unlock, sleep blanking (dim/off stays in M4) | long/chord/tick behave; `ui_model_test` passes |
| M2 | Menu, About, Connection, Settings; Diagnostics pager with 3 list pages; band/identity fields in `UiStatus`. Built: fixed screen stack, per-screen list cursors, three-row windows whose selected row is an inverted band, `O` pages Diagnostics / `<` backs out, LED patterns applying on `V`, About pulling the firmware version, identity slots staying `----` until pairing | navigation loops correctly, placeholders visible; `ui_model_test` covers every push/pop, list wrap and activation |
| M3 | RPE, resting, call/urgent state machines with undo window and placeholder senders | states and copy match the spec table. **Built:** RPE 1–10 with words, menu confirmation for calls, long-O send, O+V urgent, 5 s undo, retry on failure, ack dwell | `ui_model_test` covers RPE, confirm/send/ack/fail/undo, and urgent replacement |
| M4 | Alerts (inverted), sleep/dim/lock, cue rate limits | alerts render; screen sleeps and wakes. **Built:** priority alert overlay, O dismissal with condition latches, above-zone 2 s hold, dim at 20 s / panel off at 30 s, over-zone 30 s + 4-repeat limit, call-ack and send-failed cues | alerts render; screen sleeps and wakes |
| M5 | Replace placeholders when protocol/commands land: assignment, zone, ack, call/rest/RPE upload | end-to-end with the relay. **Built:** `set_zone` / `set_exercise` / `cue` parsing, `command_ack` notification, framed BLE messages, ack handling, assignment/zone display, `activity.rpe` / `resting` / `request` upload | relay forwards frames/commands/acks to `POST /api/ingest`, `GET /api/device/commands`, `POST /api/device/command_ack` |

M0 and M1 deliver most of the visible alignment and are independently flashable.

M5 caveat: resolved. The current Azrust server understands `rpe`, `resting`
and `request`: `request` is latched per participant until an instructor acks
(`POST /participants/{id}/ack`), and `resting` suppresses the idle penalty and
renders as a `😴 resting` note. Assignment, zone, cue and `command_ack` are
likewise understood end to end.

## 10. Test plan

- Host (`test/ui_model_test.cpp`): page wrapping, list scroll/selection, menu
  push/pop, long-press and chord resolution, lock/sleep/wake, undo expiry,
  ack dwell, request timeout, urgent replacement, alert priority/dismissal,
  dim-before-sleep, placeholder selection when a status field is unknown.
- On target: region layout on the OLED, button feel at 1.5 s, buzzer patterns,
  dim/off timing, and that unchanged frames do not flush.

## 11. Open items

- RPE scale 1–10 (spec §12 leaves it open).
- Assignment text is capped at 16 characters until a narrower font is added.
- Volume semantics: on/off only with a passive piezo; safety alerts not mutable.
- Icon bitmaps need artwork; simple 8×8 glyphs are assumed acceptable.
- Keep the urgent-vs-call distinction (spec §12 asks whether it is worth the extra gesture).
- Staff gestures remain logged placeholders until pairing/reset exist.

## 12. Non-goals

- No font changes, no new panel size, no hardware additions.
- No sensing or algorithm changes; placeholders stand in for values the firmware
  does not measure yet.
- No protocol/server work; this plan only prepares the band-side hooks.
