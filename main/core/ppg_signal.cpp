#include "core/ppg_signal.hpp"

#include <cmath>

namespace band {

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

}  // namespace band
