#include "app/band_app.hpp"
#include "app/band_protocol.hpp"
#include "app/band_ui.hpp"
#include "app/ble_service.hpp"
#include "app/boot_logo.hpp"
#include "app/net_task.hpp"
#include "app/screen.hpp"
#include "app/sensor_hub.hpp"
#include "app/sensor_state.hpp"
#include "app/time_base.hpp"
#include "app/ui_status.hpp"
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
#include "nvs_flash.h"

namespace {
constexpr const char *TAG = "MAIN";

// NVS backs the Settings and the activity baselines, so it has to be up before
// the app restores them, with or without Wi-Fi. NetTask calls nvs_flash_init()
// again later; on an initialised partition that returns ESP_OK.
void initNvs()
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs a format: %s", esp_err_to_name(err));
        if (nvs_flash_erase() == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS unavailable (%s); settings will not persist", esp_err_to_name(err));
    }
}

// Wi-Fi is preferred. This task starts the BLE relay once the station's boot
// outcome is settled: connected, or failed after net_cfg::kWifiMaxConnectAttempts.
// A path with no Wi-Fi at all (disabled, splash chord, init failure) starts the
// relay after kBleStartDelayMs. NetTask owns the 5-minute retry cadence and
// pauses advertising around each attempt, so this task exits after the start.
constexpr uint32_t kBlePollMs = 1000;

struct BleStartArgs {
    band::TimeBase *time = nullptr;
    band::SensorStore *sensors = nullptr;
    band::NetTask *net = nullptr;
    // False when there is no Wi-Fi path at all (disabled, no credentials, init
    // failure). Such a build still waits kBleStartDelayMs before BLE so the
    // Wi-Fi setup transient has settled on the rail.
    bool wifi_usable = false;
};

void bleStartTask(void *arg)
{
    auto *ctx = static_cast<BleStartArgs *>(arg);

    if (!ctx->wifi_usable) {
        ESP_LOGI(TAG, "no Wi-Fi path; starting BLE after %lu ms",
                 static_cast<unsigned long>(band::net_cfg::kBleStartDelayMs));
    } else {
        uint32_t waited_ms = 0;
        while (!ctx->net->connected() && !ctx->net->failed() &&
               waited_ms < band::net_cfg::kBleStartMaxWaitMs) {
            vTaskDelay(pdMS_TO_TICKS(kBlePollMs));
            waited_ms += kBlePollMs;
        }
        if (ctx->net->connected()) {
            ESP_LOGI(TAG, "Wi-Fi connected; starting BLE relay");
        } else if (ctx->net->failed()) {
            ESP_LOGI(TAG, "Wi-Fi failed %u attempts; starting BLE relay",
                     static_cast<unsigned>(band::net_cfg::kWifiMaxConnectAttempts));
        } else {
            ESP_LOGW(TAG, "Wi-Fi unresolved after %lu ms; starting BLE relay anyway",
                     static_cast<unsigned long>(waited_ms));
        }
    }

    // Let the Wi-Fi radio finish its post-association burst before the BLE
    // controller powers up on the shared Super Mini rail.
    vTaskDelay(pdMS_TO_TICKS(band::net_cfg::kBleStartDelayMs));

    const esp_err_t err = band::bleStart(*ctx->time, *ctx->sensors);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BLE relay failed to start: %s", esp_err_to_name(err));
    }
    vTaskDelete(nullptr);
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
// so a fast sensor init cannot make the splash flash past. While it waits it
// samples SW1+SW2 directly: the IRQ dispatcher has not started yet, so the
// ButtonManager cannot see edges. Holding both switches for kSplashChordMs
// disables Wi-Fi for this boot (runtime only, nothing is persisted).
enum class SplashResult : uint8_t { Normal, WifiDisabled };

