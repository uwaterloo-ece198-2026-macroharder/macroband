#include "app/band_app.hpp"

#include "config/band_config.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"

namespace band {
namespace {
constexpr const char *TAG = "APP";

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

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
                        BandUiState &ui_state, StatusLeds &leds, ButtonManager &buttons,
                        TimeBase &time)
{
    events_ = &events;
    cue_ = &cue;
    battery_ = &battery;
    ui_state_ = &ui_state;
    leds_ = &leds;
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

        if (ui_state_ != nullptr && ui_state_->mode == BandMode::LedTest &&
            (cue_ == nullptr || !cue_->active())) {
            handleLedTest(nowMs());
        }
    }
}

void BandApp::handle(const AppEvent &ev)
{
    if (ev.type == AppEventType::SensorIrq) {
        ESP_LOGI(TAG, "sensor irq %s at %lu ms", bnoSourceName(ev.source),
                 static_cast<unsigned long>(ev.timestamp_ms));
        // Extension point: wake the UI, mark activity start, count impacts, etc.
        return;
    }

    const char *type = "?";
    switch (ev.type) {
        case AppEventType::ButtonDown:
            type = "down";
            break;
        case AppEventType::ButtonUp:
            type = "up";
            break;
        case AppEventType::ButtonLong:
            type = "long";
            break;
        case AppEventType::SensorIrq:
            break;  // handled above
    }

    ESP_LOGI(TAG, "button %u %s at %lu ms", static_cast<unsigned>(ev.source), type,
             static_cast<unsigned long>(ev.timestamp_ms));

    if (ev.type == AppEventType::ButtonLong) {
        // RPE is defined by Product Design §4.6; the app layer owns the
        // value-selection UI. This hook is where the RPE state machine lands.
        ESP_LOGI(TAG, "RPE press");
        return;
    }

    if (ev.type != AppEventType::ButtonDown || ui_state_ == nullptr) {
        return;
    }

    switch (ev.source) {
        case 0:  // SW1: BNO055 mode
            ui_state_->mode = BandMode::Imu;
            if (cue_ != nullptr) {
                cue_->play(CueKind::Assignment);
            }
            break;

        case 1:  // SW2: oximeter mode
            ui_state_->mode = BandMode::Oximeter;
            if (cue_ != nullptr) {
                cue_->play(CueKind::Assignment);
            }
            break;

        case 2:  // SW3: LED test mode / next pattern
            if (ui_state_->mode != BandMode::LedTest) {
                ui_state_->mode = BandMode::LedTest;
                ui_state_->led_pattern = 0;
                led_state_ = false;
                last_led_step_ms_ = 0;
            } else {
                ui_state_->led_pattern = static_cast<uint8_t>((ui_state_->led_pattern + 1) & 0x03);
            }
            if (cue_ != nullptr) {
                cue_->play(CueKind::Assignment);
            }
            break;

        default:
            break;
    }
}

void BandApp::handleLedTest(uint32_t now_ms)
{
    if (ui_state_ == nullptr || leds_ == nullptr) {
        return;
    }

    switch (ui_state_->led_pattern) {
        case 0:  // alternating blink
            if (now_ms - last_led_step_ms_ >= 120) {
                last_led_step_ms_ = now_ms;
                led_state_ = !led_state_;
                leds_->setMask(led_state_ ? 0b11 : 0b00);
            }
            break;

        case 1:  // strobe
            if (now_ms - last_led_step_ms_ >= 60) {
                last_led_step_ms_ = now_ms;
                led_state_ = !led_state_;
                leds_->setMask(led_state_ ? 0b11 : 0b00);
            }
            break;

        case 2:  // solid on
            leds_->setMask(0b11);
            break;

        case 3:  // off
            leds_->setMask(0b00);
            break;

        default:
            break;
    }
}

}  // namespace band
