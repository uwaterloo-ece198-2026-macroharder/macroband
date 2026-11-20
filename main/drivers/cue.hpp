#pragma once

#include <cstddef>
#include <cstdint>

#include "drivers/buzzer.hpp"
#include "drivers/led.hpp"
#include "esp_err.h"

namespace band {

enum class CueKind : uint8_t {
    OverZone = 0,
    Assignment,
    EaseOff,
    LowBattery,
    CallAck,      // server acked the frame carrying a request (delivery)
    HelpHandled,  // staff confirmed they are coming to help
    SendFailed,   // request or upload could not be delivered
    Tick,         // hold threshold reached; buzzer only, no LEDs
};

class CueEngine {
public:
    struct Step {
        uint16_t duration_ms;
        uint8_t led_mask;
        bool buzzer;
    };

    esp_err_t init(StatusLeds &leds, Buzzer &buzzer);
    void play(CueKind kind);
    void tick();
    void stop();
    bool active() const { return pattern_ != nullptr; }

    // Over-zone cues are rate limited (at most once per 30 s, capped repeats).
    // The app calls this when the participant is back in or below the zone so
    // the next excursion can cue again.
    void resetOverZone();

    // Participant-facing mute for operation sounds (Settings). Safety cues
    // (over-zone, low battery) stay audible: their volume is not the
    // participant's to change, per the interaction spec §8.
    void setBuzzerEnabled(bool enabled);
    bool buzzerEnabled() const { return buzzer_enabled_; }

private:
    void apply(const Step &step, uint32_t now_ms);
    void playPattern(const Step *steps, size_t count);

    static bool isSafetyCue(CueKind kind);

    StatusLeds *leds_ = nullptr;
    Buzzer *buzzer_ = nullptr;
    bool buzzer_enabled_ = true;
    bool pattern_audible_ = true;
    bool pattern_is_safety_ = false;  // safety cues ignore participant mute
    const Step *pattern_ = nullptr;
    size_t pattern_len_ = 0;
    size_t pattern_index_ = 0;
    uint32_t next_step_ms_ = 0;
    uint32_t last_over_zone_ms_ = 0;
    uint8_t over_zone_repeats_ = 0;
};

}  // namespace band
