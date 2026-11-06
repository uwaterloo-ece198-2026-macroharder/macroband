#include "drivers/heart_rate.hpp"

#include "esp_log.h"

namespace band {
namespace {
constexpr const char *TAG = "HR";
}

HeartRate::~HeartRate()
{
    if (handle_ != nullptr) {
        esp_health_hr_close(handle_);
        handle_ = nullptr;
    }
}

esp_err_t HeartRate::init(uint32_t sample_rate_hz)
{
    sample_rate_hz_ = sample_rate_hz;
    min_samples_ = static_cast<size_t>(sample_rate_hz) * 8;   // 8 s
    window_samples_ = static_cast<size_t>(sample_rate_hz) * 10;  // 10 s
    if (min_samples_ > kCapacity) min_samples_ = kCapacity;
    if (window_samples_ > kCapacity) window_samples_ = kCapacity;
    if (window_samples_ < min_samples_) window_samples_ = min_samples_;

    if (handle_ != nullptr) {
        return ESP_OK;
    }

    esp_health_hr_cfg_t cfg{};
    cfg.sample_rate = sample_rate_hz;

    esp_health_err_t err = esp_health_hr_open(&cfg, &handle_);
    if (err != ESP_HEALTH_ERR_OK) {
        ESP_LOGE(TAG, "esp_health_hr_open failed: %d", static_cast<int>(err));
        handle_ = nullptr;
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "HR algorithm ready (%lu Hz, %u-sample window)",
             static_cast<unsigned long>(sample_rate_hz),
             static_cast<unsigned>(window_samples_));
    return ESP_OK;
}

void HeartRate::addSample(uint32_t red_count)
{
    const float value = static_cast<float>(red_count);

    if (count_ < kCapacity) {
        samples_[(head_ + count_) % kCapacity] = value;
        ++count_;
    } else {
        samples_[head_] = value;
        head_ = (head_ + 1) % kCapacity;
    }
}

void HeartRate::reset()
{
    head_ = 0;
    count_ = 0;
    bpm_ = 0;
    min_bpm_ = 0;
    max_bpm_ = 0;
    perfusion_permille_ = 0;
}

void HeartRate::process()
{
    if (handle_ == nullptr || count_ < min_samples_) {
        return;
    }

    const size_t n = count_ < window_samples_ ? count_ : window_samples_;
    const size_t start = (head_ + count_ - n) % kCapacity;
    for (size_t i = 0; i < n; ++i) {
        window_[i] = samples_[(start + i) % kCapacity];
    }

    // Perfusion index from the same window: the AC component's share of the DC
    // level. Computed before the algorithm call so the contact gate still has
    // a value when esp_health refuses the window.
    float min_v = window_[0];
    float max_v = window_[0];
    float sum = 0.0f;
    for (size_t i = 0; i < n; ++i) {
        const float v = window_[i];
        if (v < min_v) min_v = v;
        if (v > max_v) max_v = v;
        sum += v;
    }
    const float mean = sum / static_cast<float>(n);
    if (mean > 0.0f) {
        const float pi = (max_v - min_v) / mean;
        const uint32_t permille = static_cast<uint32_t>(pi * 1000.0f + 0.5f);
        perfusion_permille_ = static_cast<uint16_t>(permille > 0xFFFFu ? 0xFFFFu : permille);
    }

    esp_health_hr_result_t result{};
    esp_health_err_t err = esp_health_hr_process(handle_, window_.data(),
                                                 static_cast<int>(n), &result);
    if (err != ESP_HEALTH_ERR_OK) {
        ESP_LOGW(TAG, "esp_health_hr_process failed: %d", static_cast<int>(err));
        return;
    }

    if (result.avg_bpm > 0) {
        bpm_ = result.avg_bpm;
        min_bpm_ = result.min_bpm;
        max_bpm_ = result.max_bpm;
    }
}

}  // namespace band
