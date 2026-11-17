#pragma once

#include <cstddef>
#include <cstdint>

namespace band {

// Min-max normalisation for the heart-rate page IR plot.
//
// The composer owns the window (a ring of recent IR DC readings); the driver
// only maps bytes to pixels. `history` is oldest-first with `count` valid
// entries. Output is `capacity` bytes in 0..255, oldest-first, for the
// newest `min(count, capacity)` samples (right-aligned: newest last).
//
// Returns the number of output bytes written (0 when there is nothing to
// draw). A flat window (all samples equal) maps to the middle of the range
// so a constant signal reads as a flat midline rather than a floor line;
// fewer than two samples means no plot yet.
size_t normalizePlot(const uint32_t *history, size_t count, uint8_t *out, size_t capacity);

// Same, but the range ignores the `trim` lowest and `trim` highest samples, so
// one spike cannot squash the rest of the trace into a flat line. Samples
// outside the range are clamped to 0 or 255. At most kPlotTrimMax samples are
// used (the newest); `trim` 0 behaves exactly like normalizePlot().
inline constexpr size_t kPlotTrimMax = 64;
size_t normalizePlotTrimmed(const uint32_t *history, size_t count, uint8_t *out,
                            size_t capacity, size_t trim);

}  // namespace band
