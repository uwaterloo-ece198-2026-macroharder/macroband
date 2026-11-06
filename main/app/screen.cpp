#include "app/screen.hpp"

#include <cstdio>

#include "config/band_config.hpp"
#include "esp_timer.h"

namespace band {
namespace {

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

const char *contactName(ContactState contact)
{
    switch (contact) {
        case ContactState::Good: return "GOOD";
        case ContactState::Weak: return "WEAK";
        case ContactState::None: return "NONE";
    }
    return "NONE";
}

// 128 px / 8 px per glyph = 16 characters per line. Keep every line inside
// that so LVGL does not wrap a value away from its label.
void composeOximeter(char *buf, size_t len, const SensorData &data, uint32_t now_ms)
{
    const bool finger = freshFor(data.ppg.updated_ms, now_ms, kPpgMaxAgeMs) &&
                        data.ppg.reading.ir > kPpgFingerThreshold;
    const bool hr_ok = SensorStore::hrFresh(data.hr, now_ms, kHrMaxAgeMs);

    char bpm[8]{};
    if (hr_ok) {
        std::snprintf(bpm, sizeof(bpm), "%u", static_cast<unsigned>(data.hr.reading.bpm));
    } else {
        std::snprintf(bpm, sizeof(bpm), "--");
    }

    char signature[24]{};
    if (!finger) {
        std::snprintf(signature, sizeof(signature), "NO FINGER");
    } else {
        const unsigned permille = data.hr.reading.perfusion_permille;
        std::snprintf(signature, sizeof(signature), "%s PI:%u.%u%%",
                      contactName(data.hr.reading.contact),
                      permille / 10, permille % 10);
    }

    std::snprintf(buf, len, "OXIMETER\nBPM: %s\nIR: %lu\n%s",
                  bpm, static_cast<unsigned long>(data.ppg.reading.ir), signature);
}

void composeImu(char *buf, size_t len, const SensorData &data, uint32_t now_ms)
{
    const ImuSample &s = data.imu.sample;
    if (!s.valid || !freshFor(data.imu.updated_ms, now_ms, kImuMaxAgeMs)) {
        std::snprintf(buf, len, "BNO055\nOFFLINE");
        return;
    }

    std::snprintf(buf, len,
                  "BNO055\nH:%4.0f R:%4.0f\nP:%4.0f T:%dC\nCAL S%u G%u A%u",
                  s.yaw, s.roll, s.pitch, static_cast<int>(s.temperature),
                  static_cast<unsigned>(s.calib_sys), static_cast<unsigned>(s.calib_gyro),
                  static_cast<unsigned>(s.calib_accel));
}

void composeLedTest(char *buf, size_t len, uint8_t pattern)
{
    static constexpr const char *kPatterns[] = {
        "Alt", "Strobe", "Solid", "Off",
    };
    const uint8_t index = pattern & 0x03;
    std::snprintf(buf, len, "LED TEST\nPattern: %s\nLED1: %s\nTap SW3",
                  kPatterns[index], (index == 2) ? "ON" : "OFF");
}

}  // namespace

void composeScreen(void *ctx, char *buf, size_t len)
{
    auto *screen = static_cast<ScreenContext *>(ctx);
    if (screen == nullptr || buf == nullptr || len == 0) {
        return;
    }

    const uint32_t now = nowMs();
    const SensorData data = screen->store != nullptr ? screen->store->snapshot() : SensorData{};

    switch (screen->ui != nullptr ? screen->ui->mode : BandMode::Oximeter) {
        case BandMode::Oximeter:
            if (!screen->ppg_ready) {
                std::snprintf(buf, len, "OXIMETER\nOFFLINE");
                return;
            }
            composeOximeter(buf, len, data, now);
            return;

        case BandMode::Imu:
            if (!screen->imu_ready) {
                std::snprintf(buf, len, "BNO055\nOFFLINE");
                return;
            }
            composeImu(buf, len, data, now);
            return;

        case BandMode::LedTest:
            composeLedTest(buf, len, screen->ui != nullptr ? screen->ui->led_pattern : 0);
            return;
    }

    std::snprintf(buf, len, "MacroBand");
}

}  // namespace band
