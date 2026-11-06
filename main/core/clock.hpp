#pragma once

#include <cstdint>

namespace band {

// Monotonic-to-epoch mapping for frame timestamps, plus the per-boot session
// id that makes (device, boot_id, seq) unique.
//
// The local counter is supplied by the caller on every call, so this class has
// no ESP-IDF dependency and runs unchanged on the host.
//
// Two rules it exists to enforce, both from the data protocol:
//   - never produce a frame before the clock is synced (epochMs() == 0);
//   - never let a clock correction move the timeline backwards, so a small
//     correction is slewed and only a large one steps.
class Clock {
public:
    struct Sync {
        bool accepted = false;  // sample was usable at all
        bool stepped = false;   // already-synced timeline jumped (window reset)
        // Correction relative to the previous offset. Clamped to int32 because
        // a first fix differs by about 1.8e12 ms.
        int32_t delta_ms = 0;
    };

    // Two RNG words in, one 63-bit id out (protocol §2.5). 0 is remapped to 1
    // so "no boot id" can stay a distinct state later.
    static uint64_t bootIdFrom(uint64_t random64);

    void init(uint64_t boot_id);

    uint64_t bootId() const { return boot_id_; }
    bool synced() const { return synced_; }
    uint32_t lastRttMs() const { return last_rtt_ms_; }

    // Local monotonic milliseconds, whatever the sync state.
    static uint64_t monoMs(uint64_t mono_us) { return mono_us / 1000; }

    // Epoch milliseconds, or 0 while unsynced. Callers gate frame production
    // on this being non-zero rather than on a separate flag.
    uint64_t epochMs(uint64_t mono_us) const;

    // Apply a server time sample taken at `mono_us`. The server's stamp was
    // made somewhere inside the round trip, so half the RTT is added; samples
    // with a round trip above kMaxRttMs are discarded.
    Sync syncTo(uint64_t server_epoch_ms, uint32_t rtt_ms, uint64_t mono_us);

    // Consume a pending slew. Call about once a second; the correction rate is
    // kSlewMsPerSec so window boundaries drift slowly instead of jumping.
    void tick(uint64_t mono_us);

    // Remaining correction in ms (0 when converged). Useful for telemetry.
    int64_t slewRemainingMs() const { return target_offset_ms_ - offset_ms_; }

private:
    static constexpr int64_t kStepThresholdMs = 1000;
    static constexpr int64_t kSlewMsPerSec = 20;
    static constexpr uint32_t kMaxRttMs = 2000;

    uint64_t boot_id_ = 0;
    int64_t offset_ms_ = 0;         // applied: epoch = mono + offset
    int64_t target_offset_ms_ = 0;  // what the last accepted sample implies
    uint32_t last_rtt_ms_ = 0;
    bool synced_ = false;
    bool tick_started_ = false;
    int64_t last_tick_ms_ = 0;
};

}  // namespace band
