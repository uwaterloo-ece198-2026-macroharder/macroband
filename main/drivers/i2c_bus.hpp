#pragma once

#include <cstddef>
#include <cstdint>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace band {

// Thin wrapper around the IDF v6 I2C master. Individual transactions are not
// thread-safe; lock()/unlock() serialize the sensor task (BNO055, MAX30102)
// against the LVGL task's SSD1306 flush.
class I2cBus {
public:
    esp_err_t init(gpio_num_t sda, gpio_num_t scl, uint32_t speed_hz);
    esp_err_t addDevice(uint16_t address, uint32_t speed_hz, i2c_master_dev_handle_t *out);

    i2c_master_bus_handle_t handle() const { return bus_; }

    esp_err_t write(i2c_master_dev_handle_t dev, const uint8_t *data, size_t len);
    esp_err_t read(i2c_master_dev_handle_t dev, uint8_t *data, size_t len);
    esp_err_t writeRead(i2c_master_dev_handle_t dev, const uint8_t *write, size_t write_len,
                        uint8_t *read, size_t read_len);
    esp_err_t writeReg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value);
    esp_err_t readReg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *value, size_t len);

    // Used by the display flush to serialize a multi-chunk panel write with
    // sensor transactions.
    void lock();
    void unlock();

private:
    i2c_master_bus_handle_t bus_ = nullptr;
    uint32_t speed_hz_ = 400'000;
    SemaphoreHandle_t lock_ = nullptr;
    static constexpr int kTimeoutMs = 100;
};

}  // namespace band
