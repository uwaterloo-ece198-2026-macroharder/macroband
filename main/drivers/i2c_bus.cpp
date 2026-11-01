#include "drivers/i2c_bus.hpp"

#include "esp_log.h"

namespace band {
namespace {
constexpr const char *TAG = "I2C";
}

esp_err_t I2cBus::init(gpio_num_t sda, gpio_num_t scl, uint32_t speed_hz)
{
    speed_hz_ = speed_hz;
    if (lock_ == nullptr) {
        lock_ = xSemaphoreCreateMutex();
        if (lock_ == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }

    i2c_master_bus_config_t config{};
    config.i2c_port = I2C_NUM_0;
    config.sda_io_num = sda;
    config.scl_io_num = scl;
    config.clk_source = I2C_CLK_SRC_DEFAULT;
    config.glitch_ignore_cnt = 7;
    config.flags.enable_internal_pullup = true;

    esp_err_t err = i2c_new_master_bus(&config, &bus_);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "bus on SDA=%d SCL=%d @ %lu Hz", static_cast<int>(sda),
             static_cast<int>(scl), static_cast<unsigned long>(speed_hz_));
    return ESP_OK;
}

esp_err_t I2cBus::addDevice(uint16_t address, uint32_t speed_hz, i2c_master_dev_handle_t *out)
{
    if (bus_ == nullptr || out == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }

    i2c_device_config_t config{};
    config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    config.device_address = address;
    config.scl_speed_hz = speed_hz;

    esp_err_t err = i2c_master_bus_add_device(bus_, &config, out);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "add device 0x%02X: %s", address, esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "device 0x%02X @ %lu Hz", address, static_cast<unsigned long>(speed_hz));
    return ESP_OK;
}

esp_err_t I2cBus::write(i2c_master_dev_handle_t dev, const uint8_t *data, size_t len)
{
    if (dev == nullptr || data == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t err = i2c_master_transmit(dev, data, len, kTimeoutMs);
    unlock();
    return err;
}

esp_err_t I2cBus::read(i2c_master_dev_handle_t dev, uint8_t *data, size_t len)
{
    if (dev == nullptr || data == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t err = i2c_master_receive(dev, data, len, kTimeoutMs);
    unlock();
    return err;
}

esp_err_t I2cBus::writeRead(i2c_master_dev_handle_t dev, const uint8_t *write_data,
                            size_t write_len, uint8_t *read_data, size_t read_len)
{
    if (dev == nullptr || write_data == nullptr || read_data == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t err = i2c_master_transmit_receive(dev, write_data, write_len, read_data, read_len, kTimeoutMs);
    unlock();
    return err;
}

void I2cBus::lock()
{
    if (lock_ != nullptr) {
        xSemaphoreTake(lock_, portMAX_DELAY);
    }
}

void I2cBus::unlock()
{
    if (lock_ != nullptr) {
        xSemaphoreGive(lock_);
    }
}

esp_err_t I2cBus::writeReg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value)
{
    const uint8_t buffer[2] = {reg, value};
    return write(dev, buffer, sizeof(buffer));
}

esp_err_t I2cBus::readReg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *value, size_t len)
{
    return writeRead(dev, &reg, 1, value, len);
}

}  // namespace band
