#include "app/time_base.hpp"

#include <sys/time.h>
#include <time.h>

#include <cstdint>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

namespace band {
namespace {

constexpr const char *TAG = "TIME";

// Used when the build timestamp cannot be parsed. Any plausible date works:
// it only has to satisfy certificate validity until the first server sync.
constexpr uint64_t kFallbackEpochMs = 1'790'000'000'000ull;

uint64_t buildEpochMs()
{
    // __DATE__ uses a double space before single-digit days ("Nov  5 2026"),
    // which strptime's whitespace matching absorbs. The string is UTC because
    // the build script passes TZ=UTC.
    const char stamp[] = __DATE__ " " __TIME__;
    struct tm tm_value {};
    const char *end = strptime(stamp, "%b %d %Y %H:%M:%S", &tm_value);
    if (end == nullptr) {
        ESP_LOGW(TAG, "cannot parse build timestamp '%s'; using fallback", stamp);
        return kFallbackEpochMs;
    }

    const time_t seconds = timegm(&tm_value);
    if (seconds <= 0) {
        return kFallbackEpochMs;
    }
    return static_cast<uint64_t>(seconds) * 1000ull;
}

const char *sourceName(TimeSource source)
{
    switch (source) {
        case TimeSource::Wifi: return "Wi-Fi";
        case TimeSource::Ble: return "BLE";
        case TimeSource::None: break;
    }
    return "none";
}

}  // namespace

uint64_t TimeBase::monoUs()
{
    return static_cast<uint64_t>(esp_timer_get_time());
}

esp_err_t TimeBase::init()
{
    const uint64_t random64 = (static_cast<uint64_t>(esp_random()) << 32) | esp_random();

    portENTER_CRITICAL(&lock_);
    clock_.init(Clock::bootIdFrom(random64));
    const uint64_t boot_id = clock_.bootId();
    portEXIT_CRITICAL(&lock_);

    bootstrapSystemClock();

    ESP_LOGI(TAG, "boot_id=0x%016llx build_epoch=%llu",
             static_cast<unsigned long long>(boot_id),
             static_cast<unsigned long long>(buildEpochMs()));
    return ESP_OK;
}

bool TimeBase::synced() const
{
    portENTER_CRITICAL(&lock_);
    const bool value = clock_.synced();
    portEXIT_CRITICAL(&lock_);
    return value;
}

uint32_t TimeBase::lastRttMs() const
{
    portENTER_CRITICAL(&lock_);
    const uint32_t rtt_ms = clock_.lastRttMs();
    portEXIT_CRITICAL(&lock_);
    return rtt_ms;
}

TimeSource TimeBase::source() const
{
    portENTER_CRITICAL(&lock_);
    const TimeSource value = source_;
    portEXIT_CRITICAL(&lock_);
    return value;
}

uint64_t TimeBase::epochMs() const
{
    const uint64_t now_us = monoUs();
    portENTER_CRITICAL(&lock_);
    const uint64_t ms = clock_.epochMs(now_us);
    portEXIT_CRITICAL(&lock_);
    return ms;
}

void TimeBase::bootstrapSystemClock()
{
    // The RTC starts at the Unix epoch, which fails every certificate check.
    // The build time is a lower bound on "now" and is always in the past, so
    // it is safe: the worst case is a clock that is slightly behind until the
    // first server sync corrects it.
    const uint64_t build_ms = buildEpochMs();
    struct timeval tv {};
    tv.tv_sec = static_cast<time_t>(build_ms / 1000ull);
    tv.tv_usec = static_cast<suseconds_t>((build_ms % 1000ull) * 1000ull);
    if (settimeofday(&tv, nullptr) != 0) {
        ESP_LOGW(TAG, "settimeofday failed; TLS may reject certificates");
    }
}

void TimeBase::applySystemClock(uint64_t epoch_ms)
{
    if (epoch_ms == 0) {
        return;
    }
    struct timeval tv {};
    tv.tv_sec = static_cast<time_t>(epoch_ms / 1000ull);
    tv.tv_usec = static_cast<suseconds_t>((epoch_ms % 1000ull) * 1000ull);
    if (settimeofday(&tv, nullptr) != 0) {
        ESP_LOGW(TAG, "settimeofday failed");
    }
}

Clock::Sync TimeBase::syncToServer(uint64_t server_epoch_ms, uint32_t rtt_ms,
                                   TimeSource source, uint64_t mono_us)
{
    const uint64_t sample_us = mono_us == 0 ? monoUs() : mono_us;
    const uint64_t now_us = monoUs();

    portENTER_CRITICAL(&lock_);
    if (source_ != TimeSource::None && source_ != source) {
        const TimeSource holder = source_;
        portEXIT_CRITICAL(&lock_);
        ESP_LOGW(TAG, "%s time ignored: %s already set the clock", sourceName(source),
                 sourceName(holder));
        return Clock::Sync{};
    }
    const bool first_fix = !clock_.synced();
    const Clock::Sync result = clock_.syncTo(server_epoch_ms, rtt_ms, sample_us);
    if (result.accepted && source_ == TimeSource::None) {
        source_ = source;
    }
    const uint64_t epoch_ms = clock_.epochMs(now_us);
    portEXIT_CRITICAL(&lock_);

    if (!result.accepted) {
        ESP_LOGW(TAG, "time sample rejected (rtt=%lu ms)", static_cast<unsigned long>(rtt_ms));
        return result;
    }

    // settimeofday can block, so it stays outside the critical section. Only
    // step on a real jump: applying a sloped clock every second would make log
    // timestamps jump around.
    if (first_fix || result.stepped) {
        applySystemClock(epoch_ms);
    }

    ESP_LOGI(TAG, "time sync: %s rtt=%lu ms delta=%ld ms epoch=%llu",
             first_fix || result.stepped ? "step" : "slew",
             static_cast<unsigned long>(rtt_ms), static_cast<long>(result.delta_ms),
             static_cast<unsigned long long>(epoch_ms));
    if (first_fix) {
        ESP_LOGI(TAG, "time source: %s", sourceName(source));
    }
    return result;
}

void TimeBase::tick()
{
    const uint64_t now_us = monoUs();
    portENTER_CRITICAL(&lock_);
    clock_.tick(now_us);
    portEXIT_CRITICAL(&lock_);
}

}  // namespace band
