#include "drivers/max30102.hpp"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"

namespace band {
namespace {

constexpr const char *TAG = "MAX30102";

constexpr uint8_t REG_INTR_STATUS_1 = 0x00;
constexpr uint8_t REG_INTR_STATUS_2 = 0x01;
constexpr uint8_t REG_INTR_ENABLE_1 = 0x02;
constexpr uint8_t REG_INTR_ENABLE_2 = 0x03;
constexpr uint8_t REG_FIFO_WR_PTR = 0x04;
constexpr uint8_t REG_OVF_COUNTER = 0x05;
constexpr uint8_t REG_FIFO_RD_PTR = 0x06;
constexpr uint8_t REG_FIFO_DATA = 0x07;
constexpr uint8_t REG_FIFO_CONFIG = 0x08;
constexpr uint8_t REG_MODE_CONFIG = 0x09;
constexpr uint8_t REG_SPO2_CONFIG = 0x0A;
constexpr uint8_t REG_LED1_PA = 0x0C;
constexpr uint8_t REG_LED2_PA = 0x0D;
constexpr uint8_t REG_PILOT_PA = 0x10;
constexpr uint8_t REG_PART_ID = 0xFF;

constexpr uint8_t PART_ID_MAX30102 = 0x15;
constexpr uint8_t INTR_A_FULL_EN = 0x80;  // INTR_ENABLE_1 bit 7
constexpr uint8_t INTR_PPG_RDY_EN = 0x40; // INTR_ENABLE_1 bit 6
constexpr uint8_t MODE_RESET = 0x40;
constexpr uint8_t MODE_SPO2 = 0x03;
constexpr uint8_t MODE_SHUTDOWN = 0x80;

constexpr size_t FIFO_DEPTH = 32;
// 32 samples at ~25 Hz fill the FIFO in 1.3 s, so an empty-looking FIFO after
// a longer stall is actually full (wr == rd is ambiguous).
constexpr int64_t kFifoStallUs = 1'500'000;

}  // namespace

esp_err_t Max30102::init(I2cBus &bus, TaskHandle_t *sensor_task, bool enable_irq)
{
    bus_ = &bus;
    sensor_task_ = sensor_task;
    ready_ = false;
    enable_irq_ = enable_irq;

    esp_err_t err = bus_->addDevice(kMax30102Addr, kI2cFreqHz, &dev_);
    if (err != ESP_OK) {
        return err;
    }

    err = reset();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "reset: %s", esp_err_to_name(err));
        return err;
    }

    if (enable_irq_) {
        err = configureIntPin();
        if (err != ESP_OK) {
            return err;
        }
    }

    err = configure();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "configure: %s", esp_err_to_name(err));
        return err;
    }

    ready_ = true;
    uint8_t int_en = 0;
    uint8_t fifo_cfg = 0;
    readReg(REG_INTR_ENABLE_1, &int_en, 1);
    readReg(REG_FIFO_CONFIG, &fifo_cfg, 1);
    ESP_LOGI(TAG, "MAX30102 ready at 0x%02X (%s) INTR_EN1=0x%02X FIFO_CFG=0x%02X INT=%d",
             kMax30102Addr, enable_irq_ ? "irq" : "polled",
             int_en, fifo_cfg, gpio_get_level(kPinMaxInt));
    return ESP_OK;
}

