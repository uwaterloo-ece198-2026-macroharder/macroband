// Host test for main/core/imu_record.cpp. No ESP-IDF, no hardware.
//
//   g++ -std=c++17 -Wall -Wextra -Werror -I main test/imu_record_test.cpp
//       main/core/imu_record.cpp -o build/imu_record_test && build/imu_record_test
//
// `--hex` prints one packed fixture batch so tools/test_ble_record.py can
// check that the Python decoder reads exactly what the firmware writes.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "core/imu_record.hpp"

namespace {

int failures = 0;

void expect(bool condition, const char *what)
{
    if (!condition) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

uint16_t u16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

int16_t i16(const uint8_t *p)
{
    return static_cast<int16_t>(u16(p));
}

uint32_t u32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// The fixture shared with the Python decoder test.
void fixture(band::ImuRecordSample (&s)[3])
{
    s[0] = band::ImuRecordSample{{0.12f, -9.81f, 1.5f}, {1.0f, -2.5f, 0.0625f},
                                 {359.9375f, -12.5f, 45.0f}, 100000};
    s[1] = band::ImuRecordSample{{0.0f, 0.0f, 9.80665f}, {0.0f, 0.0f, 0.0f},
                                 {0.0f, 0.0f, 0.0f}, 100040};
    // Out of range on purpose: must clamp, not wrap.
    s[2] = band::ImuRecordSample{{400.0f, -400.0f, 0.0f}, {3000.0f, -3000.0f, 0.0f},
                                 {0.0f, 0.0f, 0.0f}, 100080};
}

void testCapacity()
{
    expect(band::imuRecordMaxSamples(0) == 0, "no payload, no samples");
    expect(band::imuRecordMaxSamples(8) == 0, "header only, no samples");
    expect(band::imuRecordMaxSamples(20) == 0, "default MTU 23 fits no sample");
    expect(band::imuRecordMaxSamples(28) == 1, "header + one sample");
    expect(band::imuRecordMaxSamples(244) == 11, "MTU 247 fits 11 samples");
}

void testLayout()
{
    band::ImuRecordSample s[3];
    fixture(s);
    uint8_t buf[128]{};
    const size_t n = band::imuRecordPack(s, 3, 0xBEEF, buf, sizeof(buf));
    expect(n == 8 + 3 * 20, "three samples pack to 68 bytes");
    expect(buf[0] == band::kImuRecordVersion, "version byte");
    expect(buf[1] == 3, "count byte");
    expect(u16(buf + 2) == 0xBEEF, "batch seq little-endian");
    expect(u32(buf + 4) == 100000, "t0 little-endian");

    const uint8_t *a = buf + 8;
    expect(u16(a) == 0, "first sample dt is 0");
    expect(i16(a + 2) == 12 && i16(a + 4) == -981 && i16(a + 6) == 150, "accel 0.01 m/s2");
    expect(i16(a + 8) == 16 && i16(a + 10) == -40 && i16(a + 12) == 1, "gyro 1/16 dps");
    expect(i16(a + 14) == 5759 && i16(a + 16) == -200 && i16(a + 18) == 720,
           "euler 1/16 deg");

    const uint8_t *b = buf + 28;
    expect(u16(b) == 40, "second sample dt is 40 ms");
    expect(i16(b + 6) == 981, "gravity rounds to 981");

    const uint8_t *c = buf + 48;
    expect(i16(c + 2) == 32767 && i16(c + 4) == -32768, "accel clamps");
    expect(i16(c + 8) == 32767 && i16(c + 10) == -32768, "gyro clamps");
}

void testRejects()
{
    band::ImuRecordSample s[3];
    fixture(s);
    uint8_t buf[64]{};
    expect(band::imuRecordPack(s, 0, 0, buf, sizeof(buf)) == 0, "empty batch rejected");
    expect(band::imuRecordPack(s, 3, 0, buf, 67) == 0, "too small a buffer rejected");
    expect(band::imuRecordPack(nullptr, 1, 0, buf, sizeof(buf)) == 0, "null samples rejected");
    expect(band::imuRecordPack(s, 1, 0, nullptr, 64) == 0, "null output rejected");

    band::ImuRecordSample nan{};
    nan.accel_m_s2[0] = std::nanf("");
    nan.t_ms = 5;
    uint8_t one[28]{};
    expect(band::imuRecordPack(&nan, 1, 0, one, sizeof(one)) == 28, "one sample fits 28 bytes");
    expect(i16(one + 10) == 0, "NaN packs as 0");

    // Monotonic time wraps after ~49 days; dt must still be small.
    band::ImuRecordSample wrap[2]{};
    wrap[0].t_ms = 0xFFFFFFF0u;
    wrap[1].t_ms = 0x00000018u;
    uint8_t w[48]{};
    expect(band::imuRecordPack(wrap, 2, 0, w, sizeof(w)) == 48, "wrapping batch packs");
    expect(u16(w + 28) == 40, "dt survives the 32-bit wrap");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc > 1 && std::strcmp(argv[1], "--hex") == 0) {
        band::ImuRecordSample s[3];
        fixture(s);
        uint8_t buf[128]{};
        const size_t n = band::imuRecordPack(s, 3, 0xBEEF, buf, sizeof(buf));
        for (size_t i = 0; i < n; ++i) {
            std::printf("%02x", buf[i]);
        }
        std::printf("\n");
        return n == 0 ? 1 : 0;
    }

    testCapacity();
    testLayout();
    testRejects();

    if (failures == 0) {
        std::printf("imu_record_test: all checks passed\n");
        return 0;
    }
    std::printf("imu_record_test: %d check(s) failed\n", failures);
    return 1;
}
