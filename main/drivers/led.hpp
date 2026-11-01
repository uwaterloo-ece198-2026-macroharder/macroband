#pragma once

#include <cstdint>

#include "config/band_config.hpp"
#include "esp_err.h"

namespace band {

class StatusLeds {
public:
    esp_err_t init();
    void setMask(uint8_t mask);
    void off();

private:
    static constexpr uint8_t kLed1Bit = 0x01;
    static constexpr uint8_t kLed2Bit = 0x02;
};

}  // namespace band
