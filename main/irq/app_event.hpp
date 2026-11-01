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
};

struct AppEvent {
    AppEventType type;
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
