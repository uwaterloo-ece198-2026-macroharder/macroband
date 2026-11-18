#pragma once

#include <cstddef>
#include <cstdint>

namespace band {

// Raw IMU recording batches (tools/ble_record.py, ACTIVITY_SCORING §11.1).
// Pure C++, no ESP-IDF: test/imu_record_test.cpp checks the byte layout on the
// host, and tools/ble_record.py decodes the same layout.
//
// One batch is one BLE notification, little-endian:
//   header (8 bytes)
//     u8  version       kImuRecordVersion
//     u8  count         samples in this batch
//     u16 batch_seq     wraps; a gap means the host lost a batch
//     u32 t0_ms         band monotonic time of the first sample
//   sample (20 bytes) x count
//     u16 dt_ms         milliseconds after t0_ms
//     i16 accel[3]      0.01 m/s^2 per LSB (the BNO055's own resolution)
//     i16 gyro[3]       1/16 deg/s per LSB
//     i16 euler[3]      yaw, roll, pitch, 1/16 deg per LSB
// Values outside int16 are clamped, never wrapped.

inline constexpr uint8_t kImuRecordVersion = 1;
inline constexpr size_t kImuRecordHeaderBytes = 8;
inline constexpr size_t kImuRecordSampleBytes = 20;

struct ImuRecordSample {
    float accel_m_s2[3] = {};
    float gyro_dps[3] = {};
    float euler_deg[3] = {};  // yaw, roll, pitch
    uint32_t t_ms = 0;
};

// Samples that fit in `payload_bytes` (MTU - 3 for one notification).
constexpr size_t imuRecordMaxSamples(size_t payload_bytes)
{
    return payload_bytes <= kImuRecordHeaderBytes
               ? 0
               : (payload_bytes - kImuRecordHeaderBytes) / kImuRecordSampleBytes;
}

// Packs `count` samples into `out`. Returns the bytes written, or 0 when the
// batch is empty, has more than 255 samples, or does not fit in `capacity`.
size_t imuRecordPack(const ImuRecordSample *samples, size_t count, uint16_t batch_seq,
                     uint8_t *out, size_t capacity);

}  // namespace band
