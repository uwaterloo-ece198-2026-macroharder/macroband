#include "app/band_app.hpp"

#include "config/band_config.hpp"
#include "config/ui_config.hpp"
#include "esp_log.h"
#include "esp_timer.h"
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

const char *screenName(UiScreen screen)
{
    switch (screen) {
        case UiScreen::Home: return "home";
        case UiScreen::Menu: return "menu";
        case UiScreen::Connection: return "connection";
        case UiScreen::Settings: return "settings";
        case UiScreen::About: return "about";
        case UiScreen::Diagnostics: return "diagnostics";
    }
    return "?";
}

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

// The UI model cannot include band_config.hpp (it must stay host-buildable), so
// it carries its own copy of the chord window.
static_assert(kUiChordWindowMs == kButtonChordWindowMs,
              "UI wake guard must match the button chord window");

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

    ui_ = UiState{};
    ui_.last_input_ms = nowMs();
    if (cue_ != nullptr) {
        cue_->setBuzzerEnabled(ui_.buzzer_on);
    }
    syncUiState();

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

        if (uiTick(ui_, nowMs(), ui_cfg::kSleepTimeoutMs)) {
            ESP_LOGI(TAG, "idle, screen blanked");
        }

        syncUiState();

        if (cue_ != nullptr) {
            cue_->tick();
        }

        serviceLedTest(nowMs());
    }
}

void BandApp::handle(const AppEvent &ev)
{
    if (ev.type == AppEventType::SensorIrq) {
        ESP_LOGI(TAG, "sensor irq %s at %lu ms", bnoSourceName(ev.source),
                 static_cast<unsigned long>(ev.timestamp_ms));
        return;
    }

    UiInputKind kind = UiInputKind::Down;
    switch (ev.type) {
        case AppEventType::ButtonDown: kind = UiInputKind::Down; break;
        case AppEventType::ButtonUp: kind = UiInputKind::Up; break;
        case AppEventType::ButtonLong: kind = UiInputKind::Long; break;
        case AppEventType::Combo: kind = UiInputKind::Combo; break;
        default: return;
    }

    // Threshold feedback belongs to the input engine, not the UI model: it is
    // audible even for a gesture the UI ignores because the screen is locked.
    if ((kind == UiInputKind::Long || kind == UiInputKind::Combo) && cue_ != nullptr) {
        cue_->play(CueKind::Tick);
    }

    const UiScreen before = uiScreen(ui_);
    dispatch(uiHandle(ui_, UiInput{kind, ev.source, ev.timestamp_ms}));
    syncUiState();

    // Navigation is silent on purpose; the screen is the feedback. Log the
    // transition so a display-less bring-up can still follow the stack.
    if (uiScreen(ui_) != before) {
        ESP_LOGI(TAG, "screen %s", screenName(uiScreen(ui_)));
    }
}

void BandApp::dispatch(UiAction action)
{
    switch (action) {
        case UiAction::NextPage:
            ESP_LOGI(TAG, "home page %u", static_cast<unsigned>(ui_.home_page));
            break;
        case UiAction::ToggleLock:
            ESP_LOGI(TAG, "screen %s", ui_.locked ? "locked" : "unlocked");
            break;
        case UiAction::ToggleResting:
            // Local flag only; the upload is a placeholder until M5.
            ESP_LOGI(TAG, "resting %s", ui_.resting ? "on" : "off");
            break;
        case UiAction::CallInstructor:
            ESP_LOGI(TAG, "call instructor (placeholder, no link)");
            break;
        case UiAction::Cancel:
            ESP_LOGI(TAG, "cancel -> home");
            break;
        case UiAction::ToggleBuzzer:
            if (cue_ != nullptr) {
                cue_->setBuzzerEnabled(ui_.buzzer_on);
            }
            ESP_LOGI(TAG, "buzzer %s", ui_.buzzer_on ? "on" : "off");
            break;
        case UiAction::ApplyLedPattern:
            ESP_LOGI(TAG, "led test pattern %u", static_cast<unsigned>(ui_.led_pattern));
            break;
        case UiAction::Placeholder:
            ESP_LOGI(TAG, "not implemented yet (%s)",
                     screenName(uiScreen(ui_)));
            break;
        case UiAction::None:
            break;
    }
}

void BandApp::serviceLedTest(uint32_t now_ms)
{
    if (leds_ == nullptr) {
        return;
    }
    // A cue owns the LEDs while it plays; the test resumes when it finishes.
    if (cue_ != nullptr && cue_->active()) {
        return;
    }

    const bool on_page = !ui_.asleep && uiScreen(ui_) == UiScreen::Diagnostics &&
                         ui_.diag_page == static_cast<uint8_t>(UiDiagPage::LedTest);
    if (!on_page) {
        if (led_test_) {
            led_test_ = false;
            leds_->off();
        }
        return;
    }

    if (!led_test_) {
        led_test_ = true;
        led_step_ms_ = now_ms;
        led_on_ = false;
    }

    switch (static_cast<UiLedPattern>(ui_.led_pattern)) {
        case UiLedPattern::Alt:
            if (now_ms - led_step_ms_ >= 120) {
                led_step_ms_ = now_ms;
                led_on_ = !led_on_;
            }
            break;
        case UiLedPattern::Strobe:
            if (now_ms - led_step_ms_ >= 60) {
                led_step_ms_ = now_ms;
                led_on_ = !led_on_;
            }
            break;
        case UiLedPattern::Solid:
            led_on_ = true;
            break;
        case UiLedPattern::Off:
            led_on_ = false;
            break;
    }

    leds_->setMask(led_on_ ? 0b11 : 0b00);
}

void BandApp::syncUiState()
{
    if (ui_state_ == nullptr) {
        return;
    }

    const UiScreen screen = uiScreen(ui_);
    const uint8_t slot = static_cast<uint8_t>(screen);
    ui_state_->home_page = ui_.home_page;
    ui_state_->screen = slot;
    ui_state_->list_index = ui_.list_index[slot];
    ui_state_->list_top = ui_.list_top[slot];
    ui_state_->diag_page = ui_.diag_page;
    ui_state_->led_pattern = ui_.led_pattern;
    ui_state_->asleep = ui_.asleep;
    ui_state_->locked = ui_.locked;
    ui_state_->buzzer_on = ui_.buzzer_on;

    // The longest hold drives the one progress bar, so a chord shows a single
    // growing bar instead of two overlapping ones.
    uint8_t hold = 0;
    if (buttons_ != nullptr) {
        for (size_t i = 0; i < 3; ++i) {
            const uint8_t percent = static_cast<uint8_t>(buttons_->holdPermille(i) / 10);
            if (percent > hold) {
                hold = percent;
            }
        }
    }
    ui_state_->hold_percent = hold;
}

}  // namespace band
