#pragma once

#include <cstdint>

#include "bno055.h"
#include "config/band_config.hpp"
#include "drivers/i2c_bus.hpp"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "irq/irq.hpp"

namespace band {

struct ImuSample {
    float yaw = 0;
    float roll = 0;
    float pitch = 0;
    float accel_x = 0;
    float accel_y = 0;
    float accel_z = 0;
    float gyro_x = 0;
    float gyro_y = 0;
    float gyro_z = 0;
    float temperature = 0;
    uint8_t calib_sys = 0;
    uint8_t calib_gyro = 0;
    uint8_t calib_accel = 0;
    uint8_t calib_mag = 0;
    uint32_t timestamp_ms = 0;
    bool valid = false;
};

class Bno055 {
public:
    // enable_irq configures the selected BNO055 interrupt (data-ready on SW
    // 3.14+, otherwise any-motion) and the INT GPIO. registerIrq() enables the
    // pin once the sensor task exists.
    esp_err_t init(I2cBus &bus, TaskHandle_t *sensor_task, bool enable_irq);
    esp_err_t read(ImuSample &out);
    esp_err_t clearInterrupt();
    esp_err_t registerIrq(IrqBus &irq);

    // The dispatcher sets mask/bit and notifies the sensor task. The task
    // clears the mask, reads the sensor, then rearms the pin.
    void setIrqSink(volatile uint32_t *mask, uint32_t bit);

    // Optional task-context hook for app-level reactions (motion, no-motion,
    // high-G). Runs in irq_task: post an event, do not block.
    using IrqCallback = void (*)(void *ctx, BnoIrqSource source);
    void setIrqCallback(IrqCallback cb, void *ctx);

    static IrqResult irqHandler(void *ctx, const IrqEvent &ev);

    bool ready() const { return ready_; }
    bool irqEnabled() const { return enable_irq_; }
    BnoIrqSource irqSource() const { return irq_source_; }
    bool motionIrq() const { return irq_source_ == BnoIrqSource::AnyMotion; }

private:
    esp_err_t resetHardware();
    esp_err_t configureInterrupt();
    esp_err_t configureIntPin();
    esp_err_t writeReg(uint8_t reg, uint8_t value);
    esp_err_t readReg(uint8_t reg, uint8_t *value, size_t len);

    I2cBus *bus_ = nullptr;
    i2c_master_dev_handle_t dev_ = nullptr;
    TaskHandle_t *sensor_task_ = nullptr;
    volatile uint32_t *irq_mask_ = nullptr;
    uint32_t irq_bit_ = 0;
    IrqCallback irq_cb_ = nullptr;
    void *irq_cb_ctx_ = nullptr;
    uint16_t sw_rev_ = 0;
    uint8_t irq_status_bit_ = 0x01;
    bno055_t imu_{};
    bool ready_ = false;
    bool enable_irq_ = false;
    BnoIrqSource irq_source_ = BnoIrqSource::Auto;
};

}  // namespace band
