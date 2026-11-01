#pragma once

#include <cstddef>
#include <cstdint>

#include "config/band_config.hpp"
#include "drivers/ssd1306.hpp"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"

namespace band {

// LVGL-backed UI for the SSD1306. The sensor task updates the label; a small
// LVGL task renders it and flushes the 1-bit buffer through esp_lcd.
class DisplayUi {
public:
    esp_err_t init(Ssd1306 &display);
    void setText(const char *text);
    void setLines(const char *line1, const char *line2,
                  const char *line3, const char *line4);

    bool ready() const { return display_ != nullptr && lv_display_ != nullptr; }

private:
    static constexpr size_t kPaletteSize = 8;
    static constexpr size_t kBufferSize = kDisplayWidth * kDisplayHeight / 8;

    static void flushCb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map);
    static uint32_t tickGetCb();
    static void taskEntry(void *arg);
    void run();
    void lock();
    void unlock();

    Ssd1306 *display_ = nullptr;
    lv_display_t *lv_display_ = nullptr;
    lv_obj_t *label_ = nullptr;
    SemaphoreHandle_t lock_ = nullptr;
    TaskHandle_t task_ = nullptr;
    alignas(4) uint8_t draw_buffer_[kBufferSize + kPaletteSize]{};
    alignas(4) uint8_t oled_buffer_[kBufferSize]{};
};

}  // namespace band
