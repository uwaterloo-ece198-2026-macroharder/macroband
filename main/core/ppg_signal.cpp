#include "core/ppg_signal.hpp"

#include <algorithm>
#include <cmath>

namespace band {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kGravityMs2 = 9.80665f;

// 2nd-order Butterworth high-pass at 0.65 Hz (39 bpm), fs = 25 Hz.
constexpr float kHpB0 = 0.89088909f;
constexpr float kHpB1 = -1.78177817f;
constexpr float kHpB2 = 0.89088909f;
constexpr float kHpA1 = -1.76983733f;
constexpr float kHpA2 = 0.79371901f;

// 2nd-order Butterworth low-pass at 4.50 Hz (preserves 2nd harmonic up to 135 bpm), fs = 25 Hz.
constexpr float kLpB0 = 0.17508764f;
constexpr float kLpB1 = 0.35017529f;
constexpr float kLpB2 = 0.17508764f;
constexpr float kLpA1 = -0.51930341f;
constexpr float kLpA2 = 0.21965398f;

constexpr float kDcBlockAlpha = 0.95f;  // ~0.20 Hz corner at 25 Hz
// Relative sample-to-sample IR jump threshold (1.8%): above even a strong 5%
// fingertip pulse at 120 bpm (~1.26%/sample), catches bicep-flex/strap steps.
constexpr float kStepAbsorbFraction = 0.018f;
constexpr uint8_t kBlankSamples = 15;       // 0.6 s step blanking
constexpr uint8_t kOnsetHoldSamples = 38;   // 1.5 s motion-onset settle

// NLMS adaptive motion canceller parameters.
constexpr float kNlmsMinPower = 0.004f;  // gate adaptation off while still
constexpr float kNlmsMu = 0.12f;
constexpr float kNlmsEps = 0.02f;
constexpr float kNlmsLeak = 0.998f;
constexpr float kNlmsIdleDecay = 0.99f;
constexpr float kNlmsMaxWeight = 0.15f;

constexpr float kMinBpm = 40.0f;
constexpr float kMaxBpm = 200.0f;
constexpr float kMinSpsHz = 16.0f;
constexpr float kMaxSpsHz = 40.0f;
// Minimum median(|bp_ppg|) required to treat a window as having a real
// physiological pulse (~0.015% p-p). Keeps inanimate surfaces (desk/table with
// only ~0.002% ADC noise) from false-locking without blocking weak ~0.1% bicep PPG.
constexpr float kMinPulseMedAbs = 0.000065f;

float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

float stepBiquad(float x, float b0, float b1, float b2, float a1, float a2,
                 float &z1, float &z2)
{
    const float y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
}

void fftRadix2(float *re, float *im, size_t n)
{
    size_t j = 0;
    for (size_t i = 1; i < n; ++i) {
        size_t bit = n >> 1;
        while ((j & bit) != 0) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }

    for (size_t len = 2; len <= n; len <<= 1) {
        const float ang = -2.0f * kPi / static_cast<float>(len);
        const float wlen_r = std::cos(ang);
        const float wlen_i = std::sin(ang);
        const size_t half = len >> 1;
        for (size_t i = 0; i < n; i += len) {
            float wr = 1.0f;
            float wi = 0.0f;
            for (size_t k = 0; k < half; ++k) {
                const float ur = re[i + k];
                const float ui = im[i + k];
                const float vr = re[i + k + half] * wr - im[i + k + half] * wi;
                const float vi = re[i + k + half] * wi + im[i + k + half] * wr;
                re[i + k] = ur + vr;
                im[i + k] = ui + vi;
                re[i + k + half] = ur - vr;
                im[i + k + half] = ui - vi;
                const float next_wr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = next_wr;
            }
        }
    }
}

uint16_t roundBpm(float bpm)
{
    if (bpm <= 0.5f) {
        return 0;
    }
    return static_cast<uint16_t>(bpm + 0.5f);
}

}  // namespace

