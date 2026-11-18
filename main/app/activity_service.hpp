#pragma once

#include <cstdint>

#include "core/activity.hpp"
#include "drivers/bno055.hpp"

namespace band {

// One closed window plus the state the frame builder needs to decide what to
// emit. `valid == false` before the first window closes.
struct ActivitySnapshot {
    ActivityWindow window{};
    RepGate gate = RepGate::Off;
    bool valid = false;
};

// RTOS glue between sensor_task, the BLE host task and the activity aggregator
// (docs/ACTIVITY_SCORING.md §9). The aggregator itself is pure logic in
// core/activity; this file owns the single instance, serialises access to it
// (sensor_task writes at 25 Hz, the BLE host task reads and reassigns), and
// persists the per-exercise quality baseline in NVS so a returning participant
// is measured against their own good reps.
void activityServiceInit();

// sensor_task, every successful IMU read.
void activityServiceOnImu(const ImuSample &sample, uint32_t now_ms);

// sensor_task, whenever the PPG contact state changes meaningfully.
void activityServiceSetHrContact(bool good);

// Cut the open window at `now_ms` and copy the result. Called once per frame,
// so every frame carries exactly one window. Returns false before the first
// window holds enough samples to describe.
bool activityServiceSnapshot(ActivitySnapshot &out, uint32_t now_ms);

// Copy the last closed window without cutting a new one, for the Diagnostics
// page. The frame builder owns the cut: calling `activityServiceSnapshot()`
// from the UI thread would hand the next frame a truncated window and drop
// reps. Returns false before the first window closes.
bool activityServicePeek(ActivitySnapshot &out);

// Running totals for the current assignment, for the Home reps page. Unlike
// activityServicePeek() these update every window, with or without a relay.
struct ActivityTotals {
    RepGate gate = RepGate::Off;
    TimedMode timed = TimedMode::None;
    uint16_t reps = 0;
    float timed_s = 0.0f;
};
void activityServiceTotals(ActivityTotals &out);

// New assignment from `set_exercise` (protocol §3.2). Any argument may be null;
// an empty exercise turns rep counting off, and `tracking` (reps/hold/timed/none)
// overrides the category's default. Persists the outgoing exercise's baseline
// and restores the incoming one.
void activityServiceSetAssignment(const char *exercise, const char *category,
                                  const char *tracking = nullptr);

}  // namespace band
