#pragma once

#include "app/band_ui.hpp"
#include "app/sensor_state.hpp"
#include "app/time_base.hpp"
#include "drivers/display_ui.hpp"

namespace band {

// Everything the screen needs that the sensors do not publish themselves.
// Filled once after boot; the composer runs in the LVGL task.
struct ScreenContext {
    const SensorStore *store = nullptr;
    const BandUiState *ui = nullptr;
    // Read-only clock for the status bar. Null or unsynced renders "--:--".
    const TimeBase *time = nullptr;
    bool imu_ready = false;
    bool ppg_ready = false;
};

// DisplayUi composer. Formats one frame from a SensorStore snapshot; it never
// reads a driver, so a slow I2C device cannot stall the UI and vice versa.
void composeScreen(void *ctx, UiFrame &frame);

}  // namespace band
