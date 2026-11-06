#include "drivers/bno055.hpp"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"

namespace band {
namespace {

constexpr const char *TAG = "BNO055_WRAP";
constexpr uint8_t kPageIdReg = 0x07;
constexpr uint8_t kIntMaskReg = 0x0F;
constexpr uint8_t kIntEnableReg = 0x10;
constexpr uint8_t kIntStatusReg = 0x37;
constexpr uint8_t kSysTriggerReg = 0x3F;
constexpr uint8_t kRstIntBit = 0x40;
constexpr uint8_t kIntDataReadyBit = 0x01;  // ACC/BSX data ready
// Page 1 any-motion configuration. Available on older firmware where the
// data-ready interrupt (SW 3.14+) is not implemented.
constexpr uint8_t kAccAmThresReg = 0x11;
constexpr uint8_t kAccIntSettingsReg = 0x12;
constexpr uint8_t kAccHgDurationReg = 0x13;
constexpr uint8_t kAccHgThresReg = 0x14;
constexpr uint8_t kAccNmThresReg = 0x15;
constexpr uint8_t kAccNmSetReg = 0x16;
constexpr uint8_t kIntAccHgBit = 0x20;
constexpr uint8_t kIntAccAmBit = 0x40;
constexpr uint8_t kIntAccNmBit = 0x80;
constexpr uint16_t kSwRevDataReady = 0x030E;  // 3.14

// nRESET is active low. Hold it long enough to cover the slowest supply ramp
// and wait out the 650 ms boot time from the datasheet before any I2C access.
constexpr uint32_t kResetPulseMs = 30;
constexpr uint32_t kBootTimeMs = 700;
// A sensor that stayed powered through an MCU-only reset can keep its I2C slave
// stuck in a NAKing state. One retry with another reset covers that case.
constexpr uint32_t kProbeAttempts = 2;
constexpr int kProbeTimeoutMs = 100;

const char *sourceName(BnoIrqSource source)
{
    switch (source) {
        case BnoIrqSource::DataReady: return "data-ready";
        case BnoIrqSource::AnyMotion: return "any-motion";
        case BnoIrqSource::NoMotion: return "no-motion";
        case BnoIrqSource::HighG: return "high-g";
        default: return "auto";
    }
}

}  // namespace

esp_err_t Bno055::init(I2cBus &bus, TaskHandle_t *sensor_task, bool enable_irq)
{
    bus_ = &bus;
    sensor_task_ = sensor_task;
    ready_ = false;
    enable_irq_ = enable_irq;

    // Reset before probing. The BNO055 keeps running through an MCU-only reset
    // and its I2C slave can end up NAKing every transaction. Probing first made
    // that state unrecoverable in software: init returned before ever pulsing
    // the reset line, so only a full power cycle brought the sensor back.
    esp_err_t err = resetHardware();
    if (err != ESP_OK) {
        return err;
    }

    uint8_t address = 0;
    for (uint32_t attempt = 0; attempt < kProbeAttempts && address == 0; ++attempt) {
        if (attempt != 0) {
            ESP_LOGW(TAG, "BNO055 did not answer after reset, retrying");
            err = resetHardware();
            if (err != ESP_OK) {
                return err;
            }
        }
        if (i2c_master_probe(bus_->handle(), kBno055Addr, kProbeTimeoutMs) == ESP_OK) {
            address = kBno055Addr;
        } else if (i2c_master_probe(bus_->handle(), kBno055AltAddr, kProbeTimeoutMs) == ESP_OK) {
            address = kBno055AltAddr;
        }
    }
    if (address == 0) {
        ESP_LOGE(TAG, "BNO055 not found at 0x%02X or 0x%02X", kBno055Addr, kBno055AltAddr);
        return ESP_ERR_NOT_FOUND;
    }

    err = bus_->addDevice(address, kI2cFreqHz, &dev_);
    if (err != ESP_OK) {
        return err;
    }

    imu_ = {};
    imu_.config.slave_handle = dev_;
    imu_.config.reset.method = RESET_HW;
    imu_.config.reset.pin = static_cast<int>(kPinBnoReset);
    imu_.config.state.mode = CONFIG_MODE;
    imu_.config.state.units = 0;  // m/s^2, deg/s, degrees
    // The driver enables the external crystal whenever this flag is false, so
    // keep it true to suppress that write. SYS_TRIGGER is then explicitly set
    // to 0x00 below, matching the working Arduino sketch (internal oscillator).
    imu_.config.state.external_crystal = 1;
    imu_.config.interrupt_pin = kPinBnoInt;

    err = bno055_initialize(&imu_);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bno055_initialize: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t sw_lsb = 0;
    uint8_t sw_msb = 0;
    readReg(0x04, &sw_lsb, 1);
    readReg(0x05, &sw_msb, 1);
    sw_rev_ = static_cast<uint16_t>((static_cast<uint16_t>(sw_msb) << 8) | sw_lsb);
    ESP_LOGI(TAG, "BNO055 SW rev %u.%u (raw 0x%04X)",
             static_cast<unsigned>(sw_msb), static_cast<unsigned>(sw_lsb),
             static_cast<unsigned>(sw_rev_));

    // Match the working sketch's power/trigger setup before NDOF.
    err = writeReg(0x3E, 0x00);  // PWR_MODE: normal
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
    err = writeReg(0x3F, 0x00);  // SYS_TRIGGER: no reset, internal oscillator
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    if (enable_irq_) {
        // INT_EN/INT_MSK live on page 1 and must be programmed while the
        // device is still in CONFIG_MODE, before switching to NDOF.
        err = configureIntPin();
        if (err != ESP_OK) {
            return err;
        }
        err = configureInterrupt();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "configureInterrupt: %s", esp_err_to_name(err));
            return err;
        }
    }

    err = bno055_configure(&imu_, NDOF_MODE, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bno055_configure: %s", esp_err_to_name(err));
        return err;
    }

    ready_ = true;
    ESP_LOGI(TAG, "BNO055 ready at 0x%02X (%s) INT=%d",
             kBno055Addr, enable_irq_ ? "irq" : "polled", gpio_get_level(kPinBnoInt));
    return ESP_OK;
}

