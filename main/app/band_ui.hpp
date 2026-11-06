#pragma once

#include <cstdint>

namespace band {

// Shared between the app task (button changes) and the LVGL task (composer).
// 8-bit aligned fields are atomic on the C3; this is UI state only.
struct BandUiState {
    volatile uint8_t home_page = 0;      // 0..kHomePageCount-1
    volatile uint8_t hold_percent = 0;   // 0..100, longest held button
    volatile bool asleep = false;        // frame blanked
    volatile bool locked = false;        // navigation ignored
};

}  // namespace band
