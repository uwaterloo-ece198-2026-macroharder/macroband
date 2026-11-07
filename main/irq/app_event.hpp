#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

namespace band {

enum class AppEventType : uint8_t {
    ButtonDown = 0,
    ButtonUp,
    ButtonLong,
    SensorIrq,  // source carries the sensor-specific source id (e.g. BnoIrqSource)
    // Two or more buttons held past the long-press threshold. `source` is a
    // bitmask of ButtonManager indices (bit0 = V, bit1 = <, bit2 = O).
    Combo,
    // BLE protocol notice. `source` is a ProtocolNotice value.
    Protocol,
};

struct AppEvent {
    AppEventType type;
    // Button index for Down/Up/Long, button bitmask for Combo, sensor source
    // id for SensorIrq, ProtocolNotice for Protocol.
    uint8_t source;
    uint32_t timestamp_ms;
};

class AppEventBus {
public:
    esp_err_t init(size_t depth = 16);
    bool post(const AppEvent &ev);
    bool receive(AppEvent &ev, TickType_t timeout);

private:
    QueueHandle_t queue_ = nullptr;
};

}  // namespace band
