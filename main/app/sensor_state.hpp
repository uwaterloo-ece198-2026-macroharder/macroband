#pragma once

#include <cstdint>

#include "drivers/bno055.hpp"
#include "freertos/FreeRTOS.h"

namespace band {

// Shared sensor state for the whole firmware.
//
// Ownership:
//   - sensor_task is the ONLY writer of every group below.
//   - Every other task reads through SensorStore::snapshot(), which returns a
//     value. A reference to a locked field must never escape this API: holding
//     one across I2C, LVGL, or logging is exactly how a sensor read stalls.
//   - ISRs never touch this state. They only post an event / notify a task.
//
// This store is the observable state (UI, app decisions, telemetry). It is NOT
// the measurement pipeline: WindowAggregator keeps its own accumulators and
// builds frames from those, so a frame can never be assembled from a torn
// cross-group snapshot.

enum class ContactState : uint8_t {
    None = 0,  // no finger/bicep contact
    Weak,      // signal present but below the perfusion threshold
    Good,
};

struct PpgReading {
    uint32_t red = 0;
    uint32_t ir = 0;
};

struct HrReading {
    uint16_t bpm = 0;  // 0 means "no valid reading"; omit from the frame
    // Pulse strength of the drift-removed IR signal in tenths of a percent
    // (perfusion index, see core/ppg_signal). A contact-quality signal, not
    // SpO2.
    uint16_t perfusion_permille = 0;
    ContactState contact = ContactState::None;
};

struct ImuState {
    ImuSample sample{};
    uint32_t updated_ms = 0;  // 0 = never read
};

struct PpgState {
    PpgReading reading{};
    uint32_t updated_ms = 0;
    // Recent pulse-trace values (core/ppg_signal PulseTrace, offset to stay
    // positive) for the heart-rate page plot, one per PPG sample, oldest
    // first. `ir_hist_count` caps the valid prefix; the composer scales over
    // it (see core/plot.hpp), so the plot always spans its own window.
    // Size = kIrPlotWindowMs / kIrHistoryPushMs (asserted in sensor_state.cpp).
    static constexpr size_t kIrHistoryLen = 64;
    uint32_t ir_hist[kIrHistoryLen]{};
    uint8_t ir_hist_count = 0;
    // Bit i set: the beat detector fired at ir_hist[i].
    uint64_t ir_hist_beats = 0;
};

struct HrState {
    HrReading reading{};
    uint32_t updated_ms = 0;  // last time the algorithm produced a value
};

struct BatteryState {
    int8_t percent = -1;  // -1 = unknown
    uint32_t updated_ms = 0;
};

// Plain POD copy of the whole store. Small (a few hundred bytes with the IR
// history), safe to hold for as long as a reader likes.
struct SensorData {
    ImuState imu;
    PpgState ppg;
    HrState hr;
    BatteryState battery;
};

// Wrap-safe staleness check. `updated_ms == 0` means the group was never
// written, which is always stale. Using signed difference also handles the
// benign preemption case where higher-priority sensor_task stamps updated_ms
// slightly after a consumer captured now_ms.
inline bool freshFor(uint32_t updated_ms, uint32_t now_ms, uint32_t max_age_ms)
{
    return updated_ms != 0 &&
           static_cast<int32_t>(now_ms - updated_ms) <= static_cast<int32_t>(max_age_ms);
}

// One small POD group behind its own portMUX.
//
// A per-field lock is correct here because the groups are written at very
// different rates (IMU 25 Hz, PPG 25 Hz, HR 1 Hz, battery ~0.02 Hz) and read by
// different tasks. A single store-wide lock would make a 1 Hz HR update wait on
// an IMU copy, and vice versa, for no benefit.
//
// Rules for the callback:
//   - trivial only: assign or read a few fields;
//   - never take another LockedField inside it (no nesting);
//   - no allocation, I2C, LVGL, logging, or blocking.
template <typename T>
class LockedField {
public:
    void set(const T &value)
    {
        portENTER_CRITICAL(&mux_);
        value_ = value;
        portEXIT_CRITICAL(&mux_);
    }

    T get() const
    {
        portENTER_CRITICAL(&mux_);
        const T copy = value_;
        portEXIT_CRITICAL(&mux_);
        return copy;
    }

    template <typename Fn>
    void update(Fn &&fn)
    {
        portENTER_CRITICAL(&mux_);
        fn(value_);
        portEXIT_CRITICAL(&mux_);
    }

private:
    mutable portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
    T value_{};
};

class SensorStore {
public:
    SensorStore() = default;

    SensorStore(const SensorStore &) = delete;
    SensorStore &operator=(const SensorStore &) = delete;

    // sensor_task only. Timestamps come from the caller so this layer never
    // mixes esp_timer and FreeRTOS ticks.
    void setImu(const ImuSample &sample, uint32_t now_ms);
    void setPpg(const PpgReading &reading, uint32_t now_ms);
    // Record one plot value per PPG sample, with its beat mark; drops the
    // oldest entry once full.
    void pushIrHistory(uint32_t value, bool beat);
    void setHr(const HrReading &reading, uint32_t now_ms);

    // Contact lost: stamp the group and clear the value, so readers see "no
    // reading" instead of a BPM that never expires.
    void clearHr(uint32_t now_ms);

    void setBattery(int8_t percent, uint32_t now_ms);

    // Any task. Each group is copied under its own lock, so the result is
    // consistent per group but not atomic across groups. That is enough for
    // display and logging; frames come from the aggregator, not from here.
    SensorData snapshot() const;

    // The only validity rule for HR: fresh, non-zero, and in contact. Use this
    // before putting `hr` in a frame or on a screen.
    static bool hrFresh(const HrState &state, uint32_t now_ms, uint32_t max_age_ms)
    {
        return freshFor(state.updated_ms, now_ms, max_age_ms) &&
               state.reading.bpm > 0 &&
               state.reading.contact != ContactState::None;
    }

private:
    LockedField<ImuState> imu_;
    LockedField<PpgState> ppg_;
    LockedField<HrState> hr_;
    LockedField<BatteryState> battery_;
};

}  // namespace band
