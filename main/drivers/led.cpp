#include "drivers/led.hpp"

#include "driver/gpio.h"
#include "esp_log.h"

namespace band {
namespace {
constexpr const char *TAG = "LED";
}

esp_err_t StatusLeds::init()
{
    gpio_config_t io{};
    io.pin_bit_mask = (1ULL << static_cast<uint32_t>(kPinLed1)) |
                      (1ULL << static_cast<uint32_t>(kPinLed2));
    io.mode = GPIO_MODE_OUTPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;

    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config: %s", esp_err_to_name(err));
        return err;
    }

    // Matches the working hardware: LED anode to GPIO, cathode via resistor
    // to GND. High = on.
    gpio_set_level(kPinLed1, 0);
    gpio_set_level(kPinLed2, 0);
    ESP_LOGI(TAG, "LEDs on GPIO %d/%d (active-high)",
             static_cast<int>(kPinLed1), static_cast<int>(kPinLed2));
    return ESP_OK;
}

void StatusLeds::setMask(uint8_t mask)
{
    gpio_set_level(kPinLed1, (mask & kLed1Bit) != 0 ? 1 : 0);
    gpio_set_level(kPinLed2, (mask & kLed2Bit) != 0 ? 1 : 0);
}

void StatusLeds::off()
{
    setMask(0);
}

}  // namespace band
