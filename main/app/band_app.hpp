#pragma once

#include <cstdint>

#include "app/band_ui.hpp"
#include "app/time_base.hpp"
#include "core/ui_model.hpp"
#include "drivers/battery.hpp"
#include "drivers/button.hpp"
#include "drivers/cue.hpp"
#include "drivers/led.hpp"
#include "esp_err.h"
#include "irq/app_event.hpp"

namespace band {

class BandApp {
public:
    esp_err_t init(AppEventBus &events, CueEngine &cue, Battery &battery,
                   BandUiState &ui_state, StatusLeds &leds, ButtonManager &buttons,
                   TimeBase &time);
    esp_err_t start(UBaseType_t priority = 5, uint32_t stack_bytes = 4096);

private:
    static void taskEntry(void *arg);
    void run();
    void handle(const AppEvent &ev);
    void dispatch(UiAction action);
    void syncUiState();
    // Diagnostics LED test: a bring-up aid that drives the LEDs directly while
    // the Diagnostics -> LED page is open and no cue owns them.
    void serviceLedTest(uint32_t now_ms);

    AppEventBus *events_ = nullptr;
    CueEngine *cue_ = nullptr;
    Battery *battery_ = nullptr;
    BandUiState *ui_state_ = nullptr;
    StatusLeds *leds_ = nullptr;
    ButtonManager *buttons_ = nullptr;
    TimeBase *time_ = nullptr;
    UiState ui_{};

    bool led_test_ = false;
    bool led_on_ = false;
    uint32_t led_step_ms_ = 0;
};

}  // namespace band
