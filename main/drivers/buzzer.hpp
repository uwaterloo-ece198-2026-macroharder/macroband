#pragma once

#include <cstdint>

#include "config/band_config.hpp"
#include "esp_err.h"

namespace band {

class Buzzer {
public:
    esp_err_t init(gpio_num_t pin, bool passive, uint32_t freq_hz = 2700);
    void set(bool on);

private:
    gpio_num_t pin_ = GPIO_NUM_NC;
    bool passive_ = false;
    uint32_t freq_hz_ = 2700;
};

}  // namespace band
