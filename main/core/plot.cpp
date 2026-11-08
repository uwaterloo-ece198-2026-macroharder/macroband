#include "core/plot.hpp"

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
    const uint32_t span = hi - lo;
    for (size_t i = 0; i < count; ++i) {
        out[i] = static_cast<uint8_t>(((history[i] - lo) * 255u) / span);
    }
    return count;
}

}  // namespace band