PpgStep PpgSignal::update(uint32_t ir)
{
    PpgStep step{};
    if (has_prev_) {
        const uint32_t diff = ir > prev_ir_ ? ir - prev_ir_ : prev_ir_ - ir;
        // Both sides stay far below 2^32 for an 18-bit ADC.
        if (diff * 1000u > kJumpPermille * prev_ir_) {
            step.jump = true;
            reset();
        }
    }
    prev_ir_ = ir;
    has_prev_ = true;

    if (base_count_ < kBaselineSamples) {
        base_[(base_head_ + base_count_) % kBaselineSamples] = ir;
        ++base_count_;
    } else {
        base_sum_ -= base_[base_head_];
        base_[base_head_] = ir;
        base_head_ = (base_head_ + 1) % kBaselineSamples;
    }
    base_sum_ += ir;

    const float mean = static_cast<float>(base_sum_) / static_cast<float>(base_count_);
    step.ac = static_cast<float>(ir) - mean;

    if (ac_count_ < kStrengthSamples) {
        ac_[(ac_head_ + ac_count_) % kStrengthSamples] = step.ac;
        ++ac_count_;
    } else {
        ac_[ac_head_] = step.ac;
        ac_head_ = (ac_head_ + 1) % kStrengthSamples;
    }
    return step;
}

void PpgSignal::reset()
{
    base_head_ = 0;
    base_count_ = 0;
    base_sum_ = 0;
    ac_head_ = 0;
    ac_count_ = 0;
    prev_ir_ = 0;
    has_prev_ = false;
}

uint16_t PpgSignal::perfusionPermille() const
{
    if (ac_count_ < kStrengthSamples || base_count_ == 0 || base_sum_ == 0) {
        return 0;
    }
    float mean = 0.0f;
    for (const float v : ac_) {
        mean += v;
    }
    mean /= static_cast<float>(kStrengthSamples);
    float var = 0.0f;
    for (const float v : ac_) {
        const float d = v - mean;
        var += d * d;
    }
    var /= static_cast<float>(kStrengthSamples);

    const float dc = static_cast<float>(base_sum_) / static_cast<float>(base_count_);
    const float peak_to_peak = 2.8284271f * std::sqrt(var);
    const float permille = peak_to_peak / dc * 1000.0f + 0.5f;
    if (permille >= 65535.0f) {
        return 0xFFFF;
    }
    return static_cast<uint16_t>(permille);
}

uint16_t BpmSmoother::push(uint16_t bpm)
{
    if (bpm == 0) {
        return shown_;
    }
    if (count_ < kHistory) {
        history_[(head_ + count_) % kHistory] = bpm;
        ++count_;
    } else {
        history_[head_] = bpm;
        head_ = (head_ + 1) % kHistory;
    }
    if (count_ < kMinResults) {
        return shown_;
    }

    std::array<uint16_t, kHistory> sorted{};
    for (size_t i = 0; i < count_; ++i) {
        sorted[i] = history_[(head_ + i) % kHistory];
    }
    for (size_t i = 1; i < count_; ++i) {
        const uint16_t v = sorted[i];
        size_t j = i;
        while (j > 0 && sorted[j - 1] > v) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = v;
    }
    const size_t mid = count_ / 2;
    const uint16_t median =
        (count_ % 2 != 0)
            ? sorted[mid]
            : static_cast<uint16_t>((sorted[mid - 1] + sorted[mid] + 1) / 2);

    if (shown_ == 0) {
        shown_ = median;
        pending_ = 0;
        return shown_;
    }
    const uint16_t step = median > shown_ ? static_cast<uint16_t>(median - shown_)
                                          : static_cast<uint16_t>(shown_ - median);
    if (step <= kMaxStepBpm) {
        shown_ = median;
        pending_ = 0;
    } else if (++pending_ >= kConfirmResults) {
        shown_ = median;
        pending_ = 0;
    }
    return shown_;
}

