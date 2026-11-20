# Activity Scoring — Accelerometer Metrics (ENMO, reps, quality)

**Status:** implemented (`alg = "q3"`). Upgraded from 1D vertical acceleration (`q1`/`q2`) to 6-axis accel+gyro dual-channel tracking (orientation-free 3D gyro PCA rotation in degrees + world-vertical displacement in cm) with speed-independent ROM, posture-locked Hold quality, and `mobility` rep tracking, tuned against 25 Hz forearm hardware recordings (`test/activity_test.cpp` + `main/app/activity_service.cpp` NVS magic `"QL3\0"`). Everything marked *(tune)* below reflects the original `q1`/`q2` baseline; see §13 for `q3` deltas.
**Scope:** the band's per-window activity aggregation (`main/app/activity.*`), the `activity` fields it emits, and how the server consumes them.
**Non-goals:** heart-rate zones, the attention score (`Azrust/src/scorer.rs`), RPE, and any clinical inference.

---

## 1. The contract

Everything here exists to fill three protocol fields without lying to the instructor:

| Field | Type | Meaning | Present when |
| --- | --- | --- | --- |
| `intensity` | 0.0–1.0 | Motion volume for the window (ENMO, calibrated) | The band is worn and the IMU is fresh |
| `reps` | int | Completed repetitions of the assigned exercise in this window | An exercise is assigned and the band is worn |
| `quality` | object | `{consistency, rom, smoothness}`, each 0.0–1.0 | All three can be computed honestly — see §6.4 |
| `timed_s` | number | Seconds of the window spent holding still (hold) or moving (timed), §5.5 | A hold/timed exercise is assigned and the band is worn |
| `alg` | string | Algorithm version, e.g. `"q1"` | Whenever `intensity` or `quality` is sent |

Three rules that matter more than the math:

1. **`quality` is all-or-nothing.** The fields are non-optional inside `quality`, so the band either sends all three from the same rep buffer or sends no `quality` at all. A partial or default-valued score is worse than silence.
2. **Never send a guessed score.** If the gates in §6.4 fail, omit the field. `scorer.rs` already treats a missing `quality` as "no form flag" and a missing `reps` as "not idle", which is the correct behaviour for unknown data.
3. **`alg` is sticky.** It identifies the definitions, not the frame. Change any definition in §4–§6 and the version changes (`q1` → `q2`); never reuse a string for different math, or stored history becomes uninterpretable.

---

## 2. What the sensor can and cannot tell you

- **BNO055 on the bicep, polled at 25 Hz** (`kSensorLoopTickMs = 40`). `ImuSample.accel_*` is in **m/s²**; the driver is configured with `ACC_M_S2` (1 LSB ≈ 1 mg ≈ 0.01 m/s²). Convert once at the aggregator's input: `g = m_s2 / 9.80665`. All constants below are in **g**.
- **Strap rotation is unknown.** Volunteers fit the band; the sensor axes mean nothing a priori. Nothing here may assume an orientation. Gravity gives a usable "down" for free (§3.2); exercises that are not vertical-dominant need a learned axis (§6.1).
- **It measures the arm, not the body.** For squats and sit-to-stand the bicep rides the torso, so vertical acceleration is a reasonable proxy. Arm swing adds a component, which is the main measurement risk (§12).
- **Acceleration is not displacement.** `rom` is a *repetition amplitude proxy* in g peak-to-peak, not degrees or centimetres. It is comparable only to the same participant on the same exercise.
- **25 Hz is enough.** Repetition fundamentals are 0.17–1.25 Hz; the band-pass stops at 2.5 Hz, well under the 12.5 Hz Nyquist. Do not raise the poll rate for this: it buys nothing and costs bus time and power. This path needs acceleration only, so it does not need the 25 Hz Euler read at all.
- **Do not use the BNO055's fused linear acceleration.** The NDOF fusion output lags and drifts on this module (SW 3.8). The deterministic gravity estimate in §3 is steadier and yields the gravity direction as a by-product.

---

## 3. Pipeline

Runs in task context on every IMU sample (never the ISR). Per-sample cost is five biquads and a dozen multiply-adds; state is O(1) plus the rep buffer.

### 3.1 Filters

Second-order Butterworth sections, prewarped bilinear transform, **fs = 25 Hz**, `Q = 1/√2`. Three sections, five filter instances (the gravity estimate runs once per axis).

| Name | Kind | Cutoff | Purpose |
| --- | --- | --- | --- |
| `grav` | low-pass | 0.08 Hz | Gravity estimate, one per axis (x, y, z) |
| `mov_hp` | high-pass | 0.15 Hz | Removes posture drift from the movement channel |
| `mov_lp` | low-pass | 2.5 Hz | Removes sensor noise and arm-swing harmonics |

