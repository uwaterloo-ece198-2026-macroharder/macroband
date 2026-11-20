#include "app/band_app.hpp"

#include "app/band_protocol.hpp"
#include "app/ble_service.hpp"
#include "app/fitness_zone.hpp"
#include "app/sensor_state.hpp"
#include "app/ui_status.hpp"
#include "config/band_config.hpp"
#include "config/ui_config.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "nvs.h"

namespace {
// Settings that survive a reboot (Settings screen), in their own NVS
// namespace, apart from the activity baselines. Missing keys keep defaults.
constexpr const char *kSettingsNamespace = "settings";
constexpr const char *kSettingsTag = "SETTINGS";

void loadSettings(band::UiState &ui)
{
    nvs_handle_t handle = 0;
    if (nvs_open(kSettingsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return;  // first boot, or NVS unavailable: defaults
    }
    uint8_t value = 0;
    if (nvs_get_u8(handle, "buzzer", &value) == ESP_OK) {
        ui.buzzer_on = value != 0;
    }
    if (nvs_get_u8(handle, "bright", &value) == ESP_OK && value < band::kUiBrightnessLevels) {
        ui.brightness = value;
    }
    nvs_close(handle);
}

// Runs on app_task after a Settings press, never on a per-sample path.
void saveSettings(const band::UiState &ui)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kSettingsNamespace, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, "buzzer", ui.buzzer_on ? 1 : 0);
        if (err == ESP_OK) {
            err = nvs_set_u8(handle, "bright", ui.brightness);
        }
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGW(kSettingsTag, "settings not saved: %s", esp_err_to_name(err));
    }
}
}  // namespace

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
        case UiScreen::Rpe: return "rpe";
        case UiScreen::Call: return "call";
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
                        TimeBase &time, SensorStore &sensors)
{
    events_ = &events;
    cue_ = &cue;
    battery_ = &battery;
    ui_state_ = &ui_state;
    leds_ = &leds;
    buttons_ = &buttons;
    time_ = &time;
    sensors_ = &sensors;

    ui_ = UiState{};
    ui_.last_input_ms = nowMs();
    loadSettings(ui_);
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

        const uint32_t now = nowMs();
        const uint8_t tick_flags = uiTick(ui_, now, ui_cfg::kSleepTimeoutMs);
        if ((tick_flags & kUiTickDim) != 0) {
            ESP_LOGI(TAG, "idle, screen dimmed");
        }
        if ((tick_flags & kUiTickSleep) != 0) {
            ESP_LOGI(TAG, "idle, panel off");
        }
        if ((tick_flags & kUiTickRequestFailed) != 0) {
            ESP_LOGW(TAG, "request not acknowledged");
            // The request is no longer on screen; do not let a stale one ride a
            // much later frame.
            protocolCancelRequest();
            if (cue_ != nullptr) {
                cue_->play(CueKind::SendFailed);
            }
        }
        if ((tick_flags & kUiTickRequestDone) != 0) {
            ESP_LOGI(TAG, "request acknowledged, screen returns");
        }

        // Alert producers run at 2 Hz: fast enough for HR/link changes, far
        // slower than the composer's 5 Hz pass.
        if ((now - last_poll_ms_) >= 500) {
            last_poll_ms_ = now;
            pollConditions(now);
        }

        syncUiState();

        if (cue_ != nullptr) {
            cue_->tick();
        }

        serviceLedTest(now);
    }
}