TraceStep PulseTrace::update(float ac, uint32_t level)
{
    const float raw = -ac;
    if (smooth_count_ < kSmoothSamples) {
        smooth_[smooth_count_] = raw;  // head stays 0 until full
        ++smooth_count_;
    } else {
        smooth_[smooth_head_] = raw;
        smooth_head_ = (smooth_head_ + 1) % kSmoothSamples;
    }
    float sum = 0.0f;
    for (size_t i = 0; i < smooth_count_; ++i) {
        sum += smooth_[i];
    }
    const float value = sum / static_cast<float>(smooth_count_);

    TraceStep step{};
    step.value = value;

    if (seen_ <= kSettleSamples) {
        ++seen_;
    }
    if (since_beat_ < kSinceCap) {
        ++since_beat_;
    }
    envelope_ *= kEnvelopeDecay;

    if (seen_ == 1) {
        prev_ = value;
        prev2_ = value;
        trough_ = value;
    } else if (seen_ == kSettleSamples) {
        // Ignore anything the drift removal produced while it was settling.
        trough_ = value;
    } else if (seen_ > kSettleSamples && prev_ > prev2_ && prev_ >= value) {
        const float swing = prev_ - trough_;
        float need = kBeatFraction * envelope_;
        const float floor_counts = kMinSwingFraction * static_cast<float>(level);
        if (need < floor_counts) {
            need = floor_counts;
        }
        if (swing >= need && since_beat_ > kRefractorySamples) {
            step.beat = true;
            if (have_beat_) {
                last_interval_ = since_beat_ - 1;  // the peak was one sample ago
            }
            have_beat_ = true;
            since_beat_ = 1;
            if (swing > envelope_) {
                envelope_ = swing;
            }
            trough_ = value;
        }
    }
    if (value < trough_) {
        trough_ = value;
    }
    prev2_ = prev_;
    prev_ = value;
    return step;
}

void PulseTrace::reset()
{
    smooth_ = {};
    smooth_head_ = 0;
    smooth_count_ = 0;
    prev_ = 0.0f;
    prev2_ = 0.0f;
    trough_ = 0.0f;
    envelope_ = 0.0f;
    seen_ = 0;
    since_beat_ = kSinceCap;
    last_interval_ = 0;
    have_beat_ = false;
}

void BpmSmoother::reset()
{
    history_ = {};
    head_ = 0;
    count_ = 0;
    shown_ = 0;
    pending_ = 0;
}

