// Raw IMU recording batches. See core/imu_record.hpp for the byte layout.

#include "core/imu_record.hpp"

#include <cmath>

namespace band {
namespace {

void putU16(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>(v >> 8);
}

void putU32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i) {
        p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
    }
}

// Scales and rounds to int16, clamping instead of wrapping. NaN becomes 0.
int16_t toI16(float value, float scale)
{
    const float scaled = value * scale;
    if (!(scaled == scaled)) {
        return 0;
    }
    if (scaled >= 32767.0f) {
        return 32767;
    }
    if (scaled <= -32768.0f) {
        return -32768;
    }
    return static_cast<int16_t>(std::lround(scaled));
}

void putI16(uint8_t *p, int16_t v)
{
    putU16(p, static_cast<uint16_t>(v));
}

}  // namespace

size_t imuRecordPack(const ImuRecordSample *samples, size_t count, uint16_t batch_seq,
                     uint8_t *out, size_t capacity)
{
    if (samples == nullptr || out == nullptr || count == 0 || count > 255) {
        return 0;
    }
    const size_t needed = kImuRecordHeaderBytes + count * kImuRecordSampleBytes;
    if (needed > capacity) {
        return 0;
    }

    const uint32_t t0 = samples[0].t_ms;
    out[0] = kImuRecordVersion;
    out[1] = static_cast<uint8_t>(count);
    putU16(out + 2, batch_seq);
    putU32(out + 4, t0);

    uint8_t *p = out + kImuRecordHeaderBytes;
    for (size_t i = 0; i < count; ++i) {
        const ImuRecordSample &s = samples[i];
        const uint32_t dt = s.t_ms - t0;
        putU16(p, dt > 0xFFFFu ? 0xFFFFu : static_cast<uint16_t>(dt));
        for (int axis = 0; axis < 3; ++axis) {
            putI16(p + 2 + 2 * axis, toI16(s.accel_m_s2[axis], 100.0f));
            putI16(p + 8 + 2 * axis, toI16(s.gyro_dps[axis], 16.0f));
            putI16(p + 14 + 2 * axis, toI16(s.euler_deg[axis], 16.0f));
        }
        p += kImuRecordSampleBytes;
    }
    return needed;
}

}  // namespace band
