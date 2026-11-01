#pragma once

#include <cstdint>

#include "app/band_ui.hpp"
#include "drivers/battery.hpp"
#include "drivers/bno055.hpp"
#include "drivers/display_ui.hpp"
#include "drivers/heart_rate.hpp"
#include "drivers/i2c_bus.hpp"
#include "drivers/max30102.hpp"
#include "drivers/ssd1306.hpp"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "irq/irq.hpp"

namespace band {

class SensorHub {
public:
    // enable_irq programs the sensor interrupt registers; start() then
    // registers the INT pins once the sensor task handle exists.
    esp_err_t init(I2cBus &bus, BandUiState &ui_state, bool enable_irq);
    esp_err_t start(IrqBus *irq = nullptr);

    Battery &battery() { return battery_; }
    bool imuReady() const { return imu_ready_; }
    bool ppgReady() const { return ppg_ready_; }

    void setImuIrqCallback(Bno055::IrqCallback cb, void *ctx)
    {
        imu_.setIrqCallback(cb, ctx);
    }

    const ImuSample &lastImu() const { return last_imu_; }
    uint32_t lastRed() const { return last_red_; }
    uint32_t lastIr() const { return last_ir_; }
    int bpm() const { return hr_.bpm(); }

private:
    static void taskEntry(void *arg);
    void run();
    void readImu(uint32_t now);
    void readPpg(uint32_t now);
    void updateDisplay();

    Bno055 imu_;
    Max30102 ppg_;
    Ssd1306 display_;
    DisplayUi ui_;
    HeartRate hr_;
    UnknownBattery battery_;
    BandUiState *ui_state_ = nullptr;
    IrqBus *irq_ = nullptr;

    static constexpr uint32_t kImuIrqBit = 1u << 0;
    static constexpr uint32_t kHrIrqBit = 1u << 1;

    TaskHandle_t task_ = nullptr;
    volatile uint32_t irq_pending_ = 0;
    portMUX_TYPE irq_mux_ = portMUX_INITIALIZER_UNLOCKED;
    ImuSample last_imu_{};
    uint32_t last_red_ = 0;
    uint32_t last_ir_ = 0;
    uint32_t last_log_ms_ = 0;
    uint32_t last_display_ms_ = 0;
    uint32_t last_hr_process_ms_ = 0;
    uint32_t last_imu_read_ms_ = 0;
    uint32_t last_ppg_read_ms_ = 0;
    uint32_t last_imu_error_log_ms_ = 0;
    bool imu_ready_ = false;
    bool ppg_ready_ = false;
    bool use_irq_ = false;
};

}  // namespace band