```
grav (LP 0.08 Hz)
  b0 = +0.0000996448   b1 = +0.0001992895   b2 = +0.0000996448
  a1 = -1.9715674247   a2 = +0.9719660038

mov_hp (HP 0.15 Hz)
  b0 = +0.9736948117   b1 = -1.9473896234   b2 = +0.9736948117
  a1 = -1.9466975408   a2 = +0.9480817061

mov_lp (LP 2.5 Hz)
  b0 = +0.0674552739   b1 = +0.1349105478   b2 = +0.0674552739
  a1 = -1.1429805025   a2 = +0.4128015981
```

Verification: each section is −3.00 dB at its cutoff, the low-passes are 0.0 dB at DC and the high-pass 0.0 dB at Nyquist. The cascaded movement band-pass is −0.3 dB at 0.3 Hz, −1.2 dB at 0.2 Hz, −9.6 dB at 4 Hz.

Transposed direct form II, `y = b0·x + z1; z1 = b1·x − a1·y + z2; z2 = b2·x − a2·y`. The 0.08 Hz section is numerically well-behaved in `float` at 25 Hz (poles at r ≈ 0.986); do not switch the state to `double` to "fix" anything that is not broken, and do not drop to `half`.

**Priming is mandatory, and it must be exact.** The gravity filter needs ~10 s to settle from zero state, so a cold start reports the participant's body weight as acceleration until it does. Initialise the state in closed form for the first sample instead of warming it up — `z1 = x(1 - b0)`, `z2 = x(b2 - a2)`, which holds because the section has unity DC gain, so the next step returns `x` exactly.

Warming the filter instead is not good enough: 200 samples still leaves a ~2 % residual, and 2 % of a 1 g gravity vector is a 0.02 g offset — larger than the active floor. Measured on the host, a still band read **0.90 active** for its whole first window with a warm-up and **0.00** with the closed form. That is the difference between a dashboard that thinks a resting participant is exercising and one that does not.

### 3.2 Channels

```
g[n]    = grav(a[n])                      three filters, m/s² -> g
ĝ[n]    = g[n] / |g[n]|                   "down", orientation-free
lin[n]  = a[n] - g[n]                     motion
v[n]    = lin[n] · ĝ[n]                   vertical translation (g)
m[n]    = mov_lp(mov_hp(v[n]))            movement channel for reps
|lin|[n] = |lin[n]|                       motion magnitude
ENMO[n] = max(0, |a[n]| - 1)              Euclidean norm minus one g
```

`v[n]` is the important one: it needs no strap alignment and no learned axis, so every vertical-dominant movement works out of the box.

### 3.3 Window summary

5 s / 125 samples, cut **explicitly by the frame builder** at the moment it assembles a frame (`ActivityAggregator::cut`), with the internal sample-count boundary as a fallback when frames stall.

The explicit cut is not a convenience. If the frame tick and the sample boundary drift apart, a tick that lands a few milliseconds early finds no closed window and would hand the *previous* window to the next frame — the server would then count those reps twice. Cutting on the tick makes it one frame, one window, every time.

At each cut, emit `intensity`, `active_fraction`, `reps`, and (if gated in) `quality`, then clear the window accumulators. Rep and quality state carries across cuts; only the counters reset.

---

## 4. Volume

### 4.1 Intensity (ENMO)

ENMO (Euclidean norm minus one) is the standard open accelerometry metric (GGIR), which keeps `intensity` comparable with the physical-activity literature:

```
ENMO_win = mean(ENMO[n])
intensity = clamp((ENMO_win - e0) / k_int, 0, 1)
e0   = quiet-baseline ENMO, default 0.010 g   (tune, per session)
k_int = 0.12 g                                (tune)
```

The deadband `e0` is not cosmetic: `scorer.rs` treats `intensity < 0.05` as idle, so the scale has to put "standing still" at ~0 and a real movement well above 0.05. Measured behaviour (§11):

Per 5 s window, during continuous movement, 6 mg/axis sensor noise:

| Movement | ENMO | `intensity` |
| --- | --- | --- |
| standing still | 0.003 g | 0.00 |
| slow squat, 4.0 s / 0.12 g | 0.036 g | 0.28 |
| normal squat, 3.2 s / 0.18 g | 0.055 g | 0.44 |
| curl, 1.1 s / 0.22 g | 0.069 g | 0.56 |
| fast squat, 2.4 s / 0.25 g | 0.081 g | 0.66 |

These are per-window numbers, which is what the field carries. A session average that includes rest reads lower — a 60 s run with a 10 s lead-in gives 0.048 g / 0.32 for the same normal squat — so compare like with like when tuning. The top of the scale needs ~0.12 g ENMO, i.e. vigorous arm work; a squat set sits mid-range, which is the intent.

