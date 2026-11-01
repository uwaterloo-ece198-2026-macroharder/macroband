#include "app/band_app.hpp"
#include "app/band_ui.hpp"
#include "app/sensor_hub.hpp"
#include "config/band_config.hpp"
#include "drivers/buzzer.hpp"
#include "drivers/cue.hpp"
#include "drivers/i2c_bus.hpp"
#include "drivers/led.hpp"
#include "drivers/button.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "irq/app_event.hpp"
#include "irq/irq.hpp"

namespace {
constexpr const char *TAG = "MAIN";

// BNO055 interrupt hook. Runs in irq_task, so it only posts an app event.
// Data-ready is per-sample; keep it off the app queue and let the sensor task
// consume it. Any-motion / no-motion / high-G are low-rate and app-visible.
void onImuIrq(void *ctx, band::BnoIrqSource source)
{
    if (source == band::BnoIrqSource::DataReady) {
        return;
    }
    auto *events = static_cast<band::AppEventBus *>(ctx);
    if (events == nullptr) {
        return;
    }
    const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    band::AppEvent ev{band::AppEventType::SensorIrq,
                      static_cast<uint8_t>(source), now};
    events->post(ev);
}
}  // namespace

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "MacroBand boot");

    esp_log_level_set("BNO055", ESP_LOG_WARN);
    esp_log_level_set("BNO055_WRAP", ESP_LOG_INFO);
    esp_log_level_set("I2C", ESP_LOG_WARN);
    esp_log_level_set("MAX30102", ESP_LOG_INFO);
    esp_log_level_set("HR", ESP_LOG_INFO);
    esp_log_level_set("SENSOR_HUB", ESP_LOG_INFO);
    esp_log_level_set("IRQ", ESP_LOG_INFO);

    static band::AppEventBus events;
    band::IrqBus &irq = band::IrqBus::instance();
    static band::StatusLeds leds;
    static band::Buzzer buzzer;
    static band::CueEngine cue;
    static band::ButtonManager buttons;
    static band::I2cBus bus;
    static band::BandUiState ui_state;
    static band::SensorHub hub;
    static band::BandApp app;

    ESP_ERROR_CHECK(events.init());
    ESP_ERROR_CHECK(irq.init());

    ESP_ERROR_CHECK(leds.init());
    ESP_ERROR_CHECK(buzzer.init(band::kPinBuzzer, band::kBuzzerPassive, band::kBuzzerFreqHz));
    ESP_ERROR_CHECK(cue.init(leds, buzzer));
    ESP_ERROR_CHECK(buttons.init(events, &irq));

    esp_err_t err = bus.init(band::kPinSda, band::kPinScl, band::kI2cFreqHz);
    if (err == ESP_OK) {
        esp_err_t hub_err = hub.init(bus, ui_state, /*enable_irq=*/true);
        if (hub_err != ESP_OK) {
            ESP_LOGW(TAG, "sensor hub initialized with warnings");
        }
        // App-level hook for BNO055 motion/no-motion/high-G events. Set before
        // start() so the first interrupt cannot be missed.
        hub.setImuIrqCallback(&onImuIrq, &events);
        // hub.start() creates sensor_task before enabling the sensor INT pins.
        ESP_ERROR_CHECK(hub.start(&irq));
    } else {
        ESP_LOGE(TAG, "I2C bus init failed: %s", esp_err_to_name(err));
    }

    ESP_ERROR_CHECK(app.init(events, cue, hub.battery(), ui_state, leds, buttons));
    ESP_ERROR_CHECK(app.start(5, 4096));

    // Start the dispatcher last: both consumer tasks now exist, and any edges
    // captured during boot are already sitting in the IRQ queue.
    ESP_ERROR_CHECK(irq.startTask(band::kIrqTaskPriority, band::kIrqTaskStackBytes));

    ESP_LOGI(TAG, "MacroBand ready");
}
