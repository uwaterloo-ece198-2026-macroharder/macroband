#pragma once

#include <cstdint>

#include "core/ui_model.hpp"

namespace band {

// Shared between the app task (which owns the authoritative UiState) and the
// LVGL task (the composer). This is a one-way mirror: the composer only reads
// it. 8-bit aligned fields are atomic on the C3; this is UI state only.
struct BandUiState {
    volatile uint8_t home_page = 0;    // 0..kHomePageCount-1
    volatile uint8_t screen = 0;       // UiScreen
    volatile uint8_t list_index = 0;   // selected row on the current list screen
    volatile uint8_t list_top = 0;     // first visible row
    volatile uint8_t diag_page = 0;    // 0..kUiDiagPageCount-1
    volatile uint8_t led_pattern = 0;  // applied UiLedPattern
    volatile uint8_t hold_percent = 0; // 0..100, longest held button
    // Request overlay. `request_ms` lets the composer show the undo hint for
    // kUndoWindowMs and then switch to the waiting copy.
    volatile uint8_t request_kind = 0;   // UiRequestKind
    volatile uint8_t request_state = 0;  // UiRequestState
    volatile uint32_t request_ms = 0;
    volatile uint8_t rpe_draft = 5;
    volatile uint8_t alert = 0;        // UiAlert; 0 = no full-screen alert
    volatile bool asleep = false;      // panel off
    volatile bool dimmed = false;      // reduced contrast
    volatile bool locked = false;      // navigation ignored
    volatile bool buzzer_on = true;    // Settings: operation sounds
    volatile uint8_t brightness = 1;   // Settings: 0 low, 1 medium, 2 high
    volatile bool resting = false;     // "I'm resting" upload flag
};

}  // namespace band