float HrTracker::pushSample(uint32_t ir, const HrImuInput &imu)
{
    if (ir == 0) {
        return 0.0f;
    }

    const float ir_f = static_cast<float>(ir);
    float d_norm = 0.0f;
    if (!has_prev_ir_) {
        prev_ir_ = ir_f;
        has_prev_ir_ = true;
    } else {
        const float diff = ir_f - prev_ir_;
        const float denom = prev_ir_ > 1.0f ? prev_ir_ : 1.0f;
        if (std::fabs(diff) > kStepAbsorbFraction * denom) {
            // Absorb contact/strap steps directly instead of letting a giant
            // discontinuity ring through the bandpass filter or wiping BPM.
            d_norm = 0.0f;
            blank_rem_ = kBlankSamples;
        } else {
            // Inverted: reflected IR dips on systole, so negating makes beats point up.
            d_norm = -diff / denom;
        }
        prev_ir_ = ir_f;
    }

    ppg_dc_y_ = kDcBlockAlpha * ppg_dc_y_ + d_norm;
    const float ppg_hp = stepBiquad(ppg_dc_y_, kHpB0, kHpB1, kHpB2, kHpA1, kHpA2,
                                    ppg_hp_.z1, ppg_hp_.z2);
    const float ppg_bp = stepBiquad(ppg_hp, kLpB0, kLpB1, kLpB2, kLpA1, kLpA2,
                                    ppg_lp_.z1, ppg_lp_.z2);

    float abp[3] = {0.0f, 0.0f, 0.0f};
    if (imu.valid) {
        const float acc_g[3] = {
            imu.accel_x / kGravityMs2,
            imu.accel_y / kGravityMs2,
            imu.accel_z / kGravityMs2,
        };
        if (!has_prev_acc_) {
            for (size_t c = 0; c < 3; ++c) {
                prev_acc_[c] = acc_g[c];
            }
            has_prev_acc_ = true;
        }
        for (size_t c = 0; c < 3; ++c) {
            const float da = acc_g[c] - prev_acc_[c];
            prev_acc_[c] = acc_g[c];
            acc_dc_y_[c] = kDcBlockAlpha * acc_dc_y_[c] + da;
            const float hp = stepBiquad(acc_dc_y_[c], kHpB0, kHpB1, kHpB2, kHpA1, kHpA2,
                                        acc_hp_[c].z1, acc_hp_[c].z2);
            abp[c] = stepBiquad(hp, kLpB0, kLpB1, kLpB2, kLpA1, kLpA2,
                                acc_lp_[c].z1, acc_lp_[c].z2);
        }

        const float acc_sq = abp[0] * abp[0] + abp[1] * abp[1] + abp[2] * abp[2];
        const float gyro_sq = imu.gyro_x * imu.gyro_x +
                              imu.gyro_y * imu.gyro_y +
                              imu.gyro_z * imu.gyro_z;
        acc_fast_ = 0.85f * acc_fast_ + 0.15f * acc_sq;
        acc_slow_ = 0.985f * acc_slow_ + 0.015f * acc_sq;
        gyro_fast_ = 0.85f * gyro_fast_ + 0.15f * gyro_sq;

        // Sharp surge in arm acceleration or rotation marks movement onset:
        // hold a brief settle window so NLMS converges before onset artifacts
        // can pull the HR estimate off course.
        if ((acc_fast_ > 0.015f && acc_fast_ > 2.5f * (acc_slow_ + 0.004f)) ||
            (gyro_fast_ > 1600.0f && acc_fast_ > 1.8f * (acc_slow_ + 0.004f))) {
            if (onset_rem_ < kOnsetHoldSamples) {
                onset_rem_ = kOnsetHoldSamples;
            }
        }
    }

    // Shift NLMS reference delay line and estimate acceleration-coupled motion.
    float norm2 = 0.0f;
    float motion_hat = 0.0f;
    for (size_t c = 0; c < 3; ++c) {
        for (size_t t = kNlmsTaps - 1; t > 0; --t) {
            nlms_u_[c][t] = nlms_u_[c][t - 1];
        }
        nlms_u_[c][0] = abp[c];
        for (size_t t = 0; t < kNlmsTaps; ++t) {
            const float u = nlms_u_[c][t];
            norm2 += u * u;
            motion_hat += nlms_w_[c][t] * u;
        }
    }

    const float ppg_clean = ppg_bp - motion_hat;

    if (blank_rem_ == 0 && imu.valid && norm2 > kNlmsMinPower) {
        const float step = kNlmsMu * ppg_clean / (norm2 + kNlmsEps);
        for (size_t c = 0; c < 3; ++c) {
            for (size_t t = 0; t < kNlmsTaps; ++t) {
                const float nw = kNlmsLeak * nlms_w_[c][t] + step * nlms_u_[c][t];
                nlms_w_[c][t] = clampf(nw, -kNlmsMaxWeight, kNlmsMaxWeight);
            }
        }
    } else if (!imu.valid || norm2 <= kNlmsMinPower) {
        for (size_t c = 0; c < 3; ++c) {
            for (size_t t = 0; t < kNlmsTaps; ++t) {
                nlms_w_[c][t] *= kNlmsIdleDecay;
            }
        }
    }

    // Sample weight: 0 during step blanking, 0.25 during movement onset, 1.0 otherwise.
    uint8_t wt = 255;
    if (blank_rem_ > 0) {
        wt = 0;
        --blank_rem_;
    } else if (onset_rem_ > 0) {
        wt = 64;
        --onset_rem_;
    }

    size_t idx = 0;
    if (count_ < kWindowSamples) {
        idx = (head_ + count_) % kWindowSamples;
        ++count_;
    } else {
        idx = head_;
        head_ = (head_ + 1) % kWindowSamples;
    }
    ppg_ring_[idx] = ppg_clean;
    ax_ring_[idx] = abp[0];
    ay_ring_[idx] = abp[1];
    az_ring_[idx] = abp[2];
    wt_ring_[idx] = wt;
    return ppg_clean;
}

