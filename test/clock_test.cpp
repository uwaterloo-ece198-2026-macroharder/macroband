// Host test for main/core/clock.cpp. No ESP-IDF, no hardware.
//
//   clang++ -std=c++17 -Wall -Wextra -Werror -I main \
//       test/clock_test.cpp main/core/clock.cpp -o build/clock_test && build/clock_test
//
// Deliberately standalone rather than wired into the IDF build: it must run
// without a board, a toolchain or a flash cycle.

#include <cstdint>
#include <cstdio>

#include "core/clock.hpp"

namespace {

int failures = 0;

void expect(bool condition, const char *what)
{
    if (!condition) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

void expectEq(uint64_t actual, uint64_t expected, const char *what)
{
    if (actual != expected) {
        std::printf("FAIL: %s (expected %llu, got %llu)\n", what,
                    static_cast<unsigned long long>(expected),
                    static_cast<unsigned long long>(actual));
        ++failures;
    }
}

constexpr uint64_t kBase = 1'790'000'000'000ull;  // a plausible epoch, in ms

void testUnsyncedProducesNothing()
{
    band::Clock clock;
    clock.init(band::Clock::bootIdFrom(0xDEADBEEFCAFEF00Dull));
    expect(!clock.synced(), "fresh clock is unsynced");
    expectEq(clock.epochMs(0), 0, "unsynced epoch is 0");
    expectEq(clock.epochMs(60'000'000), 0, "unsynced epoch stays 0");
}

void testFirstFixSteps()
{
    band::Clock clock;
    clock.init(band::Clock::bootIdFrom(1));
    const auto result = clock.syncTo(kBase, 40, /*mono_us=*/5'000'000);

    expect(result.accepted, "first fix accepted");
    expect(!result.stepped, "first fix is not a step on an existing timeline");
    expect(clock.synced(), "clock is synced");
    // Half the RTT is added, so 20 ms of a 40 ms round trip.
    expectEq(clock.epochMs(5'000'000), kBase + 20, "epoch at receive includes half RTT");

    // The mapping is a straight line afterwards.
    expectEq(clock.epochMs(6'000'000) - clock.epochMs(5'000'000), 1000,
             "epoch advances with the monotonic clock");
}

void testSmallCorrectionSlews()
{
    band::Clock clock;
    clock.init(band::Clock::bootIdFrom(1));
    clock.syncTo(kBase, 0, 0);
    expectEq(clock.epochMs(0), kBase, "initial epoch");

    // Server is 500 ms ahead: below the step threshold, so it must not jump.
    const auto result = clock.syncTo(kBase + 10'500, 0, /*mono_us=*/10'000'000);
    expect(result.accepted, "slew sample accepted");
    expect(!result.stepped, "500 ms correction is slewed, not stepped");
    expectEq(clock.epochMs(10'000'000), kBase + 10'000, "no instant jump on slew");
    expectEq(static_cast<uint64_t>(clock.slewRemainingMs()), 500, "500 ms of slew pending");

    uint64_t previous = clock.epochMs(10'000'000);
    clock.tick(10'000'000);  // baseline tick
    for (uint64_t mono_ms = 11'000; mono_ms <= 35'000; mono_ms += 1'000) {
        clock.tick(mono_ms * 1000);
        const uint64_t now = clock.epochMs(mono_ms * 1000);
        expect(now > previous, "slewing never moves the timeline backwards");
        previous = now;
    }
    expectEq(static_cast<uint64_t>(clock.slewRemainingMs()), 0, "slew converged");
    expectEq(clock.epochMs(35'000'000), kBase + 35'500, "converged onto server time");
}

void testLargeCorrectionSteps()
{
    band::Clock clock;
    clock.init(band::Clock::bootIdFrom(1));
    clock.syncTo(kBase, 0, 0);

    const auto result = clock.syncTo(kBase + 5'000, 0, /*mono_us=*/10'000'000);
    expect(result.accepted, "step sample accepted");
    expect(result.stepped, "5 s correction steps");
    expectEq(clock.epochMs(10'000'000), kBase + 5'000, "stepped immediately");
    expectEq(clock.slewRemainingMs(), 0, "no slew left after a step");
}

void testSlowRoundTripRejected()
{
    band::Clock clock;
    clock.init(band::Clock::bootIdFrom(1));
    clock.syncTo(kBase, 0, 0);

    const auto result = clock.syncTo(kBase + 900, 5'000, 1'000'000);
    expect(!result.accepted, "slow sample rejected");
    expectEq(clock.epochMs(1'000'000), kBase + 1'000, "rejected sample changed nothing");
}

void testBootId()
{
    expectEq(band::Clock::bootIdFrom(0), 1, "zero remaps to 1");
    expectEq(band::Clock::bootIdFrom(0xFFFF'FFFF'FFFF'FFFFull), 0x7FFF'FFFF'FFFF'FFFFull,
             "top bit cleared");
    expectEq(band::Clock::bootIdFrom(0x8000'0000'0000'0001ull), 1, "masked value kept");
}

}  // namespace

int main()
{
    testUnsyncedProducesNothing();
    testFirstFixSteps();
    testSmallCorrectionSlews();
    testLargeCorrectionSteps();
    testSlowRoundTripRejected();
    testBootId();

    if (failures != 0) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("clock: all checks passed\n");
    return 0;
}
