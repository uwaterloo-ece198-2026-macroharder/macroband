#include "app/time_zone.hpp"

#include <cstdio>
#include <cstdlib>

namespace band {
namespace {

// Written by net_task, read by the LVGL composer. The display tolerates a torn
// value across a reboot; a 32-bit aligned store/load is atomic on the C3.
volatile int32_t g_offset_seconds = 0;

}  // namespace

void timeZoneSetOffsetSeconds(int32_t offset_seconds)
{
    g_offset_seconds = offset_seconds;
}

int32_t timeZoneOffsetSeconds()
{
    return g_offset_seconds;
}

void timeZoneFormatOffset(char *out, size_t len)
{
    if (out == nullptr || len == 0) {
        return;
    }
    const int32_t offset = g_offset_seconds;
    const char sign = offset < 0 ? '-' : '+';
    const long total = std::labs(static_cast<long>(offset));
    std::snprintf(out, len, "UTC%c%02ld:%02ld", sign, total / 3600, (total % 3600) / 60);
}

}  // namespace band
