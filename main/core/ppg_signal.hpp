#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace band {

// PPG signal conditioning for the heart-rate path. No ESP-IDF headers:
// `main/core` builds on the host (see test/ppg_signal_test.cpp).
//
// On the arm the IR level drifts by tens of counts per second as the strap
// settles, while the pulse is a fraction of a percent of the level. A raw
// window therefore measures the drift, not the pulse. PpgSignal subtracts a
// 1 s moving average from each sample so mostly the pulse is left, measures
// pulse strength from that, and flags sample-to-sample jumps (band put on,
// bumped, strap shifted) that the HR algorithm would otherwise count as beats.
//
// Sizes assume the ~25 Hz PPG rate (kPpgSampleRateHz).

struct PpgStep {
    float ac = 0.0f;    // sample minus the 1 s moving average, in ADC counts
    bool jump = false;  // level jumped since the previous sample; the
                        // conditioner restarted, and the HR window should too
};

class PpgSignal {
public:
    static constexpr size_t kBaselineSamples = 25;  // 1 s
    static constexpr size_t kStrengthSamples = 75;  // 3 s
    // A pulse moves the IR level by well under 1% per sample even on a
    // fingertip; a step larger than this is contact changing, not blood.
    static constexpr uint32_t kJumpPermille = 30;  // 3% of the level

    PpgStep update(uint32_t ir);
    void reset();

    // Pulse strength in tenths of a percent: 2*sqrt(2) times the standard
    // deviation of the drift-removed signal over the last 3 s, divided by the
    // mean level. For a clean pulse this is its peak-to-peak size relative to
    // the level (the perfusion index). The standard deviation, not the RMS,
    // so the constant offset a steady drift leaves after the moving average
    // does not count as pulse. 0 until 3 s have accumulated since reset().
    uint16_t perfusionPermille() const;
    // True once the 3 s pulse-strength window has filled since reset().
    bool ready() const { return ac_count_ >= kStrengthSamples; }

private:
    std::array<uint32_t, kBaselineSamples> base_{};
    size_t base_head_ = 0;  // oldest entry once full
    size_t base_count_ = 0;
    uint32_t base_sum_ = 0;  // 25 samples of an 18-bit ADC fit easily

    std::array<float, kStrengthSamples> ac_{};
    size_t ac_head_ = 0;
    size_t ac_count_ = 0;

    uint32_t prev_ir_ = 0;
    bool has_prev_ = false;
};

// What the heart-rate page draws, and the beat marks on it. Not used for the
// BPM value. Each sample is inverted (reflected IR falls as blood volume
// rises, so this makes each beat point up, like a monitor's pleth trace) and
// lightly smoothed. A beat is a local maximum that rose at least half as far
// as recent beats did, and at least kMinSwingFraction of the IR level so pure
// noise never marks beats, no sooner than kRefractorySamples after the last.
struct TraceStep {
    float value = 0.0f;  // smoothed, inverted pulse in ADC counts
    bool beat = false;   // a beat peaked one sample ago
};

class PulseTrace {
public:
    static constexpr size_t kSmoothSamples = 3;        // 120 ms moving average
    static constexpr uint32_t kSettleSamples = 25;     // 1 s for the drift removal
    static constexpr uint32_t kRefractorySamples = 8;  // 320 ms: at most ~187 bpm
    static constexpr uint32_t kStaleSamples = 75;      // 3 s without a beat
    static constexpr float kEnvelopeDecay = 0.99f;     // per sample, ~4 s
    static constexpr float kBeatFraction = 0.5f;
    static constexpr float kMinSwingFraction = 0.0005f;  // 0.05% of the IR level

    // `ac` is PpgStep::ac for this sample, `level` the raw IR count.
    TraceStep update(float ac, uint32_t level);
    void reset();

    // Samples between the last two beats; 0 before two beats, or once no beat
    // has come for kStaleSamples.
    uint32_t lastIntervalSamples() const
    {
        return since_beat_ > kStaleSamples ? 0 : last_interval_;
    }

private:
    static constexpr uint32_t kSinceCap = 10000;

    std::array<float, kSmoothSamples> smooth_{};
    size_t smooth_head_ = 0;  // oldest entry once full
    size_t smooth_count_ = 0;
    float prev_ = 0.0f;   // smoothed value one sample ago
    float prev2_ = 0.0f;  // two samples ago
    float trough_ = 0.0f;  // lowest value since the last beat
    float envelope_ = 0.0f;  // rise of recent beats, decaying
    uint32_t seen_ = 0;  // samples since reset, capped past kSettleSamples
    uint32_t since_beat_ = kSinceCap;
    uint32_t last_interval_ = 0;
    bool have_beat_ = false;
};

// Turns the HR algorithm's once-per-second results into the value shown and
// sent. The median of the last five results drops a lone wild reading. A
// change of more than kMaxStepBpm from the shown value must persist for
// kConfirmResults results before it is accepted, so a short glitch is held
// out while a real change still comes through, a few seconds late.
class BpmSmoother {
public:
    static constexpr size_t kHistory = 5;
    static constexpr size_t kMinResults = 3;
    static constexpr uint16_t kMaxStepBpm = 15;
    static constexpr uint8_t kConfirmResults = 2;

    // `bpm` 0 means the algorithm found no rate this time; it is ignored.
    // Returns the value to show: 0 until kMinResults results have arrived.
    uint16_t push(uint16_t bpm);
    uint16_t value() const { return shown_; }
    void reset();

private:
    std::array<uint16_t, kHistory> history_{};
    size_t head_ = 0;  // oldest entry once full
    size_t count_ = 0;
    uint16_t shown_ = 0;
    uint8_t pending_ = 0;
};