esp_err_t Bno055::resetHardware()
{
    gpio_config_t reset_io{};
    reset_io.pin_bit_mask = 1ULL << static_cast<uint32_t>(kPinBnoReset);
    reset_io.mode = GPIO_MODE_OUTPUT;
    reset_io.pull_up_en = GPIO_PULLUP_ENABLE;
    reset_io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    reset_io.intr_type = GPIO_INTR_DISABLE;
    esp_err_t err = gpio_config(&reset_io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config reset: %s", esp_err_to_name(err));
        return err;
    }

    gpio_set_level(kPinBnoReset, 0);
    vTaskDelay(pdMS_TO_TICKS(kResetPulseMs));
    gpio_set_level(kPinBnoReset, 1);
    vTaskDelay(pdMS_TO_TICKS(kBootTimeMs));
    return ESP_OK;
}

esp_err_t Bno055::configureIntPin()
{
    gpio_config_t io{};
    io.pin_bit_mask = 1ULL << static_cast<uint32_t>(kPinBnoInt);
    io.mode = GPIO_MODE_INPUT;
    // Push-pull active-high; the pull-down only defines the level while the
    // sensor is held in reset.
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_ENABLE;
    io.intr_type = GPIO_INTR_DISABLE;  // IrqBus::add() sets POSEDGE
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config int: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t Bno055::registerIrq(IrqBus &irq)
{
    IrqRegistration reg{
        IrqId::Imu,
        kPinBnoInt,
        // The BNO055 drives INT high on a data-ready or any-motion event and
        // latches it. Match the Arduino guide's RISING trigger; clearInterrupt()
        // pulses RST_INT so the next event produces a fresh rising edge.
        GPIO_INTR_POSEDGE,
        false,  // edge-triggered; do not mask the pin
        true,   // one pending work item is enough
        &Bno055::irqHandler,
        this,
    };
    return irq.add(reg);
}

esp_err_t Bno055::configureInterrupt()
{
    esp_err_t err = writeReg(kPageIdReg, 0x01);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    // Resolve Auto: data-ready is only implemented on SW 3.14+. Older modules
    // (this one reports 3.8) fall back to any-motion.
    BnoIrqSource source = kBnoIrqSource;
    if (source == BnoIrqSource::Auto) {
        source = (sw_rev_ >= kSwRevDataReady) ? BnoIrqSource::DataReady
                                              : BnoIrqSource::AnyMotion;
    }
    irq_source_ = source;

    uint8_t irq_bit = kIntDataReadyBit;
    switch (source) {
        case BnoIrqSource::DataReady:
            irq_bit = kIntDataReadyBit;
            break;

        case BnoIrqSource::AnyMotion:
            irq_bit = kIntAccAmBit;
            err = writeReg(kAccAmThresReg, kBnoAnyMotionThres);
            if (err != ESP_OK) {
                return err;
            }
            err = writeReg(kAccIntSettingsReg, kBnoAnyMotionSettings);
            if (err != ESP_OK) {
                return err;
            }
            break;

        case BnoIrqSource::NoMotion:
            irq_bit = kIntAccNmBit;
            err = writeReg(kAccNmThresReg, kBnoNoMotionThres);
            if (err != ESP_OK) {
                return err;
            }
            err = writeReg(kAccNmSetReg, kBnoNoMotionSet);
            if (err != ESP_OK) {
                return err;
            }
            err = writeReg(kAccIntSettingsReg, kBnoNoMotionSettings);
            if (err != ESP_OK) {
                return err;
            }
            break;

        case BnoIrqSource::HighG:
            irq_bit = kIntAccHgBit;
            err = writeReg(kAccHgThresReg, kBnoHighGThres);
            if (err != ESP_OK) {
                return err;
            }
            err = writeReg(kAccHgDurationReg, kBnoHighGDuration);
            if (err != ESP_OK) {
                return err;
            }
            err = writeReg(kAccIntSettingsReg, kBnoHighGSettings);
            if (err != ESP_OK) {
                return err;
            }
            break;

        default:
            break;
    }
    irq_status_bit_ = irq_bit;

    err = writeReg(kIntEnableReg, irq_bit);
    if (err != ESP_OK) {
        return err;
    }
    err = writeReg(kIntMaskReg, irq_bit);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t int_en = 0;
    uint8_t int_msk = 0;
    err = readReg(kIntEnableReg, &int_en, 1);
    if (err != ESP_OK) {
        return err;
    }
    err = readReg(kIntMaskReg, &int_msk, 1);
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "BNO055 page1 INT_EN=0x%02X INT_MSK=0x%02X (%s)",
             int_en, int_msk, sourceName(irq_source_));

    vTaskDelay(pdMS_TO_TICKS(10));
    err = writeReg(kPageIdReg, 0x00);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    uint8_t status = 0;
    err = readReg(kIntStatusReg, &status, 1);
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "BNO055 INT configured: INT_STA=0x%02X INT=%d",
             status, gpio_get_level(kPinBnoInt));
    return ESP_OK;
}

