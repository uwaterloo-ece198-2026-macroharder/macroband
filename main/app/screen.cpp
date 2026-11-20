#include "app/screen.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "app/activity_service.hpp"
#include "app/fitness_zone.hpp"
#include "app/time_zone.hpp"
#include "app/ui_status.hpp"
#include "core/plot.hpp"
#include "config/band_config.hpp"
#include "config/ui_config.hpp"
#include "esp_app_desc.h"
#include "esp_timer.h"

namespace band {
namespace {

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

void formatBattery(char *out, size_t len, const BatteryState &battery)
{
    if (battery.percent >= 0) {
        std::snprintf(out, len, "%d%%", static_cast<int>(battery.percent));
        return;
    }
    std::snprintf(out, len, "%s", ui_cfg::kUnknownNumber);
}

// HH:MM from the synced clock, shifted by the IP-derived local offset. The
// offset is 0 (UTC) until the geolocation lookup succeeds.
void formatClock(char *out, size_t len, uint64_t epoch_ms)
{
    if (epoch_ms == 0) {
        std::snprintf(out, len, "%s", ui_cfg::kUnknownClock);
        return;
    }
    int64_t minutes =
        (static_cast<int64_t>(epoch_ms / 1000) + timeZoneOffsetSeconds()) / 60;
    minutes %= 1440;
    if (minutes < 0) {
        minutes += 1440;
    }
    std::snprintf(out, len, "%02u:%02u", static_cast<unsigned>(minutes / 60),
                  static_cast<unsigned>(minutes % 60));
}

void formatBand(char *out, size_t len, const UiStatus &status)
{
    if (!status.hasBandNumber()) {
        std::snprintf(out, len, "Band %s", ui_cfg::kUnknownId);
        return;
    }
    std::snprintf(out, len, "Band %04u", static_cast<unsigned>(status.band_number));
}

const char *contactName(ContactState contact)
{
    switch (contact) {
        case ContactState::Good: return "Good";
        case ContactState::Weak: return "Weak";
        case ContactState::None: return "None";
    }
    return "None";
}

// 128 px / 8 px per glyph = 16 characters per line. Keep every line inside
// that so LVGL does not clip a value away from its label.
// A link badge reads as: strikethrough when the transport has no path this
// boot, blinking underline while it works towards a link, solid underline
// while initialised and idle, inverted while connected. The clock follows a
// smaller language: strikethrough without a clock, blinking underline until
// the first sync, then plain. There is no clock standby: synced time is the
// steady state, not something waiting, so it carries no decor.
// Each badge follows its own link state, and all loading badges share one
// blink phase.
bool badgeBlinkOn(uint32_t now_ms)
{
    return ((now_ms / ui_cfg::kBadgeBlinkMs) % 2) == 0;
}

void badgeForLink(LinkState state, uint32_t now_ms, bool &up, BadgeDecor &decor)
{
    switch (state) {
        case LinkState::Disabled:
            up = false;
            decor = BadgeDecor::Strike;
            break;
        case LinkState::Loading:
            up = false;
            decor = badgeBlinkOn(now_ms) ? BadgeDecor::Underline : BadgeDecor::None;
            break;
        case LinkState::Standby:
            up = false;
            decor = BadgeDecor::Underline;
            break;
        case LinkState::Up:
            up = true;
            decor = BadgeDecor::None;
            break;
    }
}

BadgeDecor clockDecor(bool available, bool synced, uint32_t now_ms)
{
    if (!available) {
        return BadgeDecor::Strike;
    }
    if (!synced) {
        return badgeBlinkOn(now_ms) ? BadgeDecor::Underline : BadgeDecor::None;
    }
    return BadgeDecor::None;
}

void composeStatusBar(UiFrame &frame, const SensorData &data, const UiStatus &status,
                     uint64_t epoch_ms, bool clock_available, uint32_t now_ms)
{
    formatClock(frame.status_time, sizeof(frame.status_time), epoch_ms);
    std::snprintf(frame.status_bt, sizeof(frame.status_bt), "BT");
    std::snprintf(frame.status_wifi, sizeof(frame.status_wifi), "Wi");
    badgeForLink(status.bt, now_ms, frame.bt_up, frame.bt_decor);
    badgeForLink(status.wifi, now_ms, frame.wifi_up, frame.wifi_decor);
    frame.clock_decor = clockDecor(clock_available, epoch_ms != 0, now_ms);

    // No fuel gauge means no battery slot at all; the Diagnostics Sys page still
    // reports the value as unknown.
    frame.battery_known = data.battery.percent >= 0;
    if (frame.battery_known) {
        formatBattery(frame.status_battery, sizeof(frame.status_battery), data.battery);
    } else {
        frame.status_battery[0] = '\0';
    }
}

// Hint bar: one slot per physical button, V left, O centre, `<` right.
void setHint(UiFrame &frame, const ui_cfg::HintSet &hint)
{
    std::snprintf(frame.hint_left, sizeof(frame.hint_left), "%s", hint.left);
    std::snprintf(frame.hint_center, sizeof(frame.hint_center), "%s", hint.center);
    std::snprintf(frame.hint_right, sizeof(frame.hint_right), "%s", hint.right);
}

// ---------------------------------------------------------------------------
// Lists. The main region shows kListRows rows at a time, one label per row, so
// the driver can invert the selected one instead of prefixing a marker.
// ---------------------------------------------------------------------------

struct RowList {
    static constexpr uint8_t kMaxRows = kUiMenuRowCount;

