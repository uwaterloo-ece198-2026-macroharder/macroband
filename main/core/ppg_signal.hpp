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

}  // namespace band