A span of 0.30 g (an earlier draft) puts a normal squat at 0.17 and makes the scale unusable — the bicep rarely exceeds 0.15 g ENMO.

Measure `e0` from the first 5 s of a session where `|lin|` stays below the activity floor; if no quiet window exists, use the default.

### 4.2 Active fraction

Active fraction answers "was there meaningful movement in this window" and must not be derived from ENMO. ENMO rectifies, so it is zero for the whole negative half of every cycle: a continuous 0.18 g squat set measures **0.44** active by an ENMO rule but **0.82** by the motion-magnitude rule (measured). Use:

```
a_act       = clamp(3 * quiet |lin|, 0.015 g, 0.05 g)
quiet |lin| = running mean of |lin| over samples with ENMO < 0.02 g
active      = fraction of samples with |lin| > a_act
```

The floor has to follow the strap, not a datasheet: a tight strap on a quiet arm and a loose one on a shaky arm do not share a noise level, and 6 mg/axis of sensor noise puts the mean `|lin|` at 0.010 g — two thirds of the fixed 0.015 g floor, so noise alone would read as movement for ~9 % of a still window.

Seed the estimate with a **running mean** over the first 40 quiet samples, then switch to a 2 s EMA. An EMA started on the very first sample is wrong by construction: that sample's `|lin|` is exactly 0 because the gravity filter was just primed to it, and the floor then sits low long enough to count noise as movement.

Standing still measures 0.00. That is the number the card should show.

### 4.3 Not worn

If `|lin|` stays below `a_act` for the whole window **and** every gyro axis is below ~10 °/s **and** there is no HR contact, the band is on a table or in a bag. Omit `intensity`, `reps` and `quality` entirely. Omitting `reps` matters: `scorer.rs` only flags idle when `reps == Some(0)`, so `None` correctly suppresses a false "idle" alarm while staleness still catches a dead band.

---

## 5. Rep detection

### 5.1 Amplitude-adaptive hysteresis

Fixed thresholds cannot work: older adults move at a third of the amplitude of the validation volunteers. The threshold follows the signal's own envelope:

```
ema_abs  <- 0.95 * ema_abs + 0.05 * |m[n]|      (init: |m| of the first sample)
h         = max(k_rep * ema_abs, h_floor)
k_rep     = 0.50                                  (tune)
h_floor   = 0.02 g                                (tune)
```

`k_rep = 0.5` sits at about a third of the peak for a sinusoidal rep, which is deep enough to reject noise and shallow enough not to clip the amplitude estimate. Measured: correct counts for every threshold from 0.35 to 1.0 on a 0.18 g squat, so the choice is not delicate.

### 5.2 State machine

```
IDLE  --(m < -h)-->  DOWN    (start segment: t0, min, max)
DOWN  --(m > +h)-->  UP      (peak seen)
UP    --(m < -h)-->  IDLE    (rep completes: T = t - t0; if T >= T_min_rep, count)
```

Segment bookkeeping (`min`, `max` of `m`) starts at the DOWN transition and continues through UP, so the completed segment spans both extremes.

- Rep duration ≥ `T_min_rep` = 0.40 s *(tune)* — rejects double-triggering from noise.
- The rep is attributed to the window in which it **completes** (the second `-h` crossing), so a rep straddling a boundary is counted exactly once.
- `reps` is per window; the server sums. Do not send a cumulative count.

### 5.3 Period gate

Raw periodicity cannot distinguish a squat from an arm swing: a 1.5 Hz arm swing produces 70 clean "reps" in 60 s in simulation. The assignment disambiguates it.

**Read the gate from the category and `tracking`, not the name (`q2`).** The category is one of the clinic's functional categories (CCCARE "Sample Exercises and Categories"), picked from a dashboard dropdown. The exercise name is free text and only labels the set and keys the baseline. `repGateFor(exercise, category, tracking)` decides in this order:

1. No exercise: `Off`.
2. `tracking` set: `reps` counts on the category's band (or, for a non-counted or unknown category, the name rule below, never `Off`). `hold`, `timed`, `none` and any unknown mode never count reps.
3. A clinic category decides:

| Category | Gate | Accepted period |
| --- | --- | --- |
| `squat_lunge` | `LowerBody` | 1.2–6.0 s |
| `push`, `pull` | `UpperBody` | 0.8–5.0 s |
| `hinge`, `core` | `Generic` | 0.8–6.0 s |
| `carry`, `stretch`, `mobility` | `Off` | never counts |

Hinge uses the wide band because kettlebell swings run near 1 s per rep. Category matching is exact and case-insensitive.

4. No clinic category (missing, or the older block values `strength`, `endurance`, …): the `q1` name rule still applies, so older assignments keep working.

