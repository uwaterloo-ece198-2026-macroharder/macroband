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
    void addSample(uint32_t red_count);
    void process();
    void reset();

    int bpm() const { return bpm_; }
    uint16_t minBpm() const { return min_bpm_; }
    uint16_t maxBpm() const { return max_bpm_; }

    // AC/DC ratio of the red channel over the last processed window, in
    // tenths of a percent. A contact-quality gate, not SpO2.
    uint16_t perfusionPermille() const { return perfusion_permille_; }

private:
    static constexpr size_t kCapacity = 1000;  // up to 10 s at 100 Hz

    esp_health_hr_handle_t handle_ = nullptr;
    std::array<float, kCapacity> samples_{};
    std::array<float, kCapacity> window_{};
    size_t head_ = 0;
    size_t count_ = 0;
    size_t min_samples_ = 0;
    size_t window_samples_ = 0;
    uint32_t sample_rate_hz_ = 0;
    uint16_t perfusion_permille_ = 0;
    int bpm_ = 0;
    uint16_t min_bpm_ = 0;
    uint16_t max_bpm_ = 0;
};

}  // namespace band