void BandApp::handle(const AppEvent &ev)
{
    if (ev.type == AppEventType::SensorIrq) {
        ESP_LOGI(TAG, "sensor irq %s at %lu ms", bnoSourceName(ev.source),
                 static_cast<unsigned long>(ev.timestamp_ms));
        return;
    }

    if (ev.type == AppEventType::Protocol) {
        handleProtocol(ev.source);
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
    const UiAlert before_alert = ui_.alert;
    const UiAction action = uiHandle(ui_, UiInput{kind, ev.source, ev.timestamp_ms});
    if (action == UiAction::DismissAlert && before_alert != UiAlert::None) {
        latchAlertDismissed(before_alert);
    }
    dispatch(action);
    syncUiState();

    // Navigation is silent on purpose; the screen is the feedback. Log the
    // transition so a display-less bring-up can still follow the stack.
    if (uiScreen(ui_) != before) {
        ESP_LOGI(TAG, "screen %s", screenName(uiScreen(ui_)));
    }
}

void BandApp::latchAlertDismissed(UiAlert alert)
{
    // The participant dismissed a live condition; keep it quiet until the
    // condition clears rather than letting the 2 Hz producer bring it back.
    switch (alert) {
        case UiAlert::AboveZone: above_zone_dismissed_ = true; break;
        case UiAlert::LinkLost: link_lost_dismissed_ = true; break;
        case UiAlert::SignalWeak: signal_weak_dismissed_ = true; break;
        case UiAlert::LowBattery:
        case UiAlert::Assignment:
        case UiAlert::HelpHandled:
        case UiAlert::None:
            break;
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
            protocolSetResting(ui_.resting);
            ESP_LOGI(TAG, "resting %s", ui_.resting ? "on" : "off");
            break;
        case UiAction::CallInstructor:
        case UiAction::UrgentRequest: {
            const bool urgent = action == UiAction::UrgentRequest;
            if (!bleRelayConnected()) {
                uiRequestFailed(ui_, nowMs());
                if (cue_ != nullptr) {
                    cue_->play(CueKind::SendFailed);
                }
                ESP_LOGW(TAG, "%s request failed: no relay", urgent ? "urgent" : "call");
            } else {
                protocolQueueRequest(urgent);
                ESP_LOGI(TAG, "%s request sent", urgent ? "urgent" : "call");
            }
            break;
        }
        case UiAction::CancelRequest:
            protocolCancelRequest();
            ESP_LOGI(TAG, "request cancelled");
            break;
        case UiAction::SaveRpe:
            protocolSetRpe(ui_.rpe_value);
            if (cue_ != nullptr) {
                cue_->play(CueKind::Tick);
            }
            ESP_LOGI(TAG, "rpe saved: %u", static_cast<unsigned>(ui_.rpe_value));
            break;
        case UiAction::DismissAlert:
            ESP_LOGI(TAG, "alert dismissed");
            break;
        case UiAction::Cancel:
            protocolCancelRequest();
            ESP_LOGI(TAG, "cancel -> home");
            break;
        case UiAction::ToggleBuzzer:
            if (cue_ != nullptr) {
                cue_->setBuzzerEnabled(ui_.buzzer_on);
            }
            ESP_LOGI(TAG, "buzzer %s", ui_.buzzer_on ? "on" : "off");
            saveSettings(ui_);
            break;
        case UiAction::CycleBrightness:
            ESP_LOGI(TAG, "brightness %u", static_cast<unsigned>(ui_.brightness));
            saveSettings(ui_);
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

void BandApp::handleProtocol(uint8_t notice)
{
    const uint32_t now = nowMs();
    switch (static_cast<ProtocolNotice>(notice)) {
        case ProtocolNotice::Assignment:
            uiRaiseAlert(ui_, UiAlert::Assignment, now);
            if (cue_ != nullptr) {
                cue_->play(CueKind::Assignment);
            }
            ESP_LOGI(TAG, "new assignment");
            break;
        case ProtocolNotice::Zone:
            break;
        case ProtocolNotice::CueOverZone:
            if (cue_ != nullptr) {
                cue_->play(CueKind::OverZone);
            }
            if (!above_zone_dismissed_) {
                uiRaiseAlert(ui_, UiAlert::AboveZone, now);
            }
            break;
        case ProtocolNotice::CueAssignment:
            uiRaiseAlert(ui_, UiAlert::Assignment, now);
            if (cue_ != nullptr) {
                cue_->play(CueKind::Assignment);
            }
            break;
        case ProtocolNotice::CueEaseOff:
            above_zone_ms_ = 0;
            in_zone_ms_ = 0;
            above_zone_dismissed_ = true;
            uiClearAlert(ui_, UiAlert::AboveZone);
            if (cue_ != nullptr) {
                cue_->resetOverZone();
                cue_->play(CueKind::EaseOff);
            }
            break;
        case ProtocolNotice::CueHelpAck:
            protocolCancelRequest();
            uiRequestHandled(ui_, now, ui_cfg::kHelpHandledTtlMs);
            if (cue_ != nullptr) {
                cue_->play(CueKind::HelpHandled);
            }
            ESP_LOGI(TAG, "help request handled by staff");
            break;
        case ProtocolNotice::RequestAcked:
            uiRequestAcknowledged(ui_, now);
            if (cue_ != nullptr) {
                cue_->play(CueKind::CallAck);
            }
            ESP_LOGI(TAG, "request delivered");
            break;
    }
}

// Alert producers. The UI model only owns priority and dismissal; the app
// decides when a condition exists and clears it with hysteresis.
void BandApp::pollConditions(uint32_t now_ms)
{
    const SensorData data = sensors_ != nullptr ? sensors_->snapshot() : SensorData{};
    now_ms = nowMs();
    const UiStatus status = uiStatusSnapshot();

    // HR zone: the condition has to hold briefly before it takes over the
    // screen. The cue engine applies the 30 s / capped-repeat limit itself, so
    // calling it every poll while above zone produces the intended repeats.
    const ZoneState zone = zoneState(status, data.hr, now_ms);
    if (zone == ZoneState::Above) {
        if (above_zone_ms_ == 0) {
            above_zone_ms_ = now_ms;
        }
        in_zone_ms_ = 0;
        if ((now_ms - above_zone_ms_) >= ui_cfg::kAboveZoneHoldMs) {
            if (cue_ != nullptr) {
                cue_->play(CueKind::OverZone);
            }
            if (!above_zone_dismissed_) {
                uiRaiseAlert(ui_, UiAlert::AboveZone, now_ms);
            }
        }
    } else {
        if (above_zone_ms_ != 0) {
            if (in_zone_ms_ == 0) {
                in_zone_ms_ = now_ms;
            } else if ((now_ms - in_zone_ms_) >= 1000) {
                above_zone_ms_ = 0;
                in_zone_ms_ = 0;
                above_zone_dismissed_ = false;
                uiClearAlert(ui_, UiAlert::AboveZone);
                if (cue_ != nullptr) {
                    cue_->resetOverZone();
                }
            }
        } else {
            above_zone_dismissed_ = false;
        }
    }

    // Link lost: frames upload over BLE, so the alert follows the relay link,
    // not Wi-Fi (Wi-Fi only supplies time). It also only fires after a relay
    // actually existed, so a relay-only boot does not greet the participant
    // with a connection alert.
    const bool link_up = status.btUp();
    if (link_up) {
        had_link_ = true;
        link_lost_ms_ = 0;
        link_lost_dismissed_ = false;
        uiClearAlert(ui_, UiAlert::LinkLost);
    } else if (had_link_) {
        if (link_lost_ms_ == 0) {
            link_lost_ms_ = now_ms;
        } else if ((now_ms - link_lost_ms_) >= ui_cfg::kLinkLostHoldMs &&
                   !link_lost_dismissed_) {
            uiRaiseAlert(ui_, UiAlert::LinkLost, now_ms);
        }
    }

    // Low battery: latch until the cell recovers above 25 % so dismissing the
    // alert does not immediately bring it back.
    if (data.battery.percent >= 0 && data.battery.percent <= 20) {
        if (!low_battery_raised_) {
            uiRaiseAlert(ui_, UiAlert::LowBattery, now_ms);
            // A higher-priority alert may still own the screen. Do not latch
            // this one until it is actually visible, so it can follow later.
            if (ui_.alert == UiAlert::LowBattery) {
                low_battery_raised_ = true;
                if (cue_ != nullptr) {
                    cue_->play(CueKind::LowBattery);
                }
            }
        }
    } else if (data.battery.percent > 25) {
        low_battery_raised_ = false;
    }

    // Signal quality: only interrupt with the full-screen alert if weak contact
    // persists for kSignalWeakHoldMs (15 s) with no locked BPM. Normal 5-7 s
    // acquisition and brief low-PI bicep dips stay on the Home screen instead.
    const bool weak = freshFor(data.hr.updated_ms, now_ms, kHrMaxAgeMs) &&
                      data.hr.reading.bpm == 0 &&
                      data.hr.reading.contact == ContactState::Weak;
    if (weak) {
        if (weak_ms_ == 0) {
            weak_ms_ = now_ms;
        } else if ((now_ms - weak_ms_) >= ui_cfg::kSignalWeakHoldMs &&
                   !signal_weak_dismissed_) {
            uiRaiseAlert(ui_, UiAlert::SignalWeak, now_ms);
        }
    } else {
        weak_ms_ = 0;
        signal_weak_dismissed_ = false;
        uiClearAlert(ui_, UiAlert::SignalWeak);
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
    BandUiSnapshot next{};
    next.home_page = ui_.home_page;
    next.screen = slot;
    next.list_index = ui_.list_index[slot];
    next.list_top = ui_.list_top[slot];
    next.diag_page = ui_.diag_page;
    next.led_pattern = ui_.led_pattern;
    next.request_kind = static_cast<uint8_t>(ui_.request_kind);
    next.request_state = static_cast<uint8_t>(ui_.request_state);
    next.request_ms = ui_.request_ms;
    next.rpe_draft = ui_.rpe_draft;
    next.alert = static_cast<uint8_t>(ui_.alert);
    next.asleep = ui_.asleep;
    next.dimmed = ui_.dimmed;
    next.locked = ui_.locked;
    next.buzzer_on = ui_.buzzer_on;
    next.brightness = ui_.brightness;
    next.resting = ui_.resting;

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
    next.hold_percent = hold;
    ui_state_->set(next);
}

}  // namespace band
