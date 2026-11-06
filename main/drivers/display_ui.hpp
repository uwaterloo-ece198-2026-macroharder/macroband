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

// One composed screen. The composer runs in the LVGL task and only fills text;
// the driver never formats or chooses values itself.
struct UiFrame {
    char status[24]{};  // status bar, one line
    char main[96]{};    // body, up to three lines
    char task[24]{};    // current assignment
    char hint[24]{};    // button hints
    bool inverted = false;      // full-screen alert style
    uint8_t hold_percent = 0;   // held-button progress, 0 hides the bar
};

// LVGL-backed UI for the SSD1306. This class owns the LVGL task, the four
// region labels and the flush path; it does not own any sensor state. A
// composer callback fills the frame from whatever state the app layer wants to
// show, so display rendering never touches drivers or the sensor path.
class DisplayUi {
public:
    // Runs in the LVGL task. Fill `frame` only: no LVGL calls, no I2C, no locks.
    using ComposeFn = void (*)(void *ctx, UiFrame &frame);

    esp_err_t init(Ssd1306 &display);

    // Call after the composer's context is initialised and populated. Safe from
    // any task; the LVGL task starts composing on its next pass.
    void setComposer(ComposeFn fn, void *ctx);

    bool ready() const { return display_ != nullptr && lv_display_ != nullptr; }

private:
    static constexpr size_t kPaletteSize = 8;
    static constexpr size_t kBufferSize = kDisplayWidth * kDisplayHeight / 8;
    // Recompose at 5 Hz: faster than the eye needs, slower than the I2C flush.
    static constexpr uint32_t kComposePeriodMs = 200;

    static void flushCb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map);
    static uint32_t tickGetCb();
    static void taskEntry(void *arg);
    void run();
    void composeIfDue();
    void applyFrame(const UiFrame &frame);
    lv_obj_t *createLabel(lv_obj_t *parent, int16_t y, int16_t line_space);
    lv_obj_t *createHoldBar(lv_obj_t *parent);
    void lock();
    void unlock();

    Ssd1306 *display_ = nullptr;
    lv_display_t *lv_display_ = nullptr;
    lv_obj_t *label_status_ = nullptr;
    lv_obj_t *label_main_ = nullptr;
    lv_obj_t *label_task_ = nullptr;
    lv_obj_t *label_hint_ = nullptr;
    lv_obj_t *bar_hold_ = nullptr;
    SemaphoreHandle_t lock_ = nullptr;
    TaskHandle_t task_ = nullptr;
    ComposeFn compose_ = nullptr;
    void *compose_ctx_ = nullptr;
    UiFrame last_frame_{};
    bool has_frame_ = false;
    uint32_t last_compose_ms_ = 0;
    alignas(4) uint8_t draw_buffer_[kBufferSize + kPaletteSize]{};
    alignas(4) uint8_t oled_buffer_[kBufferSize]{};
};

}  // namespace band
