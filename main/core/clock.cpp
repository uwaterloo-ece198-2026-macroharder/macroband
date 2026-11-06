#include "core/clock.hpp"

namespace band {
namespace {

constexpr uint64_t kBootIdMask = 0x7FFF'FFFF'FFFF'FFFFull;

int32_t clampToInt32(int64_t value)
{
    if (value > INT32_MAX) {
        return INT32_MAX;
    }
    if (value < INT32_MIN) {
        return INT32_MIN;
    }
    return static_cast<int32_t>(value);
}

}  // namespace

uint64_t Clock::bootIdFrom(uint64_t random64)
{
    const uint64_t id = random64 & kBootIdMask;
    return id == 0 ? 1 : id;
}

void Clock::init(uint64_t boot_id)
{
    boot_id_ = boot_id;
    offset_ms_ = 0;
    target_offset_ms_ = 0;
    last_rtt_ms_ = 0;
    synced_ = false;
    tick_started_ = false;
    last_tick_ms_ = 0;
}

uint64_t Clock::epochMs(uint64_t mono_us) const
{
    if (!synced_) {
        return 0;
    }
    return static_cast<uint64_t>(static_cast<int64_t>(mono_us / 1000) + offset_ms_);
}

Clock::Sync Clock::syncTo(uint64_t server_epoch_ms, uint32_t rtt_ms, uint64_t mono_us)
{
    Sync out{};

    // A slow round trip cannot bound the error, so the sample is worse than no
    // sample: the RTT could hide seconds of clock difference.
    if (rtt_ms > kMaxRttMs) {
        return out;
    }

    const int64_t server_at_now = static_cast<int64_t>(server_epoch_ms) +
                                  static_cast<int64_t>(rtt_ms / 2);
    const int64_t local_mono_ms = static_cast<int64_t>(mono_us / 1000);
    const int64_t target = server_at_now - local_mono_ms;
    const int64_t delta = target - offset_ms_;

    out.accepted = true;
    out.delta_ms = clampToInt32(delta);
    last_rtt_ms_ = rtt_ms;

    const bool was_synced = synced_;
    if (!was_synced || delta > kStepThresholdMs || delta < -kStepThresholdMs) {
        // First fix, or a correction too large to hide: move the timeline.
        // The frame builder restarts its window when `stepped` is set.
        offset_ms_ = target;
        target_offset_ms_ = target;
        synced_ = true;
        out.stepped = was_synced;
        return out;
    }

    // Small correction: keep the current offset and let tick() converge.
    target_offset_ms_ = target;
    return out;
}

void Clock::tick(uint64_t mono_us)
{
    if (!synced_) {
        return;
    }

    const int64_t now_ms = static_cast<int64_t>(mono_us / 1000);
    if (!tick_started_) {
        tick_started_ = true;
        last_tick_ms_ = now_ms;
        return;
    }

    int64_t elapsed_ms = now_ms - last_tick_ms_;
    if (elapsed_ms <= 0) {
        return;
    }
    // A long gap (logging, a stall) must not turn into a jump.
    if (elapsed_ms > 1000) {
        elapsed_ms = 1000;
    }

    const int64_t diff = target_offset_ms_ - offset_ms_;
    if (diff == 0) {
        last_tick_ms_ = now_ms;
        return;
    }

    const int64_t max_move = (kSlewMsPerSec * elapsed_ms) / 1000;
    if (max_move <= 0) {
        // Sub-millisecond step: leave last_tick_ms_ alone so the next call
        // accumulates instead of losing this interval.
        return;
    }
    last_tick_ms_ = now_ms;

    if (diff > 0) {
        offset_ms_ += (diff < max_move ? diff : max_move);
    } else {
        offset_ms_ -= (-diff < max_move ? -diff : max_move);
    }
}

}  // namespace band