| Gate | Matches the name (fallback only) | Accepted period |
| --- | --- | --- |
| `LowerBody` | squat, lunge, stand, step, leg, chair, calf, bridge | 1.2–6.0 s |
| `UpperBody` | row, curl, press, raise, pull, extension, fly | 0.8–5.0 s |
| `Generic` | any other named exercise | 0.8–6.0 s |
| `Off` | category endurance/cardio/warmup/cooldown/mobility/balance | never counts |

Holds and timed work (planks, wall sits, carries) send no `reps` in `q2`; timing them is a separate feature. Intensity and active fraction are still reported.

Apply the gate at rep completion: a segment outside the window is not counted and its features are discarded. This is why a 0.67 s arm swing never reaches the counter, and why the same movement assigned to the wrong gate counts zero (measured both ways in §11).

**Arm-up.** The state machine needs one trough to arm, so a signal that begins mid-cycle loses part of the first rep; a set that starts from stillness loses at most one. Measured over 60 s the difference is one rep, which is why the acceptance test below counts completed reps and allows ±1.

### 5.4 Confidence

Run a second state machine at `1.6·h`. A real repetitive movement produces the same count at both thresholds; a movement too small to measure reliably does not — the primary counts it because `h` floors at 0.02 g, the stricter counter never crosses.

Compare the two counts as a **ratio, not a difference**: require the stricter counter to find at least half the primary's reps.

```
consistent = 2 * secondary_count >= primary_count
```

A ±1 tolerance looks reasonable but misses the case it exists for: a movement sitting between the thresholds yields 1-vs-0 in most windows, which never trips a difference test (measured: 8 of 12 windows passed). The ratio flags it in every window and still tolerates one rep landing on a window boundary.

When the counters disagree, the window's `reps` is still sent — the primary count is the better estimate — but `quality` is suppressed for that window and the buffer age is not extended.

(An autocorrelation cross-check was considered and rejected: a 5 s window cannot observe a 4 s repetition, which is exactly the population this is for.)

---

### 5.5 Hold and timed seconds (`timed_s`)

Planks, wall sits, stretches and carries are prescribed in time, not reps. `timedModeFor(exercise, category, tracking)` picks the mode: a `tracking` of `hold` or `timed` wins; unset, `stretch` defaults to Hold and `carry` to Timed; everything else is None and sends no `timed_s`.

Hold counts samples whose `|lin|` is at or below the adaptive active floor (§4.2); Timed counts samples above it. At window close `timed_s = elapsed × matched / samples`, clamped to the window length so a late cut never claims more than `dur`. It is sent with one decimal, only on worn windows. Reassigning drops the open window's seconds.

Limit: hold time means "the arm was still". It cannot tell a held plank from a participant who sat down, so the instructor's eye and "I'm resting" still matter. The server sums `timed_s` since the current assignment for the card (`time m:ss`) and over the session for the summary and export (`total_timed_s`).

## 6. Quality

Quality answers a different question from volume: *is this the right movement, done well, for the exercise that was assigned?* It is only meaningful with an assignment, and only once enough reps exist to describe a pattern.

### 6.1 Per-rep features

At rep completion, from the buffered segment of `m` (native 25 Hz, ≤ 160 samples):

| Feature | Definition |
| --- | --- |
| `A` | `max - min` of the segment, g peak-to-peak (amplitude/ROM proxy) |
| `T` | rep duration, s |
| `W` | the segment linearly resampled to 40 points over its own span, then centred and scaled to [−1, 1] |

`W` is **time-normalized and amplitude-normalized** on purpose: it isolates *shape* from speed and size, which are scored separately.

For non-vertical exercises (curl, press, row) the channel `m` is the projection of `lin` onto a learned axis instead of `v`: the dominant eigenvector of the 3×3 covariance of `lin` over the calibration reps (six accumulators and three power iterations, computed once per set, not per sample).

### 6.2 The three subscores

Let `sat(u) = clamp((u - 0.5) / 0.5, 0, 1)` — the shared mapping from a "relative to baseline" ratio to a 0–1 score.

**`rom` — amplitude against the personal baseline.**

```
rom = sat(A_med / A0)          A_med = median of the last 3 rep amplitudes
```

`A0` is the personal baseline (§7). Measured: full ROM → 1.00, 75% → 0.50, 50% → 0.00.

**`consistency` — rep-to-rep variability, absolute (not baseline-relative).**

```
cv_A   = std(A over buffer) / mean(A)
cv_T   = std(T over buffer) / mean(T)
d_shape= mean(1 - corr(W_i, W_med))                    (0 = identical shapes)
bad    = max( min(1, cv_A/0.35), min(1, cv_T/0.35), min(1, d_shape/0.35) )
consistency = 1 - bad
```

