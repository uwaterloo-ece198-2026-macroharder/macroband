#include "drivers/button.hpp"

#include "esp_log.h"
#include "esp_timer.h"

namespace band {
namespace {

constexpr const char *TAG = "BUTTON";

constexpr std::array<gpio_num_t, 3> kPins = {
    kPinButton0,
    kPinButton1,
    kPinButton2,
};

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

}  // namespace

esp_err_t ButtonManager::init(AppEventBus &events, IrqBus *irq)
{
    events_ = &events;
    use_irq_ = irq != nullptr;

    for (size_t i = 0; i < buttons_.size(); ++i) {
        gpio_config_t io{};
        io.pin_bit_mask = 1ULL << static_cast<uint32_t>(kPins[i]);
        io.mode = GPIO_MODE_INPUT;
        io.pull_up_en = GPIO_PULLUP_DISABLE;
        io.pull_down_en = GPIO_PULLDOWN_ENABLE;  // external pull-down, active-high
        // IrqBus::add() sets the real trigger type. Disable here so a stray
        // edge cannot fire before the registration table is populated.
        io.intr_type = GPIO_INTR_DISABLE;

        esp_err_t err = gpio_config(&io);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "gpio_config(%d): %s", static_cast<int>(kPins[i]), esp_err_to_name(err));
            return err;
        }

        ButtonState &state = buttons_[i];
        state.pin = kPins[i];
        state.raw = gpio_get_level(kPins[i]) != 0;
        state.stable = state.raw;
        state.raw_change_ms = nowMs();
        state.pressed_ms = 0;
        state.long_sent = false;
    }

    if (irq != nullptr) {
        esp_err_t err = registerIrq(*irq);
        if (err != ESP_OK) {
            return err;
        }
    }

    ESP_LOGI(TAG, "3 buttons initialized on GPIO %d/%d/%d levels=%d/%d/%d (%s)",
             static_cast<int>(kPins[0]), static_cast<int>(kPins[1]), static_cast<int>(kPins[2]),
             gpio_get_level(kPins[0]), gpio_get_level(kPins[1]), gpio_get_level(kPins[2]),
             use_irq_ ? "edge irq" : "polled");
    return ESP_OK;
}

esp_err_t ButtonManager::registerIrq(IrqBus &irq)
{
    for (size_t i = 0; i < buttons_.size(); ++i) {
        IrqRegistration reg{
            static_cast<IrqId>(static_cast<uint8_t>(IrqId::Button0) + i),
            kPins[i],
            GPIO_INTR_ANYEDGE,
            false,  // edge, not level-latched
            false,  // every edge is significant
            &ButtonManager::irqHandler,
            this,
        };
        esp_err_t err = irq.add(reg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "irq add button %u: %s", static_cast<unsigned>(i), esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

IrqResult ButtonManager::irqHandler(void *ctx, const IrqEvent &ev)
{
    auto *self = static_cast<ButtonManager *>(ctx);
    if (self != nullptr) {
        self->onEdge(ev);
    }
    return IrqResult::Handled;
}

void ButtonManager::onEdge(const IrqEvent &ev)
{
    const size_t index = static_cast<size_t>(ev.id) - static_cast<size_t>(IrqId::Button0);
    if (index < buttons_.size()) {
        update(index, nowMs(), true, ev.level != 0);
    }
}

void ButtonManager::tick()
{
    const uint32_t now = nowMs();
    for (size_t i = 0; i < buttons_.size(); ++i) {
        if (use_irq_) {
            // The edge ISR owns raw sampling; only advance the debounce and
            // long-press timers here.
            update(i, now, false, false);
        } else {
            update(i, now, true, gpio_get_level(buttons_[i].pin) != 0);
        }
    }
}

void ButtonManager::update(size_t index, uint32_t now_ms, bool have_raw, bool raw)
{
    ButtonState &state = buttons_[index];
    if (state.pin == GPIO_NUM_NC) {
        return;
    }

    if (have_raw && raw != state.raw) {
        state.raw = raw;
        state.raw_change_ms = now_ms;
    }

    if (state.raw != state.stable && (now_ms - state.raw_change_ms) >= kButtonDebounceMs) {
        state.stable = state.raw;
        if (state.raw) {
            state.pressed_ms = now_ms;
            state.long_sent = false;
            emit(AppEventType::ButtonDown, index, now_ms);
        } else {
            emit(AppEventType::ButtonUp, index, now_ms);
        }
    }

    if (state.stable && !state.long_sent &&
        (now_ms - state.pressed_ms) >= kButtonLongPressMs) {
        state.long_sent = true;
        emit(AppEventType::ButtonLong, index, now_ms);
    }
}

void ButtonManager::emit(AppEventType type, size_t index, uint32_t now_ms)
{
    if (events_ == nullptr) {
        return;
    }
    AppEvent ev{type, static_cast<uint8_t>(index), now_ms};
    if (!events_->post(ev)) {
        ESP_LOGW(TAG, "app event queue full, dropped button %u type %u",
                 static_cast<unsigned>(index), static_cast<unsigned>(type));
    }
}

}  // namespace band
