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
    volatile bool asleep = false;      // frame blanked
    volatile bool locked = false;      // navigation ignored
    volatile bool buzzer_on = true;    // Settings: operation sounds
};

}  // namespace band