This is the one subscore that needs no calibration, because "similar to the last rep" is already self-referential. `0.35` is the variability at which a dimension scores zero *(tune)*.

The aggregation is `max`, not a mean, and that is deliberate: averaging caps a fully inconsistent dimension at 0.67, which sits above the 0.6 check threshold, so a participant whose amplitude swung 40% every rep would sail through. Consistency is "as consistent as the weakest of amplitude, tempo and shape", which is also the plain-language meaning an instructor would expect. Measured: steady reps 0.95, ±40 % alternating amplitude 0.00.

Correlation alone is **not** sufficient here, and this was measured, not assumed: two reps at half and full amplitude correlate at **r = 1.000**, and a jerky rep correlates with a smooth one at **r = 0.997**. Correlation is scale-invariant and dominated by the fundamental, so it cannot see the two things the spec asks about — tempo and amplitude. Hence the explicit `cv_A` and `cv_T` terms; `corr` only contributes shape.

**`smoothness` — curvature of the normalized waveform against baseline.**

```
R   = mean( (W[i+1] - 2*W[i] + W[i-1])^2 )      i = 1..38
u   = (R0 + r_floor) / (R + r_floor)
smoothness = sat(u)
r_floor = 0.02                                  (tune)
```

`R` is period-invariant for a fixed shape (a sine scores 0.0003 at 1 s, 2 s, 3.2 s and 4 s — measured), which is the property a spectral or jerk-based metric lacks. A two-band energy ratio was prototyped and dropped: a smooth but *fast* movement lands its harmonics above 2.5 Hz and would be scored as jerky. Measured: sine R = 0.0003 → 1.00, a hesitant rep R = 0.0007 → 0.97, a jerky rep R = 0.0207 → 0.00.

### 6.3 Aggregation on the band

The band sends the three subscores and **no aggregate**. The geometric mean belongs to the server (§10), because that is where the policy about "how bad is bad" lives, and because `q1`-vs-`q2` changes must not require a firmware update to the policy.

### 6.4 Gates — when to send nothing

Compute `quality` only when **all** of these hold; otherwise omit the field. Implemented in `ActivityAggregator::closeWindow`.

1. An exercise with a category is assigned.
2. A baseline exists for this participant × exercise (§7).
3. The buffer holds **≥ 3 reps** completed within the last 20 s.
4. Both threshold counters agree (§5.4) in this window.
5. The window is not "not worn" (§4.3) and the last IMU sample is < 500 ms old (`kImuMaxAgeMs`).

Gate 3 is what makes the first ~10 s of every set quality-free. That is correct: consistency over two reps is noise. The Home-3 card shows `--` until quality appears.

Quality also persists for up to 20 s after a set stops, because the buffer is a 20 s window, not "since the last rep". A participant who pauses briefly keeps their last score; one who stops for good loses it. That is the intended reading: the score describes the last few reps, not the instant.

---

## 7. Baseline and calibration

Per (participant, exercise), persisted in NVS:

| Value | Captured from | Update rule |
| --- | --- | --- |
| `A0` | 75th percentile of the calibration reps (3–5) | Raise only: at set end, if `A_med > A0`, `A0 += 0.05 * (A_med - A0)`. Never lowered automatically |
| `R0` | median curvature of those reps | Same slow raise-only EMA |
| axis | dominant eigenvector (non-vertical exercises only) | Re-learned on each `set_exercise`, superseded only when the new set has ≥ 3 accepted reps |

Rules:

- **Calibration is the first 3 accepted reps, not a whole set.** With no stored baseline, reps 1–3 of the first set establish `A0`/`R0` and quality starts at rep 4 — no set is wasted. With a stored baseline, quality starts at rep 3. A set too short to reach the gate emits reps and intensity only.
- **Raise-only** prevents the baseline from ratcheting down during a fatiguing session, while still letting genuine improvement move the target. A participant who gets stronger is eventually judged against the stronger baseline.
- **Persistence is per session-block exercise**, so the second time someone does a goblet squat they get a real score from the first rep.
- **Purge on re-fit.** If the band is removed and re-donned (not-worn detected, or a long gap), re-prime the filters and re-learn the axis; keep `A0`/`R0` unless the exercise changed.

---

## 8. Parameters

Defaults marked *(tune)* must be refitted on labelled data (§11) before the "check" flag is trusted; the rest are structural.

