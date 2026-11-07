#pragma once

#include <cstddef>
#include <cstdint>

namespace band {

// Local time offset from UTC in seconds. The net task sets it from IP
// geolocation once the station has a connection; until then it stays 0 (UTC).
// 32-bit aligned accesses are atomic on the C3, and the value is display-only.
void timeZoneSetOffsetSeconds(int32_t offset_seconds);
int32_t timeZoneOffsetSeconds();

// "UTC-05:00" style label for diagnostics and logs.
void timeZoneFormatOffset(char *out, size_t len);

}  // namespace band
