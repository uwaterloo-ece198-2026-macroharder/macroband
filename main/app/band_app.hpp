#pragma once

#include <cstdint>

#include "app/band_ui.hpp"
#include "app/time_base.hpp"
#include "core/ui_model.hpp"
#include "drivers/battery.hpp"
#include "drivers/button.hpp"
#include "drivers/cue.hpp"
#include "esp_err.h"
#include "irq/app_event.hpp"

namespace band {

class BandApp {
public:
    esp_err_t init(AppEventBus &events, CueEngine &cue, Battery &battery,
                   BandUiState &ui_state, ButtonManager &buttons, TimeBase &time);
    esp_err_t start(UBaseType_t priority = 5, uint32_t stack_bytes = 4096);

private:
    static void taskEntry(void *arg);
    void run();
    void handle(const AppEvent &ev);
    void dispatch(UiAction action);
    void syncUiState();

    AppEventBus *events_ = nullptr;
    CueEngine *cue_ = nullptr;
    Battery *battery_ = nullptr;
    BandUiState *ui_state_ = nullptr;
    ButtonManager *buttons_ = nullptr;
    TimeBase *time_ = nullptr;
    UiState ui_{};
};

}  // namespace band
