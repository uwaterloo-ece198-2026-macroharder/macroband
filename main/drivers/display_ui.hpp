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
// Badge underline/strikethrough affordance for the status bar. The composer
// resolves the transport/clock state plus the blink phase into this; the
// driver only renders it, so animation never needs a clock in the driver.
enum class BadgeDecor : uint8_t {
    None = 0,       // plain text
    Underline = 1,  // standby: initialised and idle
    Strike = 2,     // disabled: no path this boot
};

struct UiFrame {
    // Status bar, split into slots so BT/Wi can be drawn as inverted badges.
    char status_time[6]{};     // "HH:MM" or "--:--" until the clock syncs
    char status_bt[3]{};       // "BT"
    char status_wifi[3]{};     // "Wi"
    char status_battery[5]{};  // "85%"; empty when there is no gauge
    bool bt_up = false;        // invert the BT badge
    bool wifi_up = false;      // invert the Wi badge
    // Loading blinks the underline: the composer alternates Underline/None at
    // kBadgeBlinkMs, so the driver still only renders a static decor value.
    BadgeDecor bt_decor = BadgeDecor::None;
    BadgeDecor wifi_decor = BadgeDecor::None;
    BadgeDecor clock_decor = BadgeDecor::None;
    bool battery_known = false;  // hide the battery slot when false
    char main[96]{};    // body, up to three lines
    // Pulse waveform for the heart-rate page: the smoothed pulse scaled to
    // 0..255, oldest first. The composer fills it (see core/plot.hpp); the
    // driver only maps bytes to pixels. When `show_plot` is set the canvas
    // below replaces body rows 2-3, so `main` carries just the header line.
    static constexpr size_t kPlotPoints = 64;
    static constexpr int16_t kPlotY = 24;        // first text row ends at y=20
    static constexpr int16_t kPlotHeight = 20;  // rows 2-3 region (24..44)
    uint8_t plot[kPlotPoints]{};
    uint8_t plot_count = 0;  // valid prefix of plot (<= kPlotPoints)
    bool show_plot = false;
    uint64_t plot_beats = 0;  // bit i set: a beat was detected at plot[i]
    static_assert(kPlotPoints <= 64, "plot_beats is a 64-bit mask");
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
    bool dim = false;           // reduced contrast after the dim timeout
    uint8_t contrast = 128;     // contrast when not dimmed (Settings brightness)
    bool asleep = false;        // panel off until the next input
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
    lv_obj_t *createSlotLabel(lv_obj_t *parent, int16_t x, int16_t y, int16_t width,
                              lv_text_align_t align);
    lv_obj_t *createHintLabel(lv_obj_t *parent, int16_t x, int16_t width,
                              lv_text_align_t align);
    lv_obj_t *createRowLabel(lv_obj_t *parent, int16_t y);
    lv_obj_t *createHoldBar(lv_obj_t *parent);
    lv_obj_t *createPlotCanvas(lv_obj_t *parent);
    void drawPlot(const UiFrame &frame);
    void createScrollbar(lv_obj_t *parent);
    void updateScrollbar(const UiFrame &frame);
    void positionStatusSlots(bool battery_known);
    static void applyRowStyle(lv_obj_t *label, bool selected, bool inverted);
    static void applyBadgeStyle(lv_obj_t *label, bool active, BadgeDecor decor, bool inverted);
    void showHints(bool show);
    void lock();
    void unlock();

    Ssd1306 *display_ = nullptr;
    lv_display_t *lv_display_ = nullptr;
    lv_obj_t *label_clock_ = nullptr;
    lv_obj_t *label_bt_ = nullptr;
    lv_obj_t *label_wifi_ = nullptr;
    lv_obj_t *label_battery_ = nullptr;
    lv_obj_t *label_main_ = nullptr;
    lv_obj_t *label_task_ = nullptr;
    lv_obj_t *label_hint_left_ = nullptr;
    lv_obj_t *label_hint_center_ = nullptr;
    lv_obj_t *label_hint_right_ = nullptr;
    lv_obj_t *plot_canvas_ = nullptr;
    lv_obj_t *hint_bg_ = nullptr;
    lv_obj_t *label_rows_[kRowCount]{};
    lv_obj_t *bar_track_ = nullptr;
    lv_obj_t *bar_thumb_ = nullptr;
    lv_obj_t *bar_hold_ = nullptr;
    SemaphoreHandle_t lock_ = nullptr;
    TaskHandle_t task_ = nullptr;
    ComposeFn compose_ = nullptr;
    void *compose_ctx_ = nullptr;
    UiFrame last_frame_{};
    // 128x20 I1 canvas (320 B) plus align slack for the canvas draw buffer.
    static constexpr size_t kPlotBufSize = 384;
    alignas(4) uint8_t plot_buf_[kPlotBufSize]{};
    bool has_frame_ = false;
    uint32_t last_compose_ms_ = 0;
    alignas(4) uint8_t draw_buffer_[kBufferSize + kPaletteSize]{};
    alignas(4) uint8_t oled_buffer_[kBufferSize]{};
};

}  // namespace band
