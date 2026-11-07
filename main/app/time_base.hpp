#pragma once

#include <cstdint>

#include "core/clock.hpp"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

namespace band {

// Which transport set the clock for this boot. The first accepted sample owns
// the clock; a sample from the other transport is rejected, so Wi-Fi and BLE
// can never override each other. The owning transport may still refresh it.
enum class TimeSource : uint8_t { None = 0, Wifi, Ble };

// ESP-facing glue for core::Clock. It supplies the monotonic counter, draws the
// boot id from the hardware RNG, and keeps the system clock plausible before
// the first server sync so TLS certificate validation can succeed.
//
// Ownership: one instance, created in app_main and shared by reference. One
// task per build writes the clock (the NimBLE host task in relay builds,
// net_task with Wi-Fi); app_task drives the slew and the frame builder reads
// timestamps from another task, so access is serialized here.
class TimeBase {
public:
    // Generates the boot id and bootstraps the system clock from the build
    // timestamp. Call once, early, before any task touches the clock.
    esp_err_t init();

    // Immutable after init(); readable from any task.
    uint64_t bootId() const { return clock_.bootId(); }

    bool synced() const;
    uint32_t lastRttMs() const;
    // TimeSource::None until the first accepted sample.
    TimeSource source() const;

    // 0 until the first server sync: frames must not be produced before this
    // returns non-zero.
    uint64_t epochMs() const;
    uint64_t monoMs() const { return monoUs() / 1000; }

    // Feed a server time sample (`GET /api/time`, SNTP, or the BLE `time`
    // characteristic). Also moves the system clock when the timeline steps, so
    // TLS and log timestamps follow the server. `mono_us` is the monotonic time
    // at which the sample was taken; 0 means "now". Samples from a transport
    // other than the one that first synced the clock are rejected.
    Clock::Sync syncToServer(uint64_t server_epoch_ms, uint32_t rtt_ms, TimeSource source,
                             uint64_t mono_us = 0);

    // Consume a pending slew. Called from app_task, which runs in every build.
    void tick();

    static uint64_t monoUs();

private:
    void bootstrapSystemClock();
    void applySystemClock(uint64_t epoch_ms);

    mutable portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    Clock clock_;
    TimeSource source_ = TimeSource::None;
};

}  // namespace band
