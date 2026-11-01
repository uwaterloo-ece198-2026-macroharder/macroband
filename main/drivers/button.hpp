#pragma once

#include <array>
#include <cstdint>

#include "config/band_config.hpp"
#include "esp_err.h"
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

    // Called periodically for debounce and long-press timing.
    void tick();

private:
    struct ButtonState {
        gpio_num_t pin = GPIO_NUM_NC;
        bool raw = false;
        bool stable = false;
        uint32_t raw_change_ms = 0;
        uint32_t pressed_ms = 0;
        bool long_sent = false;
    };

    static IrqResult irqHandler(void *ctx, const IrqEvent &ev);
    esp_err_t registerIrq(IrqBus &irq);
    void update(size_t index, uint32_t now_ms, bool have_raw, bool raw);
    void emit(AppEventType type, size_t index, uint32_t now_ms);

    std::array<ButtonState, 3> buttons_{};
    AppEventBus *events_ = nullptr;
    bool use_irq_ = false;
};

}  // namespace band
