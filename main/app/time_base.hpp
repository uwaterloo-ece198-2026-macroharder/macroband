#pragma once

#include <cstdint>

#include "core/clock.hpp"
#include "esp_err.h"

namespace band {

// ESP-facing glue for core::Clock. It supplies the monotonic counter, draws the
// boot id from the hardware RNG, and keeps the system clock plausible before
// the first server sync so TLS certificate validation can succeed.
//
// Ownership: one instance, created in app_main, passed by reference to the
// network task and the frame builder. All methods are task-safe because they
// only touch this object from the calling task; call syncToServer()/tick()
// from one task only (the network task).
class TimeBase {
public:
    // Generates the boot id and bootstraps the system clock from the build
    // timestamp. Call once, early, before Wi-Fi starts.
    esp_err_t init();

    uint64_t bootId() const { return clock_.bootId(); }
    bool synced() const { return clock_.synced(); }
    uint32_t lastRttMs() const { return clock_.lastRttMs(); }

    // 0 until the first server sync: frames must not be produced before this
    // returns non-zero.
    uint64_t epochMs() const { return clock_.epochMs(monoUs()); }
    uint64_t monoMs() const { return monoUs() / 1000; }

    // Feed a server time sample (`GET /api/time`, `welcome`, or `ack`). Also
    // moves the system clock when the timeline steps, so TLS and log
    // timestamps follow the server. `mono_us` is the monotonic time at which
    // the sample was taken; 0 means "now".
    Clock::Sync syncToServer(uint64_t server_epoch_ms, uint32_t rtt_ms, uint64_t mono_us = 0);

    // Consume a pending slew. Call about once a second.
    void tick();

    static uint64_t monoUs();

private:
    void bootstrapSystemClock();
    void applySystemClock();

    Clock clock_;
};

}  // namespace band
