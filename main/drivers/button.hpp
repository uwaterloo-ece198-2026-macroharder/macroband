#pragma once

#include <array>
#include <cstdint>

#include "config/band_config.hpp"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "irq/app_event.hpp"
#include "irq/irq.hpp"

namespace band {

class ButtonManager {
public:
    // irq == nullptr keeps the legacy polling behaviour. With an IrqBus the
    // GPIOs are edge-triggered and tick() only advances debounce/long-press.
    esp_err_t init(AppEventBus &events, IrqBus *irq = nullptr);

    // Called from the IRQ dispatcher when a button edge arrives.
    void onEdge(const IrqEvent &ev);

    // Called periodically for debounce, long-press and chord timing.
    void tick();

    // Consume a hold that was already handled before the IRQ dispatcher started
    // (the boot splash Wi-Fi chord). Buttons that are down now stay out of the
    // app event stream until they are released.
    void suppressUntilRelease();

    // 0..1000 progress of a held button towards the long-press threshold, 0
    // when it is not pressed. The composer draws this without owning a timer.
    uint16_t holdPermille(size_t index) const;

private:
    struct ButtonState {
        gpio_num_t pin = GPIO_NUM_NC;
        bool raw = false;
        bool stable = false;
        uint32_t raw_change_ms = 0;
        uint32_t pressed_ms = 0;
        bool long_sent = false;
    };

    struct PendingEvents {
        std::array<AppEvent, 8> items{};
        size_t count = 0;
        void push(AppEventType type, uint8_t source, uint32_t now_ms)
        {
            if (count < items.size()) {
                items[count++] = AppEvent{type, source, now_ms};
            }
        }
    };

    static IrqResult irqHandler(void *ctx, const IrqEvent &ev);
    esp_err_t registerIrq(IrqBus &irq);
    void update(size_t index, uint32_t now_ms, bool have_raw, bool raw, PendingEvents &out);
    void onStableDown(size_t index, uint32_t now_ms);
    void updateChord(uint32_t now_ms, PendingEvents &out);
    void flushEvents(const PendingEvents &out);
    uint8_t heldMask() const;

    mutable portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
    std::array<ButtonState, 3> buttons_{};
    AppEventBus *events_ = nullptr;
    bool use_irq_ = false;

    // Chord candidate. `chord_mask_` is a bitmask of ButtonManager indices;
    // the threshold is measured from the first button of the group.
    uint8_t chord_mask_ = 0;
    uint32_t chord_start_ms_ = 0;
    bool chord_armed_ = false;
    // Buttons whose current press was consumed before the dispatcher ran.
    uint8_t suppress_mask_ = 0;
};

}  // namespace band
