// Per-window accelerometer metrics (docs/ACTIVITY_SCORING.md §3-§5).
// Pure C++: no ESP-IDF, no FreeRTOS, no heap. See test/activity_test.cpp.

#include "core/activity.hpp"

#include <algorithm>
#include <cmath>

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

// A window is only published when it holds at least this share of the nominal
// sample count; after a stall (Wi-Fi association, I2C retries) the summary
// would be computed from a handful of samples.
constexpr uint32_t kNominalSampleHz = 25;
constexpr uint32_t kMinCoveragePercent = 50;

inline float clamp01(float v)
{
    return std::clamp(v, 0.0f, 1.0f);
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

}  // namespace

RepGate repGateFor(const char *exercise, const char *category)
{
    if (exercise == nullptr || exercise[0] == '\0') {
        return RepGate::Off;
    }
    // Endurance/cardio blocks are prescribed in minutes, not repetitions. The
    // schema seeds `strength`/`endurance`; the protocol example shows
    // `squat_lunge`. Only the non-repetition words matter here, so both land
    // somewhere sensible.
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

    env_abs_ = 0.0f;
    env_init_ = false;
    primary_ = RepTracker{};
    secondary_ = RepTracker{};
    last_rep_amp_g_ = 0.0f;
    last_rep_period_s_ = 0.0f;

    pending_ = ActivityWindow{};
    have_pending_ = false;
}

void ActivityAggregator::setAssignment(const char *exercise, const char *category)
{
    gate_ = repGateFor(exercise, category);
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

void ActivityAggregator::onSample(const ActivitySample& sample)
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
        closeWindow();
        window_start_ms_ = sample.timestamp_ms;
        window_samples_ = 0;
        sum_enmo_ = 0.0f;
        active_samples_ = 0;
        max_gyro_dps_ = 0.0f;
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
    if (linear_mag > active_floor) {
        ++active_samples_;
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

void ActivityAggregator::feedTracker(RepTracker& t, float m, float h, uint32_t now_ms,
                                     bool primary)
{
    switch (t.state) {
    case RepState::Idle:
        if (m < -h) {
            t.state = RepState::Trough;
            t.start_ms = now_ms;
            t.min_g = m;
            t.max_g = m;
        }
        break;
    case RepState::Trough:
        t.min_g = std::min(t.min_g, m);
        t.max_g = std::max(t.max_g, m);
        if (m > h) {
            t.state = RepState::Peak;
        }
        break;
    case RepState::Peak:
        t.min_g = std::min(t.min_g, m);
        t.max_g = std::max(t.max_g, m);
        if (m < -h) {
            const float period_s = static_cast<float>(now_ms - t.start_ms) / 1000.0f;
            if (period_s >= kRepMinDurationS && period_s >= band_min_s_ &&
                period_s <= band_max_s_) {
                if (t.count < 255) {
                    ++t.count;
                }
                if (primary) {
                    last_rep_amp_g_ = t.max_g - t.min_g;
                    last_rep_period_s_ = period_s;
                }
            }
            // The crossing that completes one rep is the trough of the next.
            t.state = RepState::Trough;
            t.start_ms = now_ms;
            t.min_g = m;
            t.max_g = m;
        }
        break;
    }
}

void ActivityAggregator::closeWindow()
{
    const uint32_t expected =
        window_ms_ * kNominalSampleHz / 1000u * kMinCoveragePercent / 100u;
    if (window_samples_ < expected) {
        return;  // not enough coverage to describe the window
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
    have_pending_ = true;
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

bool ActivityAggregator::takeWindow(ActivityWindow& out)
{
    if (!have_pending_) {
        return false;
    }
    out = pending_;
    have_pending_ = false;
    return true;
}

}  // namespace band
