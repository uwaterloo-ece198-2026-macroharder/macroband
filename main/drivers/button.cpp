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
    chord_mask_ = 0;
    chord_start_ms_ = 0;
    chord_armed_ = false;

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
    if (index >= buttons_.size()) {
        return;
    }
    PendingEvents pending{};
    const uint32_t now = nowMs();
    portENTER_CRITICAL(&mux_);
    update(index, now, true, ev.level != 0, pending);
    // A debounced transition can land exactly on an edge; run the chord and
    // long-press resolution here too so nothing waits for the next tick.
    updateChord(now, pending);
    portEXIT_CRITICAL(&mux_);
    flushEvents(pending);
}

void ButtonManager::tick()
{
    PendingEvents pending{};
    const uint32_t now = nowMs();
    bool levels[3]{};
    for (size_t i = 0; i < buttons_.size(); ++i) {
        if (buttons_[i].pin != GPIO_NUM_NC) {
            levels[i] = gpio_get_level(buttons_[i].pin) != 0;
        }
    }

    portENTER_CRITICAL(&mux_);
    for (size_t i = 0; i < buttons_.size(); ++i) {
        if (use_irq_) {
            // The edge ISR owns raw sampling; only advance the debounce and
            // long-press timers here.
            update(i, now, false, false, pending);
            // A suppressed hold that was released before the dispatcher ran
            // never produces a stable transition, so clear it from the pin.
            const uint8_t bit = static_cast<uint8_t>(1u << i);
            if ((suppress_mask_ & bit) != 0 && !buttons_[i].stable &&
                buttons_[i].pin != GPIO_NUM_NC && !levels[i]) {
                suppress_mask_ = static_cast<uint8_t>(suppress_mask_ & ~bit);
            }
        } else {
            update(i, now, true, levels[i], pending);
        }
    }
    updateChord(now, pending);
    portEXIT_CRITICAL(&mux_);
    flushEvents(pending);
}

void ButtonManager::suppressUntilRelease()
{
    uint8_t mask = 0;
    for (size_t i = 0; i < buttons_.size(); ++i) {
        if (buttons_[i].pin != GPIO_NUM_NC && gpio_get_level(buttons_[i].pin) != 0) {
            mask |= static_cast<uint8_t>(1u << i);
        }
    }
    portENTER_CRITICAL(&mux_);
    suppress_mask_ = mask;
    portEXIT_CRITICAL(&mux_);
    if (mask != 0) {
        ESP_LOGI(TAG, "boot hold consumed, swallowing mask 0x%02x until release",
                 static_cast<unsigned>(mask));
    }
}

uint16_t ButtonManager::holdPermille(size_t index) const
{
    if (index >= buttons_.size()) {
        return 0;
    }
    portENTER_CRITICAL(&mux_);
    const ButtonState state = buttons_[index];
    const uint8_t suppressed = suppress_mask_;
    portEXIT_CRITICAL(&mux_);

    if (state.pin == GPIO_NUM_NC || !state.stable ||
        (suppressed & static_cast<uint8_t>(1u << index)) != 0) {
        return 0;
    }
    const uint32_t now = nowMs();
    if (static_cast<int32_t>(now - state.pressed_ms) <= 0) {
        return 0;
    }
    const uint32_t held_ms = now - state.pressed_ms;
    if (held_ms >= kButtonLongPressMs) {
        return 1000;
    }
    return static_cast<uint16_t>(held_ms * 1000u / kButtonLongPressMs);
}

uint8_t ButtonManager::heldMask() const
{
    uint8_t mask = 0;
    for (size_t i = 0; i < buttons_.size(); ++i) {
        if (buttons_[i].stable) {
            mask |= static_cast<uint8_t>(1u << i);
        }
    }
    return mask;
}

void ButtonManager::update(size_t index, uint32_t now_ms, bool have_raw, bool raw,
                           PendingEvents &out)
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
        const uint8_t bit = static_cast<uint8_t>(1u << index);
        if (state.raw) {
            state.pressed_ms = now_ms;
            state.long_sent = false;
            state.stable = true;
            if ((suppress_mask_ & bit) != 0) {
                // Already handled before the app/IRQ tasks existed.
                state.long_sent = true;
                return;
            }
            onStableDown(index, now_ms);
            out.push(AppEventType::ButtonDown, static_cast<uint8_t>(index), now_ms);
        } else {
            state.stable = false;
            if ((suppress_mask_ & bit) != 0) {
                suppress_mask_ = static_cast<uint8_t>(suppress_mask_ & ~bit);
                return;
            }
            out.push(AppEventType::ButtonUp, static_cast<uint8_t>(index), now_ms);
        }
    }
}

// A press opens a chord candidate. A second button that arrives inside the
// chord window joins it; a later one starts a group of its own, so it stays an
// independent long press.
void ButtonManager::onStableDown(size_t index, uint32_t now_ms)
{
    const uint8_t bit = static_cast<uint8_t>(1u << index);

    if (chord_armed_ && (now_ms - chord_start_ms_) <= kButtonChordWindowMs) {
        // Keep only group members that are still held: a released button
        // cannot be part of a chord.
        const uint8_t held = static_cast<uint8_t>(heldMask() & chord_mask_);
        chord_mask_ = static_cast<uint8_t>(held | bit);
        if (chord_mask_ == bit) {
            // Everyone else from the old group let go; restart the threshold
            // from this press.
            chord_start_ms_ = now_ms;
        }
        return;
    }

    chord_mask_ = bit;
    chord_start_ms_ = now_ms;
    chord_armed_ = true;
}

void ButtonManager::updateChord(uint32_t now_ms, PendingEvents &out)
{
    if (chord_armed_) {
        if ((heldMask() & chord_mask_) == 0) {
            chord_armed_ = false;
        } else if ((now_ms - chord_start_ms_) >= kButtonLongPressMs) {
            const uint8_t mask = chord_mask_;
            chord_armed_ = false;
            const bool multiple = mask != 0 && (mask & static_cast<uint8_t>(mask - 1)) != 0;
            // Every member must still be down; a chord that lost a button
            // degrades to the surviving buttons' individual long presses.
            if (multiple && (heldMask() & mask) == mask) {
                for (size_t i = 0; i < buttons_.size(); ++i) {
                    if ((mask & (1u << i)) != 0) {
                        buttons_[i].long_sent = true;
                    }
                }
                out.push(AppEventType::Combo, mask, now_ms);
            }
        }
    }

    for (size_t i = 0; i < buttons_.size(); ++i) {
        ButtonState &state = buttons_[i];
        if (state.stable && !state.long_sent &&
            (now_ms - state.pressed_ms) >= kButtonLongPressMs) {
            state.long_sent = true;
            out.push(AppEventType::ButtonLong, static_cast<uint8_t>(i), now_ms);
        }
    }
}

void ButtonManager::flushEvents(const PendingEvents &out)
{
    if (events_ == nullptr) {
        return;
    }
    for (size_t i = 0; i < out.count; ++i) {
        if (!events_->post(out.items[i])) {
            ESP_LOGW(TAG, "app event queue full, dropped button type %u source 0x%02x",
                     static_cast<unsigned>(out.items[i].type),
                     static_cast<unsigned>(out.items[i].source));
        }
    }
}

}  // namespace band
