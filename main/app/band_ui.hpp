#pragma once

#include <cstdint>

#include "core/ui_model.hpp"
#include "freertos/FreeRTOS.h"

namespace band {

// Plain copyable UI snapshot shared between app_task (writer) and lvgl_task
// (reader). Taken atomically through BandUiState::snapshot() so screen, cursor,
// request_state, and request_ms can never tear across tasks.
struct BandUiSnapshot {
    uint8_t home_page = 0;    // 0..kHomePageCount-1
    uint8_t screen = 0;       // UiScreen
    uint8_t list_index = 0;   // selected row on the current list screen
    uint8_t list_top = 0;     // first visible row
    uint8_t diag_page = 0;    // 0..kUiDiagPageCount-1
    uint8_t led_pattern = 0;  // applied UiLedPattern
    uint8_t hold_percent = 0; // 0..100, longest held button
    // Request overlay. `request_ms` lets the composer show the undo hint for
    // kUndoWindowMs and then switch to the waiting copy.
    uint8_t request_kind = 0;   // UiRequestKind
    uint8_t request_state = 0;  // UiRequestState
    uint32_t request_ms = 0;
    uint8_t rpe_draft = 5;
    uint8_t alert = 0;        // UiAlert; 0 = no full-screen alert
    bool asleep = false;      // panel off
    bool dimmed = false;      // reduced contrast
    bool locked = false;      // navigation ignored
    bool buzzer_on = true;    // Settings: operation sounds
    uint8_t brightness = 1;   // Settings: 0 low, 1 medium, 2 high
    bool resting = false;     // "I'm resting" upload flag
};

class BandUiState {
public:
    void set(const BandUiSnapshot &next)
    {
        portENTER_CRITICAL(&mux_);
        value_ = next;
        portEXIT_CRITICAL(&mux_);
    }

    BandUiSnapshot snapshot() const
    {
        portENTER_CRITICAL(&mux_);
        const BandUiSnapshot copy = value_;
        portEXIT_CRITICAL(&mux_);
        return copy;
    }

private:
    mutable portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
    BandUiSnapshot value_{};
};

}  // namespace band
