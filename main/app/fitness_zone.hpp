#pragma once

#include <cstdint>

#include "app/sensor_state.hpp"
#include "app/ui_status.hpp"
#include "config/band_config.hpp"

namespace band {

// Local HR-zone state. The band can only classify HR when the server has sent
// a zone and the sensor has a fresh, in-contact reading; otherwise the screens
// keep the `--` placeholder instead of inventing a zone.
enum class ZoneState : uint8_t {
    Unknown = 0,
    Below,
    In,
    Above,
};

inline ZoneState zoneState(const UiStatus &status, const HrState &hr, uint32_t now_ms)
{
    if (!status.hasZone() || !SensorStore::hrFresh(hr, now_ms, kHrMaxAgeMs) ||
        hr.reading.contact != ContactState::Good) {
        return ZoneState::Unknown;
    }
    const uint16_t bpm = hr.reading.bpm;
    if (bpm < status.zone_low) {
        return ZoneState::Below;
    }
    if (bpm > status.zone_high) {
        return ZoneState::Above;
    }
    return ZoneState::In;
}

// Protocol §2.2 values.
inline const char *zoneProtocolName(ZoneState state)
{
    switch (state) {
        case ZoneState::Below: return "below";
        case ZoneState::In: return "in";
        case ZoneState::Above: return "above";
        case ZoneState::Unknown: break;
    }
    return nullptr;
}

// Short display copy. The up/down markers stand in for the icon artwork the
// interaction spec still lists as an open item.
inline const char *zoneWord(ZoneState state)
{
    switch (state) {
        case ZoneState::Below: return "Pick up";
        case ZoneState::In: return "OK";
        case ZoneState::Above: return "Slow down";
        case ZoneState::Unknown: break;
    }
    return nullptr;
}

inline const char *zoneArrow(ZoneState state)
{
    switch (state) {
        case ZoneState::Below: return "v ";
        case ZoneState::In: return "";
        case ZoneState::Above: return "^ ";
        case ZoneState::Unknown: break;
    }
    return "";
}

}  // namespace band
