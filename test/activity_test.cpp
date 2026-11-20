// Host test for main/core/activity.cpp. No ESP-IDF, no hardware.
//
//   clang++ -std=c++17 -Wall -Wextra -Werror -I main \
//       test/activity_test.cpp main/core/activity.cpp -o build/activity_test \
//       && build/activity_test
//
// The synthetic cases mirror docs/ACTIVITY_SCORING.md §11: gravity along a
// tilted axis (the strap is never aligned), per-axis sensor noise, and squats
// at a known period and amplitude. They assert the mechanics, not the
// physiology.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "core/activity.hpp"

namespace {

int failures = 0;

void expect(bool condition, const char *what)
{
    if (!condition) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

void expectNear(float actual, float expected, float tolerance, const char *what)
{
    if (std::fabs(actual - expected) > tolerance) {
        std::printf("FAIL: %s (expected %.4f +/- %.4f, got %.4f)\n", what,
                    static_cast<double>(expected), static_cast<double>(tolerance),
                    static_cast<double>(actual));
        ++failures;
    }
}

void expectIn(float actual, float low, float high, const char *what)
{
    if (actual < low || actual > high) {
        std::printf("FAIL: %s (expected %.3f..%.3f, got %.3f)\n", what,
                    static_cast<double>(low), static_cast<double>(high),
                    static_cast<double>(actual));
        ++failures;
    }
}

constexpr float kG = 9.80665f;
constexpr uint32_t kStepMs = 40;  // 25 Hz, matches kSensorLoopTickMs
constexpr float kPi = 3.14159265358979f;

// Deterministic LCG + Box-Muller: the same seed must give the same window
// numbers on every host, so the tolerances below stay meaningful.
struct Rng {
    uint32_t state = 0x9E3779B9u;

    uint32_t next()
    {
        state = state * 1664525u + 1013904223u;
        return state;
    }

    float uniform()
    {
        return static_cast<float>(next() >> 8) * (1.0f / 16777216.0f);
    }

    float gauss()
    {
        const float u1 = std::fmax(uniform(), 1e-7f);
        const float u2 = uniform();
        return std::sqrt(-2.0f * std::log(u1)) * std::cos(2.0f * kPi * u2);
    }
};

// Gravity at ~20 degrees off the sensor's Z axis: nothing may assume "down" is
// -Z, because a volunteer strapped this on.
const float kTiltSin = std::sin(0.35f);
const float kTiltCos = std::cos(0.35f);

band::ActivitySample makeSample(Rng &rng, uint32_t t_ms, float motion_g, float noise_g,
                                float gyro_dps)
{
    band::ActivitySample s{};
    const float vertical = 1.0f + motion_g;
    s.accel_m_s2[0] = (kTiltSin * vertical + rng.gauss() * noise_g) * kG;
    s.accel_m_s2[1] = (rng.gauss() * noise_g) * kG;
    s.accel_m_s2[2] = (kTiltCos * vertical + rng.gauss() * noise_g) * kG;
    s.gyro_dps[0] = rng.gauss() * gyro_dps;
    s.gyro_dps[1] = rng.gauss() * gyro_dps;
    s.gyro_dps[2] = rng.gauss() * gyro_dps;
    s.timestamp_ms = t_ms;
    s.valid = true;
    return s;
}

struct FeedSpec {
    uint32_t duration_ms = 5000;
    float squat_amp_g = 0.0f;   // 0 = still
    float squat_period_s = 3.2f;
    float noise_g = 0.006f;
    float gyro_dps = 0.5f;
    float jerk_g = 0.0f;     // 3.5 Hz additive component: "jerky" movement
    float amp_jitter = 0.0f; // alternating per-rep amplitude: "inconsistent" movement
    // Feed one sample past the end so the last window closes. Without it a
    // 5 s feed is 125 samples spanning [0, 4960] and no boundary is reached.
    bool flush = true;
};

// Feeds `spec.duration_ms` of samples starting at `cursor_ms`, returning every
// window that closed on the way. The cursor advances so cases can chain.
std::vector<band::ActivityWindow> feed(band::ActivityAggregator &agg, Rng &rng,
                                       const FeedSpec &spec, uint32_t &cursor_ms)
{
    std::vector<band::ActivityWindow> closed;
    const uint32_t samples = spec.duration_ms / kStepMs;
    for (uint32_t i = 0; i < samples; ++i) {
        const float t_s = static_cast<float>(cursor_ms) / 1000.0f;
        float motion = 0.0f;
        if (spec.squat_amp_g > 0.0f) {
            motion = spec.squat_amp_g * std::sin(2.0f * kPi * t_s / spec.squat_period_s);
            motion *= 1.0f + spec.amp_jitter * std::sin(kPi * t_s / spec.squat_period_s);
            motion += spec.jerk_g * std::sin(2.0f * kPi * 3.5f * t_s);
        }
        agg.onSample(makeSample(rng, cursor_ms, motion, spec.noise_g, spec.gyro_dps));
        cursor_ms += kStepMs;

        band::ActivityWindow window;
        if (agg.takeWindow(window)) {
            closed.push_back(window);
        }
    }
    if (spec.flush) {
        agg.onSample(makeSample(rng, cursor_ms, 0.0f, spec.noise_g, spec.gyro_dps));
        ++cursor_ms;
        band::ActivityWindow window;
        if (agg.takeWindow(window)) {
            closed.push_back(window);
        }
    }
    return closed;
}

// A 5 s still lead-in so the quiet baseline is measured before any movement.
uint32_t calibrate(band::ActivityAggregator &agg, Rng &rng)
{
    uint32_t cursor = 0;
    const FeedSpec still{};
    feed(agg, rng, still, cursor);
    return cursor;
}

void testStillBandIsNotWorn()
{
    band::ActivityAggregator agg;
    Rng rng;
    agg.setHrContact(false);

    uint32_t cursor = 0;
    const FeedSpec spec{};
    const auto windows = feed(agg, rng, spec, cursor);

    if (windows.empty()) {
        expect(false, "still 5 s closes one window");
        return;
    }
    const auto &w = windows.back();
    expect(!w.worn, "still band with no HR contact is not worn");
    expectNear(w.active_fraction, 0.0f, 0.0f, "still band has no active samples");
    expectNear(w.intensity, 0.0f, 0.0f, "still band reads zero intensity");
    expectIn(w.enmo_g, 0.002f, 0.012f, "still band ENMO is the noise floor");
}

void testStillBandWithContactIsWorn()
{
    band::ActivityAggregator agg;
    Rng rng;
    agg.setHrContact(true);  // a participant sitting quietly, not a band on a table

    uint32_t cursor = 0;
    const auto windows = feed(agg, rng, FeedSpec{}, cursor);

    if (windows.empty()) {
        expect(false, "resting participant closes a window");
        return;
    }
    expect(windows.back().worn, "still band with HR contact is worn");
}

void testUnknownContactDefaultsToWorn()
{
    band::ActivityAggregator agg;  // setHrContact never called
    Rng rng;

    uint32_t cursor = 0;
    const auto windows = feed(agg, rng, FeedSpec{}, cursor);

    if (windows.empty()) {
        expect(false, "unknown-contact window closes");
        return;
    }
    expect(windows.back().worn, "unknown contact stays optimistically worn");
}

void testQuietBaselineIsLearnedThenApplied()
{
    band::ActivityAggregator agg;
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    expectIn(agg.quietEnmo(), 0.002f, 0.012f, "quiet baseline learned from a still window");

    // A second still window must now sit at exactly zero intensity.
    const auto windows = feed(agg, rng, FeedSpec{}, cursor);
    if (windows.empty()) {
        expect(false, "second still window closes");
        return;
    }
    expect(windows.back().intensity == 0.0f, "intensity is zero at the learned baseline");
}

void testSquatWindowIsActive()
{
    band::ActivityAggregator agg;
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec squats{};
    squats.duration_ms = 15000;  // three windows
    squats.squat_amp_g = 0.18f;
    squats.squat_period_s = 3.2f;
    const auto windows = feed(agg, rng, squats, cursor);

    if (windows.size() < 2) {
        expect(false, "15 s of squats closes at least two windows");
        return;
    }
    // Average the windows that are wholly inside the squat block: a single 5 s
    // window covers ~1.5 reps, so its ENMO depends on where the cut falls.
    // A 5 s window at a 3.2 s period is not a whole number of cycles, so one
    // window alone can read 40 % off the long-run mean.
    float intensity = 0.0f;
    float active = 0.0f;
    float enmo = 0.0f;
    int counted = 0;
    for (std::size_t i = 1; i < windows.size(); ++i) {
        expect(windows[i].worn, "squatting band is worn");
        intensity += windows[i].intensity;
        active += windows[i].active_fraction;
        enmo += windows[i].enmo_g;
        ++counted;
    }
    const float n = static_cast<float>(counted);
    expectIn(intensity / n, 0.38f, 0.52f, "0.18 g squat intensity (spec: ~0.44)");
    expectIn(active / n, 0.78f, 0.95f, "0.18 g squat active fraction (spec: ~0.82)");
    expectIn(enmo / n, 0.045f, 0.065f, "0.18 g squat ENMO (spec: ~0.055)");
}

void testFastSquatIsMoreIntense()
{
    band::ActivityAggregator agg;
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec squats{};
    squats.duration_ms = 10000;
    squats.squat_amp_g = 0.25f;
    squats.squat_period_s = 2.4f;
    const auto windows = feed(agg, rng, squats, cursor);

    if (windows.empty()) {
        expect(false, "fast squat closes a window");
        return;
    }
    expect(windows.back().intensity > 0.50f, "0.25 g squat is more intense than 0.18 g");
}

void testSlowSmallSquatIsNotIdle()
{
    // The population this exists for: small, slow, deliberate movement. It must
    // clear the server's intensity < 0.05 idle test.
    band::ActivityAggregator agg;
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec squats{};
    squats.duration_ms = 10000;
    squats.squat_amp_g = 0.12f;
    squats.squat_period_s = 4.0f;
    const auto windows = feed(agg, rng, squats, cursor);

    if (windows.empty()) {
        expect(false, "slow squat closes a window");
        return;
    }
    expect(windows.back().intensity > 0.10f, "slow 0.12 g squat is not idle");
}

void testWindowLengthIsOneHundredTwentyFiveSamples()
{
    band::ActivityAggregator agg;
    Rng rng;

    uint32_t cursor = 0;
    FeedSpec spec{};
    spec.duration_ms = 25000;
    const auto windows = feed(agg, rng, spec, cursor);

    expect(windows.size() == 5, "25 s yields five 5 s windows");
}

void testInvalidSamplesAreIgnored()
{
    band::ActivityAggregator agg;
    Rng rng;

    band::ActivitySample bad{};
    bad.timestamp_ms = 0;
    bad.valid = false;
    for (int i = 0; i < 1000; ++i) {
        agg.onSample(bad);
    }
    band::ActivityWindow window;
    expect(!agg.takeWindow(window), "invalid samples never close a window");

    uint32_t cursor = 0;
    const auto windows = feed(agg, rng, FeedSpec{}, cursor);
    expect(windows.size() == 1, "valid samples after a bad run still close a window");
}

void testShortWindowAfterAStallIsDropped()
{
    band::ActivityAggregator agg;
    Rng rng;

    uint32_t cursor = 0;
    FeedSpec partial{};
    partial.duration_ms = 1000;  // 25 samples, well under half a window
    feed(agg, rng, partial, cursor);

    // 60 s later the band resumes; the 25-sample window must not be published.
    cursor = 60000;
    band::ActivitySample first = makeSample(rng, cursor, 0.0f, 0.006f, 0.5f);
    agg.onSample(first);
    band::ActivityWindow window;
    expect(!agg.takeWindow(window), "a window with no coverage is not published");

    FeedSpec resume{};
    resume.duration_ms = 6000;
    const auto windows = feed(agg, rng, resume, cursor);
    expect(!windows.empty(), "the resynced window still closes normally");
}

void testGyroAloneMarksWorn()
{
    // Rotating on a table is still "in use": only stillness can mean not-worn.
    band::ActivityAggregator agg;
    Rng rng;
    agg.setHrContact(false);

    uint32_t cursor = 0;
    FeedSpec spec{};
    spec.gyro_dps = 40.0f;
    const auto windows = feed(agg, rng, spec, cursor);

    if (windows.empty()) {
        expect(false, "rotating band closes a window");
        return;
    }
    expect(windows.back().worn, "rotation alone marks the band worn");
}


// --- rep detection (ACTIVITY_SCORING §5) --------------------------------

int totalReps(const std::vector<band::ActivityWindow> &windows)
{
    int total = 0;
    for (const auto &w : windows) {
        total += w.reps;
    }
    return total;
}

void testRepGateMapping()
{
    // The name decides the band; the category only rules out non-rep blocks.
    expect(band::repGateFor("goblet_squat", "strength") == band::RepGate::LowerBody,
           "goblet_squat is lower body");
    expect(band::repGateFor("step_ups", nullptr) == band::RepGate::LowerBody,
           "step_ups is lower body");
    expect(band::repGateFor("sit_to_stand", "strength") == band::RepGate::LowerBody,
           "sit_to_stand is lower body");
    expect(band::repGateFor("bodyweight_rows", "strength") == band::RepGate::UpperBody,
           "rows are upper body");
    expect(band::repGateFor("bicep_curl", nullptr) == band::RepGate::UpperBody,
           "curls are upper body");
    expect(band::repGateFor("leg_press", nullptr) == band::RepGate::LowerBody,
           "leg press is lower body despite 'press'");
    expect(band::repGateFor("cardio", "endurance") == band::RepGate::Off,
           "endurance work is not rep-counted");
    expect(band::repGateFor("goblet_squat", "endurance") == band::RepGate::Off,
           "the block type can veto rep counting");
    expect(band::repGateFor(nullptr, "strength") == band::RepGate::Off,
           "no exercise means no reps");
    expect(band::repGateFor("", nullptr) == band::RepGate::Off, "empty exercise is off");
    expect(band::repGateFor("mystery_move", "strength") == band::RepGate::Generic,
           "an unrecognised exercise still counts, on the wide band");
}

void testCategoryGateMapping()
{
    using band::RepGate;
    using band::repGateFor;
    // The clinic categories decide the band, whatever the name says.
    expect(repGateFor("goblet_squat", "squat_lunge") == RepGate::LowerBody,
           "squat_lunge is lower body");
    expect(repGateFor("chest_press", "push") == RepGate::UpperBody, "push is upper body");
    expect(repGateFor("bicep_curl", "pull") == RepGate::UpperBody, "pull is upper body");
    expect(repGateFor("kettlebell_swing", "hinge") == RepGate::Generic,
           "hinge uses the wide band");
    expect(repGateFor("glute_bridge", "hinge") == RepGate::Generic,
           "category beats the 'bridge' name token");
    expect(repGateFor("mountain_climbers", "core") == RepGate::Generic,
           "core uses the wide band");
    expect(repGateFor("farmers_carry", "carry") == RepGate::Off, "carry is not counted");
    expect(repGateFor("hamstring_stretch", "stretch") == RepGate::Off,
           "stretch is not counted");
    expect(repGateFor("arm_rainbows", "mobility") == RepGate::Generic,
           "mobility counts slow sweeps on the wide band");
    expect(repGateFor("Goblet Squat", "Squat_Lunge") == RepGate::LowerBody,
           "category match ignores case");
    expect(repGateFor("chest_press", "push_pull") == RepGate::UpperBody,
           "an unknown category uses the name rule (press -> upper)");

    // `tracking` overrides the category default.
    expect(repGateFor("wall_sit", "squat_lunge", "hold") == RepGate::Off,
           "a hold never counts reps");
    expect(repGateFor("plank", "core", "hold") == RepGate::Off, "plank hold is off");
    expect(repGateFor("chest_press", "push", "timed") == RepGate::Off, "timed is off");
    expect(repGateFor("chest_press", "push", "none") == RepGate::Off, "none is off");
    expect(repGateFor("chest_press", "push", "future_mode") == RepGate::Off,
           "an unknown tracking mode never guesses a count");
    expect(repGateFor("chest_press", "push", "") == RepGate::UpperBody,
           "an empty tracking string is treated as unset");
    expect(repGateFor("dead_bug", "core", "reps") == RepGate::Generic,
           "reps on a counted category keeps its band");
    expect(repGateFor("leg_raise", "stretch", "reps") == RepGate::LowerBody,
           "explicit reps on a non-counted category falls back to the name");
    expect(repGateFor("mystery", "mobility", "reps") == RepGate::Generic,
           "explicit reps never ends up Off");
    expect(repGateFor("goblet_squat", nullptr, "reps") == RepGate::LowerBody,
           "reps without a category uses the name");
    expect(repGateFor(nullptr, "push", "reps") == RepGate::Off,
           "no exercise is always off");
}

float totalTimed(const std::vector<band::ActivityWindow> &windows)
{
    float total = 0.0f;
    for (const auto &w : windows) {
        if (w.has_timed) {
            total += w.timed_s;
        }
    }
    return total;
}

void testTimedModeMapping()
{
    using band::TimedMode;
    using band::timedModeFor;
    expect(timedModeFor("wall_sit", "squat_lunge", "hold") == TimedMode::Hold, "hold tracking");
    expect(timedModeFor("plank", "core", "hold") == TimedMode::Hold, "plank hold");
    expect(timedModeFor("farmers_carry", "carry", nullptr) == TimedMode::Timed,
           "carry defaults to timed");
    expect(timedModeFor("hamstring_stretch", "stretch", nullptr) == TimedMode::Hold,
           "stretch defaults to hold");
    expect(timedModeFor("farmers_carry", "carry", "none") == TimedMode::None,
           "tracking none overrides the carry default");
    expect(timedModeFor("goblet_squat", "squat_lunge", nullptr) == TimedMode::None,
           "rep categories are not timed");
    expect(timedModeFor("goblet_squat", "squat_lunge", "reps") == TimedMode::None,
           "reps tracking is not timed");
    expect(timedModeFor("arm_rainbows", "mobility", nullptr) == TimedMode::None,
           "mobility is neither counted nor timed");
    expect(timedModeFor("plank", "core", "future_mode") == TimedMode::None,
           "an unknown tracking mode is not timed");
    expect(timedModeFor(nullptr, "stretch", "hold") == TimedMode::None,
           "no exercise is never timed");
}

void testStillHoldCountsFullWindows()
{
    band::ActivityAggregator agg;
    agg.setHrContact(true);  // a still band is only worn with skin contact
    Rng rng;
    uint32_t cursor = calibrate(agg, rng);
    agg.setAssignment("plank", "core", "hold");

    FeedSpec still{};
    still.duration_ms = 15000;
    const auto windows = feed(agg, rng, still, cursor);

    expect(agg.timedMode() == band::TimedMode::Hold, "plank hold sets the timed mode");
    expect(windows.size() == 3, "15 s of hold closes three windows");
    for (const auto &w : windows) {
        expect(w.worn, "a still band with contact is worn");
        expect(w.has_timed, "every hold window carries timed seconds");
        expectIn(w.timed_s, 4.5f, 5.0f, "a still 5 s window is ~5 s of hold");
        expect(w.reps == 0, "a hold counts no reps");
    }
    expectIn(totalTimed(windows), 14.0f, 15.0f, "15 s still is ~15 s of hold");
}

void testMovingDuringHoldEarnsLittleTime()
{
    band::ActivityAggregator agg;
    Rng rng;
    uint32_t cursor = calibrate(agg, rng);
    agg.setAssignment("wall_sit", "squat_lunge", "hold");

    FeedSpec squats{};
    squats.duration_ms = 15000;
    squats.squat_amp_g = 0.18f;
    squats.squat_period_s = 3.2f;
    const auto windows = feed(agg, rng, squats, cursor);

    // Squat motion is above the active floor ~82 % of the time, so a "hold"
    // that is really a squat set earns at most a few seconds.
    expect(totalTimed(windows) < 4.5f, "moving through a hold earns little hold time");
}

void testCarryCountsMovingTime()
{
    band::ActivityAggregator agg;
    Rng rng;
    uint32_t cursor = calibrate(agg, rng);
    agg.setAssignment("farmers_carry", "carry", nullptr);

    FeedSpec walk{};
    walk.duration_ms = 15000;
    walk.squat_amp_g = 0.18f;
    walk.squat_period_s = 1.1f;
    const auto windows = feed(agg, rng, walk, cursor);

    expect(agg.timedMode() == band::TimedMode::Timed, "carry sets the timed mode");
    expect(agg.repGate() == band::RepGate::Off, "carry counts no reps");
    expectIn(totalTimed(windows), 9.0f, 15.0f, "15 s of carrying is mostly moving time");
    expect(totalReps(windows) == 0, "carry windows report zero reps");

    FeedSpec still{};
    still.duration_ms = 10000;
    agg.setHrContact(true);
    const auto rest = feed(agg, rng, still, cursor);
    expect(totalTimed(rest) < 1.5f, "standing still earns no carry time");
}

void testTimedSecondsResetOnReassignment()
{
    band::ActivityAggregator agg;
    agg.setHrContact(true);
    Rng rng;
    uint32_t cursor = calibrate(agg, rng);
    agg.setAssignment("plank", "core", "hold");

    FeedSpec part{};
    part.duration_ms = 3000;
    part.flush = false;
    (void)feed(agg, rng, part, cursor);

    // Switch mid-window: the 3 s of plank must not show up under the squat.
    agg.setAssignment("goblet_squat", "squat_lunge", nullptr);
    FeedSpec rest{};
    rest.duration_ms = 2000;
    const auto windows = feed(agg, rng, rest, cursor);
    expect(!windows.empty(), "the window still closes after reassignment");
    for (const auto &w : windows) {
        expect(!w.has_timed, "a rep exercise carries no timed seconds");
    }
}

void testCutClampsTimedSecondsToTheWindow()
{
    band::ActivityAggregator agg;
    agg.setHrContact(true);
    Rng rng;
    uint32_t cursor = calibrate(agg, rng);
    agg.setAssignment("plank", "core", "hold");

    FeedSpec still{};
    still.duration_ms = 4800;
    still.flush = false;
    (void)feed(agg, rng, still, cursor);
    // A late frame tick cuts well after the 5 s mark.
    expect(agg.cut(cursor + 2000), "the late cut publishes the window");
    band::ActivityWindow w;
    expect(agg.takeWindow(w), "the cut window can be taken");
    expect(w.has_timed && w.timed_s <= 5.0f, "timed seconds never exceed the window");
}

void testTotalsRunAcrossWindows()
{
    band::ActivityAggregator agg;
    Rng rng;
    uint32_t cursor = calibrate(agg, rng);
    agg.setAssignment("goblet_squat", "squat_lunge");

    FeedSpec squats{};
    squats.duration_ms = 30000;
    squats.squat_amp_g = 0.18f;
    squats.squat_period_s = 3.2f;
    const auto windows = feed(agg, rng, squats, cursor);

    expect(windows.size() >= 5, "30 s closes several windows");
    expect(agg.totalReps() == totalReps(windows),
           "the running total equals the sum of the published windows");
    expectIn(static_cast<float>(agg.totalReps()), 8.0f, 10.0f,
             "30 s of 3.2 s squats totals ~9 reps");

    // A new assignment starts the total from zero.
    agg.setAssignment("bicep_curl", "pull");
    expect(agg.totalReps() == 0, "reassignment clears the rep total");
    expect(agg.totalTimedS() == 0.0f, "reassignment clears the time total");
}

void testTotalsCountWindowsNobodyTook()
{
    // No relay: the frame builder never calls cut(), windows close on the
    // sample boundary and are never taken. The total must still count them.
    band::ActivityAggregator agg;
    Rng rng;
    uint32_t cursor = calibrate(agg, rng);
    agg.setAssignment("goblet_squat", "squat_lunge");
    uint32_t t = cursor;
    for (uint32_t i = 0; i < 20000 / kStepMs; ++i) {
        const float t_s = static_cast<float>(t) / 1000.0f;
        const float motion = 0.18f * std::sin(2.0f * kPi * t_s / 3.2f);
        agg.onSample(makeSample(rng, t, motion, 0.006f, 0.5f));
        t += kStepMs;
    }
    expectIn(static_cast<float>(agg.totalReps()), 4.0f, 7.0f,
             "reps are totalled even when no window is taken");
}

void testHoldTotalAccumulates()
{
    band::ActivityAggregator agg;
    agg.setHrContact(true);
    Rng rng;
    uint32_t cursor = calibrate(agg, rng);
    agg.setAssignment("plank", "core", "hold");

    FeedSpec still{};
    still.duration_ms = 20000;
    (void)feed(agg, rng, still, cursor);
    expectIn(agg.totalTimedS(), 19.0f, 20.0f, "20 s still totals ~20 s of hold");
    expect(agg.totalReps() == 0, "a hold totals no reps");

    // Off the body (no contact, no motion) adds nothing.
    agg.setHrContact(false);
    const float before = agg.totalTimedS();
    (void)feed(agg, rng, still, cursor);
    expectNear(agg.totalTimedS(), before, 0.01f, "a band on a table adds no hold time");
}

void testHoldTrackingCountsNothing()
{
    band::ActivityAggregator agg;
    agg.setAssignment("wall_sit", "squat_lunge", "hold");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec squats{};
    squats.duration_ms = 15000;
    squats.squat_amp_g = 0.18f;
    squats.squat_period_s = 3.2f;
    const auto windows = feed(agg, rng, squats, cursor);

    expect(agg.repGate() == band::RepGate::Off, "hold tracking turns the gate off");
    expect(totalReps(windows) == 0, "a hold sends no reps even if the arm moves");
    expect(!windows.empty() && windows.back().intensity > 0.3f,
           "intensity is still measured during a hold");
}

void testPullCategoryCountsCurls()
{
    band::ActivityAggregator agg;
    // A name the old token rule did not know: only the category says "pull".
    agg.setAssignment("hammer_thing", "pull");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec curls{};
    curls.duration_ms = 20000;
    curls.squat_amp_g = 0.22f;
    curls.squat_period_s = 1.1f;
    const auto windows = feed(agg, rng, curls, cursor);

    expect(agg.repGate() == band::RepGate::UpperBody, "pull maps to the upper-body band");
    expectIn(static_cast<float>(totalReps(windows)), 16.0f, 19.0f,
             "20 s of 1.1 s reps counts ~18 on the pull band");
}

void testAssignedSquatCountsReps()
{
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec squats{};
    squats.duration_ms = 15000;
    squats.squat_amp_g = 0.18f;
    squats.squat_period_s = 3.2f;
    const auto windows = feed(agg, rng, squats, cursor);

    // 15 s at 3.2 s per rep is 4.7 cycles, so four complete reps and one in
    // progress. Window cuts move a rep either side of a boundary but never lose
    // or duplicate one.
    const int reps = totalReps(windows);
    expectIn(static_cast<float>(reps), 4.0f, 5.0f, "15 s of 3.2 s squats counts 4 reps");
    expect(agg.lastRepPeriodS() > 3.0f && agg.lastRepPeriodS() < 3.4f,
           "measured rep period is ~3.2 s");
    expectIn(agg.lastRepAmplitude(), 50.0f, 100.0f,
             "rep amplitude is ~78 cm vertical displacement");
    for (const auto &w : windows) {
        expect(w.reps_consistent, "clean squat reps agree at both thresholds");
    }
}

void testLongSetDoesNotDrift()
{
    // A minute of continuous squats: 18.8 cycles, 18 completed. Catches an
    // off-by-one per window, which a short set would hide.
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec squats{};
    squats.duration_ms = 60000;
    squats.squat_amp_g = 0.18f;
    squats.squat_period_s = 3.2f;
    const auto windows = feed(agg, rng, squats, cursor);

    expectIn(static_cast<float>(totalReps(windows)), 17.0f, 19.0f,
             "60 s of 3.2 s squats counts 18 reps");
}

void testStillBandWithAssignmentCountsNoReps()
{
    // False reps on a resting participant are the failure mode that destroys
    // instructor trust: nothing on the card, but a rep count climbing.
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = 0;
    const auto windows = feed(agg, rng, FeedSpec{}, cursor);
    expect(totalReps(windows) == 0, "a still band with an assignment counts no reps");
}

void testNoAssignmentCountsNothing()
{
    band::ActivityAggregator agg;  // gate stays Off
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec squats{};
    squats.duration_ms = 15000;
    squats.squat_amp_g = 0.18f;
    squats.squat_period_s = 3.2f;
    const auto windows = feed(agg, rng, squats, cursor);

    expect(totalReps(windows) == 0, "an unassigned band counts no reps");
    expect(!windows.empty(), "the windows still close and carry intensity");
    expect(windows.back().intensity > 0.3f, "volume is still measured without an assignment");
}

void testArmSwingIsRejectedByThePeriodGate()
{
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec wave{};
    wave.duration_ms = 15000;
    wave.squat_amp_g = 0.20f;
    wave.squat_period_s = 0.67f;  // 1.5 Hz arm swing: a perfect "rep" otherwise
    const auto windows = feed(agg, rng, wave, cursor);

    expect(totalReps(windows) == 0, "a 1.5 Hz arm swing is not a squat");
}

void testUpperBodyGateAcceptsCurls()
{
    band::ActivityAggregator agg;
    agg.setAssignment("bicep_curl", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec curls{};
    curls.duration_ms = 15000;
    curls.squat_amp_g = 0.22f;
    curls.squat_period_s = 1.1f;
    const auto windows = feed(agg, rng, curls, cursor);

    // 15 s at 1.1 s per rep is 13.6 cycles.
    const int reps = totalReps(windows);
    expectIn(static_cast<float>(reps), 12.0f, 14.0f, "15 s of 1.1 s curls counts 13 reps");
}

void testLowerBodyGateRejectsTheSameCurls()
{
    // Same movement, wrong assignment: a 1.1 s cycle is faster than a squat can
    // be done, so it must not be counted as one.
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec curls{};
    curls.duration_ms = 15000;
    curls.squat_amp_g = 0.22f;
    curls.squat_period_s = 1.1f;
    const auto windows = feed(agg, rng, curls, cursor);

    expect(totalReps(windows) == 0, "a 1.1 s cycle is not a squat");
}

void testSlowSmallSquatIsCounted()
{
    band::ActivityAggregator agg;
    agg.setAssignment("sit_to_stand", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec slow{};
    slow.duration_ms = 20000;
    slow.squat_amp_g = 0.12f;
    slow.squat_period_s = 4.0f;
    const auto windows = feed(agg, rng, slow, cursor);

    // 20 s at 4.0 s per rep is 5.0 cycles.
    const int reps = totalReps(windows);
    expectIn(static_cast<float>(reps), 4.0f, 5.0f,
             "20 s of 4 s sit-to-stands counts 5 reps at 0.12 g");
}

void testTinyMovementIsFlaggedLowConfidence()
{
    // 0.03 g crosses the primary threshold (which floors at 0.02 g) but not the
    // stricter one at 1.6x. The rep count is still sent; the flag says do not
    // trust it for a quality score.
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec tiny{};
    tiny.duration_ms = 60000;
    tiny.squat_amp_g = 0.03f;
    tiny.squat_period_s = 3.2f;
    const auto windows = feed(agg, rng, tiny, cursor);

    int counted = 0;
    int flagged = 0;
    for (const auto &w : windows) {
        if (w.reps > 0) {
            ++counted;
            if (!w.reps_consistent) {
                ++flagged;
            }
        }
    }
    // Not every window: at this amplitude the stricter counter occasionally
    // catches a rep the noise pushes over its threshold. It must flag most of
    // them, though - a detector that "counts" a 0.03 g wobble is not measuring
    // repetition (measured: 7 of 12).
    expect(counted >= 10, "the tiny movement still produces counts");
    expect(flagged >= counted * 2 / 3,
           "a too-small movement is flagged as unreliable in most windows");
}

void testChangingAssignmentRestartsDetection()
{
    band::ActivityAggregator agg;
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec squats{};
    squats.duration_ms = 8000;
    squats.squat_amp_g = 0.18f;
    squats.squat_period_s = 3.2f;

    agg.setAssignment("goblet_squat", "strength");
    feed(agg, rng, squats, cursor);

    // Mid-set reassignment must not carry a partial rep or unconsumed pending
    // window into the new exercise.
    agg.setAssignment("bicep_curl", "strength");
    expect(agg.lastRepPeriodS() == 0.0f, "reassignment clears the last-rep state");
    band::ActivityWindow leaked{};
    expect(!agg.takeWindow(leaked), "reassignment clears any unconsumed pending window");

    FeedSpec curls{};
    curls.duration_ms = 8000;
    curls.squat_amp_g = 0.22f;
    curls.squat_period_s = 1.1f;
    const auto windows = feed(agg, rng, curls, cursor);
    expect(totalReps(windows) > 0, "curls count after the reassignment");
}


// --- quality (ACTIVITY_SCORING §6, §7) -----------------------------------

// The newest window that carries a quality score, or false if none does.
bool lastQuality(const std::vector<band::ActivityWindow> &windows, band::ActivityWindow &out)
{
    for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
        if (it->has_quality) {
            out = *it;
            return true;
        }
    }
    return false;
}

// One 20 s set at the given amplitude, after any earlier set has aged out of
// the 20 s rep buffer.
std::vector<band::ActivityWindow> runSet(band::ActivityAggregator &agg, Rng &rng,
                                        uint32_t &cursor, float amp, float jerk, float jitter)
{
    FeedSpec rest{};
    rest.duration_ms = 25000;  // ages the buffer; leaves the baseline alone
    feed(agg, rng, rest, cursor);

    FeedSpec set{};
    set.duration_ms = 35000;  // long enough that the ramp-up reps age out
    set.squat_amp_g = amp;
    set.squat_period_s = 3.2f;
    set.jerk_g = jerk;
    set.amp_jitter = jitter;
    return feed(agg, rng, set, cursor);
}

void testCutPublishesTheOpenWindowOnce()
{
    // The frame builder cuts on its own tick. Each cut must yield exactly one
    // window: if it yielded none, the next frame would repeat the previous
    // window and the server would count its reps twice.
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);

    FeedSpec part{};
    part.duration_ms = 3000;  // 60 % of a window: enough coverage to publish
    part.squat_amp_g = 0.18f;
    part.squat_period_s = 3.2f;
    part.flush = false;
    feed(agg, rng, part, cursor);

    const bool published = agg.cut(cursor);
    expect(published, "a 60 % window publishes on demand");

    band::ActivityWindow window;
    expect(agg.takeWindow(window), "the cut window is available");
    expect(window.intensity > 0.1f, "the cut window carries the partial summary");
    expect(!agg.cut(cursor + 100), "a cut with no new samples publishes nothing");
}

void testQualityAppearsAfterCalibration()
{
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec squats{};
    squats.duration_ms = 20000;
    squats.squat_amp_g = 0.18f;
    squats.squat_period_s = 3.2f;
    const auto windows = feed(agg, rng, squats, cursor);

    // The first three reps calibrate; quality starts at the fourth.
    expect(!windows.front().has_quality, "the first window has no quality yet");
    band::ActivityWindow scored{};
    expect(lastQuality(windows, scored), "a later window carries quality");
    expect(agg.baseline().valid, "the baseline is captured by the third rep");
    expectIn(agg.baseline().amp, 50.0f, 100.0f, "baseline amplitude is ~78 cm");
}

void testGoodRepsScoreHigh()
{
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    band::ActivityWindow w{};
    const auto windows = runSet(agg, rng, cursor, 0.18f, 0.0f, 0.0f);
    expect(lastQuality(windows, w), "a settled set has quality");
    expectIn(w.quality.rom, 0.85f, 1.0f, "steady amplitude scores full rom");
    expectIn(w.quality.consistency, 0.85f, 1.0f, "identical reps score high consistency");
    expectIn(w.quality.smoothness, 0.80f, 1.0f, "sinusoidal reps score high smoothness");
}

void testHalfRomScoresZero()
{
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    runSet(agg, rng, cursor, 0.18f, 0.0f, 0.0f);  // establishes the baseline

    band::ActivityWindow w{};
    const auto windows = runSet(agg, rng, cursor, 0.09f, 0.0f, 0.0f);
    expect(lastQuality(windows, w), "the reduced set still has quality");
    expectIn(w.quality.rom, 0.0f, 0.15f, "half the baseline amplitude scores ~0 rom");
    // The participant is also moving half as much, which is what the volume
    // fields are for; intensity is not a quality dimension.
    expect(w.quality.consistency > 0.5f, "moving consistently, just smaller");
}

void testJerkyMovementScoresLowSmoothness()
{
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    runSet(agg, rng, cursor, 0.18f, 0.0f, 0.0f);

    band::ActivityWindow w{};
    const auto windows = runSet(agg, rng, cursor, 0.18f, 0.12f, 0.0f);
    expect(lastQuality(windows, w), "the jerky set still has quality");
    expectIn(w.quality.smoothness, 0.0f, 0.35f, "jerky movement scores low smoothness");
    expect(w.quality.rom > 0.8f, "amplitude is unaffected by the jerk");
}

void testAmplitudeJitterLowersConsistency()
{
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    runSet(agg, rng, cursor, 0.18f, 0.0f, 0.0f);

    band::ActivityWindow w{};
    const auto windows = runSet(agg, rng, cursor, 0.18f, 0.0f, 0.6f);
    expect(lastQuality(windows, w), "the inconsistent set still has quality");
    expect(w.quality.consistency < 0.55f, "alternating amplitudes lower consistency");
}

void testRestoredBaselineSkipsCalibration()
{
    band::ActivityAggregator agg;
    agg.setAssignment("goblet_squat", "strength");
    // What the application would load from NVS for a returning participant
    // (vertical displacement in cm for a 0.18 g, 3.2 s squat).
    agg.setBaseline(
        band::QualityBaseline{63.0f, 0.0006f, band::MotionChannel::Vertical, true});
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec squats{};
    squats.duration_ms = 20000;
    squats.squat_amp_g = 0.18f;
    squats.squat_period_s = 3.2f;
    const auto windows = feed(agg, rng, squats, cursor);

    band::ActivityWindow w{};
    expect(lastQuality(windows, w), "a restored baseline yields quality in the first set");
    expectIn(w.quality.rom, 0.85f, 1.0f, "the restored baseline matches this participant");
}

void testNoQualityWithoutAssignment()
{
    band::ActivityAggregator agg;  // gate Off
    Rng rng;

    uint32_t cursor = calibrate(agg, rng);
    FeedSpec squats{};
    squats.duration_ms = 25000;
    squats.squat_amp_g = 0.18f;
    squats.squat_period_s = 3.2f;
    const auto windows = feed(agg, rng, squats, cursor);

    for (const auto &w : windows) {
        expect(!w.has_quality, "no assignment means no quality");
    }
    expect(!agg.baseline().valid, "no assignment means no baseline");
}

// Pure rotational movement (e.g. forearm curl or arm rainbow) rotating gravity
// around an oblique body axis so nothing assumes strap alignment.
band::ActivitySample makeRotSample(uint32_t t_ms, float angle_deg, float omega_dps)
{
    band::ActivitySample s{};
    const float rad = angle_deg * (kPi / 180.0f);
    // Rotating the body +rad around +Y moves world +Z gravity to [-sin, 0, cos]
    // in the body frame (right-handed).
    s.accel_m_s2[0] = -std::sin(rad) * kG;
    s.accel_m_s2[1] = 0.0f;
    s.accel_m_s2[2] = std::cos(rad) * kG;
    s.gyro_dps[0] = 0.0f;
    s.gyro_dps[1] = omega_dps;
    s.gyro_dps[2] = 0.0f;
    s.timestamp_ms = t_ms;
    s.valid = true;
    return s;
}

void testRotationalCurlsAndHalfRom()
{
    band::ActivityAggregator agg;
    agg.setAssignment("Bicep curls", "pull");
    uint32_t t = 0;

    // 5 s still lead-in.
    for (int i = 0; i < 125; ++i) {
        agg.onSample(makeRotSample(t, 0.0f, 0.0f));
        t += kStepMs;
    }

    // 25 s of 120 deg peak-to-peak curls at 3.0 s period (~8.3 cycles).
    std::vector<band::ActivityWindow> full_wins;
    for (int i = 0; i <= 625; ++i) {
        const float ts = static_cast<float>(i) * 0.04f;
        const float ang = 60.0f * (1.0f - std::cos(2.0f * kPi * ts / 3.0f));
        const float omg = 60.0f * (2.0f * kPi / 3.0f) * std::sin(2.0f * kPi * ts / 3.0f);
        agg.onSample(makeRotSample(t, ang, omg));
        t += kStepMs;
        band::ActivityWindow w;
        if (agg.takeWindow(w)) full_wins.push_back(w);
    }
    expect(agg.activeChannel() == band::MotionChannel::Rotational,
           "bicep curls auto-select the rotational channel");
    expectIn(static_cast<float>(totalReps(full_wins)), 7.0f, 9.0f,
             "24 s of 3 s curls counts ~8 reps");
    band::ActivityWindow full_q{};
    expect(lastQuality(full_wins, full_q), "full curls produce quality");
    expectIn(full_q.quality.rom, 0.85f, 1.0f, "full curls score high rom");
    expectIn(full_q.quality.consistency, 0.80f, 1.0f, "steady curls score high consistency");

    // 18 s of half-ROM (55 deg) curls -> rom must drop sharply!
    std::vector<band::ActivityWindow> half_wins;
    for (int i = 0; i < 450; ++i) {
        const float ts = static_cast<float>(i) * 0.04f;
        const float ang = 27.5f * (1.0f - std::cos(2.0f * kPi * ts / 3.0f));
        const float omg = 27.5f * (2.0f * kPi / 3.0f) * std::sin(2.0f * kPi * ts / 3.0f);
        agg.onSample(makeRotSample(t, ang, omg));
        t += kStepMs;
        band::ActivityWindow w;
        if (agg.takeWindow(w)) half_wins.push_back(w);
    }
    band::ActivityWindow half_q{};
    expect(lastQuality(half_wins, half_q), "half-ROM curls still produce quality");
    expectIn(half_q.quality.rom, 0.0f, 0.25f, "half-ROM curls drop rom sharply");
}

void testMobilityArmRainbowsCountSlowSweeps()
{
    band::ActivityAggregator agg;
    agg.setAssignment("Arm rainbows", "mobility");
    uint32_t t = 0;
    for (int i = 0; i < 125; ++i) {
        agg.onSample(makeRotSample(t, 0.0f, 0.0f));
        t += kStepMs;
    }
    // 25 s of slow 4.5 s, 180 deg arm rainbows (~5.5 cycles).
    std::vector<band::ActivityWindow> wins;
    for (int i = 0; i < 625; ++i) {
        const float ts = static_cast<float>(i) * 0.04f;
        const float ang = 90.0f * (1.0f - std::cos(2.0f * kPi * ts / 4.5f));
        const float omg = 90.0f * (2.0f * kPi / 4.5f) * std::sin(2.0f * kPi * ts / 4.5f);
        agg.onSample(makeRotSample(t, ang, omg));
        t += kStepMs;
        band::ActivityWindow w;
        if (agg.takeWindow(w)) wins.push_back(w);
    }
    expectIn(static_cast<float>(totalReps(wins)), 4.0f, 6.0f,
             "slow 4.5 s arm rainbows count ~5 reps on mobility category");
}

void testPostureBreakStopsHoldTimer()
{
    band::ActivityAggregator agg;
    agg.setHrContact(true);
    agg.setAssignment("Plank", "core", "hold");
    uint32_t t = 0;

    // 10 s solid horizontal plank hold -> earns ~10 s and high stability quality.
    std::vector<band::ActivityWindow> hold_wins;
    for (int i = 0; i < 251; ++i) {
        agg.onSample(makeRotSample(t, 0.0f, 0.0f));
        t += kStepMs;
        band::ActivityWindow w;
        if (agg.takeWindow(w)) hold_wins.push_back(w);
    }
    expectIn(totalTimed(hold_wins), 9.0f, 10.0f, "solid 10 s plank earns ~10 s");
    expect(!hold_wins.empty() && hold_wins.back().has_quality &&
               hold_wins.back().quality.consistency > 0.85f,
           "steady plank reports high hold stability quality");

    // Rotate 60 deg over 1 s (breaking plank posture) -> loses hold lock while moving.
    std::vector<band::ActivityWindow> break_wins;
    for (int i = 0; i < 125; ++i) {
        const float ang = i < 25 ? static_cast<float>(i) * 2.4f : 60.0f;
        const float omg = i < 25 ? 60.0f : 0.0f;
        agg.onSample(makeRotSample(t, ang, omg));
        t += kStepMs;
        band::ActivityWindow w;
        if (agg.takeWindow(w)) break_wins.push_back(w);
    }
    expect(!break_wins.empty() && break_wins.back().timed_s < 4.5f,
           "breaking plank posture pauses hold accumulation during the transition");
}

}  // namespace

int main()
{
    testStillBandIsNotWorn();
    testStillBandWithContactIsWorn();
    testUnknownContactDefaultsToWorn();
    testQuietBaselineIsLearnedThenApplied();
    testSquatWindowIsActive();
    testFastSquatIsMoreIntense();
    testSlowSmallSquatIsNotIdle();
    testWindowLengthIsOneHundredTwentyFiveSamples();
    testInvalidSamplesAreIgnored();
    testShortWindowAfterAStallIsDropped();
    testGyroAloneMarksWorn();
    testRepGateMapping();
    testCategoryGateMapping();
    testHoldTrackingCountsNothing();
    testTotalsRunAcrossWindows();
    testTotalsCountWindowsNobodyTook();
    testHoldTotalAccumulates();
    testTimedModeMapping();
    testStillHoldCountsFullWindows();
    testMovingDuringHoldEarnsLittleTime();
    testCarryCountsMovingTime();
    testTimedSecondsResetOnReassignment();
    testCutClampsTimedSecondsToTheWindow();
    testPullCategoryCountsCurls();
    testAssignedSquatCountsReps();
    testLongSetDoesNotDrift();
    testStillBandWithAssignmentCountsNoReps();
    testNoAssignmentCountsNothing();
    testArmSwingIsRejectedByThePeriodGate();
    testUpperBodyGateAcceptsCurls();
    testLowerBodyGateRejectsTheSameCurls();
    testSlowSmallSquatIsCounted();
    testTinyMovementIsFlaggedLowConfidence();
    testChangingAssignmentRestartsDetection();
    testCutPublishesTheOpenWindowOnce();
    testQualityAppearsAfterCalibration();
    testGoodRepsScoreHigh();
    testHalfRomScoresZero();
    testJerkyMovementScoresLowSmoothness();
    testAmplitudeJitterLowersConsistency();
    testRestoredBaselineSkipsCalibration();
    testNoQualityWithoutAssignment();
    testRotationalCurlsAndHalfRom();
    testMobilityArmRainbowsCountSlowSweeps();
    testPostureBreakStopsHoldTimer();

    if (failures == 0) {
        std::printf("activity_test: all checks passed\n");
        return 0;
    }
    std::printf("activity_test: %d check(s) failed\n", failures);
    return 1;
}
