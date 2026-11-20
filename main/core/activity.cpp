// Per-window 6-axis IMU activity metrics (docs/ACTIVITY_SCORING.md, alg `q3`).
// Pure C++: no ESP-IDF, no FreeRTOS, no heap. See test/activity_test.cpp.

#include "core/activity.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace band {
namespace {

struct Biquad {
    float b0, b1, b2, a1, a2;
};

// Movement band-pass on the vertical acceleration channel: 0.15 Hz HP then
// 2.5 Hz LP (2nd-order Butterworth, fs = 25 Hz). Removes residual posture
// drift and high-frequency sensor noise while preserving 0.2-2.5 Hz motion
// and 3.5 Hz jerk cues.
constexpr Biquad kMovHp{0.9736948117f, -1.9473896234f, 0.9736948117f, -1.9466975408f,
                        0.9480817061f};
constexpr Biquad kMovLp{0.0674552739f, 0.1349105478f, 0.0674552739f, -1.1429805025f,
                        0.4128015981f};

inline float stepBiquad(const Biquad &c, float x, float &z1, float &z2)
{
    const float y = c.b0 * x + z1;
    z1 = c.b1 * x - c.a1 * y + z2;
    z2 = c.b2 * x - c.a2 * y;
    return y;
}

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kStandardGravity = 9.80665f;

// 6-axis complementary gravity tracker gain (rad/s, ~0.24 Hz crossover).
constexpr float kGravityKp = 1.5f;

// ENMO quiet-baseline deadband and intensity span (§4.1).
constexpr float kQuietDefaultG = 0.010f;
constexpr float kQuietMinG = 0.002f;
constexpr float kQuietMaxG = 0.020f;
constexpr float kIntensitySpanG = 0.12f;

// Adaptive quiet floor for active_fraction / carry (§4.2).
constexpr float kActiveFloorG = 0.015f;
constexpr float kActiveFloorMaxG = 0.05f;
constexpr float kQuietEnmoG = 0.02f;
constexpr float kFloorAlpha = 0.02f;
constexpr uint32_t kFloorBootstrapSamples = 40;
constexpr float kStillGyroDps = 10.0f;

// Dual-channel turnaround rep detection (`q3`):
//   - Rotational: 3D gyro principal angle (degrees). 30 deg rejects casual
//     fidgeting while cleanly catching curls (110-155 deg), rows (30-45 deg),
//     raises/flys (60-130 deg), and arm rainbows (175-250 deg).
//   - Vertical: 6-axis world-vertical displacement (cm). 8 cm rejects fidgets
//     (<4 cm) while catching fast upper-body presses/curls (10-35 cm), rows
//     (20-35 cm), and squats (55-75 cm).
constexpr float kRotMinAmpDeg = 30.0f;
constexpr float kVertMinAmpCm = 8.0f;
constexpr float kRotNormScale = 30.0f;   // 1.0 normalized unit for auto-selection
constexpr float kVertNormScale = 15.0f;
constexpr float kConfidenceRatio = 1.6f; // secondary counter min_amp multiple
constexpr float kRepMinDurationS = 0.40f;
constexpr uint32_t kEndOfSetPauseMs = 450;

// Period bands (§5.3), in seconds.
constexpr float kLowerBodyMinS = 1.2f;
constexpr float kLowerBodyMaxS = 6.0f;
constexpr float kUpperBodyMinS = 0.7f;
constexpr float kUpperBodyMaxS = 6.0f;
constexpr float kGenericMinS = 0.7f;
constexpr float kGenericMaxS = 8.0f;  // accommodates slow 4-7 s mobility sweeps

// Posture-aware Hold thresholds (§5.5 / `q3`).
constexpr float kHoldStillLinG = 0.07f;
constexpr float kHoldStillGyroDps = 20.0f;
constexpr float kHoldBreakGyroDps = 35.0f;
constexpr float kHoldMaxTiltDeg = 18.0f;
constexpr float kHoldLockSec = 1.0f;

// Quality (§6).
constexpr uint32_t kQualityMinReps = 3;
constexpr float kSatKnee = 0.5f;
constexpr float kVariabilityCap = 0.40f;
constexpr float kShapeCap = 0.25f;
constexpr float kSmoothnessFloor = 0.02f;
constexpr float kBaselineAlpha = 0.05f;
constexpr uint32_t kCalibrationReps = 3;
constexpr uint32_t kQualityBufferMs = 20000;

constexpr uint32_t kNominalSampleHz = 25;
constexpr uint32_t kMinCoveragePercent = 50;

inline float clamp01(float v)
{
    return std::clamp(v, 0.0f, 1.0f);
}

inline float sat(float u)
{
    return std::clamp((u - kSatKnee) / (1.0f - kSatKnee), 0.0f, 1.0f);
}

inline char lowerAscii(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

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

// Sorts in place; callers pass a scratch copy.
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

// Normalized MAD / median (1.4826 * MAD / median). Agrees with std/mean on
// normal scatter while ignoring a lone Rep-1 stance-setup outlier when n >= 4.
float robustCv(const float *vals, uint32_t n)
{
    if (n < 2) {
        return 0.0f;
    }
    float tmp[6]{};
    const uint32_t count = std::min<uint32_t>(n, 6u);
    for (uint32_t i = 0; i < count; ++i) {
        tmp[i] = vals[i];
    }
    const float med = medianOf(tmp, count);
    if (med <= 1e-4f) {
        return 0.0f;
    }
    for (uint32_t i = 0; i < count; ++i) {
        tmp[i] = std::fabs(vals[i] - med);
    }
    const float mad = medianOf(tmp, count);
    return 1.4826f * mad / med;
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

void normalizeWave(const float *src, uint32_t n, float *dst, uint32_t points)
{
    resampleTo(src, n, dst, points);
    float mean = 0.0f;
    for (uint32_t k = 0; k < points; ++k) {
        mean += dst[k];
    }
    mean /= static_cast<float>(points);
    float half = 0.0f;
    for (uint32_t k = 0; k < points; ++k) {
        half = std::max(half, std::fabs(dst[k] - mean));
    }
    if (half < 1e-6f) {
        half = 1.0f;
    }
    for (uint32_t k = 0; k < points; ++k) {
        dst[k] = (dst[k] - mean) / half;
    }
}

float curvatureOf(const float *wave, uint32_t points)
{
    if (points < 3) {
        return 0.0f;
    }
    float c = 0.0f;
    for (uint32_t k = 1; k + 1 < points; ++k) {
        const float d = wave[k + 1] - 2.0f * wave[k] + wave[k - 1];
        c += d * d;
    }
    return c / static_cast<float>(points - 2);
}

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

enum class CategoryGate : uint8_t { Unknown, Counted, NotCounted };

// Clinic functional categories: Mobility joins Hinge and Core in Generic
// (0.7-8.0 s) so arm rainbows, wall angels, thoracic rotations, and airplanes
// track reps and angular ROM automatically via the rotational channel.
CategoryGate gateForCategory(const char *category, RepGate &gate)
{
    if (iequals(category, "squat_lunge")) {
        gate = RepGate::LowerBody;
        return CategoryGate::Counted;
    }
    if (iequals(category, "push") || iequals(category, "pull")) {
        gate = RepGate::UpperBody;
        return CategoryGate::Counted;
    }
    if (iequals(category, "hinge") || iequals(category, "core") ||
        iequals(category, "mobility")) {
        gate = RepGate::Generic;
        return CategoryGate::Counted;
    }
    if (iequals(category, "carry") || iequals(category, "stretch")) {
        gate = RepGate::Off;
        return CategoryGate::NotCounted;
    }
    return CategoryGate::Unknown;
}

RepGate legacyGateFor(const char *exercise, const char *category)
{
    if (icontains(category, "endurance") || icontains(category, "cardio") ||
        icontains(category, "warmup") || icontains(category, "cooldown") ||
        icontains(category, "balance")) {
        return RepGate::Off;
    }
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
            if (kind == CategoryGate::Counted) {
                return category_gate;
            }
            const RepGate legacy = legacyGateFor(exercise, nullptr);
            return legacy == RepGate::Off ? RepGate::Generic : legacy;
        }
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

void ActivityAggregator::resetChannel(ChannelTracker &ch, bool keep_baseline)
{
    const QualityBaseline saved = ch.baseline;
    ch = ChannelTracker{};
    if (keep_baseline) {
        ch.baseline = saved;
    }
}

void ActivityAggregator::reset(uint32_t now_ms)
{
    gb_[0] = 0.0f;
    gb_[1] = 0.0f;
    gb_[2] = 1.0f;
    g_mag_ = 1.0f;
    last_sample_ms_ = 0;
    primed_ = false;

    mov_hp_z1_ = mov_hp_z2_ = 0.0f;
    mov_lp_z1_ = mov_lp_z2_ = 0.0f;
    vel_v_ = 0.0f;
    vel_dc_ = 0.0f;
    disp_v_ = 0.0f;

    for (int k = 0; k < 3; ++k) {
        theta_[k] = 0.0f;
        theta_lp_[k] = 0.0f;
        for (int j = 0; j < 3; ++j) {
            cov_g_[k][j] = 0.0f;
        }
    }
    gyro_lp_z1_ = gyro_lp_z2_ = 0.0f;
    u_g_[0] = 0.57735f;
    u_g_[1] = 0.57735f;
    u_g_[2] = 0.57735f;
    env_rot_ = 0.0f;
    env_vert_ = 0.0f;

    window_start_ms_ = now_ms;
    window_samples_ = 0;
    sum_enmo_ = 0.0f;
    active_samples_ = 0;
    max_gyro_dps_ = 0.0f;
    timed_samples_ = 0;

    hold_locked_ = false;
    hold_still_s_ = 0.0f;
    hold_still_samples_ = 0;
    hold_win_samples_ = 0;
    hold_tilt_sum_ = 0.0f;
    hold_tilt_max_ = 0.0f;
    hold_gyro_sum_ = 0.0f;

    resetChannel(rot_ch_, true);
    resetChannel(vert_ch_, true);
    last_rep_amp_ = 0.0f;
    last_rep_period_s_ = 0.0f;

    pending_ = ActivityWindow{};
    have_pending_ = false;
}

void ActivityAggregator::setAssignment(const char *exercise, const char *category,
                                       const char *tracking)
{
    gate_ = repGateFor(exercise, category, tracking);
    timed_ = timedModeFor(exercise, category, tracking);
    timed_samples_ = 0;
    total_reps_ = 0;
    total_timed_s_ = 0.0f;

    switch (gate_) {
    case RepGate::LowerBody:
        band_min_s_ = kLowerBodyMinS;
        band_max_s_ = kLowerBodyMaxS;
        active_chan_ = MotionChannel::Vertical;
        break;
    case RepGate::UpperBody:
        band_min_s_ = kUpperBodyMinS;
        band_max_s_ = kUpperBodyMaxS;
        active_chan_ = MotionChannel::Rotational;
        break;
    case RepGate::Generic:
        band_min_s_ = kGenericMinS;
        band_max_s_ = kGenericMaxS;
        active_chan_ = MotionChannel::Rotational;
        break;
    case RepGate::Off:
    default:
        band_min_s_ = 0.0f;
        band_max_s_ = 0.0f;
        active_chan_ = MotionChannel::Rotational;
        break;
    }

    // Reset channel-selection envelopes & PCA so a new exercise learns fresh.
    for (int k = 0; k < 3; ++k) {
        theta_[k] = 0.0f;
        theta_lp_[k] = 0.0f;
        for (int j = 0; j < 3; ++j) {
            cov_g_[k][j] = 0.0f;
        }
    }
    vel_v_ = 0.0f;
    vel_dc_ = 0.0f;
    disp_v_ = 0.0f;
    env_rot_ = 0.0f;
    env_vert_ = 0.0f;

    hold_locked_ = false;
    hold_still_s_ = 0.0f;
    hold_still_samples_ = 0;
    hold_win_samples_ = 0;
    hold_tilt_sum_ = 0.0f;
    hold_tilt_max_ = 0.0f;
    hold_gyro_sum_ = 0.0f;

    resetChannel(rot_ch_, false);
    resetChannel(vert_ch_, false);
    last_rep_amp_ = 0.0f;
    last_rep_period_s_ = 0.0f;

    pending_ = ActivityWindow{};
    have_pending_ = false;
}

QualityBaseline ActivityAggregator::baseline() const
{
    const ChannelTracker &ch = (active_chan_ == MotionChannel::Vertical) ? vert_ch_ : rot_ch_;
    return ch.baseline;
}

void ActivityAggregator::setBaseline(const QualityBaseline &baseline)
{
    if (!baseline.valid || baseline.amp <= 0.0f) {
        rot_ch_.baseline = QualityBaseline{};
        rot_ch_.calib_count = 0;
        vert_ch_.baseline = QualityBaseline{};
        vert_ch_.calib_count = 0;
        return;
    }
    if (baseline.channel == MotionChannel::Rotational) {
        rot_ch_.baseline = baseline;
        rot_ch_.calib_count = 0;
        rot_ch_.outlier_checked = true;
    } else if (baseline.channel == MotionChannel::Vertical) {
        vert_ch_.baseline = baseline;
        vert_ch_.calib_count = 0;
        vert_ch_.outlier_checked = true;
    } else {
        // Legacy/unspecified channel: attach to the currently active channel.
        ChannelTracker &ch = (active_chan_ == MotionChannel::Vertical) ? vert_ch_ : rot_ch_;
        ch.baseline = baseline;
        ch.baseline.channel = active_chan_;
        ch.calib_count = 0;
        ch.outlier_checked = true;
    }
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
    const float g_dps[3] = {
        sample.gyro_dps[0],
        sample.gyro_dps[1],
        sample.gyro_dps[2],
    };
    const float a_norm = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    const float gyro_mag = std::sqrt(g_dps[0] * g_dps[0] + g_dps[1] * g_dps[1] + g_dps[2] * g_dps[2]);

    float dt = 0.04f;
    if (!primed_) {
        if (a_norm > 0.05f) {
            gb_[0] = a[0] / a_norm;
            gb_[1] = a[1] / a_norm;
            gb_[2] = a[2] / a_norm;
            g_mag_ = (a_norm >= 0.90f && a_norm <= 1.10f) ? a_norm : 1.0f;
        } else {
            gb_[0] = 0.0f;
            gb_[1] = 0.0f;
            gb_[2] = 1.0f;
            g_mag_ = 1.0f;
        }
        last_sample_ms_ = sample.timestamp_ms;
    } else {
        const int32_t dt_ms = static_cast<int32_t>(sample.timestamp_ms - last_sample_ms_);
        if (dt_ms > 0) {
            dt = std::clamp(static_cast<float>(dt_ms) / 1000.0f, 0.005f, 0.20f);
        }
        last_sample_ms_ = sample.timestamp_ms;

        // 1. Propagate body-frame gravity vector by -omega x g_b.
        const float wx = g_dps[0] * kDegToRad;
        const float wy = g_dps[1] * kDegToRad;
        const float wz = g_dps[2] * kDegToRad;
        const float dgx = -(wy * gb_[2] - wz * gb_[1]);
        const float dgy = -(wz * gb_[0] - wx * gb_[2]);
        const float dgz = -(wx * gb_[1] - wy * gb_[0]);
        gb_[0] += dgx * dt;
        gb_[1] += dgy * dt;
        gb_[2] += dgz * dt;
        const float gn = std::sqrt(gb_[0] * gb_[0] + gb_[1] * gb_[1] + gb_[2] * gb_[2]);
        if (gn > 1e-6f) {
            gb_[0] /= gn;
            gb_[1] /= gn;
            gb_[2] /= gn;
        }

        // 2. Soft accelerometer correction (down-weighted during strong linear motion).
        if (a_norm > 0.65f && a_norm < 1.45f) {
            const float w_acc = std::max(0.15f, 1.0f - 2.0f * std::fabs(a_norm - g_mag_));
            const float alpha = std::min(0.5f, kGravityKp * w_acc * dt);
            gb_[0] += alpha * (a[0] / a_norm - gb_[0]);
            gb_[1] += alpha * (a[1] / a_norm - gb_[1]);
            gb_[2] += alpha * (a[2] / a_norm - gb_[2]);
            const float gn2 = std::sqrt(gb_[0] * gb_[0] + gb_[1] * gb_[1] + gb_[2] * gb_[2]);
            if (gn2 > 1e-6f) {
                gb_[0] /= gn2;
                gb_[1] /= gn2;
                gb_[2] /= gn2;
            }
        }

        // 3. Track resting 1g sensor scale offset so vertical integration never drifts.
        if (gyro_mag < 20.0f && a_norm >= 0.90f && a_norm <= 1.10f) {
            g_mag_ += 0.02f * (a_norm - g_mag_);
        }
    }

    // Close on window boundary before accumulating so every sample lands in
    // exactly one window.
    if (window_samples_ > 0 && sample.timestamp_ms - window_start_ms_ >= window_ms_) {
        (void)closeWindow(sample.timestamp_ms);
        window_start_ms_ = sample.timestamp_ms;
        window_samples_ = 0;
        sum_enmo_ = 0.0f;
        active_samples_ = 0;
        max_gyro_dps_ = 0.0f;
        timed_samples_ = 0;
        hold_win_samples_ = 0;
        hold_tilt_sum_ = 0.0f;
        hold_tilt_max_ = 0.0f;
        hold_gyro_sum_ = 0.0f;
        rot_ch_.window_count = 0;
        rot_ch_.sec_window_count = 0;
        vert_ch_.window_count = 0;
        vert_ch_.sec_window_count = 0;
    }
    if (window_samples_ == 0) {
        window_start_ms_ = sample.timestamp_ms;
    }

    const float lin[3] = {
        a[0] - g_mag_ * gb_[0],
        a[1] - g_mag_ * gb_[1],
        a[2] - g_mag_ * gb_[2],
    };
    const float lin_mag = std::sqrt(lin[0] * lin[0] + lin[1] * lin[1] + lin[2] * lin[2]);
    // Standard GGIR ENMO: Euclidean Norm Minus One g (ACTIVITY_SCORING §4.1).
    const float enmo = std::max(0.0f, a_norm - 1.0f);
    const float a_vert_raw = (a[0] * gb_[0] + a[1] * gb_[1] + a[2] * gb_[2]) - g_mag_;

    if (!primed_) {
        mov_hp_z1_ = -kMovHp.b0 * a_vert_raw;
        mov_hp_z2_ = kMovHp.b2 * a_vert_raw;
        mov_lp_z1_ = 0.0f;
        mov_lp_z2_ = 0.0f;
        primed_ = true;
    }

    const float a_vert_hp = stepBiquad(kMovHp, a_vert_raw, mov_hp_z1_, mov_hp_z2_);
    const float a_vert = stepBiquad(kMovLp, a_vert_hp, mov_lp_z1_, mov_lp_z2_);

    // Quiet-floor tracking for active_fraction and Carry timed mode.
    if (enmo < kQuietEnmoG) {
        if (floor_samples_ < kFloorBootstrapSamples) {
            ++floor_samples_;
            lin_floor_ += (lin_mag - lin_floor_) / static_cast<float>(floor_samples_);
        } else {
            lin_floor_ += kFloorAlpha * (lin_mag - lin_floor_);
        }
        floor_init_ = true;
    }
    const float active_floor =
        floor_init_ ? std::clamp(3.0f * lin_floor_, kActiveFloorG, kActiveFloorMaxG)
                    : kActiveFloorG;

    sum_enmo_ += enmo;
    const bool moving = lin_mag > active_floor;
    if (moving) {
        ++active_samples_;
    }
    max_gyro_dps_ = std::max(max_gyro_dps_, gyro_mag);

    // Hold / Timed accounting (`q3` posture-locked Hold).
    if (timed_ == TimedMode::Timed) {
        if (moving) {
            ++timed_samples_;
        }
    } else if (timed_ == TimedMode::Hold) {
        const float hold_lin_cap = std::max(active_floor, kHoldStillLinG);
        const bool is_still = (lin_mag <= hold_lin_cap) && (gyro_mag <= kHoldStillGyroDps);
        if (!hold_locked_) {
            if (is_still) {
                hold_still_s_ += dt;
                ++hold_still_samples_;
                if (hold_still_s_ >= kHoldLockSec) {
                    hold_locked_ = true;
                    hold_ref_[0] = gb_[0];
                    hold_ref_[1] = gb_[1];
                    hold_ref_[2] = gb_[2];
                    // Credit the settle samples that fell inside this window.
                    const uint32_t credit = std::min(hold_still_samples_, window_samples_ + 1u);
                    timed_samples_ = std::min(window_samples_ + 1u, timed_samples_ + credit);
                    hold_win_samples_ += credit;
                }
            } else {
                hold_still_s_ = 0.0f;
                hold_still_samples_ = 0;
            }
        } else {
            const float dot = std::clamp(
                gb_[0] * hold_ref_[0] + gb_[1] * hold_ref_[1] + gb_[2] * hold_ref_[2],
                -1.0f, 1.0f);
            const float tilt_deg = std::acos(dot) * kRadToDeg;
            if (is_still && tilt_deg <= kHoldMaxTiltDeg) {
                ++timed_samples_;
                ++hold_win_samples_;
                hold_tilt_sum_ += tilt_deg;
                hold_tilt_max_ = std::max(hold_tilt_max_, tilt_deg);
                hold_gyro_sum_ += gyro_mag;
                // Gentle posture settle tracking (tau ~ 20 s).
                hold_ref_[0] += 0.002f * (gb_[0] - hold_ref_[0]);
                hold_ref_[1] += 0.002f * (gb_[1] - hold_ref_[1]);
                hold_ref_[2] += 0.002f * (gb_[2] - hold_ref_[2]);
                const float rn = std::sqrt(hold_ref_[0] * hold_ref_[0] +
                                           hold_ref_[1] * hold_ref_[1] +
                                           hold_ref_[2] * hold_ref_[2]);
                if (rn > 1e-6f) {
                    hold_ref_[0] /= rn;
                    hold_ref_[1] /= rn;
                    hold_ref_[2] /= rn;
                }
            } else if (tilt_deg > kHoldMaxTiltDeg || gyro_mag > kHoldBreakGyroDps) {
                hold_locked_ = false;
                hold_still_s_ = 0.0f;
                hold_still_samples_ = 0;
            }
        }
    }

    // Channel R: 3D leaky-integrated gyro angle (deg) + online PCA.
    const float leak_th = std::exp(-dt / 2.5f);
    const float lp_a = 1.0f - std::exp(-dt * 2.0f * kPi * 2.5f);
    for (int k = 0; k < 3; ++k) {
        theta_[k] = theta_[k] * leak_th + g_dps[k] * dt;
        theta_lp_[k] += lp_a * (theta_[k] - theta_lp_[k]);
    }
    const float cov_dec = std::exp(-dt / 5.0f);
    for (int p = 0; p < 3; ++p) {
        for (int q = 0; q < 3; ++q) {
            cov_g_[p][q] = cov_g_[p][q] * cov_dec + theta_lp_[p] * theta_lp_[q];
        }
    }
    const float trace = cov_g_[0][0] + cov_g_[1][1] + cov_g_[2][2];
    if (trace > 1e-4f) {
        // Re-seed from the largest diagonal axis if u_g_ is nearly orthogonal
        // to the active rotation plane (e.g. switching from X-axis to Y-axis).
        const float rayleigh =
            u_g_[0] * (cov_g_[0][0] * u_g_[0] + cov_g_[0][1] * u_g_[1] + cov_g_[0][2] * u_g_[2]) +
            u_g_[1] * (cov_g_[1][0] * u_g_[0] + cov_g_[1][1] * u_g_[1] + cov_g_[1][2] * u_g_[2]) +
            u_g_[2] * (cov_g_[2][0] * u_g_[0] + cov_g_[2][1] * u_g_[1] + cov_g_[2][2] * u_g_[2]);
        if (rayleigh < 0.10f * trace) {
            int best_axis = 0;
            if (cov_g_[1][1] > cov_g_[best_axis][best_axis]) best_axis = 1;
            if (cov_g_[2][2] > cov_g_[best_axis][best_axis]) best_axis = 2;
            u_g_[0] = best_axis == 0 ? 1.0f : 0.0f;
            u_g_[1] = best_axis == 1 ? 1.0f : 0.0f;
            u_g_[2] = best_axis == 2 ? 1.0f : 0.0f;
        }
        for (int iter = 0; iter < 3; ++iter) {
            float nu[3] = {
                cov_g_[0][0] * u_g_[0] + cov_g_[0][1] * u_g_[1] + cov_g_[0][2] * u_g_[2],
                cov_g_[1][0] * u_g_[0] + cov_g_[1][1] * u_g_[1] + cov_g_[1][2] * u_g_[2],
                cov_g_[2][0] * u_g_[0] + cov_g_[2][1] * u_g_[1] + cov_g_[2][2] * u_g_[2],
            };
            const float n = std::sqrt(nu[0] * nu[0] + nu[1] * nu[1] + nu[2] * nu[2]);
            if (n > 1e-6f) {
                nu[0] /= n;
                nu[1] /= n;
                nu[2] /= n;
                const float dot_u = nu[0] * u_g_[0] + nu[1] * u_g_[1] + nu[2] * u_g_[2];
                if (dot_u < 0.0f) {
                    nu[0] = -nu[0];
                    nu[1] = -nu[1];
                    nu[2] = -nu[2];
                }
                u_g_[0] = nu[0];
                u_g_[1] = nu[1];
                u_g_[2] = nu[2];
            }
        }
    }
    const float rot_deg =
        theta_lp_[0] * u_g_[0] + theta_lp_[1] * u_g_[1] + theta_lp_[2] * u_g_[2];
    const float gyro_proj = g_dps[0] * u_g_[0] + g_dps[1] * u_g_[1] + g_dps[2] * u_g_[2];
    const float gyro_1d = stepBiquad(kMovLp, gyro_proj, gyro_lp_z1_, gyro_lp_z2_);

    // Channel T: world-vertical velocity (m/s) -> DC-blocked velocity -> displacement (cm).
    vel_v_ = vel_v_ * std::exp(-dt / 0.85f) + a_vert * kStandardGravity * dt;
    vel_dc_ += (1.0f - std::exp(-dt / 1.15f)) * (vel_v_ - vel_dc_);
    const float vel_ac = vel_v_ - vel_dc_;
    disp_v_ = disp_v_ * std::exp(-dt / 1.45f) + vel_ac * 100.0f * dt;

    // Channel envelopes & auto-selection (LowerBody stays Vertical).
    env_rot_ += 0.05f * (std::fabs(rot_deg) - env_rot_);
    env_vert_ += 0.05f * (std::fabs(disp_v_) - env_vert_);
    if (gate_ != RepGate::LowerBody && gate_ != RepGate::Off) {
        const float n_rot = env_rot_ / kRotNormScale;
        const float n_vert = env_vert_ / kVertNormScale;
        const bool rot_locked = rot_ch_.baseline.valid;
        const bool vert_locked = vert_ch_.baseline.valid;
        if (active_chan_ == MotionChannel::Rotational &&
            (!rot_locked || rot_ch_.window_count == 0) &&
            n_vert > (rot_locked ? 2.5f : 1.25f) * n_rot && n_vert > 0.35f) {
            active_chan_ = MotionChannel::Vertical;
        } else if (active_chan_ == MotionChannel::Vertical &&
                   (!vert_locked || vert_ch_.window_count == 0) &&
                   n_rot > (vert_locked ? 2.5f : 1.25f) * n_vert && n_rot > 0.35f) {
            active_chan_ = MotionChannel::Rotational;
        }
    }

    if (gate_ != RepGate::Off) {
        feedChannel(rot_ch_, rot_deg, gyro_1d, kRotMinAmpDeg, sample.timestamp_ms,
                    MotionChannel::Rotational);
        feedSecondary(rot_ch_, rot_deg, kRotMinAmpDeg * kConfidenceRatio, sample.timestamp_ms);

        feedChannel(vert_ch_, disp_v_, a_vert, kVertMinAmpCm, sample.timestamp_ms,
                    MotionChannel::Vertical);
        feedSecondary(vert_ch_, disp_v_, kVertMinAmpCm * kConfidenceRatio, sample.timestamp_ms);

        // If no reps have been reported yet on the default channel, switch early
        // when the alternate channel completes a valid rep (e.g. first shoulder press).
        if (gate_ != RepGate::LowerBody && total_reps_ == 0) {
            const float n_rot = env_rot_ / kRotNormScale;
            const float n_vert = env_vert_ / kVertNormScale;
            if (active_chan_ == MotionChannel::Rotational && rot_ch_.window_count == 0 &&
                vert_ch_.window_count > 0 && n_vert >= 0.70f * n_rot) {
                active_chan_ = MotionChannel::Vertical;
            } else if (active_chan_ == MotionChannel::Vertical && vert_ch_.window_count == 0 &&
                       rot_ch_.window_count > 0 && n_rot >= 0.70f * n_vert) {
                active_chan_ = MotionChannel::Rotational;
            }
        }
    }

    ++window_samples_;
}

void ActivityAggregator::finishRep(ChannelTracker &ch, uint32_t end_t, bool to_outbound,
                                   float pos, float rate, float min_amp, MotionChannel tag)
{
    if (ch.seg_len >= 2) {
        float mn = ch.seg_pos[0];
        float mx = ch.seg_pos[0];
        for (uint32_t i = 1; i < ch.seg_len; ++i) {
            mn = std::min(mn, ch.seg_pos[i]);
            mx = std::max(mx, ch.seg_pos[i]);
        }
        const float amp = mx - mn;
        const float period_s = static_cast<float>(end_t - ch.start_t) / 1000.0f;

        // Kinematic period guard on Vertical: rejects fast out-of-band oscillations
        // (e.g. 1.5 Hz arm swings) whose step-onset transient creates a slow DC hump
        // in integrated displacement while acceleration is oscillating much faster.
        bool kinematic_ok = true;
        if (tag == MotionChannel::Vertical && ch.seg_len >= 4) {
            float mean_p = 0.0f;
            float mean_r = 0.0f;
            for (uint32_t i = 0; i < ch.seg_len; ++i) {
                mean_p += ch.seg_pos[i];
                mean_r += ch.seg_rate[i];
            }
            const float inv_n = 1.0f / static_cast<float>(ch.seg_len);
            mean_p *= inv_n;
            mean_r *= inv_n;
            float var_p = 0.0f;
            float var_r = 0.0f;
            for (uint32_t i = 0; i < ch.seg_len; ++i) {
                const float dp = ch.seg_pos[i] - mean_p;
                const float dr = ch.seg_rate[i] - mean_r;
                var_p += dp * dp;
                var_r += dr * dr;
            }
            const float rms_p = std::sqrt(var_p * inv_n);
            const float rms_r = std::sqrt(var_r * inv_n);
            if (rms_r > 0.01f) {
                const float t_kin =
                    2.0f * kPi * std::sqrt(rms_p / (rms_r * kStandardGravity * 100.0f));
                if (t_kin < 0.85f * band_min_s_) {
                    kinematic_ok = false;
                }
            }
        }

        if (kinematic_ok && amp >= min_amp && period_s >= kRepMinDurationS &&
            period_s >= band_min_s_ && period_s <= band_max_s_) {
            if (ch.window_count < 255) {
                ++ch.window_count;
            }
            ch.run_amp = 0.7f * ch.run_amp + 0.3f * amp;

            float wave_pos[kWavePoints];
            float wave_rate[kWavePoints];
            normalizeWave(ch.seg_pos, ch.seg_len, wave_pos, kWavePoints);
            normalizeWave(ch.seg_rate, ch.seg_len, wave_rate, kWavePoints);
            const float curv = curvatureOf(wave_rate, kWavePoints);

            if (ch.rep_fill == kRepRingCapacity) {
                for (uint32_t i = 0; i + 1 < kRepRingCapacity; ++i) {
                    ch.reps[i] = ch.reps[i + 1];
                }
                ch.rep_fill = kRepRingCapacity - 1;
            }
            RepRecord &r = ch.reps[ch.rep_fill++];
            r.amp = amp;
            r.period_s = period_s;
            r.curvature = curv;
            r.completed_ms = end_t;
            std::memcpy(r.wave, wave_pos, sizeof(r.wave));

            if (tag == active_chan_) {
                last_rep_amp_ = amp;
                last_rep_period_s_ = period_s;
            }

            if (!ch.baseline.valid && ch.calib_count < kCalibrationReps) {
                ch.calib_amp[ch.calib_count] = amp;
                ch.calib_curv[ch.calib_count] = curv;
                ++ch.calib_count;
                if (ch.calib_count == kCalibrationReps) {
                    float a_copy[3] = {ch.calib_amp[0], ch.calib_amp[1], ch.calib_amp[2]};
                    float c_copy[3] = {ch.calib_curv[0], ch.calib_curv[1], ch.calib_curv[2]};
                    ch.baseline.amp = medianOf(a_copy, kCalibrationReps);
                    ch.baseline.curvature = medianOf(c_copy, kCalibrationReps);
                    ch.baseline.channel = tag;
                    ch.baseline.valid = true;
                }
            } else if (ch.baseline.valid && !ch.outlier_checked && ch.rep_fill >= 4) {
                // One-time stance-setup outlier guard: if Rep 1 included bending
                // into position (>1.6x the median of Reps 2-4), re-anchor A0 to
                // Reps 2-4 so the rest of the set is judged fairly.
                ch.outlier_checked = true;
                float a234[3] = {ch.reps[1].amp, ch.reps[2].amp, ch.reps[3].amp};
                const float med234 = medianOf(a234, 3);
                if (ch.reps[0].amp > 1.6f * med234 && med234 >= min_amp) {
                    ch.baseline.amp = med234;
                }
            }
        }
    }

    ch.base = ch.ret_val;
    ch.base_t = end_t;
    if (to_outbound) {
        ch.state = TurnState::Outbound;
        ch.start_t = end_t;
        ch.mid_val = pos;
        ch.seg_pos[0] = ch.ret_val;
        ch.seg_pos[1] = pos;
        ch.seg_rate[0] = rate;
        ch.seg_rate[1] = rate;
        ch.seg_len = 2;
    } else {
        ch.state = TurnState::Idle;
        ch.seg_len = 0;
    }
}

void ActivityAggregator::feedChannel(ChannelTracker &ch, float pos, float rate, float min_amp,
                                     uint32_t now_ms, MotionChannel tag)
{
    if (!ch.inited) {
        ch.base = pos;
        ch.base_t = now_ms;
        ch.run_amp = min_amp;
        ch.inited = true;
        return;
    }

    const float hyst = std::max(0.24f * ch.run_amp, 0.55f * min_amp);

    if (ch.state == TurnState::Idle) {
        if (pos - ch.base >= hyst) {
            ch.state = TurnState::Outbound;
            ch.pol = 1;
            ch.start_t = ch.base_t;
            ch.mid_val = pos;
            ch.seg_pos[0] = ch.base;
            ch.seg_pos[1] = pos;
            ch.seg_rate[0] = rate;
            ch.seg_rate[1] = rate;
            ch.seg_len = 2;
        } else if (ch.base - pos >= hyst) {
            ch.state = TurnState::Outbound;
            ch.pol = -1;
            ch.start_t = ch.base_t;
            ch.mid_val = pos;
            ch.seg_pos[0] = ch.base;
            ch.seg_pos[1] = pos;
            ch.seg_rate[0] = rate;
            ch.seg_rate[1] = rate;
            ch.seg_len = 2;
        } else {
            // Gently relax baseline and running amplitude while idle so slow
            // fidget drift doesn't trigger a rep and a smaller set starts fresh.
            ch.base += 0.05f * (pos - ch.base);
            ch.run_amp += 0.02f * (min_amp - ch.run_amp);
            ch.base_t = now_ms;
        }
        return;
    }

    if (static_cast<int32_t>(now_ms - ch.start_t) > 0 &&
        static_cast<float>(now_ms - ch.start_t) / 1000.0f > band_max_s_ * 1.15f) {
        ch.state = TurnState::Idle;
        ch.base = pos;
        ch.base_t = now_ms;
        ch.seg_len = 0;
        return;
    }

    if (ch.seg_len < kSegmentCapacity) {
        ch.seg_pos[ch.seg_len] = pos;
        ch.seg_rate[ch.seg_len] = rate;
        ++ch.seg_len;
    }

    if (ch.state == TurnState::Outbound) {
        const bool further = (ch.pol > 0) ? (pos > ch.mid_val) : (pos < ch.mid_val);
        if (further) {
            ch.mid_val = pos;
        } else if (std::fabs(ch.mid_val - pos) >= hyst) {
            ch.state = TurnState::Returning;
            ch.ret_val = pos;
            ch.ret_t = now_ms;
            ch.stall_t = now_ms;
        }
    } else if (ch.state == TurnState::Returning) {
        const bool moved_back = (ch.pol > 0) ? (pos < ch.ret_val) : (pos > ch.ret_val);
        const bool reversed =
            (ch.pol > 0) ? (pos - ch.ret_val >= hyst) : (ch.ret_val - pos >= hyst);
        if (moved_back) {
            ch.ret_val = pos;
            ch.ret_t = now_ms;
            ch.stall_t = now_ms;
        } else if (reversed) {
            finishRep(ch, ch.ret_t, true, pos, rate, min_amp, tag);
        } else {
            const float excursion = std::fabs(ch.mid_val - ch.base);
            const float returned = std::fabs(ch.mid_val - ch.ret_val);
            // Reset pause timer if actively climbing back out of the turnaround.
            if (std::fabs(pos - ch.ret_val) > 0.12f * std::max(excursion, min_amp)) {
                ch.stall_t = now_ms;
            } else if (excursion >= 0.5f * min_amp && returned >= 0.65f * excursion &&
                       static_cast<int32_t>(now_ms - ch.stall_t) >=
                           static_cast<int32_t>(kEndOfSetPauseMs)) {
                finishRep(ch, ch.ret_t, false, pos, rate, min_amp, tag);
            }
        }
    }
}

void ActivityAggregator::feedSecondary(ChannelTracker &ch, float pos, float min_amp,
                                       uint32_t now_ms)
{
    if (!ch.sec_inited) {
        ch.sec_base = pos;
        ch.sec_base_t = now_ms;
        ch.sec_run_amp = min_amp;
        ch.sec_inited = true;
        return;
    }

    const float hyst = std::max(0.24f * ch.sec_run_amp, 0.55f * min_amp);

    if (ch.sec_state == TurnState::Idle) {
        if (pos - ch.sec_base >= hyst) {
            ch.sec_state = TurnState::Outbound;
            ch.sec_pol = 1;
            ch.sec_start_t = ch.sec_base_t;
            ch.sec_mid_val = pos;
        } else if (ch.sec_base - pos >= hyst) {
            ch.sec_state = TurnState::Outbound;
            ch.sec_pol = -1;
            ch.sec_start_t = ch.sec_base_t;
            ch.sec_mid_val = pos;
        } else {
            ch.sec_base += 0.05f * (pos - ch.sec_base);
            ch.sec_run_amp += 0.02f * (min_amp - ch.sec_run_amp);
            ch.sec_base_t = now_ms;
        }
        return;
    }

    if (static_cast<int32_t>(now_ms - ch.sec_start_t) > 0 &&
        static_cast<float>(now_ms - ch.sec_start_t) / 1000.0f > band_max_s_ * 1.15f) {
        ch.sec_state = TurnState::Idle;
        ch.sec_base = pos;
        ch.sec_base_t = now_ms;
        return;
    }

    if (ch.sec_state == TurnState::Outbound) {
        const bool further = (ch.sec_pol > 0) ? (pos > ch.sec_mid_val) : (pos < ch.sec_mid_val);
        if (further) {
            ch.sec_mid_val = pos;
        } else if (std::fabs(ch.sec_mid_val - pos) >= hyst) {
            ch.sec_state = TurnState::Returning;
            ch.sec_ret_val = pos;
            ch.sec_ret_t = now_ms;
            ch.sec_stall_t = now_ms;
        }
    } else if (ch.sec_state == TurnState::Returning) {
        const bool moved_back = (ch.sec_pol > 0) ? (pos < ch.sec_ret_val) : (pos > ch.sec_ret_val);
        const bool reversed =
            (ch.sec_pol > 0) ? (pos - ch.sec_ret_val >= hyst) : (ch.sec_ret_val - pos >= hyst);
        auto complete = [&](bool to_outbound) {
            const float amp = std::fabs(ch.sec_mid_val - ch.sec_ret_val);
            const float amp0 = std::fabs(ch.sec_mid_val - ch.sec_base);
            const float peak_amp = std::max(amp, amp0);
            const float period_s = static_cast<float>(ch.sec_ret_t - ch.sec_start_t) / 1000.0f;
            if (peak_amp >= min_amp && period_s >= kRepMinDurationS && period_s >= band_min_s_ &&
                period_s <= band_max_s_) {
                if (ch.sec_window_count < 255) {
                    ++ch.sec_window_count;
                }
                ch.sec_run_amp = 0.7f * ch.sec_run_amp + 0.3f * peak_amp;
            }
            ch.sec_base = ch.sec_ret_val;
            ch.sec_base_t = ch.sec_ret_t;
            if (to_outbound) {
                ch.sec_state = TurnState::Outbound;
                ch.sec_start_t = ch.sec_ret_t;
                ch.sec_mid_val = pos;
            } else {
                ch.sec_state = TurnState::Idle;
            }
        };
        if (moved_back) {
            ch.sec_ret_val = pos;
            ch.sec_ret_t = now_ms;
            ch.sec_stall_t = now_ms;
        } else if (reversed) {
            complete(true);
        } else {
            const float excursion = std::fabs(ch.sec_mid_val - ch.sec_base);
            const float returned = std::fabs(ch.sec_mid_val - ch.sec_ret_val);
            if (std::fabs(pos - ch.sec_ret_val) > 0.12f * std::max(excursion, min_amp)) {
                ch.sec_stall_t = now_ms;
            } else if (excursion >= 0.5f * min_amp && returned >= 0.65f * excursion &&
                       static_cast<int32_t>(now_ms - ch.sec_stall_t) >=
                           static_cast<int32_t>(kEndOfSetPauseMs)) {
                complete(false);
            }
        }
    }
}

void ActivityAggregator::computeRepQuality(ChannelTracker &ch, ActivityWindow &window,
                                           uint32_t now_ms)
{
    if (!ch.baseline.valid || ch.baseline.amp <= 1e-4f) {
        return;
    }

    uint32_t n = 0;
    for (uint32_t i = 0; i < ch.rep_fill; ++i) {
        const int32_t age_ms = static_cast<int32_t>(now_ms - ch.reps[i].completed_ms);
        if (age_ms <= static_cast<int32_t>(kQualityBufferMs)) {
            ++n;
        }
    }
    if (n < kQualityMinReps) {
        return;
    }
    const uint32_t first = ch.rep_fill - n;

    // ROM: median of last 3 rep amplitudes (deg or cm) vs personal baseline.
    float amps3[3]{};
    uint32_t amp_count = 0;
    const uint32_t amp_from = ch.rep_fill - std::min<uint32_t>(3, n);
    for (uint32_t i = amp_from; i < ch.rep_fill; ++i) {
        amps3[amp_count++] = ch.reps[i].amp;
    }
    const float amp_med = medianOf(amps3, amp_count);

    // Consistency: robust MAD scatter of amplitude and period + median shape deviation.
    float all_a[kRepRingCapacity]{};
    float all_t[kRepRingCapacity]{};
    for (uint32_t i = 0; i < n; ++i) {
        all_a[i] = ch.reps[first + i].amp;
        all_t[i] = ch.reps[first + i].period_s;
    }
    const float cv_a = robustCv(all_a, n);
    const float cv_t = robustCv(all_t, n);

    float column[kRepRingCapacity]{};
    float median_wave[kWavePoints]{};
    for (uint32_t k = 0; k < kWavePoints; ++k) {
        for (uint32_t i = 0; i < n; ++i) {
            column[i] = ch.reps[first + i].wave[k];
        }
        median_wave[k] = medianOf(column, n);
    }
    float shape_devs[kRepRingCapacity]{};
    for (uint32_t i = 0; i < n; ++i) {
        const float r = std::max(0.0f, correlation(ch.reps[first + i].wave, median_wave, kWavePoints));
        shape_devs[i] = 1.0f - r;
    }
    const float shape_dev = medianOf(shape_devs, n);

    const float bad = std::max({std::min(1.0f, cv_a / kVariabilityCap),
                                std::min(1.0f, cv_t / kVariabilityCap),
                                std::min(1.0f, shape_dev / kShapeCap)});
    window.quality.consistency = clamp01(1.0f - bad);
    window.quality.rom = sat(amp_med / ch.baseline.amp);

    // Smoothness: median curvature of the last 3 rate waveforms vs baseline.
    float curvs3[3]{};
    uint32_t curv_count = 0;
    for (uint32_t i = amp_from; i < ch.rep_fill; ++i) {
        curvs3[curv_count++] = ch.reps[i].curvature;
    }
    const float curv_med = medianOf(curvs3, curv_count);
    window.quality.smoothness =
        sat((ch.baseline.curvature + kSmoothnessFloor) / (curv_med + kSmoothnessFloor));

    window.has_quality = true;
    updateBaseline(ch.baseline, amp_med, curv_med);
}

void ActivityAggregator::computeHoldQuality(ActivityWindow &window) const
{
    if (hold_win_samples_ == 0 || window.timed_s < 2.5f) {
        return;
    }
    const float fn = static_cast<float>(hold_win_samples_);
    const float mean_tilt = hold_tilt_sum_ / fn;
    const float mean_gyro = hold_gyro_sum_ / fn;

    window.quality.consistency = clamp01(1.0f - mean_tilt / 15.0f);
    window.quality.rom = clamp01(1.0f - hold_tilt_max_ / 22.0f);
    window.quality.smoothness = clamp01(1.0f - mean_gyro / 20.0f);
    window.has_quality = true;
}

void ActivityAggregator::updateBaseline(QualityBaseline &b, float amp_med, float curv_med)
{
    if (amp_med > b.amp) {
        b.amp += kBaselineAlpha * (amp_med - b.amp);
    }
    if (curv_med > 0.0f && curv_med < b.curvature) {
        b.curvature += kBaselineAlpha * (curv_med - b.curvature);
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
    hold_win_samples_ = 0;
    hold_tilt_sum_ = 0.0f;
    hold_tilt_max_ = 0.0f;
    hold_gyro_sum_ = 0.0f;
    rot_ch_.window_count = 0;
    rot_ch_.sec_window_count = 0;
    vert_ch_.window_count = 0;
    vert_ch_.sec_window_count = 0;
    return published;
}

bool ActivityAggregator::closeWindow(uint32_t now_ms)
{
    ChannelTracker &ch = (active_chan_ == MotionChannel::Vertical) ? vert_ch_ : rot_ch_;

    const uint32_t reps_total = static_cast<uint32_t>(total_reps_) + ch.window_count;
    total_reps_ = static_cast<uint16_t>(reps_total > 0xFFFFu ? 0xFFFFu : reps_total);

    const uint32_t expected =
        window_ms_ * kNominalSampleHz / 1000u * kMinCoveragePercent / 100u;
    if (window_samples_ < expected) {
        return false;
    }

    const float enmo = sum_enmo_ / static_cast<float>(window_samples_);
    const bool still = active_samples_ == 0 && max_gyro_dps_ < kStillGyroDps;
    if (still && quiet_enmo_ <= 0.0f) {
        quiet_enmo_ = std::clamp(enmo, kQuietMinG, kQuietMaxG);
    }

    const float base = quiet_enmo_ > 0.0f ? quiet_enmo_ : kQuietDefaultG;
    pending_.enmo_g = enmo;
    pending_.intensity = clamp01((enmo - base) / kIntensitySpanG);
    pending_.active_fraction =
        static_cast<float>(active_samples_) / static_cast<float>(window_samples_);
    pending_.worn = decideWorn();
    pending_.reps = ch.window_count;
    pending_.reps_consistent =
        static_cast<int>(ch.sec_window_count) * 2 >= static_cast<int>(ch.window_count);

    pending_.has_timed = timed_ != TimedMode::None;
    pending_.timed_s = 0.0f;
    if (pending_.has_timed) {
        const uint32_t elapsed_ms = now_ms - window_start_ms_;
        pending_.timed_s = static_cast<float>(elapsed_ms) / 1000.0f *
                           static_cast<float>(timed_samples_) /
                           static_cast<float>(window_samples_);
        pending_.timed_s =
            std::min(pending_.timed_s, static_cast<float>(window_ms_) / 1000.0f);
        if (pending_.worn) {
            total_timed_s_ += pending_.timed_s;
        }
    }

    pending_.has_quality = false;
    pending_.quality = QualityScores{};
    if (pending_.worn) {
        if (gate_ != RepGate::Off && pending_.reps_consistent) {
            computeRepQuality(ch, pending_, now_ms);
        } else if (timed_ == TimedMode::Hold) {
            computeHoldQuality(pending_);
        }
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
