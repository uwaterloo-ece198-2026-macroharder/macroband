// Host test for main/core/plot.cpp. No ESP-IDF, no hardware.
//
//   clang++ -std=c++17 -Wall -Wextra -Werror -I main \
//       test/plot_test.cpp main/core/plot.cpp -o build/host/plot_test \
//       && build/host/plot_test
//
// Standalone like clock_test.cpp: it must run without a board or a flash cycle.

#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "core/plot.hpp"

namespace {

int failures = 0;

void expect(bool condition, const char *what)
{
    if (!condition) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

void testEmptyOrSingleYieldsNothing()
{
    uint8_t out[8]{};
    expect(band::normalizePlot(nullptr, 0, out, sizeof(out)) == 0, "null history draws nothing");
    const uint32_t one[] = {9000};
    expect(band::normalizePlot(one, 1, out, sizeof(out)) == 0, "one sample draws nothing");
    expect(band::normalizePlot(one, 0, out, sizeof(out)) == 0, "zero count draws nothing");
    expect(band::normalizePlot(one, 2, nullptr, 0) == 0, "zero capacity draws nothing");
}

void testRampSpansFullRange()
{
    const uint32_t hist[] = {1000, 2000, 3000, 4000};
    uint8_t out[8]{};
    expect(band::normalizePlot(hist, 4, out, sizeof(out)) == 4, "ramp keeps all samples");
    expect(out[0] == 0, "window minimum maps to 0");
    expect(out[3] == 255, "window maximum maps to 255");
    expect(out[0] < out[1] && out[1] < out[2] && out[2] < out[3], "ramp stays ordered");
}

void testFlatWindowReadsMidline()
{
    const uint32_t hist[] = {5000, 5000, 5000};
    uint8_t out[8]{};
    expect(band::normalizePlot(hist, 3, out, sizeof(out)) == 3, "flat window keeps samples");
    expect(out[0] == 128 && out[1] == 128 && out[2] == 128, "flat window is a midline");
}

void testNewestSamplesWinWhenOverCapacity()
{
    // Ten samples, room for four: the leading flat run must fall off so the
    // ramp at the end still spans the range instead of collapsing to the top.
    const uint32_t hist[] = {1000, 1000, 1000, 1000, 1000, 1000, 1000, 2000, 3000, 4000};
    uint8_t out[4]{};
    expect(band::normalizePlot(hist, 10, out, sizeof(out)) == 4, "over capacity keeps newest four");
    expect(out[0] == 0, "dropped prefix does not drag the minimum down");
    expect(out[3] == 255, "newest maximum maps to 255");
}

void testTrimmedZeroMatchesPlain()
{
    const uint32_t hist[] = {1000, 2500, 1800, 4000, 3100};
    uint8_t a[8]{};
    uint8_t b[8]{};
    const size_t na = band::normalizePlot(hist, 5, a, sizeof(a));
    const size_t nb = band::normalizePlotTrimmed(hist, 5, b, sizeof(b), 0);
    bool same = na == nb;
    for (size_t i = 0; i < na; ++i) {
        same = same && a[i] == b[i];
    }
    expect(same, "trim 0 is identical to normalizePlot");
}

void testTrimmedIgnoresSpike()
{
    // A steady wave between 1000 and 2000 with one spike to 9000. Untrimmed,
    // the spike squeezes the wave into the bottom eighth; trimmed, the wave
    // keeps the full height and the spike clamps to the top.
    uint32_t hist[32]{};
    for (size_t i = 0; i < 32; ++i) {
        hist[i] = (i % 4 < 2) ? 1000u : 2000u;
    }
    hist[10] = 9000u;
    uint8_t plain[32]{};
    uint8_t trimmed[32]{};
    band::normalizePlot(hist, 32, plain, sizeof(plain));
    band::normalizePlotTrimmed(hist, 32, trimmed, sizeof(trimmed), 2);
    expect(plain[2] < 40, "untrimmed spike flattens the wave");
    expect(trimmed[0] == 0 && trimmed[2] == 255, "trimmed wave spans the full range");
    expect(trimmed[10] == 255, "spike clamps to the top");
}

void testTrimmedEdgeCases()
{
    uint8_t out[8]{};
    const uint32_t two[] = {100, 200};
    expect(band::normalizePlotTrimmed(two, 2, out, sizeof(out), 5) == 2, "oversized trim still draws");
    expect(out[0] == 0 && out[1] == 255, "oversized trim falls back to the full range");
    const uint32_t one[] = {100};
    expect(band::normalizePlotTrimmed(one, 1, out, sizeof(out), 0) == 0, "one sample draws nothing");
    const uint32_t flat[] = {7, 7, 7, 7};
    band::normalizePlotTrimmed(flat, 4, out, sizeof(out), 1);
    expect(out[0] == 128 && out[3] == 128, "flat window is a midline");
}

}  // namespace

int main()
{
    testEmptyOrSingleYieldsNothing();
    testRampSpansFullRange();
    testFlatWindowReadsMidline();
    testNewestSamplesWinWhenOverCapacity();
    testTrimmedZeroMatchesPlain();
    testTrimmedIgnoresSpike();
    testTrimmedEdgeCases();
    if (failures == 0) {
        std::printf("plot_test: all passed\n");
    }
    return failures == 0 ? 0 : 1;
}
