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

}  // namespace

int main()
{
    testEmptyOrSingleYieldsNothing();
    testRampSpansFullRange();
    testFlatWindowReadsMidline();
    testNewestSamplesWinWhenOverCapacity();
    if (failures == 0) {
        std::printf("plot_test: all passed\n");
    }
    return failures == 0 ? 0 : 1;
}
