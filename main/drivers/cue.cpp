#include "drivers/cue.hpp"

#include "esp_log.h"
#include "esp_timer.h"

namespace band {
namespace {

constexpr const char *TAG = "CUE";

constexpr CueEngine::Step kOverZone[] = {
    {200, 0b11, true},
    {100, 0b00, false},
    {200, 0b11, true},
    {100, 0b00, false},
    {200, 0b11, true},
    {400, 0b00, false},
};

// Mode switch / new assignment: two short beeps (spec §8).
constexpr CueEngine::Step kAssignment[] = {
    {100, 0b10, true},
    {100, 0b00, false},
    {100, 0b10, true},
    {200, 0b00, false},
};

constexpr CueEngine::Step kEaseOff[] = {
    {500, 0b01, true},
    {500, 0b00, false},
};

constexpr CueEngine::Step kLowBattery[] = {
    {100, 0b01, true},
    {900, 0b00, false},
};

// One clear high beep when the server acks the frame carrying a request.
constexpr CueEngine::Step kCallAck[] = {
    {180, 0b11, true},
    {300, 0b00, false},
};

// Reassuring double-beep when an instructor or volunteer marks a help request
// as handled ("Help on the way").
constexpr CueEngine::Step kHelpHandled[] = {
    {120, 0b11, true},
    {90, 0b00, false},
    {180, 0b11, true},
    {250, 0b00, false},
};

// One long low beep when a request could not be delivered.
constexpr CueEngine::Step kSendFailed[] = {
    {600, 0b01, true},
    {400, 0b00, false},
};

// Long-press / chord threshold: one very short click, buzzer only. LEDs stay
// untouched so a page-change cue cannot fight the state cues.
constexpr CueEngine::Step kTick[] = {
    {20, 0b00, true},
    {20, 0b00, false},
};

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

}  // namespace

esp_err_t CueEngine::init(StatusLeds &leds, Buzzer &buzzer)
{
    leds_ = &leds;
    buzzer_ = &buzzer;
    stop();
    return ESP_OK;
}

void CueEngine::play(CueKind kind)
{
    const uint32_t now = nowMs();

    // Over-zone is the one cue that can retrigger forever: rate limit it to one
    // burst per 30 s and stop after a few repeats so it does not become noise.
    if (kind == CueKind::OverZone) {
        constexpr uint32_t kWindowMs = 30000;
        constexpr uint8_t kMaxRepeats = 4;
        if (over_zone_repeats_ >= kMaxRepeats) {
            return;
        }
        if (over_zone_repeats_ > 0 && (now - last_over_zone_ms_) < kWindowMs) {
            return;
        }
        last_over_zone_ms_ = now;
        ++over_zone_repeats_;
    }

    // A safety cue is audible even when operation sounds are muted.
    pattern_is_safety_ = isSafetyCue(kind);
    pattern_audible_ = buzzer_enabled_ || pattern_is_safety_;

    switch (kind) {
        case CueKind::OverZone:
            playPattern(kOverZone, sizeof(kOverZone) / sizeof(kOverZone[0]));
            break;
        case CueKind::Assignment:
            playPattern(kAssignment, sizeof(kAssignment) / sizeof(kAssignment[0]));
            break;
        case CueKind::EaseOff:
            playPattern(kEaseOff, sizeof(kEaseOff) / sizeof(kEaseOff[0]));
            break;
        case CueKind::LowBattery:
            playPattern(kLowBattery, sizeof(kLowBattery) / sizeof(kLowBattery[0]));
            break;
        case CueKind::CallAck:
            playPattern(kCallAck, sizeof(kCallAck) / sizeof(kCallAck[0]));
            break;
        case CueKind::HelpHandled:
            playPattern(kHelpHandled, sizeof(kHelpHandled) / sizeof(kHelpHandled[0]));
            break;
        case CueKind::SendFailed:
            playPattern(kSendFailed, sizeof(kSendFailed) / sizeof(kSendFailed[0]));
            break;
        case CueKind::Tick:
            playPattern(kTick, sizeof(kTick) / sizeof(kTick[0]));
            break;
    }
}

void CueEngine::resetOverZone()
{
    last_over_zone_ms_ = 0;
    over_zone_repeats_ = 0;
}

void CueEngine::setBuzzerEnabled(bool enabled)
{
    buzzer_enabled_ = enabled;
    // Silence an active operation cue immediately; safety cues keep sounding.
    if (pattern_ != nullptr && !pattern_is_safety_) {
        pattern_audible_ = enabled;
        if (!enabled && buzzer_ != nullptr) {
            buzzer_->set(false);
        }
    }
}

bool CueEngine::isSafetyCue(CueKind kind)
{
    return kind == CueKind::OverZone || kind == CueKind::LowBattery ||
           kind == CueKind::SendFailed || kind == CueKind::HelpHandled;
}

void CueEngine::playPattern(const Step *steps, size_t count)
{
    if (steps == nullptr || count == 0) {
        stop();
        return;
    }

    pattern_ = steps;
    pattern_len_ = count;
    pattern_index_ = 0;
    apply(pattern_[0], nowMs());
}

void CueEngine::apply(const Step &step, uint32_t now_ms)
{
    if (leds_ != nullptr) {
        leds_->setMask(step.led_mask);
    }
    if (buzzer_ != nullptr) {
        buzzer_->set(step.buzzer && pattern_audible_);
    }
    next_step_ms_ = now_ms + step.duration_ms;
    ++pattern_index_;
}

void CueEngine::tick()
{
    if (pattern_ == nullptr) {
        return;
    }

    const uint32_t now = nowMs();
    if (static_cast<int32_t>(now - next_step_ms_) < 0) {
        return;
    }

    if (pattern_index_ >= pattern_len_) {
        stop();
        return;
    }

    apply(pattern_[pattern_index_], now);
}

void CueEngine::stop()
{
    pattern_ = nullptr;
    pattern_len_ = 0;
    pattern_index_ = 0;
    next_step_ms_ = 0;

    if (leds_ != nullptr) {
        leds_->off();
    }
    if (buzzer_ != nullptr) {
        buzzer_->set(false);
    }
}

}  // namespace band
