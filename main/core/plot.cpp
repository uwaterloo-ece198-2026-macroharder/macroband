#include "core/plot.hpp"

#include <array>

namespace band {

size_t normalizePlot(const uint32_t *history, size_t count, uint8_t *out, size_t capacity)
{
    if (history == nullptr || out == nullptr || capacity == 0 || count < 2) {
        return 0;
    }
    if (count > capacity) {
        // Keep the newest samples: the plot's right edge is "now".
        history += count - capacity;
        count = capacity;
    }
    uint32_t lo = history[0];
    uint32_t hi = history[0];
    for (size_t i = 1; i < count; ++i) {
        if (history[i] < lo) {
            lo = history[i];
        }
        if (history[i] > hi) {
            hi = history[i];
        }
    }
    if (hi == lo) {
        for (size_t i = 0; i < count; ++i) {
            out[i] = 128;
        }
        return count;
    }
    const uint64_t span = hi - lo;
    for (size_t i = 0; i < count; ++i) {
        out[i] = static_cast<uint8_t>((static_cast<uint64_t>(history[i] - lo) * 255u) / span);
    }
    return count;
}

size_t normalizePlotTrimmed(const uint32_t *history, size_t count, uint8_t *out,
                            size_t capacity, size_t trim)
{
    if (history == nullptr || out == nullptr || capacity == 0 || count < 2) {
        return 0;
    }
    if (count > capacity) {
        history += count - capacity;
        count = capacity;
    }
    if (count > kPlotTrimMax) {
        history += count - kPlotTrimMax;
        count = kPlotTrimMax;
    }
    if (2 * trim >= count) {
        trim = (count - 1) / 2;
    }

    std::array<uint32_t, kPlotTrimMax> sorted{};
    for (size_t i = 0; i < count; ++i) {
        sorted[i] = history[i];
    }
    for (size_t i = 1; i < count; ++i) {
        const uint32_t v = sorted[i];
        size_t j = i;
        while (j > 0 && sorted[j - 1] > v) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = v;
    }
    const uint32_t lo = sorted[trim];
    const uint32_t hi = sorted[count - 1 - trim];
    if (hi <= lo) {
        for (size_t i = 0; i < count; ++i) {
            out[i] = 128;
        }
        return count;
    }
    const uint64_t span = hi - lo;
    for (size_t i = 0; i < count; ++i) {
        uint32_t v = history[i];
        if (v < lo) {
            v = lo;
        } else if (v > hi) {
            v = hi;
        }
        out[i] = static_cast<uint8_t>((static_cast<uint64_t>(v - lo) * 255u) / span);
    }
    return count;
}

}  // namespace band