SplashResult runBootSplash(int64_t started_us, band::Ssd1306 &display,
                           band::ButtonManager &buttons)
{
    constexpr uint32_t kPollMs = 20;
    constexpr uint32_t kSplashChordMs = 800;
    // If the chord starts late, give it this much time past the minimum splash.
    constexpr uint32_t kSplashChordGraceMs = 2000;

    int64_t last_us = esp_timer_get_time();
    uint32_t held_ms = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(kPollMs));
        const int64_t now_us = esp_timer_get_time();
        const uint32_t elapsed_ms = static_cast<uint32_t>((now_us - started_us) / 1000);
        const bool both = gpio_get_level(band::kPinButton0) != 0 &&
                          gpio_get_level(band::kPinButton1) != 0;
        if (both) {
            held_ms += static_cast<uint32_t>((now_us - last_us) / 1000);
        } else {
            held_ms = 0;
        }
        last_us = now_us;

        if (held_ms >= kSplashChordMs) {
            // Swallow the queued press edges so the hold does not page the UI
            // when the IRQ dispatcher starts.
            buttons.suppressUntilRelease();
            display.fill(false);
            display.drawText((band::kDisplayWidth - 9 * 8) / 2,
                             (band::kDisplayHeight - 8) / 2, "WI-FI OFF");
            display.flush();
            vTaskDelay(pdMS_TO_TICKS(600));
            return SplashResult::WifiDisabled;
        }

        if (elapsed_ms >= band::kBootSplashMs &&
            (held_ms == 0 || elapsed_ms >= band::kBootSplashMs + kSplashChordGraceMs)) {
            break;
        }
    }
    return SplashResult::Normal;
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
    initNvs();
    // Commands, acks and frame assembly share the event bus, clock and sensor
    // store. The pointers are captured here; BLE starts later.
    band::protocolInit(events, time, sensors);

    ESP_ERROR_CHECK(leds.init());
    ESP_ERROR_CHECK(buzzer.init(band::kPinBuzzer, band::kBuzzerPassive, band::kBuzzerFreqHz));
    ESP_ERROR_CHECK(cue.init(leds, buzzer));
    ESP_ERROR_CHECK(buttons.init(events, &irq));

    esp_err_t err = bus.init(band::kPinSda, band::kPinScl, band::kI2cFreqHz);
    // Runtime-only Wi-Fi escape hatch, decided by the splash chord below.
    bool wifi_disabled = false;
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
            if (runBootSplash(splash_start_us, display, buttons) == SplashResult::WifiDisabled) {
                wifi_disabled = true;
                ESP_LOGW(TAG, "Wi-Fi disabled for this boot (SW1+SW2 splash chord)");
            }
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

    ESP_ERROR_CHECK(app.init(events, cue, hub.battery(), ui_state, leds, buttons, time, sensors));
    ESP_ERROR_CHECK(app.start(5, 4096));

    // Start the dispatcher last: both consumer tasks now exist, and any edges
    // captured during boot are already sitting in the IRQ queue.
    ESP_ERROR_CHECK(irq.startTask(band::kIrqTaskPriority, band::kIrqTaskStackBytes));

    // Transports last: both allocate and can take a moment, and everything above
    // must keep running without them. Wi-Fi gets the first attempts; the BLE
    // relay starts once that outcome is settled (see bleStartTask).
    bool wifi_started = false;
    if (band::net_cfg::kEnableWifi && !wifi_disabled) {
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
        static BleStartArgs starter{&time, &sensors, &net, wifi_started && net.enabled()};
        if (xTaskCreate(bleStartTask, "ble_start", 4096, &starter, 3, nullptr) != pdPASS) {
            ESP_LOGW(TAG, "BLE starter task not started");
        }
    } else {
        // No BLE path this boot: the badge reads as struck through.
        band::uiStatusSetBt(band::LinkState::Disabled);
    }
    if (!wifi_started || !net.enabled()) {
        // No Wi-Fi path this boot (disabled, splash chord, or init failure):
        // the badge reads as struck through instead of blinking forever.
        band::uiStatusSetWifi(band::LinkState::Disabled);
    }

    ESP_LOGI(TAG, "MacroBand ready");
}
