# MacroBand UI & Interaction Design

Created by: Heyan Zhu
Created time: October 2, 2026 11:10 AM
Category: Specification
Last edited by: Heyan Zhu
Last updated time: October 6, 2026 11:14 PM

**ECE 198 Project · Sub Problem 2 · MacroBand**

*Status: draft v0.1 · Category: Specification*

<aside>
📝

Items marked **Decided** were confirmed by the team. Items marked **Proposed** are suggestions waiting for team review.

</aside>

---

## 1. Purpose and scope

MacroBand is the band worn on the upper arm. This document defines how a participant (and a helper) uses it **without needing the phone**: the three buttons, the OLED screen and the buzzer. The phone app and Bluetooth remain the data relay path, but nothing the participant needs during exercise should depend on them.

Out of scope: sensing and measurement algorithms, the data protocol itself, and the server and dashboard (they are affected, see section 11).

## 2. Hardware inputs and outputs

| Part | Role in the UI | Status |
| --- | --- | --- |
| ESP32 | Controller, BLE and Wi-Fi | Decided |
| Heart rate / SpO2 sensor | Source of the heart rate and zone state shown on screen | Decided |
| Accelerometer | Source of activity, reps and quality shown on screen | Decided |
| Three buttons named `<`, `O`, `V` | Navigation, selection and long-press actions | Decided |
| SSD1306 OLED | Main feedback channel. 128x64 assumed, to be confirmed | Decided |
| Buzzer | Audible alerts and button feedback | Decided |
| Vibration motor | Postponed because the driver circuit is too complex for now. No haptic feedback in this version | Decided |

## 3. Design principles

- **One screen, one thing.** Large text, high contrast, and status is never conveyed by color alone (the screen is monochrome anyway).
- **Always show what the buttons do.** The bottom line of every screen shows the button hints, so the participant does not have to remember anything.
- **Consistent meaning.** `V` moves to the next page or item (wrapping around), `O` confirms, `<` goes back or cancels. Screens where this differs (RPE) say so in the hint line.
- **Help requests work with any single button.** Combos are only for rare or destructive actions.
- **Everything that sends something can be undone** for a few seconds, and the screen always says whether it was received.
- **Safe against accidents.** Auto-lock during exercise, and the first press on a sleeping screen only wakes it.
- **The screen is the primary channel.** The buzzer supports it and is never the only signal, because training rooms are noisy and some participants have hearing loss.

## 4. Input model

- Three event types: short press, long press, combo (two buttons held together).
- Long-press thresholds (Proposed): about 1.5 s for normal actions, about 3 s for urgent or destructive actions, 5 s or more for staff actions.
- While a button is held, the screen shows a progress bar, and the buzzer gives one very short tick when the threshold is reached.
- A screen that is off wakes on any press. If the same button is still held, the long press still counts, so one continuous hold from a sleeping screen works (Proposed).
- Buttons are debounced in a dedicated input task, which sends events to the UI task.

## 5. Button map

| Gesture | Action | Status |
| --- | --- | --- |
| Short `V` | Next page or item (wraps around) | Decided |
| Short `O` | Select. On Home it opens the menu. On an alert it acknowledges it | Decided |
| Short `<` | Back or cancel | Decided |
| Long `O` | **Call instructor** | Decided |
| Long `O`  • `<` | **Force-disconnect Bluetooth and try connecting to another device.** Proposed: ask for confirmation, and disable it (or require a longer hold) while a session is running | Decided, safeguards Proposed |
| Long `O`  • `V` (about 3 s) | **Feeling unwell / urgent.** Flags the participant at the top of the instructor grid and the volunteer view, separate from a normal call | Proposed |
| Long `V` | **I'm resting.** Toggles a resting flag so the instructor sees a deliberate rest instead of idle | Proposed |
| Long `<` | Cancel a pending request and return to Home | Proposed |
| Long `<`  • `V` | Lock or unlock the screen. The screen also locks automatically during exercise | Proposed |
| Hold `<` at power-on | Enter pairing and setup mode (staff) | Proposed |
| Hold all three for 5 s or more | Clear pairing and reset settings. Only works outside a session (staff) | Proposed |

## 6. Screens

### 6.1 Home (pages, `V` to switch)

| Page | Content |
| --- | --- |
| 1. Heart rate | Large heart rate number and zone state: `OK`, `Slow down` (above zone) or `Pick up` (below zone), always with an arrow and a word. Shows `Signal weak` instead of a wrong number when contact is poor |
| 2. Assignment | Current exercise and target, as set by the instructor |
| 3. Reps and quality | Rep count and a good or check indicator. Only shown during strength blocks |
| 4. Status | Band number, participant code, Bluetooth and Wi-Fi state, battery, heart rate signal quality. Used by volunteers when fitting the band |

Sketch of page 1 (128x64):

```
[BT][WiFi]                  80%
  112 bpm            OK  v
  Goblet squat 2x15
  O Menu                V Next
```

### 6.2 Menu (press `O` on Home)

1. Rate effort (RPE)
2. I'm resting
3. Call instructor (asks for confirmation)
4. Connection (Bluetooth and Wi-Fi state, re-pair)
5. Settings
6. About (version, band number)

### 6.3 Rate effort (RPE)

