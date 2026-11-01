#include "irq/app_event.hpp"

namespace band {

esp_err_t AppEventBus::init(size_t depth)
{
    if (queue_ != nullptr) {
        return ESP_OK;
    }
    queue_ = xQueueCreate(depth, sizeof(AppEvent));
    return queue_ != nullptr ? ESP_OK : ESP_ERR_NO_MEM;
}

bool AppEventBus::post(const AppEvent &ev)
{
    if (queue_ == nullptr) {
        return false;
    }
    return xQueueSend(queue_, &ev, 0) == pdTRUE;
}

bool AppEventBus::receive(AppEvent &ev, TickType_t timeout)
{
    if (queue_ == nullptr) {
        return false;
    }
    return xQueueReceive(queue_, &ev, timeout) == pdTRUE;
}

}  // namespace band
