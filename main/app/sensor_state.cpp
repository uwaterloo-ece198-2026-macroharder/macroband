#include "app/sensor_state.hpp"

namespace band {

void SensorStore::setImu(const ImuSample &sample, uint32_t now_ms)
{
    imu_.update([&sample, now_ms](ImuState &state) {
        state.sample = sample;
        state.updated_ms = now_ms;  // stamp last: it is the commit
    });
}

void SensorStore::setPpg(const PpgReading &reading, uint32_t now_ms)
{
    ppg_.update([&reading, now_ms](PpgState &state) {
        state.reading = reading;
        state.updated_ms = now_ms;
    });
}

void SensorStore::setHr(const HrReading &reading, uint32_t now_ms)
{
    hr_.update([&reading, now_ms](HrState &state) {
        state.reading = reading;
        state.updated_ms = now_ms;
    });
}

void SensorStore::clearHr(uint32_t now_ms)
{
    hr_.update([now_ms](HrState &state) {
        state.reading = HrReading{};
        state.updated_ms = now_ms;
    });
}

void SensorStore::setBattery(int8_t percent, uint32_t now_ms)
{
    battery_.update([percent, now_ms](BatteryState &state) {
        state.percent = percent;
        state.updated_ms = now_ms;
    });
}

SensorData SensorStore::snapshot() const
{
    SensorData out;
    out.imu = imu_.get();
    out.ppg = ppg_.get();
    out.hr = hr_.get();
    out.battery = battery_.get();
    return out;
}

}  // namespace band
