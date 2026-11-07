#include "drivers/ssd1306.hpp"

#include <cstring>

#include "drivers/font8x8_basic.hpp"
#include "esp_heap_caps.h"
#include "esp_lcd_io_i2c.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_ssd1306.h"
#include "esp_log.h"

namespace band {
namespace {
constexpr const char *TAG = "SSD1306";
constexpr int kFontWidth = 8;
constexpr int kFontHeight = 8;
constexpr int kLineHeight = 16;
}

Ssd1306::~Ssd1306()
{
    if (framebuffer_ != nullptr) {
        heap_caps_free(framebuffer_);
        framebuffer_ = nullptr;
    }
    if (panel_ != nullptr) {
        esp_lcd_panel_del(panel_);
        panel_ = nullptr;
    }
    if (io_ != nullptr) {
        esp_lcd_panel_io_del(io_);
        io_ = nullptr;
    }
}

esp_err_t Ssd1306::init(I2cBus &bus, uint16_t width, uint16_t height, uint8_t address)
{
    bus_ = &bus;
    width_ = width;
    height_ = height;

    esp_lcd_panel_io_i2c_config_t io_config{};
    io_config.dev_addr = address;
    io_config.scl_speed_hz = kDisplayI2cFreqHz;
    io_config.control_phase_bytes = 1;
    io_config.dc_bit_offset = 6;
    io_config.lcd_cmd_bits = 8;
    io_config.lcd_param_bits = 8;
    io_config.transaction_timeout_ms = 100;

    esp_err_t err = esp_lcd_new_panel_io_i2c(bus.handle(), &io_config, &io_);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "new_panel_io_i2c: %s", esp_err_to_name(err));
        return err;
    }

    esp_lcd_panel_ssd1306_config_t ssd1306_config{};
    ssd1306_config.height = static_cast<uint8_t>(height_);
    ssd1306_config.contrast = 128;

    esp_lcd_panel_dev_config_t panel_config{};
    panel_config.reset_gpio_num = GPIO_NUM_NC;
    panel_config.bits_per_pixel = 1;
    panel_config.vendor_config = &ssd1306_config;

    err = esp_lcd_new_panel_ssd1306(io_, &panel_config, &panel_);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "new_panel_ssd1306: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_lcd_panel_reset(panel_);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel_reset: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_lcd_panel_init(panel_);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel_init: %s", esp_err_to_name(err));
        return err;
    }
    // The module is mounted rotated 180 degrees on the band.
    err = esp_lcd_panel_mirror(panel_, true, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel_mirror: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_lcd_panel_disp_on_off(panel_, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "disp_on_off: %s", esp_err_to_name(err));
        return err;
    }

    framebuffer_size_ = static_cast<size_t>(width_) * height_ / 8;
    framebuffer_ = static_cast<uint8_t *>(
        heap_caps_calloc(1, framebuffer_size_, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (framebuffer_ == nullptr) {
        ESP_LOGE(TAG, "framebuffer allocation failed");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "SSD1306 %ux%u at 0x%02X ready",
             static_cast<unsigned>(width_), static_cast<unsigned>(height_), address);
    return clear();
}

esp_err_t Ssd1306::clear()
{
    esp_err_t err = fill(false);
    if (err != ESP_OK) {
        return err;
    }
    return flush();
}

// 0x81 is the SSD1306 contrast command; 0 is the dimmest usable setting, not a
// full off. Sleep uses setDisplayOn(false) instead so the panel stops driving
// pixels and the OLED does not burn in.
esp_err_t Ssd1306::setContrast(uint8_t contrast)
{
    if (io_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    constexpr uint8_t kSetContrast = 0x81;
    busLock();
    const esp_err_t err = esp_lcd_panel_io_tx_param(io_, kSetContrast, &contrast, 1);
    busUnlock();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "setContrast: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t Ssd1306::setDisplayOn(bool on)
{
    if (panel_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    busLock();
    const esp_err_t err = esp_lcd_panel_disp_on_off(panel_, on);
    busUnlock();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "setDisplayOn: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t Ssd1306::fill(bool on)
{
    if (!ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    std::memset(framebuffer_, on ? 0xFF : 0x00, framebuffer_size_);
    return ESP_OK;
}

void Ssd1306::drawPixel(int x, int y, bool on)
{
    if (framebuffer_ == nullptr || x < 0 || y < 0 || x >= width_ || y >= height_) {
        return;
    }

    const size_t index = static_cast<size_t>(x) + static_cast<size_t>(y / 8) * width_;
    const uint8_t mask = static_cast<uint8_t>(1u << (y % 8));
    if (on) {
        framebuffer_[index] |= mask;
    } else {
        framebuffer_[index] &= static_cast<uint8_t>(~mask);
    }
}

esp_err_t Ssd1306::drawBitmap(int x, int y, int width, int height, const uint8_t *bitmap,
                              bool invert)
{
    if (!ready() || bitmap == nullptr || width <= 0 || height <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t stride = static_cast<size_t>((width + 7) / 8);
    for (int row = 0; row < height; ++row) {
        const uint8_t *src = bitmap + static_cast<size_t>(row) * stride;
        for (int col = 0; col < width; ++col) {
            const bool set = (src[col / 8] & (0x80u >> (col % 8))) != 0;
            drawPixel(x + col, y + row, set != invert);
        }
    }
    return ESP_OK;
}

esp_err_t Ssd1306::drawText(int x, int y, const char *text)
{
    if (!ready() || text == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    int cursor_x = x;
    for (const char *p = text; *p != '\0'; ++p) {
        unsigned char ch = static_cast<unsigned char>(*p);
        if (ch < 32 || ch > 127) {
            ch = '?';
        }

        const uint8_t *glyph = font8x8_basic[ch];
        for (int row = 0; row < kFontHeight; ++row) {
            const uint8_t bits = glyph[row];
            for (int col = 0; col < kFontWidth; ++col) {
                if ((bits & (1u << col)) != 0) {
                    drawPixel(cursor_x + col, y + row, true);
                }
            }
        }
        cursor_x += kFontWidth;
    }
    return ESP_OK;
}

esp_err_t Ssd1306::flush()
{
    if (!ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    busLock();
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel_, 0, 0, width_, height_, framebuffer_);
    busUnlock();
    return err;
}

void Ssd1306::busLock()
{
    if (bus_ != nullptr) {
        bus_->lock();
    }
}

void Ssd1306::busUnlock()
{
    if (bus_ != nullptr) {
        bus_->unlock();
    }
}

esp_err_t Ssd1306::showLines(const char *line1, const char *line2,
                             const char *line3, const char *line4)
{
    if (!ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    std::memset(framebuffer_, 0, framebuffer_size_);
    drawText(0, 0 * kLineHeight, line1 != nullptr ? line1 : "");
    drawText(0, 1 * kLineHeight, line2 != nullptr ? line2 : "");
    drawText(0, 2 * kLineHeight, line3 != nullptr ? line3 : "");
    drawText(0, 3 * kLineHeight, line4 != nullptr ? line4 : "");
    return flush();
}

}  // namespace band