- Shows a number from 1 to 10 with a short word (1 Very light, 10 Max). `V` adds one, `<` subtracts one, `O` confirms, long `<` exits. This is the one screen where `<` does not mean back, so the hint line must always be visible.
- Also offered automatically at the end of a block when the server asks for it.
- The scale itself is an open question (section 12).

### 6.4 Call instructor

| State | Screen | Next |
| --- | --- | --- |
| Holding | `Hold O to call...` with a progress bar | Release early to abort |
| Sent | `Sent... waiting`. `<` within 5 s cancels | Server acknowledgment or failure |
| Acknowledged | `Instructor notified` | Returns to Home after a few seconds |
| Failed | `Failed - O to retry` | Retries over the phone relay path if direct upload failed |

The unwell / urgent request uses the same states with different wording (`Urgent help sent`).

### 6.5 Alerts (full screen, inverted)

- **New assignment:** shows the exercise and target, `O` to acknowledge. The server learns it was seen.
- **Above zone:** `Slow down`, with the current heart rate.
- **Connection lost:** shows that data is being buffered.
- **Low battery.**
- **Signal weak:** the band needs to be re-seated.

### 6.6 Connection and pairing

Shows the band number, Bluetooth state and the device it is connected to. Offers re-pairing. The force-disconnect combo from section 5 lands here after confirmation.

### 6.7 Settings

Screen brightness and buzzer volume for operation sounds. Safety alerts are not affected by the participant's volume setting (Proposed, see section 8).

### 6.8 Sleep and lock

The screen dims and then turns off after a timeout to save battery and reduce OLED burn-in. The same presses apply as in section 4.

## 7. Display layout (128x64)

| Region | Rows (y) | Content |
| --- | --- | --- |
| Status bar | 0 to 9 | Local HH:MM clock on the left, Bluetooth and Wi-Fi badges in the centre (inverted while the link is up), battery on the right when a gauge exists |
| Main | 12 to 44 | Heart icon and large heart rate number, zone arrow and word on the right |
| Task line | 46 to 55 | Current assignment |
| Hint line | 56 to 63 | Button hints |
- The display library has built-in English fonts, so all text is English short words plus icons. A 6x10 font fits 21 characters per line. Longer text is abbreviated or scrolled.
- Only four icons need bitmaps (converted from images): Bluetooth, Wi-Fi, heart, and help or warning. Battery, arrows, check mark and progress bars are drawn with shape functions.
- Bitmaps are stored as constants in flash.

## 8. Buzzer

| Event | Pattern |
| --- | --- |
| New assignment | Two short beeps |
| Above zone | Three short beeps, at most once every 30 s, and stops after a few repeats to avoid alarm fatigue |
| Call acknowledged | One clear high beep |
| Send failed | One long low beep |
| Long-press threshold reached | One very short tick (replaces haptic feedback) |
- Proposed: use a lower pitch (around 2 kHz) because older adults often lose high-frequency hearing.
- Proposed: the participant can lower or mute operation sounds, but safety alerts (above zone, call failed) are controlled by the server or instructor.
- Every sound has a matching on-screen message.

## 9. Failure and edge behavior

| Situation | Behavior |
| --- | --- |
| Server unreachable when calling | Try the phone relay path. If both fail, show `Failed - O to retry` |
| Band loses network | Keeps working on its own, shows the connection alert, buffers data (see Product Design, exception cases) |
| Accidental press | Auto-lock, wake-only first press, 5 s undo window on every request |
| Poor heart rate contact | `Signal weak` instead of a number |
| Low battery | Alert on the band, also reported to the dashboard |
| Force-disconnect pressed by accident | Needs confirmation, and is blocked during a session (Proposed) |

## 10. Technical notes

- The display, the heart rate sensor and the accelerometer are expected to share one I2C bus. A full-frame refresh of the OLED at 400 kHz takes roughly 25 ms of bus time, so the bus needs a mutex.
- Redraw only when something changes (a dirty flag), and update the heart rate number at 1 to 2 Hz.
- Use the library's full-buffer mode (about 1 KB of RAM) for simplicity.
- Reduce contrast, time out the screen and shift static elements slightly to limit OLED burn-in.
- The UI runs in its own task, separate from sensor sampling. Screens form a stack (open menu pushes, back pops), and each screen handles its own events.

## 11. Impact on other documents

- **Product Design:** the band section, the overexertion cue (4.5), the effort check (4.6), requirements F6 and F7, and the hardware table currently assume a haptic cue and a single pushbutton. They need to change to buzzer, screen and three buttons.
- **Server Client Data Protocol:** needs new events for help request with acknowledgment, urgent request, resting flag, RPE value, and assignment acknowledged. The assignment display text should have a length limit (about 20 characters) so it fits one line.
- **Dashboard and volunteer view:** show help requests and urgent flags at the top, and treat the resting flag as different from idle.

## 12. Open questions

- Exact screen size (128x64 or 128x32) and whether the sensors share the display's I2C bus.
- RPE scale: simple 1 to 10, or a standard clinical scale?
- Is the distinction between Call instructor and Feeling unwell / urgent worth the extra gesture?
- Final long-press durations, and whether a long press may start from a sleeping screen.
- Can the participant mute anything, and who controls safety alert volume?
- Is force-disconnect allowed during a session, and who is expected to use it?
- Should the band show a battery or session summary after the session ends?