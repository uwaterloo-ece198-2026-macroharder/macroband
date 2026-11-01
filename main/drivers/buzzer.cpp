#include "drivers/buzzer.hpp"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"

namespace band {
namespace {

constexpr const char *TAG = "BUZZER";
constexpr ledc_mode_t kLedcMode = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t kLedcTimer = LEDC_TIMER_0;
constexpr ledc_channel_t kLedcChannel = LEDC_CHANNEL_0;
constexpr ledc_timer_bit_t kLedcResolution = LEDC_TIMER_10_BIT;
constexpr uint32_t kLedcDutyOn = 512;  // 50% of 10-bit

}  // namespace

esp_err_t Buzzer::init(gpio_num_t pin, bool passive, uint32_t freq_hz)
{
    pin_ = pin;
    passive_ = passive;
    freq_hz_ = freq_hz;

    if (!passive_) {
        gpio_config_t io{};
        io.pin_bit_mask = 1ULL << static_cast<uint32_t>(pin);
        io.mode = GPIO_MODE_OUTPUT;
        io.pull_up_en = GPIO_PULLUP_DISABLE;
        io.pull_down_en = GPIO_PULLDOWN_ENABLE;
        io.intr_type = GPIO_INTR_DISABLE;

        esp_err_t err = gpio_config(&io);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "gpio_config: %s", esp_err_to_name(err));
            return err;
        }
        gpio_set_level(pin_, 0);
        ESP_LOGI(TAG, "active buzzer on GPIO %d", static_cast<int>(pin_));
        return ESP_OK;
    }

    ledc_timer_config_t timer{};
    timer.speed_mode = kLedcMode;
    timer.duty_resolution = kLedcResolution;
    timer.timer_num = kLedcTimer;
    timer.freq_hz = freq_hz_;
    timer.clk_cfg = LEDC_AUTO_CLK;

    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_timer_config: %s", esp_err_to_name(err));
        return err;
    }

    ledc_channel_config_t channel{};
    channel.gpio_num = static_cast<int>(pin_);
    channel.speed_mode = kLedcMode;
    channel.channel = kLedcChannel;
    channel.timer_sel = kLedcTimer;
    channel.duty = 0;
    channel.hpoint = 0;
    channel.sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD;
    channel.flags.output_invert = 0;

    err = ledc_channel_config(&channel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_channel_config: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "passive buzzer on GPIO %d (%lu Hz)", static_cast<int>(pin_),
             static_cast<unsigned long>(freq_hz_));
    return ESP_OK;
}

void Buzzer::set(bool on)
{
    if (pin_ == GPIO_NUM_NC) {
        return;
    }

    if (!passive_) {
        gpio_set_level(pin_, on ? 1 : 0);
        return;
    }

    ledc_set_duty(kLedcMode, kLedcChannel, on ? kLedcDutyOn : 0);
    ledc_update_duty(kLedcMode, kLedcChannel);
}

}  // namespace band
