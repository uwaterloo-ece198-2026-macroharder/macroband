#include "app/screen.hpp"

#include <cstdio>

#include "app/ui_status.hpp"
#include "config/band_config.hpp"
#include "config/ui_config.hpp"
#include "esp_timer.h"

namespace band {
namespace {

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

// 128 px / 8 px per glyph = 16 characters per line. Keep every line inside
// that so LVGL does not clip a value away from its label.
void composeStatusBar(char *out, size_t len, const SensorData &data, const UiStatus &status)
{
    char battery[8] = "--%";
    if (data.battery.percent >= 0) {
        std::snprintf(battery, sizeof(battery), "%d%%", static_cast<int>(data.battery.percent));
    }
    std::snprintf(out, len, "BT%c Wi%c%9s", status.bt_up ? '+' : '-',
                  status.wifi_up ? '+' : '-', battery);
}

void composeHeartRate(UiFrame &frame, const SensorData &data, uint32_t now_ms, bool ppg_ready)
{
    if (!ppg_ready) {
        std::snprintf(frame.main, sizeof(frame.main), "Sensor offline");
        std::snprintf(frame.task, sizeof(frame.task), "Check strap");
        return;
    }

    const bool fresh = freshFor(data.hr.updated_ms, now_ms, kHrMaxAgeMs);
    if (SensorStore::hrFresh(data.hr, now_ms, kHrMaxAgeMs)) {
        std::snprintf(frame.main, sizeof(frame.main), "%u bpm     --",
                      static_cast<unsigned>(data.hr.reading.bpm));
    } else if (fresh && data.hr.reading.contact == ContactState::Weak) {
        std::snprintf(frame.main, sizeof(frame.main), "Signal weak");
    } else {
        std::snprintf(frame.main, sizeof(frame.main), "-- bpm     --");
    }
    std::snprintf(frame.task, sizeof(frame.task), "No assignment");
}

void composeAssignment(UiFrame &frame)
{
    std::snprintf(frame.main, sizeof(frame.main), "No assignment");
    std::snprintf(frame.task, sizeof(frame.task), "Waiting");
}

void composeReps(UiFrame &frame)
{
    std::snprintf(frame.main, sizeof(frame.main), "-- reps\nNot tracking");
    std::snprintf(frame.task, sizeof(frame.task), "No session");
}

void composeStatusPage(UiFrame &frame, const SensorData &data, const UiStatus &status)
{
    char battery[8] = "--%";
    if (data.battery.percent >= 0) {
        std::snprintf(battery, sizeof(battery), "%d%%", static_cast<int>(data.battery.percent));
    }
    // Identity, participant code and signal quality have no producers yet.
    std::snprintf(frame.main, sizeof(frame.main), "Band ----\nP ----  BT%c Wi%c\nBAT %s",
                  status.bt_up ? '+' : '-', status.wifi_up ? '+' : '-', battery);
    std::snprintf(frame.task, sizeof(frame.task), "HR signal: --");
}

}  // namespace

void composeScreen(void *ctx, UiFrame &frame)
{
    auto *screen = static_cast<ScreenContext *>(ctx);
    if (screen == nullptr || screen->store == nullptr || screen->ui == nullptr) {
        std::snprintf(frame.main, sizeof(frame.main), "MacroBand");
        return;
    }

    // Asleep: leave every region empty so the driver clears the labels once.
    // Waking repaints because the composed content differs again. Real dim and
    // panel-off are M4; M1 only blanks the frame.
    if (screen->ui->asleep) {
        return;
    }

    const uint32_t now = nowMs();
    const SensorData data = screen->store->snapshot();
    const UiStatus status = uiStatusSnapshot();

    // The driver draws the bar over the hint line while a button is held.
    frame.hold_percent = screen->ui->hold_percent;

    composeStatusBar(frame.status, sizeof(frame.status), data, status);
    std::snprintf(frame.hint, sizeof(frame.hint), "O:Menu <:Next");

    switch (screen->ui->home_page % ui_cfg::kHomePageCount) {
        case 0:
            composeHeartRate(frame, data, now, screen->ppg_ready);
            break;
        case 1:
            composeAssignment(frame);
            break;
        case 2:
            composeReps(frame);
            break;
        default:
            composeStatusPage(frame, data, status);
            break;
    }
}

}  // namespace band
