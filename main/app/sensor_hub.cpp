#include "app/sensor_hub.hpp"

#include <cstdio>

#include "config/band_config.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"

namespace band {
namespace {

constexpr const char *TAG = "SENSOR_HUB";

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

}  // namespace

esp_err_t SensorHub::init(I2cBus &bus, BandUiState &ui_state, bool enable_irq)
{
    esp_err_t result = ESP_OK;
    ui_state_ = &ui_state;

    if (display_.init(bus) != ESP_OK) {
        ESP_LOGW(TAG, "SSD1306 unavailable; continuing without display");
        result = ESP_FAIL;
    } else if (ui_.init(display_) != ESP_OK) {
        ESP_LOGW(TAG, "LVGL UI unavailable; continuing without display");
        result = ESP_FAIL;
    }

    if (imu_.init(bus, &task_, enable_irq) == ESP_OK) {
        imu_ready_ = true;
    } else {
        ESP_LOGW(TAG, "BNO055 unavailable");
        result = ESP_FAIL;
    }

    if (ppg_.init(bus, &task_, enable_irq) == ESP_OK) {
        ppg_ready_ = true;
    } else {
        ESP_LOGW(TAG, "MAX30102 unavailable");
        result = ESP_FAIL;
    }

    // The IRQ handlers run in irq_task and publish which sensor fired. The
    // sensor task clears the mask, reads only that sensor, then rearms.
    imu_.setIrqSink(&irq_pending_, kImuIrqBit);
    ppg_.setIrqSink(&irq_pending_, kHrIrqBit);

    if (hr_.init(kPpgSampleRateHz) != ESP_OK) {
        ESP_LOGW(TAG, "HR algorithm unavailable");
        result = ESP_FAIL;
    }

    return result;
}

esp_err_t SensorHub::start(IrqBus *irq)
{
    BaseType_t ok = xTaskCreate(taskEntry, "sensor_task", 8192, this, 6, &task_);
    if (ok != pdPASS) {
        task_ = nullptr;
        return ESP_ERR_NO_MEM;
    }

    // Register only after the task handle exists: the IRQ handlers notify
    // task_ and must not run against a null handle.
    if (irq != nullptr) {
        bool registered = true;
        if (imu_ready_ && imu_.irqEnabled()) {
            esp_err_t err = imu_.registerIrq(*irq);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "BNO055 IRQ registration failed: %s", esp_err_to_name(err));
                registered = false;
            }
        }
        if (ppg_ready_ && ppg_.irqEnabled()) {
            esp_err_t err = ppg_.registerIrq(*irq);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "MAX30102 IRQ registration failed: %s", esp_err_to_name(err));
                registered = false;
            }
        }
        if (registered) {
            irq_ = irq;
            use_irq_ = true;
        }
    }

    ESP_LOGI(TAG, "sensor task started (%s)", use_irq_ ? "irq" : "polled");
    return ESP_OK;
}

void SensorHub::taskEntry(void *arg)
{
    static_cast<SensorHub *>(arg)->run();
}

void SensorHub::readImu(uint32_t now)
{
    ImuSample sample;
    esp_err_t err = imu_.read(sample);
    if (err == ESP_OK) {
        last_imu_ = sample;
    } else if (now - last_imu_error_log_ms_ >= 1000) {
        last_imu_error_log_ms_ = now;
        ESP_LOGW(TAG, "BNO055 read: %s", esp_err_to_name(err));
    }
    imu_.clearInterrupt();
    last_imu_read_ms_ = now;
}

void SensorHub::readPpg(uint32_t now)
{
    uint32_t red[32]{};
    uint32_t ir[32]{};
    size_t got = 0;
    esp_err_t err = ppg_.readFifo(red, ir, 32, &got);
    if (err == ESP_OK && got > 0) {
        bool finger_present = false;
        for (size_t i = 0; i < got; ++i) {
            last_red_ = red[i];
            last_ir_ = ir[i];
            if (ir[i] > kPpgFingerThreshold) {
                hr_.addSample(red[i]);
                finger_present = true;
            }
        }
        if (!finger_present) {
            hr_.reset();
        }
    } else if (err == ESP_ERR_INVALID_STATE) {
        // FIFO overflow: the stream has a discontinuity.
        hr_.reset();
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "MAX30102 read: %s", esp_err_to_name(err));
    }
    ppg_.clearInterrupt();
    last_ppg_read_ms_ = now;
}

