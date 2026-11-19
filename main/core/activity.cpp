// Per-window accelerometer metrics (docs/ACTIVITY_SCORING.md §3-§7).
// Pure C++: no ESP-IDF, no FreeRTOS, no heap. See test/activity_test.cpp.

#include "core/activity.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace band {
namespace {

// Gravity section: 2nd-order Butterworth low-pass at 0.08 Hz, fs = 25 Hz,
// prewarped bilinear transform, Q = 1/sqrt(2). Slow enough that a 4 s
// repetition (0.25 Hz) is not absorbed into "gravity" — at 0.3 Hz the section
// is already 23 dB down, and the slowest rep this population produces is
// around 0.17 Hz.
struct Biquad {
    float b0, b1, b2, a1, a2;
};

constexpr Biquad kGravityLp{
    0.0000996448f, 0.0001992895f, 0.0000996448f, -1.9715674247f, 0.9719660038f,
};

// Movement band-pass on the vertical channel: 0.15 Hz high-pass then 2.5 Hz
// low-pass. The high-pass removes posture drift; the low-pass removes sensor
// noise and the harmonics of arm swing. -0.3 dB at 0.3 Hz, -1.2 dB at 0.2 Hz.
constexpr Biquad kMovHp{0.9736948117f, -1.9473896234f, 0.9736948117f, -1.9466975408f,
                        0.9480817061f};
constexpr Biquad kMovLp{0.0674552739f, 0.1349105478f, 0.0674552739f, -1.1429805025f,
                        0.4128015981f};

// Transposed direct form II. The 0.08 Hz section's poles sit at r ~ 0.986,
// which is well-conditioned at 25 Hz in float.
inline float step(const Biquad& c, float x, float& z1, float& z2)
{
    const float y = c.b0 * x + z1;
    z1 = c.b1 * x - c.a1 * y + z2;
    z2 = c.b2 * x - c.a2 * y;
    return y;
}

constexpr float kStandardGravity = 9.80665f;

// ENMO quiet-baseline deadband. scorer.rs treats intensity < 0.05 as idle, so
// the scale has to put standing still at ~0 and a real movement well above it;
// a normal bicep squat measures ENMO ~0.055 g in a window (ACTIVITY_SCORING §4).
constexpr float kQuietDefaultG = 0.010f;
constexpr float kQuietMinG = 0.002f;  // a suspiciously dead band is not a baseline
constexpr float kQuietMaxG = 0.020f;
constexpr float kIntensitySpanG = 0.12f;

// "Meaningful movement" floor for the active fraction. This is deliberately not
// an ENMO test: ENMO rectifies, so it is zero for the whole negative half of
// every cycle and a continuous squat set would read ~0.44 active. The
// gravity-removed magnitude stays above this floor for most of a rep (~0.82).
constexpr float kActiveFloorG = 0.015f;
constexpr float kActiveFloorMaxG = 0.05f;
constexpr float kQuietEnmoG = 0.02f;
constexpr float kFloorAlpha = 0.02f;
constexpr uint32_t kFloorBootstrapSamples = 40;

// A band lying on a table does not rotate. 10 deg/s is above strap settle and
// breathing artifacts, below any deliberate arm movement.
constexpr float kStillGyroDps = 10.0f;

// Rep detection (§5.1). Threshold = half the running envelope of |m|: about a
// third of the peak for a sinusoidal rep, deep enough to reject noise and
// shallow enough not to clip the amplitude estimate.
constexpr float kRepThresholdRatio = 0.5f;
constexpr float kRepFloorG = 0.02f;
constexpr float kRepEnvelopeAlpha = 0.05f;
constexpr float kRepMinDurationS = 0.40f;
// Second counter runs at this multiple of the threshold; disagreeing counts
// mean the "reps" are not stable under the choice of threshold (§5.4).
constexpr float kConfidenceRatio = 1.6f;

// Period bands (§5.3), in seconds.
constexpr float kLowerBodyMinS = 1.2f;
constexpr float kLowerBodyMaxS = 6.0f;
constexpr float kUpperBodyMinS = 0.8f;
constexpr float kUpperBodyMaxS = 5.0f;
constexpr float kGenericMinS = 0.8f;
constexpr float kGenericMaxS = 6.0f;

// Quality (§6). One rep sample buffer holds the longest accepted rep with
// slack: 6.4 s at 25 Hz.
constexpr uint32_t kWavePoints = 40;
constexpr uint32_t kSegmentCapacity = 160;
constexpr uint32_t kQualityMinReps = 3;
constexpr float kSatKnee = 0.5f;         // sat(u) hits 0 at 50% of baseline
constexpr float kVariabilityCap = 0.35f; // variability that scores 0
constexpr float kSmoothnessFloor = 0.02f;
constexpr float kBaselineAlpha = 0.05f;  // raise-only EMA at window close
constexpr uint32_t kCalibrationReps = 3;
constexpr uint32_t kQualityBufferMs = 20000;

// A window is only published when it holds at least this share of the nominal
// sample count; after a stall (Wi-Fi association, I2C retries) the summary
// would be computed from a handful of samples.
constexpr uint32_t kNominalSampleHz = 25;
constexpr uint32_t kMinCoveragePercent = 50;

inline float clamp01(float v)
{
    return std::clamp(v, 0.0f, 1.0f);
}

// Maps "relative to the personal baseline" to 0..1: at the baseline it is 1,
// at half the baseline it is 0.
inline float sat(float u)
{
    return std::clamp((u - kSatKnee) / (1.0f - kSatKnee), 0.0f, 1.0f);
}

inline char lowerAscii(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

// Case-insensitive substring test. Exercise names arrive from the server as
// free text, so matching is on tokens ("squat", "row") rather than exact names.
bool icontains(const char *haystack, const char *needle)
{
    if (haystack == nullptr || needle == nullptr) {
        return false;
    }
    for (const char *h = haystack; *h != '\0'; ++h) {
        const char *a = h;
        const char *b = needle;
        while (*a != '\0' && *b != '\0' && lowerAscii(*a) == lowerAscii(*b)) {
            ++a;
            ++b;
        }
        if (*b == '\0') {
            return true;
        }
    }
    return false;
}

// Sorts in place, so callers pass a scratch copy.
float medianOf(float *v, uint32_t n)
{
    if (n == 0) {
        return 0.0f;
    }
    for (uint32_t i = 1; i < n; ++i) {
        const float key = v[i];
        uint32_t j = i;
        while (j > 0 && v[j - 1] > key) {
            v[j] = v[j - 1];
            --j;
        }
        v[j] = key;
    }
    return (n % 2u == 0u) ? 0.5f * (v[n / 2u - 1u] + v[n / 2u]) : v[n / 2u];
}

// 75th percentile by linear interpolation: the baseline should sit near a good
// rep, not at the median, so half the reps do not score below 1.0 by design.
float percentile75(float *v, uint32_t n)
{
    if (n == 0) {
        return 0.0f;
    }
    medianOf(v, n);  // sorts
    if (n == 1) {
        return v[0];
    }
    const float index = 0.75f * static_cast<float>(n - 1);
    const uint32_t lo = static_cast<uint32_t>(index);
    const uint32_t hi = std::min(lo + 1u, n - 1u);
    return v[lo] + (v[hi] - v[lo]) * (index - static_cast<float>(lo));
}

void resampleTo(const float *src, uint32_t n, float *dst, uint32_t points)
{
    if (n == 0) {
        std::memset(dst, 0, points * sizeof(float));
        return;
    }
    if (n == 1) {
        for (uint32_t k = 0; k < points; ++k) {
            dst[k] = src[0];
        }
        return;
    }
    const float last = static_cast<float>(n - 1);
    for (uint32_t k = 0; k < points; ++k) {
        const float pos = static_cast<float>(k) * last / static_cast<float>(points - 1);
        const uint32_t i = static_cast<uint32_t>(pos);
        const float frac = pos - static_cast<float>(i);
        const float a = src[i];
        const float b = src[i + 1 < n ? i + 1 : i];
        dst[k] = a + (b - a) * frac;
    }
}

// Pearson correlation of two equal-length waveforms. Returns 0 for a flat
// signal, which scores as "no shape match" rather than as perfect agreement.
float correlation(const float *a, const float *b, uint32_t n)
{
    float mean_a = 0.0f;
    float mean_b = 0.0f;
    for (uint32_t i = 0; i < n; ++i) {
        mean_a += a[i];
        mean_b += b[i];
    }
    mean_a /= static_cast<float>(n);
    mean_b /= static_cast<float>(n);
    float num = 0.0f;
    float den_a = 0.0f;
    float den_b = 0.0f;
    for (uint32_t i = 0; i < n; ++i) {
        const float x = a[i] - mean_a;
        const float y = b[i] - mean_b;
        num += x * y;
        den_a += x * x;
        den_b += y * y;
    }
    const float den = std::sqrt(den_a * den_b);
    return den > 1e-9f ? num / den : 0.0f;
}

}  // namespace

namespace {

// Exact, case-insensitive match. Categories and tracking modes come from fixed
// dashboard dropdowns, so a substring test would only add false matches.
bool iequals(const char *a, const char *b)
{
    if (a == nullptr || b == nullptr) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        if (lowerAscii(*a) != lowerAscii(*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

enum class CategoryGate : uint8_t { Unknown, Counted, NotCounted };

// The clinic's functional categories (Sample Exercises and Categories). The
// category, not the free-text name, decides how a movement is measured.
// Hinge uses the wide band because kettlebell swings run near 1 s per rep,
// which the lower-body band (1.2 s minimum) would reject.
CategoryGate gateForCategory(const char *category, RepGate& gate)
{
    if (iequals(category, "squat_lunge")) {
        gate = RepGate::LowerBody;
        return CategoryGate::Counted;
    }
    if (iequals(category, "push") || iequals(category, "pull")) {
        gate = RepGate::UpperBody;
        return CategoryGate::Counted;
    }
    if (iequals(category, "hinge") || iequals(category, "core")) {
        gate = RepGate::Generic;
        return CategoryGate::Counted;
    }
    if (iequals(category, "carry") || iequals(category, "stretch") ||
        iequals(category, "mobility")) {
        gate = RepGate::Off;
        return CategoryGate::NotCounted;
    }
    return CategoryGate::Unknown;
}

// The pre-category rule, kept for assignments without a clinic category
// (missing, or the older block-style values such as `strength`).
RepGate legacyGateFor(const char *exercise, const char *category)
{
    // Endurance/cardio blocks are prescribed in minutes, not repetitions.
    if (icontains(category, "endurance") || icontains(category, "cardio") ||
        icontains(category, "warmup") || icontains(category, "cooldown") ||
        icontains(category, "mobility") || icontains(category, "balance")) {
        return RepGate::Off;
    }
    // Leg presses are lower body even though they contain "press", so the
    // lower-body tokens are tested first.
    if (icontains(exercise, "squat") || icontains(exercise, "lunge") ||
        icontains(exercise, "stand") || icontains(exercise, "step") ||
        icontains(exercise, "leg") || icontains(exercise, "chair") ||
        icontains(exercise, "calf") || icontains(exercise, "bridge")) {
        return RepGate::LowerBody;
    }
    if (icontains(exercise, "row") || icontains(exercise, "curl") ||
        icontains(exercise, "press") || icontains(exercise, "raise") ||
        icontains(exercise, "pull") || icontains(exercise, "extension") ||
        icontains(exercise, "fly")) {
        return RepGate::UpperBody;
    }
    return RepGate::Generic;
}

}  // namespace

RepGate repGateFor(const char *exercise, const char *category, const char *tracking)
{
    if (exercise == nullptr || exercise[0] == '\0') {
        return RepGate::Off;
    }

    RepGate category_gate = RepGate::Off;
    const CategoryGate kind = gateForCategory(category, category_gate);

    const bool tracking_set = tracking != nullptr && tracking[0] != '\0';
    if (tracking_set) {
        if (iequals(tracking, "reps")) {
            // The instructor asked for a count. A counted category keeps its
            // band; anything else falls back to the name, and never to Off,
            // because an explicit "reps" outranks a category veto.
            if (kind == CategoryGate::Counted) {
                return category_gate;
            }
            const RepGate legacy = legacyGateFor(exercise, nullptr);
            return legacy == RepGate::Off ? RepGate::Generic : legacy;
        }
        // hold, timed, none, and any mode this firmware does not know yet:
        // never guess a rep count for them (ACTIVITY_SCORING §1, rule 2).
        return RepGate::Off;
    }

    switch (kind) {
    case CategoryGate::Counted:
        return category_gate;
    case CategoryGate::NotCounted:
        return RepGate::Off;
    case CategoryGate::Unknown:
    default:
        return legacyGateFor(exercise, category);
    }
}

TimedMode timedModeFor(const char *exercise, const char *category, const char *tracking)
{
    if (exercise == nullptr || exercise[0] == '\0') {
        return TimedMode::None;
    }
    if (tracking != nullptr && tracking[0] != '\0') {
        if (iequals(tracking, "hold")) {
            return TimedMode::Hold;
        }
        if (iequals(tracking, "timed")) {
            return TimedMode::Timed;
        }
        return TimedMode::None;
    }
    if (iequals(category, "stretch")) {
        return TimedMode::Hold;
    }
    if (iequals(category, "carry")) {
        return TimedMode::Timed;
    }
    return TimedMode::None;
}

void ActivityAggregator::reset(uint32_t now_ms)
{
    g_z1_[0] = g_z1_[1] = g_z1_[2] = 0.0f;
    g_z2_[0] = g_z2_[1] = g_z2_[2] = 0.0f;
    mov_hp_z1_ = mov_hp_z2_ = 0.0f;
    mov_lp_z1_ = mov_lp_z2_ = 0.0f;
    primed_ = false;

    window_start_ms_ = now_ms;
    window_samples_ = 0;
    sum_enmo_ = 0.0f;
    active_samples_ = 0;
    max_gyro_dps_ = 0.0f;
    timed_samples_ = 0;

    env_abs_ = 0.0f;
    env_init_ = false;
    primary_ = RepTracker{};
    secondary_ = RepTracker{};
    last_rep_amp_g_ = 0.0f;
    last_rep_period_s_ = 0.0f;

    rep_fill_ = 0;
    seg_len_ = 0;

    pending_ = ActivityWindow{};
    have_pending_ = false;
}

void ActivityAggregator::setAssignment(const char *exercise, const char *category,
                                       const char *tracking)
{
    gate_ = repGateFor(exercise, category, tracking);
    timed_ = timedModeFor(exercise, category, tracking);
    // Seconds measured under the old assignment belong to it, not this one.
    timed_samples_ = 0;
    total_reps_ = 0;
    total_timed_s_ = 0.0f;
    switch (gate_) {
    case RepGate::LowerBody:
        band_min_s_ = kLowerBodyMinS;
        band_max_s_ = kLowerBodyMaxS;
        break;
    case RepGate::UpperBody:
        band_min_s_ = kUpperBodyMinS;
        band_max_s_ = kUpperBodyMaxS;
        break;
    case RepGate::Generic:
        band_min_s_ = kGenericMinS;
        band_max_s_ = kGenericMaxS;
        break;
    case RepGate::Off:
    default:
        band_min_s_ = 0.0f;
        band_max_s_ = 0.0f;
        break;
    }

    // Restart detection: a half-rep from the previous movement must not count
    // towards the new one. Counts already in the open window are dropped with
    // it, which is the honest reading of "this window belongs to the new set".
    primary_ = RepTracker{};
    secondary_ = RepTracker{};
    last_rep_amp_g_ = 0.0f;
    last_rep_period_s_ = 0.0f;

    // Quality is per exercise: the old baseline and the old calibration reps
    // say nothing about this movement. The application restores a stored
    // baseline with setBaseline() if this participant has done the exercise
    // before.
    rep_fill_ = 0;
    seg_len_ = 0;
    baseline_ = QualityBaseline{};
    calibration_reps_ = 0;

    // Drop any unconsumed pending window from the old exercise so stale reps
    // or quality cannot be attributed to the new set; keep the open window's
    // intensity/worn accumulators so the current 5 s window still closes on time.
    pending_ = ActivityWindow{};
    have_pending_ = false;
}

QualityBaseline ActivityAggregator::baseline() const
{
    return baseline_;
}

void ActivityAggregator::setBaseline(const QualityBaseline &baseline)
{
    baseline_ = baseline;
    calibration_reps_ = 0;
}

void ActivityAggregator::setHrContact(bool contact)
{
    hr_contact_ = contact;
    hr_contact_known_ = true;
}

void ActivityAggregator::setQuietEnmo(float enmo_g)
{
    quiet_enmo_ = std::clamp(enmo_g, kQuietMinG, kQuietMaxG);
}

void ActivityAggregator::onSample(const ActivitySample &sample)
{
    if (!sample.valid) {
        return;
    }

    const float a[3] = {
        sample.accel_m_s2[0] / kStandardGravity,
        sample.accel_m_s2[1] / kStandardGravity,
        sample.accel_m_s2[2] / kStandardGravity,
    };

    if (!primed_) {
        // Start the gravity estimate at steady state for the first sample
        // (z1 = x(1 - b0), z2 = x(b2 - a2), which holds because the section has
        // unity DC gain). Running the section warm instead is not good enough:
        // 200 samples leaves a ~2 % residual, which on a 1 g gravity vector is
        // a 0.02 g offset — larger than the active floor, so a still band would
        // read as moving for the whole first window.
        for (int axis = 0; axis < 3; ++axis) {
            g_z1_[axis] = a[axis] * (1.0f - kGravityLp.b0);
            g_z2_[axis] = a[axis] * (kGravityLp.b2 - kGravityLp.a2);
        }
    }

    // Close on the boundary before accumulating, so a sample lands in exactly
    // one window: the one it falls in, never the one it closes.
    if (window_samples_ > 0 && sample.timestamp_ms - window_start_ms_ >= window_ms_) {
        (void)closeWindow(sample.timestamp_ms);
        window_start_ms_ = sample.timestamp_ms;
        window_samples_ = 0;
        sum_enmo_ = 0.0f;
        active_samples_ = 0;
        max_gyro_dps_ = 0.0f;
        timed_samples_ = 0;
        primary_.count = 0;
        secondary_.count = 0;
    }
    if (window_samples_ == 0) {
        window_start_ms_ = sample.timestamp_ms;
    }

    float gravity[3] = {};
    float linear[3] = {};
    float linear_sq = 0.0f;
    for (int axis = 0; axis < 3; ++axis) {
        gravity[axis] = step(kGravityLp, a[axis], g_z1_[axis], g_z2_[axis]);
        linear[axis] = a[axis] - gravity[axis];
        linear_sq += linear[axis] * linear[axis];
    }

    const float norm = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    const float enmo = std::max(0.0f, norm - 1.0f);
    const float linear_mag = std::sqrt(linear_sq);

    // Vertical translation, orientation-free: project the motion onto the
    // gravity direction. This is what makes a squat work without knowing how
    // the strap is rotated.
    const float gnorm = std::sqrt(gravity[0] * gravity[0] + gravity[1] * gravity[1] +
                                  gravity[2] * gravity[2]);
    const float vertical =
        gnorm > 0.05f
            ? (linear[0] * gravity[0] + linear[1] * gravity[1] + linear[2] * gravity[2]) / gnorm
            : 0.0f;

    if (!primed_) {
        // A high-pass has zero output for a constant input, and the low-pass
        // then sees zero: z1 = -b0 x, z2 = b2 x.
        mov_hp_z1_ = -kMovHp.b0 * vertical;
        mov_hp_z2_ = kMovHp.b2 * vertical;
        mov_lp_z1_ = 0.0f;
        mov_lp_z2_ = 0.0f;
        primed_ = true;
    }

    const float band = step(kMovHp, vertical, mov_hp_z1_, mov_hp_z2_);
    const float m = step(kMovLp, band, mov_lp_z1_, mov_lp_z2_);

    // Quiet-floor tracking: only quiet samples move the estimate, so a set in
    // progress cannot inflate the threshold it is then measured against.
    if (enmo < kQuietEnmoG) {
        if (floor_samples_ < kFloorBootstrapSamples) {
            ++floor_samples_;
            lin_floor_ += (linear_mag - lin_floor_) / static_cast<float>(floor_samples_);
        } else {
            lin_floor_ += kFloorAlpha * (linear_mag - lin_floor_);
        }
        floor_init_ = true;
    }
    const float active_floor =
        floor_init_ ? std::clamp(3.0f * lin_floor_, kActiveFloorG, kActiveFloorMaxG)
                    : kActiveFloorG;

    sum_enmo_ += enmo;
    const bool moving = linear_mag > active_floor;
    if (moving) {
        ++active_samples_;
    }
    // A hold is the absence of motion; a carry is its presence. The same
    // adaptive floor decides both, so a shaky strap does not eat hold time.
    if ((timed_ == TimedMode::Hold && !moving) || (timed_ == TimedMode::Timed && moving)) {
        ++timed_samples_;
    }

    const float gx = sample.gyro_dps[0];
    const float gy = sample.gyro_dps[1];
    const float gz = sample.gyro_dps[2];
    max_gyro_dps_ = std::max(max_gyro_dps_, std::sqrt(gx * gx + gy * gy + gz * gz));

    // Rep detection. The envelope follows |m| whether or not we are counting,
    // so switching assignment mid-set does not need a fresh warm-up.
    const float abs_m = std::fabs(m);
    if (!env_init_) {
        env_abs_ = abs_m;
        env_init_ = true;
    } else {
        env_abs_ += kRepEnvelopeAlpha * (abs_m - env_abs_);
    }

    if (gate_ != RepGate::Off) {
        const float h = std::max(kRepThresholdRatio * env_abs_, kRepFloorG);
        feedTracker(primary_, m, h, sample.timestamp_ms, true);
        feedTracker(secondary_, m, h * kConfidenceRatio, sample.timestamp_ms, false);
    }

    ++window_samples_;
}

void ActivityAggregator::feedTracker(RepTracker &t, float m, float h, uint32_t now_ms,
                                     bool primary)
{
    switch (t.state) {
    case RepState::Idle:
        if (m < -h) {
            t.state = RepState::Trough;
            t.start_ms = now_ms;
            t.min_g = m;
            t.max_g = m;
            if (primary) {
                seg_len_ = 0;
                pushSegment(m);
            }
        }
        break;
    case RepState::Trough:
        // Stopping mid-rep in Trough would leave start_ms stale and drop the
        // first rep of the next set; time out cleanly back to Idle.
        if (static_cast<int32_t>(now_ms - t.start_ms) > 0 &&
            static_cast<float>(now_ms - t.start_ms) / 1000.0f > band_max_s_) {
            t.state = RepState::Idle;
            if (primary) {
                seg_len_ = 0;
            }
            break;
        }
        t.min_g = std::min(t.min_g, m);
        t.max_g = std::max(t.max_g, m);
        if (primary) {
            pushSegment(m);
        }
        if (m > h) {
            t.state = RepState::Peak;
        }
        break;
    case RepState::Peak:
        if (static_cast<int32_t>(now_ms - t.start_ms) > 0 &&
            static_cast<float>(now_ms - t.start_ms) / 1000.0f > band_max_s_) {
            t.state = RepState::Idle;
            if (primary) {
                seg_len_ = 0;
            }
            break;
        }
        t.min_g = std::min(t.min_g, m);
        t.max_g = std::max(t.max_g, m);
        if (primary) {
            pushSegment(m);
        }
        if (m < -h) {
            const float period_s = static_cast<float>(now_ms - t.start_ms) / 1000.0f;
            if (period_s >= kRepMinDurationS && period_s >= band_min_s_ &&
                period_s <= band_max_s_) {
                if (t.count < 255) {
                    ++t.count;
                }
                if (primary) {
                    finalizeRep(period_s, now_ms);
                }
            }
            // The crossing that completes one rep is the trough of the next.
            t.state = RepState::Trough;
            t.start_ms = now_ms;
            t.min_g = m;
            t.max_g = m;
            if (primary) {
                seg_len_ = 0;
                pushSegment(m);
            }
        }
        break;
    }
}

void ActivityAggregator::pushSegment(float m)
{
    if (seg_len_ < kSegmentCapacity) {
        seg_buf_[seg_len_++] = m;
    }
}

void ActivityAggregator::finalizeRep(float period_s, uint32_t now_ms)
{
    if (seg_len_ < 2) {
        return;
    }

    float mn = seg_buf_[0];
    float mx = seg_buf_[0];
    for (uint32_t i = 1; i < seg_len_; ++i) {
        mn = std::min(mn, seg_buf_[i]);
        mx = std::max(mx, seg_buf_[i]);
    }
    const float amp = mx - mn;

    float wave[kWavePoints];
    resampleTo(seg_buf_, seg_len_, wave, kWavePoints);
    float mean = 0.0f;
    for (uint32_t k = 0; k < kWavePoints; ++k) {
        mean += wave[k];
    }
    mean /= static_cast<float>(kWavePoints);
    float half = 0.0f;
    for (uint32_t k = 0; k < kWavePoints; ++k) {
        half = std::max(half, std::fabs(wave[k] - mean));
    }
    if (half < 1e-6f) {
        half = 1.0f;  // a flat rep has no shape; correlation will score it 0
    }
    for (uint32_t k = 0; k < kWavePoints; ++k) {
        wave[k] = (wave[k] - mean) / half;
    }

    float curvature = 0.0f;
    for (uint32_t k = 1; k + 1 < kWavePoints; ++k) {
        const float d = wave[k + 1] - 2.0f * wave[k] + wave[k - 1];
        curvature += d * d;
    }
    curvature /= static_cast<float>(kWavePoints - 2);

    // Oldest out. Six records is ~1 KB of pointers to move, once per rep.
    if (rep_fill_ == 6) {
        for (uint32_t i = 0; i + 1 < 6; ++i) {
            reps_[i] = reps_[i + 1];
        }
        rep_fill_ = 5;
    }
    RepRecord &r = reps_[rep_fill_++];
    r.amp_g = amp;
    r.period_s = period_s;
    r.curvature = curvature;
    r.completed_ms = now_ms;
    std::memcpy(r.wave, wave, sizeof(r.wave));

    last_rep_amp_g_ = amp;
    last_rep_period_s_ = period_s;

    // Calibration: the first three accepted reps of a fresh exercise define
    // the participant's own good rep, so quality can start at rep four.
    if (!baseline_.valid && calibration_reps_ < kCalibrationReps) {
        calibration_amp_[calibration_reps_] = amp;
        calibration_curv_[calibration_reps_] = curvature;
        ++calibration_reps_;
        if (calibration_reps_ == kCalibrationReps) {
            baseline_.amp_g = percentile75(calibration_amp_, kCalibrationReps);
            baseline_.curvature = medianOf(calibration_curv_, kCalibrationReps);
            baseline_.valid = true;
        }
    }
}

void ActivityAggregator::computeQuality(ActivityWindow &window, uint32_t now_ms)
{
    if (!baseline_.valid || baseline_.amp_g <= 1e-4f) {
        return;
    }

    // Reps that still describe "now". A set that paused for 20 s is over.
    // Guard against sensor_task preemption stamping completed_ms slightly after
    // a lower-priority caller's `now_ms` (which would otherwise underflow).
    uint32_t n = 0;
    for (uint32_t i = 0; i < rep_fill_; ++i) {
        const int32_t age_ms = static_cast<int32_t>(now_ms - reps_[i].completed_ms);
        if (age_ms <= static_cast<int32_t>(kQualityBufferMs)) {
            ++n;
        }
    }
    if (n < kQualityMinReps) {
        return;
    }
    const uint32_t first = rep_fill_ - n;

    // rom: the last three amplitudes, against the personal baseline.
    float amps[3];
    uint32_t amp_count = 0;
    const uint32_t amp_from = rep_fill_ - std::min<uint32_t>(3, n);
    for (uint32_t i = amp_from; i < rep_fill_; ++i) {
        amps[amp_count++] = reps_[i].amp_g;
    }
    const float amp_med = medianOf(amps, amp_count);

    // consistency: amplitude and tempo scatter plus shape agreement. The
    // explicit CV terms exist because correlation is scale-invariant and cannot
    // see either (measured: half amplitude still correlates at 1.000).
    float sum_a = 0.0f;
    float sum_a2 = 0.0f;
    float sum_t = 0.0f;
    float sum_t2 = 0.0f;
    for (uint32_t i = first; i < rep_fill_; ++i) {
        sum_a += reps_[i].amp_g;
        sum_a2 += reps_[i].amp_g * reps_[i].amp_g;
        sum_t += reps_[i].period_s;
        sum_t2 += reps_[i].period_s * reps_[i].period_s;
    }
    const float fn = static_cast<float>(n);
    const float mean_a = sum_a / fn;
    const float mean_t = sum_t / fn;
    const float var_a = std::max(0.0f, sum_a2 / fn - mean_a * mean_a);
    const float var_t = std::max(0.0f, sum_t2 / fn - mean_t * mean_t);
    const float cv_a = mean_a > 1e-4f ? std::sqrt(var_a) / mean_a : 0.0f;
    const float cv_t = mean_t > 1e-4f ? std::sqrt(var_t) / mean_t : 0.0f;

    float column[6];
    float median_wave[kWavePoints];
    for (uint32_t k = 0; k < kWavePoints; ++k) {
        uint32_t c = 0;
        for (uint32_t i = first; i < rep_fill_; ++i) {
            column[c++] = reps_[i].wave[k];
        }
        median_wave[k] = medianOf(column, n);
    }
    float shape_dev = 0.0f;
    for (uint32_t i = first; i < rep_fill_; ++i) {
        shape_dev += 1.0f - correlation(reps_[i].wave, median_wave, kWavePoints);
    }
    shape_dev /= fn;

    // Consistency is the weakest of the three, not their average: averaging
    // caps a fully inconsistent dimension at 0.67, which sits above the 0.6
    // check threshold and hides it — the same dilution the server-side
    // aggregate was changed to avoid.
    const float bad = std::max({std::min(1.0f, cv_a / kVariabilityCap),
                                std::min(1.0f, cv_t / kVariabilityCap),
                                std::min(1.0f, shape_dev / kVariabilityCap)});
    window.quality.consistency = clamp01(1.0f - bad);

    window.quality.rom = sat(amp_med / baseline_.amp_g);

    float curls[6];
    uint32_t curl_count = 0;
    for (uint32_t i = first; i < rep_fill_; ++i) {
        curls[curl_count++] = reps_[i].curvature;
    }
    const float curvature_med = medianOf(curls, curl_count);
    window.quality.smoothness =
        sat((baseline_.curvature + kSmoothnessFloor) / (curvature_med + kSmoothnessFloor));

    window.has_quality = true;
    updateBaseline(amp_med, curvature_med);
}

void ActivityAggregator::updateBaseline(float amp_med_g, float curvature_med)
{
    // Improve-only: the baseline follows genuine progress and never ratchets
    // down through a fatiguing set, which would quietly lower the bar.
    if (amp_med_g > baseline_.amp_g) {
        baseline_.amp_g += kBaselineAlpha * (amp_med_g - baseline_.amp_g);
    }
    if (curvature_med > 0.0f && curvature_med < baseline_.curvature) {
        baseline_.curvature += kBaselineAlpha * (curvature_med - baseline_.curvature);
    }
}

bool ActivityAggregator::cut(uint32_t now_ms)
{
    const bool published = closeWindow(now_ms);
    window_start_ms_ = now_ms;
    window_samples_ = 0;
    sum_enmo_ = 0.0f;
    active_samples_ = 0;
    max_gyro_dps_ = 0.0f;
    timed_samples_ = 0;
    primary_.count = 0;
    secondary_.count = 0;
    return published;
}

bool ActivityAggregator::closeWindow(uint32_t now_ms)
{
    // Reps completed in this window count towards the set total even when the
    // window is too thin to publish (a stall during Wi-Fi association): the
    // participant did them.
    const uint32_t reps_total = static_cast<uint32_t>(total_reps_) + primary_.count;
    total_reps_ = static_cast<uint16_t>(reps_total > 0xFFFFu ? 0xFFFFu : reps_total);

    const uint32_t expected =
        window_ms_ * kNominalSampleHz / 1000u * kMinCoveragePercent / 100u;
    if (window_samples_ < expected) {
        return false;  // not enough coverage to describe the window
    }

    const float enmo = sum_enmo_ / static_cast<float>(window_samples_);
    const bool still = active_samples_ == 0 && max_gyro_dps_ < kStillGyroDps;
    if (still && quiet_enmo_ <= 0.0f) {
        // First quiet window of the session measures this strap's noise floor.
        quiet_enmo_ = std::clamp(enmo, kQuietMinG, kQuietMaxG);
    }

    const float base = quiet_enmo_ > 0.0f ? quiet_enmo_ : kQuietDefaultG;
    pending_.enmo_g = enmo;
    pending_.intensity = clamp01((enmo - base) / kIntensitySpanG);
    pending_.active_fraction =
        static_cast<float>(active_samples_) / static_cast<float>(window_samples_);
    pending_.worn = decideWorn();
    pending_.reps = primary_.count;
    // Confidence is a ratio, not a difference. A small movement sits between
    // the two thresholds: the primary still counts it, the stricter counter
    // sees nothing, and a one-rep window would slip through a +/-1 tolerance
    // while the same disagreement repeats in every window (measured: 8 of 12
    // windows passed). Requiring the stricter counter to find at least half the
    // reps flags that case immediately and still tolerates a single rep landing
    // on a window boundary.
    pending_.reps_consistent =
        static_cast<int>(secondary_.count) * 2 >= static_cast<int>(primary_.count);

    // Quality is all-or-nothing (ACTIVITY_SCORING §6.4): whenever any gate
    // fails the object is omitted, never defaulted.
    // Seconds, from the share of samples that matched and the real elapsed
    // time, so a window cut early or stretched by a stall stays honest.
    pending_.has_timed = timed_ != TimedMode::None;
    pending_.timed_s = 0.0f;
    if (pending_.has_timed) {
        const uint32_t elapsed_ms = now_ms - window_start_ms_;
        pending_.timed_s = static_cast<float>(elapsed_ms) / 1000.0f *
                           static_cast<float>(timed_samples_) /
                           static_cast<float>(window_samples_);
        // The frame says `dur` = one window, so never claim more than that,
        // even when the frame task cut a little late.
        pending_.timed_s =
            std::min(pending_.timed_s, static_cast<float>(window_ms_) / 1000.0f);
        // Off the body, a still band is not a plank.
        if (pending_.worn) {
            total_timed_s_ += pending_.timed_s;
        }
    }

    pending_.has_quality = false;
    pending_.quality = QualityScores{};
    if (pending_.worn && pending_.reps_consistent && gate_ != RepGate::Off) {
        computeQuality(pending_, now_ms);
    }

    have_pending_ = true;
    return true;
}

bool ActivityAggregator::decideWorn() const
{
    const bool still = active_samples_ == 0 && max_gyro_dps_ < kStillGyroDps;
    if (!still) {
        return true;
    }
    // Still and not rotating. Only a known HR contact says the band is on a
    // body; unknown contact stays optimistically worn (see the header).
    return !hr_contact_known_ || hr_contact_;
}

bool ActivityAggregator::takeWindow(ActivityWindow &out)
{
    if (!have_pending_) {
        return false;
    }
    out = pending_;
    have_pending_ = false;
    return true;
}

}  // namespace band