esp_err_t Max30102::configureIntPin()
{
    gpio_config_t io{};
    io.pin_bit_mask = 1ULL << static_cast<uint32_t>(kPinMaxInt);
    io.mode = GPIO_MODE_INPUT;
    // Open-drain active-low. The internal pull-up is a fallback; an external
    // 10 kOhm to 3V3 is recommended.
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;  // IrqBus::add() sets NEGEDGE
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config int: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t Max30102::registerIrq(IrqBus &irq)
{
    IrqRegistration reg{
        IrqId::Hr,
        kPinMaxInt,
        // Open-drain active-low INT. Reading INTR_STATUS releases it high, so
        // the next A_FULL event produces a fresh falling edge.
        GPIO_INTR_NEGEDGE,
        false,  // edge-triggered; do not mask the pin
        true,   // one pending work item is enough
        &Max30102::irqHandler,
        this,
    };
    return irq.add(reg);
}

esp_err_t Max30102::reset()
{
    esp_err_t err = writeReg(REG_MODE_CONFIG, MODE_RESET);
    if (err != ESP_OK) {
        return err;
    }

    vTaskDelay(pdMS_TO_TICKS(100));

    uint8_t part = 0;
    for (int attempt = 0; attempt < 5; ++attempt) {
        err = readReg(REG_PART_ID, &part, 1);
        if (err == ESP_OK && part == PART_ID_MAX30102) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    ESP_LOGE(TAG, "unexpected PART_ID 0x%02X", part);
    return ESP_ERR_NOT_FOUND;
}

esp_err_t Max30102::configure()
{
    // Proven configuration from the working Arduino demo:
    // FIFO_CONFIG 0x58: SMP_AVE=4, rollover enabled, A_FULL=8.
    // At ~25 Hz, A_FULL=8 needs ~320 ms with no read; the PPG_RDY interrupt
    // and the 30 ms fallback drain the FIFO far sooner, so A_FULL rarely
    // asserts. A_FULL=15 never fired for the same reason.
    // MODE 0x03: SpO2 (red + IR).
    // SPO2_CONFIG 0x27: 4096 nA range, 100 sps, 411 us pulse width.
    //   With SMP_AVE=4 the effective output is ~25 Hz.
    // LED current 0x1F (~6 mA): the 0x40 setting saturated the 18-bit ADC on
    // bicep contact (raw IR ~262143). Lower drive keeps the PPG linear.
    constexpr uint8_t kFifoConfig = 0x58;
    constexpr uint8_t kSpo2Config = 0x27;
    constexpr uint8_t kLedCurrent = 0x1F;

    // A_FULL drives INT low at the FIFO threshold; PPG_RDY fires per sample
    // and is the reliable wake source on this part (A_FULL did not assert).
    esp_err_t err = writeReg(REG_INTR_ENABLE_1,
                             enable_irq_ ? (INTR_A_FULL_EN | INTR_PPG_RDY_EN) : 0x00);
    if (err != ESP_OK) return err;
    err = writeReg(REG_INTR_ENABLE_2, 0x00);
    if (err != ESP_OK) return err;
    err = resetFifo();
    if (err != ESP_OK) return err;
    err = writeReg(REG_FIFO_CONFIG, kFifoConfig);
    if (err != ESP_OK) return err;
    err = writeReg(REG_MODE_CONFIG, MODE_SPO2);
    if (err != ESP_OK) return err;
    err = writeReg(REG_SPO2_CONFIG, kSpo2Config);
    if (err != ESP_OK) return err;
    err = writeReg(REG_LED1_PA, kLedCurrent);
    if (err != ESP_OK) return err;
    err = writeReg(REG_LED2_PA, kLedCurrent);
    if (err != ESP_OK) return err;

    vTaskDelay(pdMS_TO_TICKS(20));
    return ESP_OK;
}

esp_err_t Max30102::resetFifo()
{
    esp_err_t err = writeReg(REG_FIFO_WR_PTR, 0x00);
    if (err != ESP_OK) return err;
    err = writeReg(REG_OVF_COUNTER, 0x00);
    if (err != ESP_OK) return err;
    return writeReg(REG_FIFO_RD_PTR, 0x00);
}

esp_err_t Max30102::readFifo(uint32_t *red, uint32_t *ir, size_t max_samples, size_t *got)
{
    if (!ready_ || red == nullptr || ir == nullptr || got == nullptr || max_samples == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *got = 0;

    uint8_t status1 = 0;
    uint8_t status2 = 0;
    esp_err_t err = readReg(REG_INTR_STATUS_1, &status1, 1);
    if (err != ESP_OK) return err;
    err = readReg(REG_INTR_STATUS_2, &status2, 1);
    if (err != ESP_OK) return err;
    (void)status2;  // read-to-clear

    uint8_t wr = 0;
    uint8_t rd = 0;
    err = readReg(REG_FIFO_WR_PTR, &wr, 1);
    if (err != ESP_OK) return err;
    err = readReg(REG_FIFO_RD_PTR, &rd, 1);
    if (err != ESP_OK) return err;

    // OVF_COUNTER is not used: on this part it reports a spurious nonzero value
    // (observed 1-2 with a single sample in the FIFO, cfg verified at 25 Hz)
    // and is not cleared reliably by a read or a pointer reset. Gating on it
    // discarded half the samples and, once latched, wedged the data path.
    // Drain by the pointers instead; a real overflow only shows up as a gap.
    const int64_t now_us = esp_timer_get_time();
    size_t available = static_cast<size_t>((wr - rd) & (FIFO_DEPTH - 1));
    if (available == 0 && (status1 & 0x80) != 0) {
        available = FIFO_DEPTH;  // full FIFO has wr == rd and A_FULL set
    } else if (available == 0 && last_read_us_ != 0 &&
               now_us - last_read_us_ > kFifoStallUs) {
        // wr == rd is also a full FIFO, and A_FULL does not always re-latch.
        // Treat an empty-looking FIFO after a long stall as full so the first
        // samples after a starved period are not lost.
        available = FIFO_DEPTH;
    }
    if (available == 0) {
        return ESP_OK;
    }
    if (available > max_samples) {
        available = max_samples;
    }

    uint8_t buffer[FIFO_DEPTH * 6]{};
    err = readReg(REG_FIFO_DATA, buffer, available * 6);
    if (err != ESP_OK) {
        resetFifo();
        return err;
    }

    for (size_t i = 0; i < available; ++i) {
        const uint8_t *p = &buffer[i * 6];
        red[i] = ((static_cast<uint32_t>(p[0]) << 16) |
                  (static_cast<uint32_t>(p[1]) << 8) |
                  static_cast<uint32_t>(p[2])) & 0x03FFFFU;
        ir[i] = ((static_cast<uint32_t>(p[3]) << 16) |
                 (static_cast<uint32_t>(p[4]) << 8) |
                 static_cast<uint32_t>(p[5])) & 0x03FFFFU;
    }

    *got = available;
    last_read_us_ = now_us;
    return ESP_OK;
}

esp_err_t Max30102::clearInterrupt()
{
    uint8_t status = 0;
    esp_err_t err = readReg(REG_INTR_STATUS_1, &status, 1);
    if (err != ESP_OK) return err;
    return readReg(REG_INTR_STATUS_2, &status, 1);
}

esp_err_t Max30102::shutdown()
{
    ready_ = false;
    return writeReg(REG_MODE_CONFIG, MODE_SHUTDOWN);
}

void Max30102::setIrqSink(volatile uint32_t *mask, uint32_t bit)
{
    irq_mask_ = mask;
    irq_bit_ = bit;
}

IrqResult Max30102::irqHandler(void *ctx, const IrqEvent &ev)
{
    (void)ev;
    auto *self = static_cast<Max30102 *>(ctx);
    if (self != nullptr && self->sensor_task_ != nullptr && *self->sensor_task_ != nullptr) {
        if (self->irq_mask_ != nullptr) {
            *self->irq_mask_ |= self->irq_bit_;
        }
        xTaskNotifyGive(*self->sensor_task_);
    }
    return IrqResult::Deferred;
}

esp_err_t Max30102::writeReg(uint8_t reg, uint8_t value)
{
    if (bus_ == nullptr || dev_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return bus_->writeReg(dev_, reg, value);
}

esp_err_t Max30102::readReg(uint8_t reg, uint8_t *value, size_t len)
{
    if (bus_ == nullptr || dev_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return bus_->readReg(dev_, reg, value, len);
}

}  // namespace band
