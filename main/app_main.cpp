#include "app/band_app.hpp"
#include "app/band_ui.hpp"
#include "app/ble_service.hpp"
#include "app/boot_logo.hpp"
#include "app/net_task.hpp"
#include "app/screen.hpp"
#include "app/sensor_hub.hpp"
#include "app/sensor_state.hpp"
#include "app/time_base.hpp"
#include "config/band_config.hpp"
#include "config/net_config.hpp"
#include "drivers/buzzer.hpp"
#include "drivers/cue.hpp"
#include "drivers/display_ui.hpp"
#include "drivers/i2c_bus.hpp"
#include "drivers/led.hpp"
#include "drivers/button.hpp"
#include "drivers/ssd1306.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "irq/app_event.hpp"
#include "irq/irq.hpp"

namespace {
constexpr const char *TAG = "MAIN";

// Wi-Fi is preferred. This task starts the BLE relay when the station has not
// associated within net_cfg::kBleFallbackAfterMs, and also after a long outage
// once the band is running. It never stops the relay again: the two radios are
// not meant to be active together during an enterprise handshake.
constexpr uint32_t kBleFallbackPollMs = 1000;

struct BleFallbackArgs {
    band::TimeBase *time = nullptr;
    band::SensorStore *sensors = nullptr;
    band::NetTask *net = nullptr;
};

void bleFallbackTask(void *arg)
{
    auto *ctx = static_cast<BleFallbackArgs *>(arg);
    uint32_t down_ms = 0;
    bool started = false;
    for (;;) {
        if (ctx->net->connected()) {
            down_ms = 0;
        } else if (!started) {
            down_ms += kBleFallbackPollMs;
            if (down_ms >= band::net_cfg::kBleFallbackAfterMs) {
                started = true;
                const esp_err_t err = band::bleStart(*ctx->time, *ctx->sensors);
                if (err == ESP_OK) {
                    ESP_LOGI(TAG, "Wi-Fi unavailable; BLE relay started");
                } else {
                    ESP_LOGW(TAG, "BLE relay failed to start: %s", esp_err_to_name(err));
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(kBleFallbackPollMs));
    }
}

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

// Holds the boot logo for at least kBootSplashMs, measured from `started_us`,
// so a fast sensor init cannot make the splash flash past.
void holdBootSplash(int64_t started_us)
{
    const int64_t elapsed_ms = (esp_timer_get_time() - started_us) / 1000;
    if (elapsed_ms < band::kBootSplashMs) {
        const auto remaining_ms = static_cast<uint32_t>(band::kBootSplashMs - elapsed_ms);
        vTaskDelay(pdMS_TO_TICKS(remaining_ms));
    }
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
    static band::TimeBase time;
    static band::StatusLeds leds;
    static band::Buzzer buzzer;
    static band::CueEngine cue;
    static band::ButtonManager buttons;
    static band::I2cBus bus;
    static band::BandUiState ui_state;
    static band::SensorStore sensors;
    static band::Ssd1306 display;
    static band::DisplayUi ui;
    static band::ScreenContext screen;
    static band::SensorHub hub;
    static band::BandApp app;
    static band::NetTask net;

    ESP_ERROR_CHECK(events.init());
    ESP_ERROR_CHECK(irq.init());
    // Clock and session identity come first: every later log line, TLS
    // connection, and frame timestamp depends on them.
    ESP_ERROR_CHECK(time.init());

    ESP_ERROR_CHECK(leds.init());
    ESP_ERROR_CHECK(buzzer.init(band::kPinBuzzer, band::kBuzzerPassive, band::kBuzzerFreqHz));
    ESP_ERROR_CHECK(cue.init(leds, buzzer));
    ESP_ERROR_CHECK(buttons.init(events, &irq));

    esp_err_t err = bus.init(band::kPinSda, band::kPinScl, band::kI2cFreqHz);
    if (err == ESP_OK) {
        // Display first so the boot screen appears even if a sensor is missing.
        // The splash is drawn straight into the panel and stays up while the
        // sensors initialise; LVGL only takes the panel over afterwards.
        const int64_t splash_start_us = esp_timer_get_time();
        bool display_ready = false;
        if (display.init(bus) != ESP_OK) {
            ESP_LOGW(TAG, "SSD1306 unavailable; continuing without display");
        } else {
            // Inverted splash: a white panel with the mark in black, so the
            // boot screen reads differently from the black UI that follows.
            esp_err_t splash_err = display.fill(true);
            if (splash_err == ESP_OK) {
                splash_err = display.drawBitmap(
                    (band::kDisplayWidth - band::boot_logo::kWidth) / 2,
                    (band::kDisplayHeight - band::boot_logo::kHeight) / 2,
                    band::boot_logo::kWidth, band::boot_logo::kHeight,
                    band::boot_logo::kBitmap, /*invert=*/true);
            }
            if (splash_err == ESP_OK) {
                splash_err = display.flush();
            }
            if (splash_err != ESP_OK) {
                ESP_LOGW(TAG, "boot logo failed: %s", esp_err_to_name(splash_err));
            }
            display_ready = true;
        }

        esp_err_t hub_err = hub.init(bus, sensors, /*enable_irq=*/true);
        if (hub_err != ESP_OK) {
            ESP_LOGW(TAG, "sensor hub initialized with warnings");
        }
        // App-level hook for BNO055 motion/no-motion/high-G events. Set before
        // start() so the first interrupt cannot be missed.
        hub.setImuIrqCallback(&onImuIrq, &events);
        // hub.start() creates sensor_task before enabling the sensor INT pins.
        ESP_ERROR_CHECK(hub.start(&irq));

        if (display_ready) {
            holdBootSplash(splash_start_us);
            if (ui.init(display) != ESP_OK) {
                ESP_LOGW(TAG, "LVGL UI unavailable; continuing without display");
            } else {
                // The LVGL task composes its own screens from the store; the
                // sensor task never formats text or touches LVGL.
                screen.store = &sensors;
                screen.ui = &ui_state;
                screen.time = &time;
                screen.imu_ready = hub.imuReady();
                screen.ppg_ready = hub.ppgReady();
                ui.setComposer(&band::composeScreen, &screen);
            }
        }
    } else {
        ESP_LOGE(TAG, "I2C bus init failed: %s", esp_err_to_name(err));
    }

    ESP_ERROR_CHECK(app.init(events, cue, hub.battery(), ui_state, leds, buttons, time));
    ESP_ERROR_CHECK(app.start(5, 4096));

    // Start the dispatcher last: both consumer tasks now exist, and any edges
    // captured during boot are already sitting in the IRQ queue.
    ESP_ERROR_CHECK(irq.startTask(band::kIrqTaskPriority, band::kIrqTaskStackBytes));

    // Transports last: both allocate and can take a moment, and everything above
    // must keep running without them. Wi-Fi is preferred; the BLE relay is the
    // fallback when the station has no credentials or cannot associate.
    bool wifi_started = false;
    if (band::net_cfg::kEnableWifi) {
        esp_err_t net_err = net.init(time);
        if (net_err != ESP_OK) {
            ESP_LOGW(TAG, "network init failed: %s", esp_err_to_name(net_err));
        } else if (net.start() != ESP_OK) {
            ESP_LOGW(TAG, "net task not started");
        } else {
            wifi_started = true;
        }
    }

    if (band::net_cfg::kEnableBleRelay) {
        if (!wifi_started || !net.enabled()) {
            // No Wi-Fi path at all: the relay is the only uplink.
            esp_err_t ble_err = band::bleStart(time, sensors);
            if (ble_err != ESP_OK) {
                ESP_LOGW(TAG, "BLE relay failed to start: %s", esp_err_to_name(ble_err));
            }
        } else {
            static BleFallbackArgs fallback{&time, &sensors, &net};
            if (xTaskCreate(bleFallbackTask, "ble_fallback", 4096, &fallback, 3, nullptr) !=
                pdPASS) {
                ESP_LOGW(TAG, "BLE fallback task not started");
            }
        }
    }

    ESP_LOGI(TAG, "MacroBand ready");
}