void SensorHub::run()
{
    for (;;) {
        uint32_t pending = 0;
        if (use_irq_) {
            // Sensor ISR handlers give this task a notification. The timeout
            // keeps display/HR housekeeping running even when no INT arrives.
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kSensorLoopTickMs));
            portENTER_CRITICAL(&irq_mux_);
            pending = irq_pending_;
            irq_pending_ = 0;
            portEXIT_CRITICAL(&irq_mux_);
        }

        uint32_t now = nowMs();
        const bool imu_fallback = use_irq_ && imu_ready_ &&
                                  (now - last_imu_read_ms_ >= kSensorIrqFallbackMs);
        const bool ppg_fallback = use_irq_ && ppg_ready_ &&
                                  (now - last_ppg_read_ms_ >= kSensorIrqFallbackMs);

        const bool read_imu = !use_irq_ || imu_fallback || ((pending & kImuIrqBit) != 0);
        const bool read_ppg = !use_irq_ || ppg_fallback || ((pending & kHrIrqBit) != 0);

        if (read_imu && imu_ready_) {
            readImu(now);
        }
        if (read_ppg && ppg_ready_) {
            readPpg(now);
        }

        if (use_irq_) {
            // Deferred sources are re-armed by the worker after the read.
            if (read_imu && imu_ready_) {
                irq_->rearm(IrqId::Imu);
            }
            if (read_ppg && ppg_ready_) {
                irq_->rearm(IrqId::Hr);
            }
        }

        now = nowMs();

        if (now - last_hr_process_ms_ >= 1000) {
            last_hr_process_ms_ = now;
            hr_.process();
        }

        if (now - last_display_ms_ >= 200) {
            last_display_ms_ = now;
            updateDisplay();
        }

        if (now - last_log_ms_ >= 1000 && ui_state_ != nullptr) {
            last_log_ms_ = now;
            if (ui_state_->mode == BandMode::Oximeter) {
                ESP_LOGI("OXIMETER", "RAW_IR:%6lu RAW_RED:%6lu BPM:%3d FINGER:%s",
                         static_cast<unsigned long>(last_ir_),
                         static_cast<unsigned long>(last_red_),
                         hr_.bpm(),
                         (last_ir_ > kPpgFingerThreshold) ? "YES" : "NO");
            } else if (ui_state_->mode == BandMode::Imu) {
                ESP_LOGI("BNO055", "H:%5.1f R:%5.1f P:%5.1f Acc:%4.1f/%4.1f/%4.1f Cal[S%u G%u A%u M%u] T:%dC",
                         last_imu_.yaw, last_imu_.roll, last_imu_.pitch,
                         last_imu_.accel_x, last_imu_.accel_y, last_imu_.accel_z,
                         last_imu_.calib_sys, last_imu_.calib_gyro,
                         last_imu_.calib_accel, last_imu_.calib_mag,
                         static_cast<int>(last_imu_.temperature));
            } else {
                ESP_LOGI("LEDS", "Pattern:%u", static_cast<unsigned>(ui_state_->led_pattern));
            }
        }

        if (!use_irq_) {
            vTaskDelay(pdMS_TO_TICKS(kSensorLoopTickMs));
        }
    }
}

void SensorHub::updateDisplay()
{
    if (!ui_.ready() || ui_state_ == nullptr) {
        return;
    }

    const bool finger = last_ir_ > kPpgFingerThreshold;
    char buffer[256]{};

    switch (ui_state_->mode) {
        case BandMode::Oximeter:
            std::snprintf(buffer, sizeof(buffer),
                          "OXIMETER\nBPM: %d\nIR: %lu\n%s",
                          hr_.bpm(),
                          static_cast<unsigned long>(last_ir_),
                          finger ? "FINGER: YES" : "FINGER: NO");
            break;

        case BandMode::Imu:
            if (last_imu_.valid) {
                std::snprintf(buffer, sizeof(buffer),
                              "BNO055\nH:%4.0f R:%4.0f\nP:%4.0f T:%dC\nCal S%u G%u A%u",
                              last_imu_.yaw, last_imu_.roll, last_imu_.pitch,
                              static_cast<int>(last_imu_.temperature),
                              last_imu_.calib_sys, last_imu_.calib_gyro,
                              last_imu_.calib_accel);
            } else {
                std::snprintf(buffer, sizeof(buffer), "BNO055\nOFFLINE");
            }
            break;

        case BandMode::LedTest: {
            static constexpr const char *kPatterns[] = {
                "Alt", "Strobe", "Solid", "Off",
            };
            const uint8_t pattern = ui_state_->led_pattern & 0x03;
            std::snprintf(buffer, sizeof(buffer),
                          "LED TEST\nPattern: %s\nLED1: %s\nTap SW3",
                          kPatterns[pattern], (pattern == 2) ? "ON" : "OFF");
            break;
        }
    }

    ui_.setText(buffer);
}

}  // namespace band