| Constant | Default | Unit | Notes |
| --- | --- | --- | --- |
| `k_fs` | 25 | Hz | `kSensorLoopTickMs = 40` |
| `k_win` | 5 | s | `kFrameWindowMs` |
| `k_grav_hz` | 0.08 | Hz | gravity LP; slowest rep is ~0.17 Hz |
| `k_mov_hp_hz` | 0.15 | Hz | movement high-pass |
| `k_mov_lp_hz` | 2.5 | Hz | movement low-pass |
| `e0` | 0.010 | g | ENMO quiet-baseline deadband *(tune)* |
| `k_int` | 0.12 | g | intensity span *(tune)* |
| `a_act` | 0.015 | g | minimum active-fraction floor *(tune)* |
| `a_act_max` | 0.05 | g | maximum adaptive floor *(tune)* |
| `k_quiet_enmo` | 0.02 | g | ENMO below which a sample counts as quiet |
| `k_floor_alpha` | 0.02 | – | floor EMA after the bootstrap (τ ≈ 2 s) |
| `k_floor_boot` | 40 | samples | running-mean bootstrap length |
| `k_rep` | 0.50 | – | hysteresis vs `ema_abs` |
| `h_floor` | 0.02 | g | minimum hysteresis *(tune)* |
| `T_min_rep` | 0.40 | s | minimum rep duration |
| `T_gate` | name table | s | §5.3 (LowerBody 1.2–6.0, UpperBody 0.8–5.0, Generic 0.8–6.0) |
| `k_conf` | 1.6 | ×h | second counter for confidence |
| `k_env_alpha` | 0.05 | – | envelope EMA of movement magnitude (τ ≈ 0.8 s) |
| `N_wave` | 40 | points | waveform resample length |
| `N_reps` | 6 | reps | buffer depth (≥ 3 required live) |
| `T_buf` | 20 | s | rep buffer age limit |
| `N_calib` | 3 | reps | calibration reps per exercise |
| `k_baseline_alpha` | 0.05 | – | improve-only baseline EMA at window close |
| `U_lo` | 0.50 | – | `sat()` knee: 50% of baseline scores 0 |
| `cv_cap` | 0.35 | – | variability that scores 0 |
| `r_floor` | 0.02 | – | curvature floor in the smoothness ratio |
| `k_alg` | `"q1"` | – | the `alg` field value |

RAM: 6 rep records (40-point waveform, amplitude, period, curvature, stamp) ≈ 1.05 KB, plus one 160-sample segment buffer ≈ 0.64 KB and the rest of the state — about **1.9 KB** for the instance. Five biquads at 25 Hz is well under 1 % CPU; the quality math (resample, median, correlation) runs once per rep and once per window, not per sample.

---

## 9. Firmware integration

Status: items 1-5 are implemented. The aggregator is fed from `sensor_task` through `app/activity_service`, which owns the one instance, the lock and the NVS baseline; the frame builder cuts and emits. Item 6 (Home page 3 showing the numbers) is still open — the screen still renders placeholders.

1. ✅ **New module** `main/core/activity.{hpp,cpp}`: `ActivityAggregator` with `onSample(const ActivitySample&)` and `takeWindow(ActivityWindow&)` (the latter called by `protocolBuildFrame`). It lives in `core/` rather than `app/` for the same reason `clock.cpp` does: no ESP-IDF headers, so the whole window contract runs in `test/activity_test.cpp` without a board. The caller converts `ImuSample` to `ActivitySample`; fed from `sensor_task`, never an ISR; no heap allocation. The summary is written by the sensor task and read by the frame builder, so guard it with the same kind of lock `I2cBus` uses — never hand over a partially updated window.
2. ✅ **Frame encoding** (`main/app/band_protocol.cpp`): add `reps`, `intensity`, `quality`, `alg` to the `activity` object. The local `char activity[192]` is marginal: the worst-case field set is 165 bytes at two decimal places and 185 at `%f`'s six, with no margin for a longer `zone`/`alg`. Raise it to 256, print the scores with `%.2f`, and confirm the `ble_service.cpp` frame buffer (`sizeof(message)`) still fits the largest frame.
3. ✅ **Assignment plumb-through**: `uiStatusSetAssignment` already receives `exercise`, `category` and `target_reps` from `set_exercise` (band_protocol.cpp:139). Route `category` to the aggregator; reset the rep buffer and re-prime on change.
4. ✅ **Host test** `test/activity_test.cpp`, same harness style as `clock_test.cpp`: feed CSV recordings, assert window summaries. Include the five synthetic cases from §11 as regression fixtures.
5. ✅ **Version**: `kActivityAlg` in `band_protocol.cpp`; bump it when any definition changes. The server stores it as-sent in `records.data`, so old rows stay interpretable.
6. ⬜ **Home page 3** still renders `--` / `Not tracking`; the numbers exist in the frame and on the server, but not yet on the band's screen.
7. ✅ **Baseline persistence** (`app/activity_service.cpp`): one NVS blob per exercise, keyed by an FNV-1a hash of the name, saved at most once a minute and on reassignment, restored on assignment. NVS I/O runs under the aggregator lock: a 30 ms stall of the sensor task costs one sample, which is cheaper than a half-updated baseline.

