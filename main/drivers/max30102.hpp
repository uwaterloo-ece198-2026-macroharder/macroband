#pragma once

#include <cstddef>
#include <cstdint>

#include "config/band_config.hpp"
#include "drivers/i2c_bus.hpp"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "irq/irq.hpp"

namespace band {

struct PpgSample {
    uint32_t red = 0;
    uint32_t ir = 0;
};

class Max30102 {
public:
    // enable_irq enables A_FULL plus PPG_RDY and configures the open-drain
    // active-low INT pin. PPG_RDY is the reliable wake source on this part.
    // registerIrq() enables the pin.
    esp_err_t init(I2cBus &bus, TaskHandle_t *sensor_task, bool enable_irq);
    esp_err_t readFifo(uint32_t *red, uint32_t *ir, size_t max_samples, size_t *got);
    esp_err_t clearInterrupt();
    esp_err_t shutdown();
    esp_err_t registerIrq(IrqBus &irq);

    // The dispatcher sets mask/bit and notifies the sensor task. The task
    // clears the mask, drains the FIFO, then rearms the pin.
    void setIrqSink(volatile uint32_t *mask, uint32_t bit);

    static IrqResult irqHandler(void *ctx, const IrqEvent &ev);

    bool ready() const { return ready_; }
    bool irqEnabled() const { return enable_irq_; }

private:
    esp_err_t reset();
    esp_err_t configure();
    esp_err_t resetFifo();
    esp_err_t configureIntPin();
    esp_err_t writeReg(uint8_t reg, uint8_t value);
    esp_err_t readReg(uint8_t reg, uint8_t *value, size_t len);

    I2cBus *bus_ = nullptr;
    int64_t last_read_us_ = 0;
    i2c_master_dev_handle_t dev_ = nullptr;
    TaskHandle_t *sensor_task_ = nullptr;
    volatile uint32_t *irq_mask_ = nullptr;
    uint32_t irq_bit_ = 0;
    bool ready_ = false;
    bool enable_irq_ = false;
};

}  // namespace band