uint16_t HrTracker::estimate(float sps_hz)
{
    if (count_ < kMinWindowSamples) {
        return bpm();
    }

    const float fs = clampf(sps_hz, kMinSpsHz, kMaxSpsHz);
    const size_t n = count_;

    // Robust scale (median of |ppg| on non-blanked samples) using fft_re_ as scratch.
    size_t active_n = 0;
    for (size_t i = 0; i < n; ++i) {
        const size_t idx = (head_ + i) % kWindowSamples;
        if (wt_ring_[idx] > 25) {
            fft_re_[active_n++] = std::fabs(ppg_ring_[idx]);
        }
    }
    if (active_n < kMinWindowSamples / 2) {
        coast();
        return bpm();
    }
    const size_t mid = active_n / 2;
    std::nth_element(fft_re_.begin(), fft_re_.begin() + static_cast<ptrdiff_t>(mid),
                     fft_re_.begin() + static_cast<ptrdiff_t>(active_n));
    const float med_abs = fft_re_[mid];
    if (med_abs < kMinPulseMedAbs) {
        last_spec_bpm_ = 0.0f;
        last_sqi_ = 0.0f;
        coast();
        return bpm();
    }
    const float clip = (3.5f * med_abs > 1e-6f) ? (3.5f * med_abs) : 1e-6f;

    // Weighted mean of robustly clipped PPG samples.
    float wsum = 0.0f;
    float mean_v = 0.0f;
    for (size_t i = 0; i < n; ++i) {
        const size_t idx = (head_ + i) % kWindowSamples;
        const float w = static_cast<float>(wt_ring_[idx]) * (1.0f / 255.0f);
        const float c = clampf(ppg_ring_[idx], -clip, clip);
        mean_v += c * w;
        wsum += w;
    }
    mean_v /= (wsum > 1e-6f ? wsum : 1e-6f);

    // 1. PPG power spectrum (Hann-windowed, zero-padded to kFftSize).
    fft_re_.fill(0.0f);
    fft_im_.fill(0.0f);
    const float hann_step = 2.0f * kPi / static_cast<float>(n - 1);
    for (size_t i = 0; i < n; ++i) {
        const size_t idx = (head_ + i) % kWindowSamples;
        const float w = static_cast<float>(wt_ring_[idx]) * (1.0f / 255.0f);
        const float c = clampf(ppg_ring_[idx], -clip, clip);
        const float hann = 0.5f * (1.0f - std::cos(hann_step * static_cast<float>(i)));
        fft_re_[i] = (c - mean_v) * w * hann;
    }
    fftRadix2(fft_re_.data(), fft_im_.data(), kFftSize);
    for (size_t k = 0; k < kSpecBins; ++k) {
        p_ppg_[k] = fft_re_[k] * fft_re_[k] + fft_im_[k] * fft_im_[k];
    }

    // 2. 3-axis IMU power spectrum (pack ax + j*ay in one FFT, then az in a second).
    fft_re_.fill(0.0f);
    fft_im_.fill(0.0f);
    for (size_t i = 0; i < n; ++i) {
        const size_t idx = (head_ + i) % kWindowSamples;
        const float hann = 0.5f * (1.0f - std::cos(hann_step * static_cast<float>(i)));
        fft_re_[i] = ax_ring_[idx] * hann;
        fft_im_[i] = ay_ring_[idx] * hann;
    }
    fftRadix2(fft_re_.data(), fft_im_.data(), kFftSize);
    p_acc_[0] = 0.0f;
    for (size_t k = 1; k < kSpecBins; ++k) {
        const size_t km = kFftSize - k;
        p_acc_[k] = 0.5f * (fft_re_[k] * fft_re_[k] + fft_im_[k] * fft_im_[k] +
                            fft_re_[km] * fft_re_[km] + fft_im_[km] * fft_im_[km]);
    }
    fft_re_.fill(0.0f);
    fft_im_.fill(0.0f);
    for (size_t i = 0; i < n; ++i) {
        const size_t idx = (head_ + i) % kWindowSamples;
        const float hann = 0.5f * (1.0f - std::cos(hann_step * static_cast<float>(i)));
        fft_re_[i] = az_ring_[idx] * hann;
    }
    fftRadix2(fft_re_.data(), fft_im_.data(), kFftSize);
    for (size_t k = 1; k < kSpecBins; ++k) {
        p_acc_[k] += fft_re_[k] * fft_re_[k] + fft_im_[k] * fft_im_[k];
    }

    const float bpm_per_bin = fs * 60.0f / static_cast<float>(kFftSize);
    size_t k_min = static_cast<size_t>(std::ceil(kMinBpm / bpm_per_bin));
    size_t k_max = static_cast<size_t>(std::floor(kMaxBpm / bpm_per_bin));
    if (k_min < 2) {
        k_min = 2;
    }
    if (k_max > kSpecBins - 3) {
        k_max = kSpecBins - 3;
    }

    float tot_ppg = 0.0f;
    float max_ppg = 0.0f;
    float tot_acc = 0.0f;
    float max_acc = 0.0f;
    for (size_t k = k_min; k <= k_max; ++k) {
        tot_ppg += p_ppg_[k];
        if (p_ppg_[k] > max_ppg) {
            max_ppg = p_ppg_[k];
        }
        tot_acc += p_acc_[k];
        if (p_acc_[k] > max_acc) {
            max_acc = p_acc_[k];
        }
    }
    if (tot_ppg <= 1e-18f || max_ppg <= 1e-18f) {
        coast();
        return bpm();
    }

    // Parseval normalization of Hann-windowed accel energy (~mean accel_bp^2 in g^2).
    const float acc_rms_sq = tot_acc / (static_cast<float>(kFftSize) * static_cast<float>(n) * 0.375f);
    const bool moving = acc_rms_sq > 0.008f;
    last_moving_ = moving;
    const bool in_onset = onset_rem_ > 0;

    float best_score = -1.0f;
    float best_bpm = 0.0f;
    float best_sqi = 0.0f;

    for (size_t k = k_min; k <= k_max; ++k) {
        if (p_ppg_[k] < p_ppg_[k - 1] || p_ppg_[k] < p_ppg_[k + 1]) {
            continue;
        }
        if (p_ppg_[k] < 0.03f * max_ppg) {
            continue;
        }

        // 3-point parabolic interpolation on spectral magnitude.
        const float a = std::sqrt(p_ppg_[k - 1]);
        const float b = std::sqrt(p_ppg_[k]);
        const float c = std::sqrt(p_ppg_[k + 1]);
        const float denom = a - 2.0f * b + c;
        float delta = (std::fabs(denom) > 1e-12f) ? (0.5f * (a - c) / denom) : 0.0f;
        delta = clampf(delta, -0.5f, 0.5f);
        const float k_int = static_cast<float>(k) + delta;
        const float cand_bpm = k_int * bpm_per_bin;
        if (cand_bpm < kMinBpm || cand_bpm > kMaxBpm) {
            continue;
        }

        const size_t lo = (k >= k_min + 2) ? (k - 2) : k_min;
        const size_t hi = (k + 2 <= k_max) ? (k + 2) : k_max;
        float local_e = 0.0f;
        for (size_t j = lo; j <= hi; ++j) {
            local_e += p_ppg_[j];
        }
        const float sqi_k = local_e / tot_ppg;

        // Harmonic / subharmonic comb scoring:
        //   - If P(2f) > 0.75 * P(f), `f` is almost certainly a 0.5x subharmonic
        //     of `2f` (e.g. 50 bpm when true HR is 100 bpm) -> penalize heavily.
        //   - Otherwise, a moderate 2nd harmonic supports a real arterial pulse.
        //   - If f > 105 bpm and P(f/2) > 0.65 * P(f), `f` may be the 2nd harmonic
        //     of a slow resting pulse -> penalize unless already tracked near `f`.
        const float p1 = p_ppg_[k];
        const size_t k2 = static_cast<size_t>(2.0f * k_int + 0.5f);
        float p2 = 0.0f;
        if (k2 + 1 < kSpecBins) {
            const size_t j0 = k2 > 0 ? k2 - 1 : 0;
            for (size_t j = j0; j <= k2 + 1; ++j) {
                if (p_ppg_[j] > p2) {
                    p2 = p_ppg_[j];
                }
            }
        }
        const size_t kh = static_cast<size_t>(0.5f * k_int + 0.5f);
        float ph = 0.0f;
        if (kh >= k_min && kh <= k_max) {
            const size_t j0 = kh > k_min ? kh - 1 : k_min;
            const size_t j1 = kh < k_max ? kh + 1 : k_max;
            for (size_t j = j0; j <= j1; ++j) {
                if (p_ppg_[j] > ph) {
                    ph = p_ppg_[j];
                }
            }
        }

        float harm_factor = 1.0f;
        if (p2 > 0.75f * p1) {
            harm_factor = (p2 > p1) ? 0.20f : 0.45f;
        } else {
            harm_factor = 1.0f + 0.25f * (p2 / (0.75f * p1 + 1e-18f));
        }
        // Only treat `cand_bpm` as a 2nd harmonic of `cand_bpm / 2` when the
        // lower peak is strictly stronger than `cand_bpm` (true slow resting HR
        // has a larger fundamental than 2nd harmonic). This avoids penalizing a
        // real ~100-120 bpm pulse in the presence of a smaller ~55 bpm drift.
        if (cand_bpm > 105.0f && kh >= k_min && ph > 1.15f * p1) {
            if (tracked_bpm_ <= 0.0f || std::fabs(cand_bpm - tracked_bpm_) > 15.0f) {
                harm_factor *= 0.35f;
            }
        }

        // IMU spectral motion masking: penalize peaks sitting on the dominant
        // exercise cadence, while keeping a soft floor if HR was already locked
        // there before movement matched it.
        float mot_factor = 1.0f;
        if (moving && max_acc > 1e-12f) {
            float acc_loc = 0.0f;
            const size_t j0 = k > 1 ? k - 1 : 1;
            const size_t j1 = (k + 1 < kSpecBins) ? k + 1 : (kSpecBins - 1);
            for (size_t j = j0; j <= j1; ++j) {
                if (p_acc_[j] > acc_loc) {
                    acc_loc = p_acc_[j];
                }
            }
            acc_loc /= max_acc;
            if (acc_loc > 0.30f) {
                float pen = 1.0f - 0.80f * clampf((acc_loc - 0.30f) / 0.50f, 0.0f, 1.0f);
                if (tracked_bpm_ > 0.0f && std::fabs(cand_bpm - tracked_bpm_) <= 10.0f) {
                    if (pen < 0.55f) {
                        pen = 0.55f;
                    }
                }
                mot_factor = pen;
            }
        }

        // Physiological prior around the currently tracked HR (widens while coasting).
        float prior = 1.0f;
        if (tracked_bpm_ > 0.0f) {
            const float sigma = clampf(12.0f + 2.0f * static_cast<float>(coast_sec_), 12.0f, 35.0f);
            const float d = (cand_bpm - tracked_bpm_) / sigma;
            prior = 0.20f + 0.80f * std::exp(-0.5f * d * d);
        }

        const float score = local_e * harm_factor * mot_factor * prior;
        if (score > best_score) {
            best_score = score;
            best_bpm = cand_bpm;
            best_sqi = sqi_k;
        }
    }

    last_spec_bpm_ = best_bpm;
    last_sqi_ = best_sqi;

    if (best_bpm <= 0.0f) {
        coast();
        return bpm();
    }

    // Initial acquisition: require 2-3 consistent estimates before showing a
    // number. Very low candidates (< 58 bpm) sit in the strap-drift band, so
    // require 3 consistent high-SQI readings before locking there.
    if (tracked_bpm_ <= 0.0f) {
        const bool very_low = best_bpm < 58.0f;
        const float min_acq_sqi = very_low ? 0.35f : ((moving || in_onset) ? 0.28f : 0.20f);
        if (best_sqi >= min_acq_sqi) {
            if (acq_count_ < acq_hist_.size()) {
                acq_hist_[acq_count_++] = best_bpm;
            } else {
                acq_hist_[0] = acq_hist_[1];
                acq_hist_[1] = acq_hist_[2];
                acq_hist_[2] = best_bpm;
            }
            if (acq_count_ >= 2) {
                std::array<float, 3> s = acq_hist_;
                std::sort(s.begin(), s.begin() + acq_count_);
                const bool enough = acq_count_ >= 3 || (!very_low && best_sqi >= 0.45f);
                if ((s[acq_count_ - 1] - s[0]) <= 12.0f && enough) {
                    tracked_bpm_ = s[acq_count_ / 2];
                    coast_sec_ = 0;
                    reacq_count_ = 0;
                }
            }
        }
        return bpm();
    }

    // Active tracking: coast through noisy/onset windows instead of jumping.
    const float min_sqi = in_onset ? 0.32f : (moving ? 0.20f : 0.15f);
    if (best_sqi < min_sqi) {
        coast();
        return bpm();
    }

    const float diff = best_bpm - tracked_bpm_;
    if (std::fabs(diff) <= 15.0f) {
        float alpha = clampf(0.22f + 0.48f * best_sqi, 0.22f, 0.65f);
        if (in_onset) {
            alpha *= 0.60f;
        } else if (moving) {
            alpha *= 0.85f;
        }
        const float max_slew = clampf(6.0f + 1.5f * static_cast<float>(coast_sec_), 6.0f, 15.0f);
        tracked_bpm_ = clampf(tracked_bpm_ + clampf(alpha * diff, -max_slew, max_slew),
                              kMinBpm, kMaxBpm);
        coast_sec_ = 0;
        reacq_count_ = 0;
    } else {
        // Large jump (> 15 bpm): guard heavily against 0.5x subharmonic DROPS
        // (e.g. 100 -> 50 bpm). Upward jumps from a low lock (< 65 bpm) are
        // allowed to re-acquire quickly so a bad ~50 bpm drift lock never traps
        // the tracker when the real pulse appears.
        const float ratio = best_bpm / tracked_bpm_;
        const bool is_subharm_drop = (ratio >= 0.40f && ratio <= 0.60f);
        const bool is_harm_double = (ratio >= 1.75f && ratio <= 2.25f) && tracked_bpm_ >= 65.0f;
        const bool guard_harm = is_subharm_drop || is_harm_double;

        const size_t kt = static_cast<size_t>(tracked_bpm_ / bpm_per_bin + 0.5f);
        float prev_e = 0.0f;
        if (kt >= k_min && kt <= k_max) {
            const size_t j0 = (kt >= k_min + 3) ? (kt - 3) : k_min;
            const size_t j1 = (kt + 3 <= k_max) ? (kt + 3) : k_max;
            for (size_t j = j0; j <= j1; ++j) {
                prev_e += p_ppg_[j];
            }
        }
        const float prev_sqi = prev_e / tot_ppg;

        if (guard_harm && prev_sqi >= 0.15f) {
            // Original fundamental is still clearly present: ignore octave flip.
            coast();
        } else {
            const float need_sqi = guard_harm ? 0.40f : 0.28f;
            const uint8_t need_cnt = guard_harm ? 6 : 3;
            if (best_sqi >= need_sqi) {
                if (reacq_count_ == 0 || std::fabs(best_bpm - reacq_bpm_) <= 10.0f) {
                    reacq_bpm_ = (reacq_count_ == 0) ? best_bpm : (0.5f * reacq_bpm_ + 0.5f * best_bpm);
                    ++reacq_count_;
                } else {
                    reacq_bpm_ = best_bpm;
                    reacq_count_ = 1;
                }
                if (reacq_count_ >= need_cnt) {
                    tracked_bpm_ = clampf(reacq_bpm_, kMinBpm, kMaxBpm);
                    reacq_count_ = 0;
                    coast_sec_ = 0;
                } else {
                    coast();
                }
            } else {
                reacq_count_ = 0;
                coast();
            }
        }
    }

    return bpm();
}

