#pragma once

#include <cstddef>
#include <cstdint>

#include "config/band_config.hpp"
#include "drivers/i2c_bus.hpp"
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_types.h"

namespace band {

class Ssd1306 {
public:
    Ssd1306() = default;
    ~Ssd1306();

    Ssd1306(const Ssd1306 &) = delete;
    Ssd1306 &operator=(const Ssd1306 &) = delete;

    esp_err_t init(I2cBus &bus, uint16_t width = kDisplayWidth,
                   uint16_t height = kDisplayHeight, uint8_t address = kSsd1306Addr);

    esp_err_t clear();
    // Paints the whole framebuffer black (on=false) or white (on=true) without
    // touching the panel; flush() pushes it out.
    esp_err_t fill(bool on);
    // Panel power and contrast. The UI driver uses these for the dim step and
    // the sleep-off step; both are safe to call repeatedly.
    esp_err_t setDisplayOn(bool on);
    esp_err_t setContrast(uint8_t contrast);
    esp_err_t drawText(int x, int y, const char *text);
    // Blits a 1-bit bitmap: row-major, MSB is the leftmost pixel, each row
    // padded to a whole byte. Pixels outside the panel are clipped. With
    // `invert`, set bits clear the panel instead of lighting it, which is what
    // a black-on-white image needs.
    esp_err_t drawBitmap(int x, int y, int width, int height, const uint8_t *bitmap,
                         bool invert = false);
    esp_err_t flush();
    esp_err_t showLines(const char *line1, const char *line2,
                        const char *line3, const char *line4);

    bool ready() const { return panel_ != nullptr && framebuffer_ != nullptr; }
    esp_lcd_panel_handle_t panelHandle() const { return panel_; }
    uint16_t width() const { return width_; }
    uint16_t height() const { return height_; }
    void busLock();
    void busUnlock();

private:
    void drawPixel(int x, int y, bool on);

    I2cBus *bus_ = nullptr;
    esp_lcd_panel_io_handle_t io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    uint16_t width_ = 0;
    uint16_t height_ = 0;
    uint8_t *framebuffer_ = nullptr;
    size_t framebuffer_size_ = 0;
};

}  // namespace band
