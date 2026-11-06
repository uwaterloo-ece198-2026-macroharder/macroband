#include "app/band_app.hpp"

#include "config/ui_config.hpp"
#include "esp_log.h"
#include "freertos/task.h"

namespace band {
namespace {
constexpr const char *TAG = "APP";

const char *bnoSourceName(uint8_t source)
{
    switch (static_cast<BnoIrqSource>(source)) {
        case BnoIrqSource::DataReady: return "data-ready";
        case BnoIrqSource::AnyMotion: return "any-motion";
        case BnoIrqSource::NoMotion: return "no-motion";
        case BnoIrqSource::HighG: return "high-g";
        default: return "auto";
    }
}

}  // namespace

esp_err_t BandApp::init(AppEventBus &events, CueEngine &cue, Battery &battery,
                        BandUiState &ui_state, ButtonManager &buttons, TimeBase &time)
{
    events_ = &events;
    cue_ = &cue;
    battery_ = &battery;
    ui_state_ = &ui_state;
    buttons_ = &buttons;
    time_ = &time;

    ESP_LOGI(TAG, "app initialized, battery=%d%%", battery_->readPercent());
    return ESP_OK;
}

esp_err_t BandApp::start(UBaseType_t priority, uint32_t stack_bytes)
{
    BaseType_t ok = xTaskCreate(taskEntry, "app_task", stack_bytes, this, priority, nullptr);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void BandApp::taskEntry(void *arg)
{
    static_cast<BandApp *>(arg)->run();
}

void BandApp::run()
{
    AppEvent ev{};

    for (;;) {
        // The slew has to run even in relay builds, where net_task never starts.
        if (time_ != nullptr) {
            time_->tick();
        }

        if (buttons_ != nullptr) {
            buttons_->tick();
        }

        if (events_ != nullptr && events_->receive(ev, pdMS_TO_TICKS(10))) {
            handle(ev);
        }

        if (cue_ != nullptr) {
            cue_->tick();
        }
    }
}

void BandApp::handle(const AppEvent &ev)
{
    if (ev.type == AppEventType::SensorIrq) {
        ESP_LOGI(TAG, "sensor irq %s at %lu ms", bnoSourceName(ev.source),
                 static_cast<unsigned long>(ev.timestamp_ms));
        return;
    }

    if (ev.type != AppEventType::ButtonDown || ui_state_ == nullptr) {
        return;
    }

    // Home has nothing to scroll, so V and < both advance the page.
    if (ev.source == ui_cfg::kButtonScroll || ev.source == ui_cfg::kButtonNext) {
        ui_state_->home_page = static_cast<uint8_t>((ui_state_->home_page + 1) %
                                                    ui_cfg::kHomePageCount);
        ESP_LOGI(TAG, "home page %u", static_cast<unsigned>(ui_state_->home_page));
        return;
    }

    if (ev.source == ui_cfg::kButtonOk) {
        ESP_LOGI(TAG, "menu not implemented yet");
        return;
    }

    ESP_LOGW(TAG, "unmapped button %u", static_cast<unsigned>(ev.source));
}

}  // namespace band