---

## 10. Server consumption (`Azrust`)

- **Aggregate with the geometric mean, not the arithmetic mean.** Implemented in `scorer::from_activity` and covered by `tests/scorer.rs`. The arithmetic mean dilutes a single failed dimension: half-ROM reads `(0.0 + 0.9 + 0.9) / 3 = 0.60` — exactly at the "check" threshold, so it passed; the geometric mean gives `0.0`. Mean and geometric mean agree closely while all three dimensions are healthy (0.8/0.85/0.9 → 0.848 vs 0.850); they diverge exactly when one collapses, which is the case the flag exists for. Subscore values are clamped to 0–1 first, so old or foreign rows cannot produce a NaN.
- **Weight by rep count** when rolling up session trends. A 1-rep window is much noisier than a 4-rep window; an unweighted mean lets empty windows dominate.
- **Refit `QUALITY_CHECK_BELOW`** after calibration. Its meaning is only stable if the three subscores share a similar distribution; verify on the validation set that each fires "check" at a similar rate.
- **Split the idle rule by block type.** `reps == 0` is right for strength blocks; `active_fraction` (or `intensity`) is right for cardio. One rule cannot cover both.
- `alg` rides in `activity` as an additive optional string; no schema change (`records.data` JSONB).

---

## 11. Verification so far

Offline, against a synthetic bicep signal at 25 Hz (gravity along a tilted axis, 0.006 g noise, 0.02 g drift), 60 s per case. This validates the mechanics, **not** the physiology — it says the filters and state machine do what they claim, not that real squats look like this.

Per-window values during continuous movement; the rep column is the raw detector count before the §5.3 period gate.

| Case | Period | Amplitude | Reps found | ENMO | `intensity` | active |
| --- | --- | --- | --- | --- | --- | --- |
| still | – | – | 0 | 0.003 | 0.00 | 0.00 |
| slow squat | 4.0 s | 0.12 g | 11 / 11 | 0.036 | 0.28 | 0.76 |
| normal squat | 3.2 s | 0.18 g | 15 / 15 | 0.055 | 0.44 | 0.82 |
| fast squat | 2.4 s | 0.25 g | 20 / 20 | 0.081 | 0.66 | 0.86 |
| curl | 1.1 s | 0.22 g | 40 / 40 | 0.069 | 0.56 | 0.84 |
| arm swing (must be rejected) | 0.67 s | 0.20 g | 70 → **0 by gate** | 0.063 | 0.51 | 0.82 |