esp_err_t Bno055::read(ImuSample &out)
{
    if (!ready_) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = bno055_get_readings(&imu_, EULER_ANGLE);
    if (err != ESP_OK) {
        return err;
    }
    err = bno055_get_readings(&imu_, ACCELEROMETER);
    if (err != ESP_OK) {
        return err;
    }
    err = bno055_get_readings(&imu_, GYROSCOPE);
    if (err != ESP_OK) {
        return err;
    }
    err = bno055_get_readings(&imu_, TEMPERATURE);
    if (err != ESP_OK) {
        return err;
    }
    err = bno055_get_calibration_status(&imu_);
    if (err != ESP_OK) {
        return err;
    }

    out.yaw = imu_.euler_angle.yaw;
    out.roll = imu_.euler_angle.roll;
    out.pitch = imu_.euler_angle.pitch;
    out.accel_x = imu_.raw_acceleration.x;
    out.accel_y = imu_.raw_acceleration.y;
    out.accel_z = imu_.raw_acceleration.z;
    out.gyro_x = imu_.gyroscope.x;
    out.gyro_y = imu_.gyroscope.y;
    out.gyro_z = imu_.gyroscope.z;
    out.temperature = imu_.temperature;
    out.calib_sys = imu_.config.calibration.sys;
    out.calib_gyro = imu_.config.calibration.gyro;
    out.calib_accel = imu_.config.calibration.xl;
    out.calib_mag = imu_.config.calibration.mag;
    out.timestamp_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    out.valid = true;
    return ESP_OK;
}

esp_err_t Bno055::clearInterrupt()
{
    // Reading INT_STA clears the status bits, but the INT pin is latched high
    // until RST_INT is pulsed in SYS_TRIGGER. Without the pulse a re-arm would
    // immediately fire again on the still-asserted level.
    uint8_t status = 0;
    esp_err_t err = readReg(kIntStatusReg, &status, 1);
    if (err != ESP_OK) {
        return err;
    }
    // Only pulse RST_INT when the configured status bit or the latched pin
    // says an interrupt is pending.
    if ((status & irq_status_bit_) == 0 && gpio_get_level(kPinBnoInt) == 0) {
        return ESP_OK;
    }

    uint8_t trigger = 0;
    err = readReg(kSysTriggerReg, &trigger, 1);
    if (err != ESP_OK) {
        return err;
    }
    err = writeReg(kSysTriggerReg, static_cast<uint8_t>(trigger | kRstIntBit));
    if (err != ESP_OK) {
        return err;
    }
    return writeReg(kSysTriggerReg, static_cast<uint8_t>(trigger & ~kRstIntBit));
}

void Bno055::setIrqSink(volatile uint32_t *mask, uint32_t bit)
{
    irq_mask_ = mask;
    irq_bit_ = bit;
}

void Bno055::setIrqCallback(IrqCallback cb, void *ctx)
{
    irq_cb_ = cb;
    irq_cb_ctx_ = ctx;
}

IrqResult Bno055::irqHandler(void *ctx, const IrqEvent &ev)
{
    (void)ev;
    auto *self = static_cast<Bno055 *>(ctx);
    if (self != nullptr && self->sensor_task_ != nullptr && *self->sensor_task_ != nullptr) {
        if (self->irq_mask_ != nullptr) {
            *self->irq_mask_ |= self->irq_bit_;
        }
        if (self->irq_cb_ != nullptr) {
            self->irq_cb_(self->irq_cb_ctx_, self->irq_source_);
        }
        xTaskNotifyGive(*self->sensor_task_);
    }
    return IrqResult::Deferred;
}

esp_err_t Bno055::writeReg(uint8_t reg, uint8_t value)
{
    if (bus_ == nullptr || dev_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return bus_->writeReg(dev_, reg, value);
}

esp_err_t Bno055::readReg(uint8_t reg, uint8_t *value, size_t len)
{
    if (bus_ == nullptr || dev_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return bus_->readReg(dev_, reg, value, len);
}

}  // namespace band