void HrTracker::coast()
{
    if (coast_sec_ < 255) {
        ++coast_sec_;
    }
    if (coast_sec_ > kMaxCoastSec) {
        tracked_bpm_ = 0.0f;
        acq_count_ = 0;
        reacq_count_ = 0;
    }
}

void HrTracker::reset()
{
    prev_ir_ = 0.0f;
    has_prev_ir_ = false;
    ppg_dc_y_ = 0.0f;
    ppg_hp_ = {};
    ppg_lp_ = {};
    prev_acc_ = {};
    has_prev_acc_ = false;
    acc_dc_y_ = {};
    acc_hp_ = {};
    acc_lp_ = {};
    nlms_u_ = {};
    nlms_w_ = {};
    blank_rem_ = 0;
    onset_rem_ = 0;
    acc_fast_ = 0.0f;
    acc_slow_ = 0.0f;
    gyro_fast_ = 0.0f;
    ppg_ring_ = {};
    ax_ring_ = {};
    ay_ring_ = {};
    az_ring_ = {};
    wt_ring_ = {};
    head_ = 0;
    count_ = 0;
    tracked_bpm_ = 0.0f;
    coast_sec_ = 0;
    acq_hist_ = {};
    acq_count_ = 0;
    reacq_bpm_ = 0.0f;
    reacq_count_ = 0;
    last_spec_bpm_ = 0.0f;
    last_sqi_ = 0.0f;
    last_moving_ = false;
}

uint16_t HrTracker::bpm() const
{
    return roundBpm(tracked_bpm_);
}

uint16_t HrTracker::lastSpectralBpm() const
{
    return roundBpm(last_spec_bpm_);
}

uint8_t HrTracker::sqiPercent() const
{
    const float pct = clampf(last_sqi_ * 100.0f + 0.5f, 0.0f, 100.0f);
    return static_cast<uint8_t>(pct);
}

}  // namespace band