Robustness: `k_rep` from 0.35 to 1.0 gives identical counts; noise from 0.003 to 0.012 g gives identical counts, and at 0.020 g one extra rep appears (0.02 g is ~10× the real sensor's noise floor).

Rep detection, 25 Hz synthetic, 6 mg/axis noise unless noted. "Cycles" is the number of complete movement cycles in the run, so a run of 4.7 cycles can only yield 4 completed reps:

| Case | Run | Cycles | Reps found |
| --- | --- | --- | --- |
| squat 3.2 s, `LowerBody` | 60 s | 18.8 | 18 |
| squat 3.2 s, `LowerBody` | 15 s | 4.7 | 4 |
| sit-to-stand 4.0 s, `LowerBody` | 20 s | 5.0 | 5 |
| curl 1.1 s, `UpperBody` | 20 s | 18.2 | 18 |
| curl 1.1 s, **`LowerBody`** (wrong gate) | 20 s | 18.2 | **0** |
| arm swing 0.67 s, `LowerBody` | 60 s | 89.6 | **0** |
| still, `LowerBody` | 60 s | – | 0 |
| still at 20 mg/axis noise | 60 s | – | 3 |

The last row is the honest limit: at three times the sensor's real noise the "still" signal is a real 20 mg oscillation, and nothing can tell it from a small movement. At realistic noise it is zero.

Quality, same harness: 35 s sets (long enough that the ramp-up reps age out of the 20 s buffer), last scored window of each set, baseline carried over from the first set:

| Case | consistency | rom | smoothness |
| --- | --- | --- | --- |
| steady 0.18 g reps | 0.97 | 1.00 | 1.00 |
| half the amplitude (0.09 g) | 0.96 | 0.02 | 0.94 |
| jerky (3.5 Hz component) | 0.93 | 1.00 | 0.00 |
| amplitude alternating ±60 % | 0.40 | 0.48 | 1.00 |

Each case moves exactly the dimension it should and leaves the others alone, which is the property that makes a "check form" flag mean something. Note the first ~20 s of any set reads lower on consistency (0.70-0.80): the buffer still holds the first reps, which were measured while the rep envelope was still ramping. It self-corrects and it errs towards under-claiming.

On-target acceptance for the real build:

1. **Rep count** within ±1 of the video-labelled count per set, per exercise (report bias and MAE separately; a systematic bias is worse than random error).
2. **Quality good/check** agreement κ ≥ 0.6 against two independent raters on video.
3. **Deliberate half-ROM** detected with ≥ 80 % sensitivity; **deliberate arm-waving** produces `reps = 0`.
4. **No check flag** on ≥ 90 % of clean sets (the false-positive rate is what destroys instructor trust).
5. **Band on a table** produces no `reps`, no `quality`, no idle flag.

---

### 11.1 Recording raw data for tuning

The tilt counter and every *(tune)* constant need labelled recordings of real sets. While a host is subscribed to characteristic `0xFFF6`, the band streams every 25 Hz IMU sample (accel, gyro, Euler angles) in packed batches, one notification each; the layout is in `main/core/imu_record.hpp`. `tools/ble_record.py` writes them to CSV and lets the operator type a label when a set starts and press Enter when it ends. Nothing is queued while no recorder is subscribed. Batches carry a 16-bit sequence number, so the recorder reports lost batches instead of silently stitching across them.

The band accepts one Bluetooth connection, so recording and the relay cannot run at the same time.

## 12. Open risks

- **Arm-dominant measurement.** The bicep sensor is a proxy for torso motion in squats. If validation shows poor rep agreement for leg-dominant movements, the answer is a different wear site, not a smarter threshold.
- **Rhythmic non-exercise movement** (rocking, fidgeting, transferring) inside the accepted period band still counts as reps. The assignment context and the period gate reduce it; they do not eliminate it. Acceptance test #3 quantifies what remains.
- **`rom` is amplitude, not joint range.** If CCCARE wants degrees, the upgrade path is integrating the vertical channel once (velocity) and high-passing, or using the NDOF quaternion for a true segment angle — both cost stability and are not worth it for v1.
- **Fast movements and the smoothness metric.** `R` is period-invariant for a fixed shape, but a fixed-frequency tremor is a larger fraction of a fast rep than a slow one. That is arguably the correct reading; it does mean `smoothness` is only comparable within an exercise at a similar tempo.
- **The 0.6 threshold is currently doing double duty** (it is both the card's `! check` and the scorer's attention input). Once validation data exists, the two should be allowed to diverge.

---

## 13. Changelog

| Date | Change |
| --- | --- |
| 2026-11-19 | `q3`: 6-axis complementary gravity tracker (magnetometer-free) + dual-channel rep & form tracking: Channel R (3D leaky-integrated gyro + online PCA, degrees, `min_amp = 30°`) and Channel T (world-vertical bandpass accel → DC-blocked leaky velocity → displacement, cm, `min_amp = 8 cm`) with automatic channel selection & calibrated lock. Turnaround excursion-and-return detector with end-of-set pause completion, vertical kinematic-period guard, speed-independent ROM (deg/cm), median baseline + Rep-1 stance-setup outlier guard, MAD consistency (`kVariabilityCap = 0.40`, `kShapeCap = 0.25`), rate-domain smoothness, posture-locked `Hold` timer + stability `quality`, and `mobility` mapped to `RepGate::Generic` (0.7–8.0 s). NVS baseline magic bumped to `QL3\0`. Verified against 8 real 25 Hz forearm recordings. |
| 2026-11-17 | `timed_s` (§5.5): hold/timed seconds per window for holds, stretches and carries. Recording mode (§11.1): raw IMU stream on `0xFFF6` and `tools/ble_record.py`. Both ship with `q2`, which was not yet released, so the tag is unchanged. |
| 2026-11-17 | `q2`: the rep gate comes from the clinic category (`squat_lunge`, `push`, `pull`, `hinge`, `core`, `carry`, `stretch`, `mobility`) and the optional `set_exercise.tracking` field (`reps`/`hold`/`timed`/`none`); the name rule is only a fallback (§5.3). Host tests cover the mapping. |
| 2026-11-09 | Implemented `q1` end to end: aggregator in `main/core/activity.*`, service glue + NVS baseline + explicit cut/peek in `main/app/activity_service.*`, frame emission in `main/app/band_protocol.cpp`, Diagnostics Activity page peeks the last closed window. |
| 2026-11-09 | Initial spec: ENMO intensity, linear-acceleration active fraction, adaptive hysteresis rep detection with period gate, CV-based consistency, curvature smoothness, `alg = "q1"`. |

Related: `docs/MacroBand UI & Interaction Design.md` §Home 3, `Azrust/docs/Server Client Data Protocol.md` §2.2, `Azrust/docs/Data Protocol v3 Delta.md`.