// Synchronized IMU reading paired with each PPG sample for motion cancellation.
struct HrImuInput {
    float accel_x = 0.0f;  // m/s^2 (total accel, gravity removed internally)
    float accel_y = 0.0f;
    float accel_z = 0.0f;
    float gyro_x = 0.0f;   // deg/s
    float gyro_y = 0.0f;
    float gyro_z = 0.0f;
    bool valid = false;
};

// Motion-robust, harmonic-safe heart-rate estimator for wearable arm PPG at
// ~25 Hz. Pure C++ (no ESP-IDF, no heap) so it runs on both the host and the
// ESP32-C3.
//
// Pipeline:
//   1. Step-absorbing DC blocker + 2nd-order Butterworth bandpass (0.65-4.5 Hz)
//      removes baseline drift and absorbs strap-shift steps without ringing.
//   2. 3-axis IMU bandpass + 4-tap-per-axis leaky NLMS adaptive filter cancels
//      acceleration-correlated motion artifacts during rhythmic exercise.
//   3. Motion-onset detector down-weights the chaotic first ~1.5 s of movement
//      while NLMS converges, preventing onset transients from poisoning the HR.
//   4. 1 Hz 512-point zero-padded FFT over the last 7.2 s combines:
//        - robust MAD amplitude clipping (limits residual impulses),
//        - IMU spectral motion masking (penalizes exercise-cadence peaks),
//        - harmonic/subharmonic comb scoring (prevents 0.5x/2x flips such as
//          jumping from 100 bpm down to 40-50 bpm),
//        - physiological prior + slew-limited tracking + coasting through
//          brief low-SQI segments.
class HrTracker {
public:
    static constexpr size_t kWindowSamples = 180;     // 7.2 s at 25 Hz
    static constexpr size_t kMinWindowSamples = 125;  // 5.0 s before first estimate
    static constexpr size_t kFftSize = 512;
    static constexpr size_t kSpecBins = 140;          // covers up to ~6.8 Hz (2nd harmonics)
    static constexpr size_t kNlmsTaps = 4;
    static constexpr uint8_t kMaxCoastSec = 15;

    // Feed one ~25 Hz IR sample and the latest synchronized IMU sample.
    // Returns the motion-cleaned, bandpass-filtered PPG signal (fractional AC,
    // inverted so systolic beats point up), suitable for feeding PulseTrace.
    float pushSample(uint32_t ir, const HrImuInput &imu);

    // Run the spectral + harmonic tracker over the current window using the
    // measured PPG sample rate `sps_hz` (defaults to 25 Hz). Call once per
    // second. Returns the tracked BPM (0 while acquiring or after sustained
    // loss of readable signal).
    uint16_t estimate(float sps_hz = 25.0f);

    void reset();

    uint16_t bpm() const;
    uint16_t lastSpectralBpm() const;
    uint8_t sqiPercent() const;
    bool moving() const { return last_moving_; }
    bool coasting() const { return tracked_bpm_ > 0.0f && coast_sec_ > 0; }

private:
    struct BiquadState {
        float z1 = 0.0f;
        float z2 = 0.0f;
    };

    void coast();

    // Front-end step-absorbing DC blocker and bandpass filter state.
    float prev_ir_ = 0.0f;
    bool has_prev_ir_ = false;
    float ppg_dc_y_ = 0.0f;
    BiquadState ppg_hp_{};
    BiquadState ppg_lp_{};

    // Synchronized 3-axis accelerometer bandpass state.
    std::array<float, 3> prev_acc_{};
    bool has_prev_acc_ = false;
    std::array<float, 3> acc_dc_y_{};
    std::array<BiquadState, 3> acc_hp_{};
    std::array<BiquadState, 3> acc_lp_{};

    // Multi-channel NLMS adaptive motion canceller (3 axes x kNlmsTaps).
    std::array<std::array<float, kNlmsTaps>, 3> nlms_u_{};
    std::array<std::array<float, kNlmsTaps>, 3> nlms_w_{};

    // Transient blanking and movement-onset tracking.
    uint8_t blank_rem_ = 0;
    uint8_t onset_rem_ = 0;
    float acc_fast_ = 0.0f;
    float acc_slow_ = 0.0f;
    float gyro_fast_ = 0.0f;

    // Sliding window ring buffers.
    std::array<float, kWindowSamples> ppg_ring_{};
    std::array<float, kWindowSamples> ax_ring_{};
    std::array<float, kWindowSamples> ay_ring_{};
    std::array<float, kWindowSamples> az_ring_{};
    std::array<uint8_t, kWindowSamples> wt_ring_{};  // 0..255 (255 = 1.0)
    size_t head_ = 0;
    size_t count_ = 0;

    // FFT scratch space (kept here instead of on sensor_task's stack).
    std::array<float, kFftSize> fft_re_{};
    std::array<float, kFftSize> fft_im_{};
    std::array<float, kSpecBins> p_ppg_{};
    std::array<float, kSpecBins> p_acc_{};

    // Tracking state machine.
    float tracked_bpm_ = 0.0f;
    uint8_t coast_sec_ = 0;
    std::array<float, 3> acq_hist_{};
    uint8_t acq_count_ = 0;
    float reacq_bpm_ = 0.0f;
    uint8_t reacq_count_ = 0;
    float last_spec_bpm_ = 0.0f;
    float last_sqi_ = 0.0f;
    bool last_moving_ = false;
};

}  // namespace band
