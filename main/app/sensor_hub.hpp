#pragma once

#include <cstdint>

#include "app/sensor_state.hpp"
#include "core/ppg_signal.hpp"
#include "drivers/battery.hpp"
#include "drivers/bno055.hpp"
#include "drivers/heart_rate.hpp"
#include "drivers/i2c_bus.hpp"
#include "drivers/max30102.hpp"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "irq/irq.hpp"

namespace band {

// Owns the I2C sensors and the sensor task. It publishes into SensorStore and
// nothing else: no display, no text formatting, no network. Consumers read the
// store; they never call into this class for data.
class SensorHub {
public:
    // enable_irq programs the sensor interrupt registers; start() then
    // registers the INT pins once the sensor task handle exists.
    esp_err_t init(I2cBus &bus, SensorStore &store, bool enable_irq);
    esp_err_t start(IrqBus *irq = nullptr);

    Battery &battery() { return battery_; }
    bool imuReady() const { return imu_ready_; }
    bool ppgReady() const { return ppg_ready_; }
    bool irqActive() const { return use_irq_; }

    void setImuIrqCallback(Bno055::IrqCallback cb, void *ctx)
    {
        imu_.setIrqCallback(cb, ctx);
    }

private:
    static void taskEntry(void *arg);
    void run();
    void readImu(uint32_t now);
    void readPpg(uint32_t now);
    void logTelemetry(uint32_t now);

    Bno055 imu_;
    Max30102 ppg_;
    HeartRate hr_;
    PpgSignal ppg_signal_;
    HrTracker hr_tracker_;
    PulseTrace pulse_trace_;
    UnknownBattery battery_;
    SensorStore *store_ = nullptr;
    IrqBus *irq_ = nullptr;

    static constexpr uint32_t kImuIrqBit = 1u << 0;
    static constexpr uint32_t kHrIrqBit = 1u << 1;

    TaskHandle_t task_ = nullptr;
    volatile uint32_t irq_pending_ = 0;
    portMUX_TYPE irq_mux_ = portMUX_INITIALIZER_UNLOCKED;
    ContactState last_contact_ = ContactState::None;
    ImuSample last_imu_sample_{};
    uint32_t last_imu_sample_ms_ = 0;
    uint32_t last_log_ms_ = 0;
    uint32_t last_hr_process_ms_ = 0;
    uint32_t last_imu_read_ms_ = 0;
    uint32_t last_ppg_read_ms_ = 0;
    // Measured PPG rate for the telemetry SPS field and spectral HR scaling.
    uint32_t ppg_first_sample_ms_ = 0;
    uint32_t ppg_sample_total_ = 0;  // samples after the first batch
    uint32_t ppg_sec_samples_ = 0;
    bool ppg_sec_gap_ = false;
    float measured_sps_ = static_cast<float>(kPpgSampleRateHz);
    uint8_t contact_lost_samples_ = 0;
    uint32_t last_imu_error_log_ms_ = 0;
    bool imu_ready_ = false;
    bool ppg_ready_ = false;
    bool use_irq_ = false;
};

}  // namespace band
