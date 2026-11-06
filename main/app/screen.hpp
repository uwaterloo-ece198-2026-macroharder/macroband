#pragma once

#include <cstddef>

#include "app/band_ui.hpp"
#include "app/sensor_state.hpp"
#include "drivers/display_ui.hpp"

namespace band {

// Everything the screen needs that the sensors do not publish themselves.
// Filled once after boot; the composer runs in the LVGL task.
struct ScreenContext {
    const SensorStore *store = nullptr;
    const BandUiState *ui = nullptr;
    bool imu_ready = false;
    bool ppg_ready = false;
};

// DisplayUi composer. Formats one screen from a SensorStore snapshot; it never
// reads a driver, so a slow I2C device cannot stall the UI and vice versa.
void composeScreen(void *ctx, char *buf, size_t len);

}  // namespace band
