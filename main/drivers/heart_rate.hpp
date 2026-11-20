#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "esp_health_hr.h"

namespace band {

class HeartRate {
public:
    HeartRate() = default;
    ~HeartRate();

    HeartRate(const HeartRate &) = delete;
    HeartRate &operator=(const HeartRate &) = delete;

    esp_err_t init(uint32_t sample_rate_hz = 100);
    void addSample(uint32_t count);
    // Runs the algorithm over the current window. Returns this window's BPM,
    // or 0 when there is not enough signal yet or no rate was found; bpm()
    // keeps the last nonzero result.
    uint16_t process();
    void reset();

    int bpm() const { return bpm_; }
    uint16_t minBpm() const { return min_bpm_; }
    uint16_t maxBpm() const { return max_bpm_; }

private:
    static constexpr size_t kCapacity = 300;  // 10 s up to 30 Hz (PPG runs at 25 Hz)

    esp_health_hr_handle_t handle_ = nullptr;
    std::array<float, kCapacity> samples_{};
    std::array<float, kCapacity> window_{};
    size_t head_ = 0;
    size_t count_ = 0;
    size_t min_samples_ = 0;
    size_t window_samples_ = 0;
    uint32_t sample_rate_hz_ = 0;
    int bpm_ = 0;
    uint16_t min_bpm_ = 0;
    uint16_t max_bpm_ = 0;
};

}  // namespace band
