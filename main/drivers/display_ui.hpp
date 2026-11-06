#pragma once

#include <cstddef>
#include <cstdint>

#include "config/band_config.hpp"
#include "config/ui_config.hpp"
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
    // Hint bar, one slot per physical button so the text sits under the key it
    // describes: V (left), O (centre), `<` (right).
    char hint_left[16]{};
    char hint_center[16]{};
    char hint_right[16]{};
    // List rows. When rows[0] is non-empty the driver shows these instead of
    // `main`, and inverts `selected_row` (-1 = no cursor) so the choice reads
    // as one highlighted band rather than a text marker.
    char rows[ui_cfg::kListRows][ui_cfg::kLineChars + 1]{};
    int8_t selected_row = -1;
    // Scroll position for a list: the first visible row and the total row
    // count. The driver draws the right-edge scrollbar when count > visible.
    uint8_t scroll_top = 0;
    uint8_t scroll_count = 0;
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
    static constexpr size_t kRowCount = ui_cfg::kListRows;
    // Recompose at 5 Hz: faster than the eye needs, slower than the I2C flush.
    static constexpr uint32_t kComposePeriodMs = 200;

    static void flushCb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map);
    static uint32_t tickGetCb();
    static void taskEntry(void *arg);
    void run();
    void composeIfDue();
    void applyFrame(const UiFrame &frame);
    lv_obj_t *createLabel(lv_obj_t *parent, int16_t y, int16_t line_space);
    lv_obj_t *createHintLabel(lv_obj_t *parent, int16_t x, int16_t width,
                              lv_text_align_t align);
    lv_obj_t *createRowLabel(lv_obj_t *parent, int16_t y);
    lv_obj_t *createHoldBar(lv_obj_t *parent);
    void createScrollbar(lv_obj_t *parent);
    void updateScrollbar(const UiFrame &frame);
    static void applyRowStyle(lv_obj_t *label, bool selected, bool inverted);
    void showHints(bool show);
    void lock();
    void unlock();

    Ssd1306 *display_ = nullptr;
    lv_display_t *lv_display_ = nullptr;
    lv_obj_t *label_status_ = nullptr;
    lv_obj_t *label_main_ = nullptr;
    lv_obj_t *label_task_ = nullptr;
    lv_obj_t *label_hint_left_ = nullptr;
    lv_obj_t *label_hint_center_ = nullptr;
    lv_obj_t *label_hint_right_ = nullptr;
    lv_obj_t *label_rows_[kRowCount]{};
    lv_obj_t *bar_track_ = nullptr;
    lv_obj_t *bar_thumb_ = nullptr;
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
