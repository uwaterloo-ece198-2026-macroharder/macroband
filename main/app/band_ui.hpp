#pragma once

#include <cstdint>

namespace band {

enum class BandMode : uint8_t {
    Oximeter = 0,
    Imu = 1,
    LedTest = 2,
};

// Shared between the app task (button changes) and the sensor task (screen).
// 8-bit aligned fields are atomic on the C3; this is UI state only.
struct BandUiState {
    volatile BandMode mode = BandMode::Oximeter;
    volatile uint8_t led_pattern = 0;
};

}  // namespace band