    // 15 characters: the arrow of the row labels stops at the 4 px scrollbar
    // column, so a 16th glyph would be clipped mid-pixel.
    char text[kMaxRows][ui_cfg::kLineChars]{};
    uint8_t count = 0;

    void addf(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        if (count >= kMaxRows) {
            return;
        }
        va_list args;
        va_start(args, fmt);
        std::vsnprintf(text[count], sizeof(text[count]), fmt, args);
        va_end(args);
        ++count;
    }
};

// Diagnostics rows are key/value pairs: the key stays left-aligned and the
// value ends on the last list column, so values line up even when the keys have
// different widths. The scrollbar occupies the 16th column on every diagnostics
// page, so the usable width is kLineChars - 1.
void addValueRow(RowList &rows, const char *key, const char *value)
{
    constexpr int kListChars = static_cast<int>(ui_cfg::kLineChars) - 1;
    const int key_len = static_cast<int>(std::strlen(key));
    const int value_len = static_cast<int>(std::strlen(value));
    int spaces = kListChars - 1 - key_len - value_len;
    if (spaces < 1) {
        spaces = 1;
    }
    rows.addf(" %s%*s%s", key, spaces, "", value);
}

void writeRows(UiFrame &frame, const RowList &rows, uint8_t index, uint8_t top)
{
    if (rows.count == 0) {
        return;
    }

    // The app writes the mirror field by field, so a torn read can pair a new
    // screen with the previous screen's cursor. Clamp instead of blanking.
    if (index >= rows.count) {
        index = static_cast<uint8_t>(rows.count - 1);
    }
    const uint8_t max_top =
        rows.count > ui_cfg::kListRows ? static_cast<uint8_t>(rows.count - ui_cfg::kListRows) : 0;
    if (top > max_top) {
        top = max_top;
    }

    frame.selected_row = static_cast<int8_t>(index - top);
    // Scrollbar input: total rows and first visible row. The driver hides the
    // bar when everything fits.
    frame.scroll_top = top;
    frame.scroll_count = rows.count;

    for (uint8_t row = 0; row < ui_cfg::kListRows; ++row) {
        const uint16_t line = static_cast<uint16_t>(top) + row;
        if (line >= rows.count) {
            break;
        }
        std::snprintf(frame.rows[row], sizeof(frame.rows[row]), "%s", rows.text[line]);
    }
}

// ---------------------------------------------------------------------------
// Home
// ---------------------------------------------------------------------------

// Fill the heart-rate page plot from the store window: the last 2.56 s of the
// pulse trace, oldest first, plus its beat marks. Scaling skips the top and
// bottom 1/16 of the window (4 of 64 samples), so one spike cannot flatten
// the beats. Returns true when it can be drawn.
bool fillIrPlot(UiFrame &frame, const SensorData &data)
{
    static_assert(UiFrame::kPlotPoints >= PpgState::kIrHistoryLen,
                  "frame plot buffer must hold the whole IR window");
    uint8_t plot[UiFrame::kPlotPoints]{};
    const size_t count = data.ppg.ir_hist_count;
    const size_t n = normalizePlotTrimmed(data.ppg.ir_hist, count, plot, UiFrame::kPlotPoints,
                                          count / 16);
    frame.show_plot = n >= 2;
    frame.plot_count = static_cast<uint8_t>(frame.show_plot ? n : 0);
    for (size_t i = 0; i < frame.plot_count; ++i) {
        frame.plot[i] = plot[i];
    }
    frame.plot_beats = frame.show_plot ? (data.ppg.ir_hist_beats >> (count - n)) : 0;
    return frame.show_plot;
}

void composeHeartRate(UiFrame &frame, const SensorData &data, const UiStatus &status,
                      const BandUiSnapshot &ui, uint32_t now_ms, bool ppg_ready)
{
    // Resting takes precedence in the task line so Long V gives immediate visual
    // feedback even while an exercise is assigned.
    if (ui.resting) {
        if (status.hasAssignment()) {
            std::snprintf(frame.task, sizeof(frame.task), "REST %.11s", status.assignment);
        } else {
            std::snprintf(frame.task, sizeof(frame.task), "RESTING");
        }
    } else if (status.hasAssignment()) {
        std::snprintf(frame.task, sizeof(frame.task), "%.16s", status.assignment);
    } else {
        std::snprintf(frame.task, sizeof(frame.task), "No assignment");
    }

    if (!ppg_ready) {
        std::snprintf(frame.main, sizeof(frame.main), "Sensor offline");
        std::snprintf(frame.task, sizeof(frame.task), "Check strap");
        return;
    }

    // The IR trace is the signal-quality readout, so it stays on screen through
    // weak contact and dropouts: that is exactly when it shows whether the
    // sensor is recovering. The header line explains the state above it.
    fillIrPlot(frame, data);

    const bool fresh = freshFor(data.hr.updated_ms, now_ms, kHrMaxAgeMs);
    const bool good = SensorStore::hrFresh(data.hr, now_ms, kHrMaxAgeMs) &&
                      data.hr.reading.contact == ContactState::Good;
    if (good) {
        const ZoneState zone = zoneState(status, data.hr, now_ms);
        // The zone word shares the value line, so body rows 2-3 stay free
        // for the IR plot below. Longest line is "250 ^ Slow down" (15).
        if (zone == ZoneState::In) {
            std::snprintf(frame.main, sizeof(frame.main), "%u bpm OK",
                          static_cast<unsigned>(data.hr.reading.bpm));
        } else if (zone != ZoneState::Unknown) {
            std::snprintf(frame.main, sizeof(frame.main), "%u %s%s",
                          static_cast<unsigned>(data.hr.reading.bpm), zoneArrow(zone),
                          zoneWord(zone));
        } else {
            // No server zone yet: show the value, keep the zone slot as `--`.
            std::snprintf(frame.main, sizeof(frame.main), "%u bpm  %s",
                          static_cast<unsigned>(data.hr.reading.bpm),
                          ui_cfg::kUnknownNumber);
        }
    } else if (fresh && data.hr.reading.contact == ContactState::Weak) {
        std::snprintf(frame.main, sizeof(frame.main), "Signal weak");
    } else {
        std::snprintf(frame.main, sizeof(frame.main), "-- bpm  %s", ui_cfg::kUnknownNumber);
    }
}

void composeAssignment(UiFrame &frame, const UiStatus &status, const BandUiSnapshot &ui)
{
    if (!status.hasAssignment()) {
        if (ui.resting) {
            std::snprintf(frame.main, sizeof(frame.main), "Resting\nSession paused");
            std::snprintf(frame.task, sizeof(frame.task), "RESTING");
        } else {
            std::snprintf(frame.main, sizeof(frame.main), "No assignment");
            std::snprintf(frame.task, sizeof(frame.task), "Waiting");
        }
        return;
    }

    std::snprintf(frame.main, sizeof(frame.main), "%.16s", status.assignment);
    if (ui.resting) {
        std::snprintf(frame.task, sizeof(frame.task), "RESTING");
    } else if (status.target_reps != 0) {
        std::snprintf(frame.task, sizeof(frame.task), "Target %u reps",
                      static_cast<unsigned>(status.target_reps));
    } else {
        std::snprintf(frame.task, sizeof(frame.task), "In progress");
    }
}

// Home page 3: what the band has counted for the current assignment, totalled
// on the band (ActivityAggregator::totalReps), so it works without a relay.
void composeReps(UiFrame &frame, const UiStatus &status, const BandUiSnapshot &ui)
{
    if (!status.hasAssignment()) {
        std::snprintf(frame.main, sizeof(frame.main), "-- reps\nNo exercise");
        std::snprintf(frame.task, sizeof(frame.task), ui.resting ? "RESTING" : "No session");
        return;
    }
    if (ui.resting) {
        std::snprintf(frame.task, sizeof(frame.task), "REST %.11s", status.assignment);
    } else {
        std::snprintf(frame.task, sizeof(frame.task), "%.16s", status.assignment);
    }

    ActivityTotals totals;
    activityServiceTotals(totals);
    if (totals.gate != RepGate::Off) {
        if (status.target_reps != 0) {
            const bool done = totals.reps >= status.target_reps;
            std::snprintf(frame.main, sizeof(frame.main), "%u / %u reps\n%s",
                          static_cast<unsigned>(totals.reps),
                          static_cast<unsigned>(status.target_reps),
                          done ? "Target hit!" : "Counting");
        } else {
            std::snprintf(frame.main, sizeof(frame.main), "%u reps\nCounting",
                          static_cast<unsigned>(totals.reps));
        }
        return;
    }
    if (totals.timed != TimedMode::None) {
        const unsigned secs = static_cast<unsigned>(totals.timed_s + 0.5f);
        const bool hold = totals.timed == TimedMode::Hold;
        std::snprintf(frame.main, sizeof(frame.main), "%u:%02u %s\n%s", secs / 60, secs % 60,
                      hold ? "hold" : "moving", hold ? "Hold still" : "Keep going");
        return;
    }
    // Mobility, or tracking "none": the band measures intensity only.
    std::snprintf(frame.main, sizeof(frame.main), "-- reps\nNot tracked");
}

void composeStatusPage(UiFrame &frame, const SensorData &data, const UiStatus &status,
                       uint32_t now_ms)
{
    char battery[8]{};
    char band[12]{};
    formatBattery(battery, sizeof(battery), data.battery);
    formatBand(band, sizeof(band), status);

    const char *participant = status.hasParticipant() ? status.participant : ui_cfg::kUnknownId;
    // Identity, participant code and signal quality have no producers yet.
    // %.5s keeps "P <code>  BT+ Wi-" inside 16 glyphs; longer codes are
    // abbreviated rather than clipped.
    // Once the server pushes the session phase (`set_block`), the third line
    // names it instead of the battery: the bar and the Sys page keep the
    // charge visible, and the phase is the glanceable item mid-session.
    // "BLK strength" is 12 glyphs, inside the 16-glyph line budget.
    if (status.hasBlock()) {
        std::snprintf(frame.main, sizeof(frame.main), "%s\nP %.5s  BT%c Wi%c\nBLK %s", band,
                      participant, status.btUp() ? '+' : '-', status.wifiUp() ? '+' : '-',
                      status.block);
    } else {
        std::snprintf(frame.main, sizeof(frame.main), "%s\nP %.5s  BT%c Wi%c\nBAT %s", band,
                      participant, status.btUp() ? '+' : '-', status.wifiUp() ? '+' : '-',
                      battery);
    }
    const bool fresh = freshFor(data.hr.updated_ms, now_ms, kHrMaxAgeMs);
    std::snprintf(frame.task, sizeof(frame.task), "HR signal: %s",
                  fresh ? contactName(data.hr.reading.contact) : ui_cfg::kUnknownNumber);
}

void composeHome(UiFrame &frame, const SensorData &data, const UiStatus &status,
                 const BandUiSnapshot &ui, uint32_t now_ms, bool ppg_ready, uint8_t page)
{
    setHint(frame, ui_cfg::kHintHome);

    switch (page % ui_cfg::kHomePageCount) {
        case 0:
            composeHeartRate(frame, data, status, ui, now_ms, ppg_ready);
            break;
        case 1:
            composeAssignment(frame, status, ui);
            break;
        case 2:
            composeReps(frame, status, ui);
            break;
        default:
            composeStatusPage(frame, data, status, now_ms);
            break;
    }
}

// ---------------------------------------------------------------------------
// Temporary screens (RPE, call/urgent)
// ---------------------------------------------------------------------------

const char *rpeWord(uint8_t value)
{
    static constexpr const char *kWords[ui_cfg::kRpeMax + 1] = {
        "",           "Very light", "Light",           "Easy",
        "Steady",     "Moderate",   "Somewhat hard",   "Hard",
        "Very hard",  "Very very hard", "Max",
    };
    return value <= ui_cfg::kRpeMax ? kWords[value] : ui_cfg::kUnknownNumber;
}

void composeRpe(UiFrame &frame, const BandUiSnapshot &ui)
{
    std::snprintf(frame.main, sizeof(frame.main), "%u\n%s",
                  static_cast<unsigned>(ui.rpe_draft), rpeWord(ui.rpe_draft));
    std::snprintf(frame.task, sizeof(frame.task), "# Rate effort");
    setHint(frame, ui_cfg::kHintRpe);
}

void composeCall(UiFrame &frame, const BandUiSnapshot &ui, uint32_t now_ms)
{
    const bool urgent = ui.request_kind == static_cast<uint8_t>(UiRequestKind::Urgent);
    std::snprintf(frame.task, sizeof(frame.task), urgent ? "# Urgent" : "# Call");

    switch (static_cast<UiRequestState>(ui.request_state)) {
        case UiRequestState::Confirm:
            std::snprintf(frame.main, sizeof(frame.main), "%s\nO to send\n< to cancel",
                          urgent ? "Urgent help?" : "Call instructor?");
            setHint(frame, ui_cfg::kHintCallConfirm);
            break;
        case UiRequestState::Sent: {
            const bool in_undo = static_cast<int32_t>(now_ms - ui.request_ms) <
                                 static_cast<int32_t>(ui_cfg::kUndoWindowMs);
            if (in_undo) {
                std::snprintf(frame.main, sizeof(frame.main), "Request sent\n< to undo");
                setHint(frame, ui_cfg::kHintCallUndo);
            } else {
                std::snprintf(frame.main, sizeof(frame.main), "Request sent\nWaiting...");
                setHint(frame, ui_cfg::kHintCallSent);
            }
            break;
        }
        case UiRequestState::Acknowledged:
            // The server ack confirms delivery to the server, not that a human
            // saw it. Keep the copy honest until a real instructor ack exists.
            std::snprintf(frame.main, sizeof(frame.main), urgent ? "Urgent sent\nDelivered"
                                                                 : "Request sent\nDelivered");
            setHint(frame, ui_cfg::kHintCallDone);
            break;
        case UiRequestState::Failed:
            std::snprintf(frame.main, sizeof(frame.main), "Failed\nNo link");
            setHint(frame, ui_cfg::kHintCallFailed);
            break;
        case UiRequestState::Idle:
            std::snprintf(frame.main, sizeof(frame.main), "Ready");
            setHint(frame, ui_cfg::kHintCallConfirm);
            break;
    }
}

// Full-screen inverted alert. The alert itself owns the body; the normal screen
// resumes as soon as it is dismissed or its condition clears.
void composeAlert(UiFrame &frame, const BandUiSnapshot &ui, const SensorData &data,
                  const UiStatus &status, uint32_t now_ms)
{
    frame.inverted = true;
    setHint(frame, ui_cfg::kHintAlert);

    switch (static_cast<UiAlert>(ui.alert)) {
        case UiAlert::HelpHandled:
            std::snprintf(frame.task, sizeof(frame.task), "# Help confirmed");
            std::snprintf(frame.main, sizeof(frame.main), "Help on the way");
            break;

        case UiAlert::Assignment:
            std::snprintf(frame.task, sizeof(frame.task), "# New assignment");
            if (status.hasAssignment()) {
                if (status.target_reps != 0) {
                    std::snprintf(frame.main, sizeof(frame.main), "%.16s\n%u reps",
                                  status.assignment,
                                  static_cast<unsigned>(status.target_reps));
                } else {
                    std::snprintf(frame.main, sizeof(frame.main), "%.16s", status.assignment);
                }
            } else {
                std::snprintf(frame.main, sizeof(frame.main), "New assignment");
            }
            break;

        case UiAlert::AboveZone: {
            const bool fresh = SensorStore::hrFresh(data.hr, now_ms, kHrMaxAgeMs);
            if (fresh) {
                std::snprintf(frame.main, sizeof(frame.main), "Slow down\n%u bpm",
                              static_cast<unsigned>(data.hr.reading.bpm));
            } else {
                std::snprintf(frame.main, sizeof(frame.main), "Slow down\n%s bpm",
                              ui_cfg::kUnknownNumber);
            }
            std::snprintf(frame.task, sizeof(frame.task), "Above zone");
            break;
        }

        case UiAlert::LinkLost:
            std::snprintf(frame.main, sizeof(frame.main), "No link\nBuffering data");
            std::snprintf(frame.task, sizeof(frame.task), "Check phone");
            break;

        case UiAlert::LowBattery:
            if (data.battery.percent >= 0) {
                std::snprintf(frame.main, sizeof(frame.main), "Low battery\n%d%%",
                              static_cast<int>(data.battery.percent));
            } else {
                std::snprintf(frame.main, sizeof(frame.main), "Low battery");
            }
            std::snprintf(frame.task, sizeof(frame.task), "Charge soon");
            break;

        case UiAlert::SignalWeak:
            std::snprintf(frame.main, sizeof(frame.main), "Signal weak\nRe-seat sensor");
            std::snprintf(frame.task, sizeof(frame.task), "Poor contact");
            break;

        case UiAlert::None:
            break;
    }
}

// ---------------------------------------------------------------------------
// Menu and its sub-screens
// ---------------------------------------------------------------------------

void composeMenu(UiFrame &frame, const BandUiSnapshot &ui)
{
    RowList rows;
    rows.addf(" Rate effort");
    rows.addf(" Resting: %s", ui.resting ? "On" : "Off");
    rows.addf(" Call instr.");
    rows.addf(" Connection");
    rows.addf(" Settings");
    rows.addf(" About");
    rows.addf(" Diagnostics");

    writeRows(frame, rows, ui.list_index, ui.list_top);
    std::snprintf(frame.task, sizeof(frame.task), "# Menu");
    setHint(frame, ui_cfg::kHintList);
}

void composeConnection(UiFrame &frame, const BandUiSnapshot &ui, const UiStatus &status)
{
    char band[12]{};
    formatBand(band, sizeof(band), status);

    RowList rows;
    rows.addf(" %s", band);
    rows.addf(" BT %c", status.btUp() ? '+' : '-');
    // The peer and the pairing stack have no producer yet.
    rows.addf(" Peer %s", ui_cfg::kUnknownId);
    rows.addf(" Re-pair %s", ui_cfg::kNotAvailable);

    writeRows(frame, rows, ui.list_index, ui.list_top);
    std::snprintf(frame.task, sizeof(frame.task), "# Connection");
    setHint(frame, ui_cfg::kHintList);
}

void composeSettings(UiFrame &frame, const BandUiSnapshot &ui)
{
    RowList rows;
    rows.addf(" Buzzer: %s", ui.buzzer_on ? "On" : "Off");
    // OLED brightness is the SSD1306 contrast register; there is no backlight.
    rows.addf(" Bright: %s", ui_cfg::kBrightnessNames[ui.brightness % kUiBrightnessLevels]);

    writeRows(frame, rows, ui.list_index, ui.list_top);
    std::snprintf(frame.task, sizeof(frame.task), "# Settings");
    setHint(frame, ui_cfg::kHintList);
}

void composeAbout(UiFrame &frame, const UiStatus &status)
{
    char band[12]{};
    formatBand(band, sizeof(band), status);

    const esp_app_desc_t *app = esp_app_get_description();
    const char *version = (app != nullptr && app->version[0] != '\0')
                              ? app->version
                              : ui_cfg::kUnknownNumber;

    std::snprintf(frame.main, sizeof(frame.main), "MacroBand\n%s\n%s", version, band);
    std::snprintf(frame.task, sizeof(frame.task), "# About");
    setHint(frame, ui_cfg::kHintAbout);
}

// ---------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------

void buildImuRows(RowList &rows, const SensorData &data, uint32_t now_ms, bool imu_ready)
{
    const bool ok = imu_ready && data.imu.sample.valid &&
                    freshFor(data.imu.updated_ms, now_ms, kImuMaxAgeMs);
    const ImuSample &sample = data.imu.sample;

    char yaw[8]{};
    char roll[8]{};
    char pitch[8]{};
    char temperature[8]{};
    char temperature_value[12]{};
    char calibration[12]{};

    if (ok) {
        std::snprintf(yaw, sizeof(yaw), "%.0f", static_cast<double>(sample.yaw));
        std::snprintf(roll, sizeof(roll), "%.0f", static_cast<double>(sample.roll));
        std::snprintf(pitch, sizeof(pitch), "%.0f", static_cast<double>(sample.pitch));
        std::snprintf(temperature, sizeof(temperature), "%.0f",
                      static_cast<double>(sample.temperature));
        std::snprintf(calibration, sizeof(calibration), "%u/%u/%u",
                      static_cast<unsigned>(sample.calib_sys),
                      static_cast<unsigned>(sample.calib_gyro),
                      static_cast<unsigned>(sample.calib_accel));
    } else {
        std::snprintf(yaw, sizeof(yaw), "%s", ui_cfg::kUnknownNumber);
        std::snprintf(roll, sizeof(roll), "%s", ui_cfg::kUnknownNumber);
        std::snprintf(pitch, sizeof(pitch), "%s", ui_cfg::kUnknownNumber);
        std::snprintf(temperature, sizeof(temperature), "%s", ui_cfg::kUnknownNumber);
        std::snprintf(calibration, sizeof(calibration), "%s", ui_cfg::kUnknownNumber);
    }

    std::snprintf(temperature_value, sizeof(temperature_value), "%sC", temperature);

    addValueRow(rows, "Yaw", yaw);
    addValueRow(rows, "Roll", roll);
    addValueRow(rows, "Pitch", pitch);
    addValueRow(rows, "Temp", temperature_value);
    addValueRow(rows, "Cal", calibration);
}

void buildOximeterRows(RowList &rows, const SensorData &data, uint32_t now_ms, bool ppg_ready)
{
    const bool hr_fresh = freshFor(data.hr.updated_ms, now_ms, kHrMaxAgeMs);
    const bool bpm_ok = SensorStore::hrFresh(data.hr, now_ms, kHrMaxAgeMs);
    const bool ppg_ok = ppg_ready && freshFor(data.ppg.updated_ms, now_ms, kPpgMaxAgeMs);

    char bpm[8]{};
    char ir[12]{};
    char perfusion[8]{};
    const char *contact = ui_cfg::kUnknownNumber;

    if (bpm_ok) {
        std::snprintf(bpm, sizeof(bpm), "%u", static_cast<unsigned>(data.hr.reading.bpm));
    } else {
        std::snprintf(bpm, sizeof(bpm), "%s", ui_cfg::kUnknownNumber);
    }

    if (hr_fresh) {
        contact = contactName(data.hr.reading.contact);
        std::snprintf(perfusion, sizeof(perfusion), "%u.%u%%",
                      static_cast<unsigned>(data.hr.reading.perfusion_permille / 10),
                      static_cast<unsigned>(data.hr.reading.perfusion_permille % 10));
    } else {
        std::snprintf(perfusion, sizeof(perfusion), "%s", ui_cfg::kUnknownNumber);
    }

    if (ppg_ok) {
        std::snprintf(ir, sizeof(ir), "%lu",
                      static_cast<unsigned long>(data.ppg.reading.ir));
    } else {
        std::snprintf(ir, sizeof(ir), "%s", ui_cfg::kUnknownNumber);
    }

    addValueRow(rows, "BPM", bpm);
    addValueRow(rows, "IR", ir);
    addValueRow(rows, "Contact", contact);
    addValueRow(rows, "PI", perfusion);
}

void buildLedRows(RowList &rows)
{
    static constexpr const char *kPatterns[kUiLedPatternCount] = {
        "Alt",
        "Strobe",
        "Solid",
        "Off",
    };
    for (const char *pattern : kPatterns) {
        rows.addf(" %s", pattern);
    }
}

// Quality scores are 0..1; the page shows two digits, so 1.0 reads as 99
// rather than borrowing a third column the list does not have.
uint8_t qualityPercent(float score)
{
    if (!(score > 0.0f)) {  // also catches NaN
        return 0;
    }
    if (score > 1.0f) {
        score = 1.0f;
    }
    return static_cast<uint8_t>(score * 99.0f + 0.5f);
}

// Short enough for the value column: the list width is 15 characters.
const char *repGateName(RepGate gate)
{
    switch (gate) {
        case RepGate::Off: return "Off";
        case RepGate::LowerBody: return "Lower";
        case RepGate::UpperBody: return "Upper";
        case RepGate::Generic: return "Gen";
    }
    return ui_cfg::kUnknownNumber;
}

// The last closed 5 s window: the same numbers the frame carries, so this page
// answers "what did the server just get" rather than "what is the filter doing".
// `Qual` is consistency/RoM/smoothness in the frame's order; it stays `--` while
// §6.4 withholds the object, which is usually "no baseline yet" on a first set.
void buildActivityRows(RowList &rows, const ActivitySnapshot &snapshot)
{
    char intensity[8]{};
    char active[8]{};
    char reps[8]{};
    char quality[12]{};
    char timed[8]{};
    const char *worn = ui_cfg::kUnknownNumber;
    const char *gate = ui_cfg::kUnknownNumber;

    // A window measured off the body suppresses its metrics on the wire
    // (ACTIVITY_SCORING §4.3), so this page must not show them either.
    if (snapshot.valid && snapshot.window.worn) {
        const ActivityWindow &w = snapshot.window;
        worn = "+";
        gate = repGateName(snapshot.gate);
        std::snprintf(intensity, sizeof(intensity), "%.2f", static_cast<double>(w.intensity));
        std::snprintf(active, sizeof(active), "%.2f",
                      static_cast<double>(w.active_fraction));
        std::snprintf(reps, sizeof(reps), "%u", static_cast<unsigned>(w.reps));
        if (w.has_timed) {
            std::snprintf(timed, sizeof(timed), "%.1fs", static_cast<double>(w.timed_s));
        } else {
            std::snprintf(timed, sizeof(timed), "%s", ui_cfg::kUnknownNumber);
        }
        if (w.has_quality) {
            std::snprintf(quality, sizeof(quality), "%02u/%02u/%02u",
                          static_cast<unsigned>(qualityPercent(w.quality.consistency)),
                          static_cast<unsigned>(qualityPercent(w.quality.rom)),
                          static_cast<unsigned>(qualityPercent(w.quality.smoothness)));
        } else {
            std::snprintf(quality, sizeof(quality), "%s", ui_cfg::kUnknownNumber);
        }
    } else if (snapshot.valid) {
        worn = "-";
        gate = repGateName(snapshot.gate);
    }

    if (intensity[0] == '\0') {
        std::snprintf(intensity, sizeof(intensity), "%s", ui_cfg::kUnknownNumber);
        std::snprintf(active, sizeof(active), "%s", ui_cfg::kUnknownNumber);
        std::snprintf(reps, sizeof(reps), "%s", ui_cfg::kUnknownNumber);
        std::snprintf(quality, sizeof(quality), "%s", ui_cfg::kUnknownNumber);
        std::snprintf(timed, sizeof(timed), "%s", ui_cfg::kUnknownNumber);
    }

    addValueRow(rows, "Worn", worn);
    addValueRow(rows, "Int", intensity);
    addValueRow(rows, "Active", active);
    addValueRow(rows, "Reps", reps);
    addValueRow(rows, "Time", timed);
    addValueRow(rows, "Qual", quality);
    addValueRow(rows, "Gate", gate);
}

// Which transport set the clock for this boot, or `--` before the first sync.
const char *timeSourceName(TimeSource source)
{
    switch (source) {
        case TimeSource::Wifi: return "Wi-Fi";
        case TimeSource::Ble: return "BLE";
        case TimeSource::None: break;
    }
    return ui_cfg::kUnknownNumber;
}

// Everything the status bar hides or cannot fit: the battery stays visible here
// even when it is unknown, and the clock row shows whether time is synced.
void buildSystemRows(RowList &rows, const SensorData &data, const UiStatus &status,
                     uint64_t epoch_ms, TimeSource source)
{
    char battery[8]{};
    char clock[8]{};
    char zone[16]{};
    char ack[12]{};
    formatBattery(battery, sizeof(battery), data.battery);
    formatClock(clock, sizeof(clock), epoch_ms);
    timeZoneFormatOffset(zone, sizeof(zone));
    if (status.last_ack_seq >= 0) {
        std::snprintf(ack, sizeof(ack), "%ld", static_cast<long>(status.last_ack_seq));
    } else {
        std::snprintf(ack, sizeof(ack), "%s", ui_cfg::kUnknownNumber);
    }

    addValueRow(rows, "BAT", battery);
    addValueRow(rows, "BLE", status.btUp() ? "+" : "-");
    addValueRow(rows, "Wi-Fi", status.wifiUp() ? "+" : "-");
    addValueRow(rows, "Clock", clock);
    addValueRow(rows, "CLK Src", timeSourceName(source));
    addValueRow(rows, "TZ", zone);
    addValueRow(rows, "ACK", ack);
}

void composeDiagnostics(UiFrame &frame, const BandUiSnapshot &ui, const SensorData &data,
                        const UiStatus &status, uint32_t now_ms, uint64_t epoch_ms,
                        TimeSource time_source, bool imu_ready, bool ppg_ready)
{
    const uint8_t page = static_cast<uint8_t>(ui.diag_page % kUiDiagPageCount);
    RowList rows;

    switch (static_cast<UiDiagPage>(page)) {
        case UiDiagPage::Imu:
            buildImuRows(rows, data, now_ms, imu_ready);
            break;
        case UiDiagPage::Oximeter:
            buildOximeterRows(rows, data, now_ms, ppg_ready);
            break;
        case UiDiagPage::LedTest:
            buildLedRows(rows);
            break;
        case UiDiagPage::System:
            buildSystemRows(rows, data, status, epoch_ms, time_source);
            break;
        case UiDiagPage::Activity: {
            ActivitySnapshot snapshot;
            (void)activityServicePeek(snapshot);
            buildActivityRows(rows, snapshot);
            break;
        }
    }

    writeRows(frame, rows, ui.list_index, ui.list_top);

    // The task line carries the page identity, which the rows cannot show.
    static constexpr const char *kPageNames[kUiDiagPageCount] = {"# IMU", "# Oxy", "# LED",
                                                                 "# Sys", "# Act"};
    if (static_cast<UiDiagPage>(page) == UiDiagPage::LedTest) {
        static constexpr const char *kPatterns[kUiLedPatternCount] = {
            "Alt", "Strobe", "Solid", "Off",
        };
        std::snprintf(frame.task, sizeof(frame.task), "%s %u/%u %s", kPageNames[page],
                      static_cast<unsigned>(page + 1), static_cast<unsigned>(kUiDiagPageCount),
                      kPatterns[ui.led_pattern % kUiLedPatternCount]);
    } else {
        std::snprintf(frame.task, sizeof(frame.task), "%s %u/%u", kPageNames[page],
                      static_cast<unsigned>(page + 1), static_cast<unsigned>(kUiDiagPageCount));
    }
    setHint(frame, ui_cfg::kHintDiag);
}

}  // namespace

void composeScreen(void *ctx, UiFrame &frame)
{
    auto *screen = static_cast<ScreenContext *>(ctx);
    if (screen == nullptr || screen->store == nullptr || screen->ui == nullptr) {
        std::snprintf(frame.main, sizeof(frame.main), "MacroBand");
        return;
    }

    // Take atomic snapshots first, then sample `now` so preemption by
    // sensor_task or app_task cannot make timestamps look newer than `now`.
    const BandUiSnapshot ui = screen->ui->snapshot();
    // Asleep: turn the panel off and leave every region empty so the labels
    // clear once. Waking repaints because the composed content differs again.
    if (ui.asleep) {
        frame.asleep = true;
        frame.dim = true;
        return;
    }

    const SensorData data = screen->store->snapshot();
    const UiStatus status = uiStatusSnapshot();
    const uint32_t now = nowMs();
    const uint64_t epoch_ms = screen->time != nullptr ? screen->time->epochMs() : 0;
    const TimeSource time_source =
        screen->time != nullptr ? screen->time->source() : TimeSource::None;

    // The driver draws the bar over the hint line while a button is held.
    frame.hold_percent = ui.hold_percent;
    frame.dim = ui.dimmed;
    frame.contrast = ui_cfg::kBrightnessContrast[ui.brightness % kUiBrightnessLevels];

    composeStatusBar(frame, data, status, epoch_ms, screen->time != nullptr, now);

    // An alert owns the whole body and inverts the frame. It outranks every
    // normal screen until O dismisses it or its condition clears.
    if (ui.alert != static_cast<uint8_t>(UiAlert::None)) {
        composeAlert(frame, ui, data, status, now);
        return;
    }

    switch (static_cast<UiScreen>(ui.screen)) {
        case UiScreen::Home:
            composeHome(frame, data, status, ui, now, screen->ppg_ready, ui.home_page);
            break;
        case UiScreen::Menu:
            composeMenu(frame, ui);
            break;
        case UiScreen::Connection:
            composeConnection(frame, ui, status);
            break;
        case UiScreen::Settings:
            composeSettings(frame, ui);
            break;
        case UiScreen::About:
            composeAbout(frame, status);
            break;
        case UiScreen::Diagnostics:
            composeDiagnostics(frame, ui, data, status, now, epoch_ms, time_source,
                               screen->imu_ready, screen->ppg_ready);
            break;
        case UiScreen::Rpe:
            composeRpe(frame, ui);
            break;
        case UiScreen::Call:
            composeCall(frame, ui, now);
            break;
    }

    // Make screen lock unmistakable so a locked band never looks frozen.
    if (ui.locked) {
        setHint(frame, ui_cfg::kHintLocked);
    }
}

}  // namespace band
