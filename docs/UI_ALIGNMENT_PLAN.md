# MacroBand UI Alignment Plan

Source spec: [`MacroBand UI & Interaction Design.md`](MacroBand%20UI%20&%20Interaction%20Design.md) (draft v0.1)
Status: M0–M2 implemented; M3–M5 outstanding.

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
| Dev screens | reachable from the menu as **Diagnostics**; 3 pages, `O` advances the page (wrapping), `<` backs out, `V` scrolls rows, list-style |
| Font | unchanged: UNSCII 8, 16 characters per line |
| Battery | placeholder `--%` (no gauge in hardware) |
| Zone state | placeholder `--` until zone configuration exists |
| Alerts | full-screen inverted, framework implemented; only connection-lost has a real producer today |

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
| Long `V` | Toggle "I'm resting" | Local only; upload is a placeholder |
| Long `O` | Call instructor | Local state machine; send is a placeholder |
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
| Three buttons, short/long/combo | short + one 900 ms long press, no combos | chord engine, 1.5 s threshold |
| Home pages (4) | one screen per dev mode | pager + fixed layout |
| Status bar (clock / BT / Wi-Fi / battery) | none | layout + status source; HH:MM clock, inverted link badges, battery slot only when known |
| Heart rate screen (big value, zone) | raw IR/perfusion screen | HR composer; zone placeholder |
| Assignment / reps / quality | not implemented | pages with placeholder copy |
| Menu (7 rows) | not implemented | list with navigation; items mostly placeholder |
| RPE 1–10 | not implemented | local selection; submit placeholder |
| Call / urgent / resting | not implemented; BLE `command` is inbound and only logged | local state; send placeholder |
| Alerts (inverted) | cue patterns only | alert renderer; connection-lost real |
| Sleep / lock / wake-only press | not implemented | implemented |
| Press progress + threshold tick | not implemented | held-button progress in the composer |
| Hint line | absent | part of every frame |
| Icons | none | 4 bitmaps, text fallback |
| Buzzer patterns / rate limit | 4 LED+buzzer patterns | extended cue set + 30 s over-zone limit |
| Dev screens | bound to buttons SW1/SW2/SW3 | moved under Menu → Diagnostics |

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
| Diagnostics | pager + lists | 4 pages (IMU, Oximeter, LED test, System) | `Dn` / `Pg` / `Bk` |
| Alert | inverted | assignment, above zone, link lost, low battery, signal weak | — / `OK` / — |

Slot widths are fixed (5 / 6 / 5 glyphs) so the three never collide; an empty
slot is simply blank (About has no `V` or `O` action).

Menu rows:

1. Rate effort
2. I'm resting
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
4. **System** — battery (including `--` when unknown), BT, Wi-Fi, clock, time source (`Wi-Fi`/`BLE`/`--`), UTC offset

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
| Menu 3 | outbound request path | state machine runs, then `Failed - O to retry` with `No link` |
| Menu 4 | pairing stack | row reads `Re-pair N/A`; activating it logs only |
| Menu 5 | brightness control | `Brightness N/A` (buzzer mute is real) |
| Menu 6 | band number | `Band ----` |
| Menu 4 → Connection | peer name | `Peer ----` |
| RPE | server submission | value stored; `Saved (no link)` |
| Resting | upload | flag toggles; `RESTING` in task line |
| Alerts | assignment / above zone / low battery producers | not raised until the producers exist |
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
| `main/app/ui_status.hpp/.cpp` | `UiStatus`: BT/Wi-Fi link state from `ble_service`/`net_task`, plus the band number and participant code slots the About/Connection/status screens render as `----` until pairing fills them. Battery stays in `SensorStore`. |
| `main/app/ui_icons.hpp` | 8×8 1-bit BT, Wi-Fi, heart, warning bitmaps. |
| `main/config/ui_config.hpp` | Layout rows, timings (1.5 s long press, sleep/undo/alert dwell), button indices, hint copy, placeholder tokens. |

`UiFrame` is declared in `drivers/display_ui.hpp` so the driver never includes
an app header.

Modified modules:

| File | Change |
| --- | --- |
| `main/drivers/display_ui.*` | Composer fills `UiFrame`; four region labels plus one per list row (the selected row is an inverted band); hold bar; invert style; only changed regions are pushed; contrast for dim/off. |
| `main/irq/app_event.hpp`, `main/drivers/button.*` | `Combo` event with a button bitmask, hold progress, 1.5 s threshold, 250 ms chord window. There is no `Wake` event: the button driver cannot see sleep, so wake is a UI-model state. |
| `main/app/band_app.cpp` | Event router: `AppEvent -> UiInput -> UiModel`, sleep tick, `UiAction` dispatch, `BandUiState` mirror, threshold tick cue. |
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
| New assignment | two short beeps | producer is a placeholder |
| Above zone | three short beeps | at most once per 30 s, capped repeats |
| Call acknowledged | one clear high beep | producer is a placeholder |
| Send failed | one long low beep | used by the call/RPE placeholders |
| Long-press threshold | one very short tick | replaces haptics |
| Above zone / low battery | keep LED masks | LEDs remain a bring-up aid, not a spec signal |

Pitch moves to ~2 kHz (spec proposal). The passive piezo has no volume control;
Settings exposes on/off only.

---

## 9. Milestones

| # | Scope | Acceptance |
| --- | --- | --- |
| M0 | `UiFrame` + 4 regions + status bar + hint line + Home pages 1–4 with placeholders + `V`/`<` paging; dev-mode buttons removed | screen matches the spec layout; `V` and `<` page through Home; static frame does not re-flush |
| M1 | Input engine: combos, 1.5 s, wake-only press, hold bar + tick, lock/unlock, sleep blanking (dim/off stays in M4) | long/chord/tick behave; `ui_model_test` passes |
| M2 | Menu, About, Connection, Settings; Diagnostics pager with 3 list pages; band/identity fields in `UiStatus`. Built: fixed screen stack, per-screen list cursors, three-row windows whose selected row is an inverted band, `O` pages Diagnostics / `<` backs out, LED patterns applying on `V`, About pulling the firmware version, identity slots staying `----` until pairing | navigation loops correctly, placeholders visible; `ui_model_test` covers every push/pop, list wrap and activation |
| M3 | RPE, resting, call/urgent state machines with undo window and placeholder senders | states and copy match the spec table |
| M4 | Alerts (inverted), sleep/dim/lock, cue rate limits | alerts render; screen sleeps and wakes |
| M5 | Replace placeholders when protocol/commands land: assignment, zone, ack, call/rest/RPE upload | end-to-end with the relay |

M0 and M1 deliver most of the visible alignment and are independently flashable.

## 10. Test plan

- Host (`test/ui_model_test.cpp`): page wrapping, list scroll/selection, menu
  push/pop, long-press and chord resolution, lock/sleep/wake, undo expiry,
  alert priority, placeholder selection when a status field is unknown.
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
