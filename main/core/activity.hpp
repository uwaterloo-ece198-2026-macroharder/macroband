#pragma once

#include <cstdint>

namespace band {

// Per-window accelerometer metrics for the `activity` frame fields
// (docs/ACTIVITY_SCORING.md). No ESP-IDF or FreeRTOS headers: `main/core`
// builds on the host, so the whole window contract is testable without a board
// (see test/activity_test.cpp).
//
// Slices implemented so far:
//   1. ENMO intensity, active fraction, worn/not-worn (§4).
//   2. Rep detection: amplitude-adaptive hysteresis, period gate, confidence (§5).
//   3. Quality: rom / consistency / smoothness against a personal baseline (§6, §7).
//
// The baseline lives in RAM. Persisting it per (participant, exercise) is the
// application's job: save baseline() when a set ends, restore it with
// setBaseline() after setAssignment().
//
// The filter coefficients assume the sensor task's ~25 Hz cadence
// (kSensorLoopTickMs = 40). A materially different poll rate means redesigning
// them, not just porting the numbers.

// One IMU sample, in the units the BNO055 reports: acceleration in m/s^2
// (~1 mg resolution) and angular rate in deg/s.
struct ActivitySample {
    float accel_m_s2[3] = {};
    float gyro_dps[3] = {};
    uint32_t timestamp_ms = 0;
    bool valid = false;
};

// Which repetition band an assignment falls into. The gate exists because
// periodicity alone cannot tell a squat from an arm swing: a 1.5 Hz wave is a
// perfectly clean "rep" to a detector that does not know what was asked for.
enum class RepGate : uint8_t {
    Off = 0,       // no assignment, or a non-repetition block: never count
    LowerBody = 1, // squat, sit-to-stand, step: 1.2-6.0 s
    UpperBody = 2, // row, curl, press: 0.8-5.0 s
    Generic = 3,   // assigned but unrecognised: 0.8-6.0 s
};

// Picks the band from the assignment (ACTIVITY_SCORING §5.3). In order:
//   1. No exercise: Off.
//   2. `tracking` set: "reps" counts (on the category's band, else the name's);
//      "hold", "timed", "none" or any unknown mode never counts.
//   3. A clinic category decides: squat_lunge -> LowerBody, push/pull ->
//      UpperBody, hinge/core -> Generic, carry/stretch/mobility -> Off.
//   4. No clinic category (missing, or older values like `strength`): the
//      pre-category rule guesses from words in the exercise name.
// Any argument may be null.
RepGate repGateFor(const char *exercise, const char *category, const char *tracking = nullptr);

// Time-based measurement for exercises that are not counted in reps
// (ACTIVITY_SCORING §5.5). Hold counts the worn seconds the arm stays still
// (plank, wall sit, stretch); Timed counts the seconds it is moving (carry).
enum class TimedMode : uint8_t {
    None = 0,
    Hold = 1,
    Timed = 2,
};

// `tracking` wins when set: "hold" -> Hold, "timed" -> Timed, anything else
// -> None. Unset, the category decides: stretch -> Hold, carry -> Timed,
// everything else -> None. Any argument may be null.
TimedMode timedModeFor(const char *exercise, const char *category, const char *tracking = nullptr);

// Movement quality for the assigned exercise (ACTIVITY_SCORING §6). All three
// are 0..1, higher is better, and all three are always produced together — the
// protocol carries the object or nothing, never a partial score.
struct QualityScores {
    float consistency = 0.0f;
    float rom = 0.0f;
    float smoothness = 0.0f;
};

// The participant's own good reps for this exercise (§7). `valid == false` means
// not captured yet, so no quality can be reported.
struct QualityBaseline {
    float amp_g = 0.0f;          // A0: 75th percentile rep amplitude, peak-to-peak
    float curvature = 0.0f;      // R0: median normalized curvature
    bool valid = false;
};

// A closed window. `worn == false` is the only field that suppresses the others:
// when the band is off, the caller omits intensity, reps and quality entirely
// (ACTIVITY_SCORING §4.3), which is what keeps a band on a table from raising a
// false "idle" alarm.
struct ActivityWindow {
    bool worn = true;
    float enmo_g = 0.0f;           // mean ENMO over the window
    float intensity = 0.0f;        // 0..1, (ENMO - quiet) / span
    float active_fraction = 0.0f;  // share of samples with |lin| above the floor
    uint8_t reps = 0;              // completed reps that passed the period gate
    // The two counters agreed closely enough to trust the count for quality
    // (ACTIVITY_SCORING §5.4, §6.4 gate 4).
    bool reps_consistent = true;
    // False whenever quality could not be computed honestly (§6.4), which is
    // most of the first set: the object is omitted rather than defaulted.
    bool has_quality = false;
    QualityScores quality;
    // Seconds of the window spent holding still (Hold) or moving (Timed).
    // Only meaningful when has_timed; the caller omits it when not worn.
    bool has_timed = false;
    float timed_s = 0.0f;
};

class ActivityAggregator {
public:
    // 5 s matches kFrameWindowMs; firmware passes it in so there is one source
    // of truth and this header stays free of the ESP-IDF config.
    static constexpr uint32_t kDefaultWindowMs = 5000;

    explicit ActivityAggregator(uint32_t window_ms = kDefaultWindowMs) : window_ms_(window_ms) {}

    // Drop all window and filter state (boot, exercise change, strap re-fit).
    // The learned noise floor, the quiet ENMO baseline and the HR-contact state
    // survive, since all three describe the participant and the strap rather
    // than the current sample burst; the floor re-adapts on its own if the
    // strap was moved.
    void reset(uint32_t now_ms);

    // The current assignment. Any argument may be null. Reps are gated by the
    // category and tracking mode (see repGateFor); changing the assignment
    // mid-window restarts rep detection so a half-rep from the old movement
    // cannot be counted.
    void setAssignment(const char *exercise, const char *category,
                       const char *tracking = nullptr);
    RepGate repGate() const { return gate_; }
    TimedMode timedMode() const { return timed_; }

    // Running totals since the last setAssignment(), for the band's Home reps
    // page. They count every closed window, including one the frame builder
    // never took (no relay connected) or one dropped for low coverage, so the
    // participant sees what they did, not what reached the server. reset()
    // leaves them alone: a strap re-fit is still the same set.
    uint16_t totalReps() const { return total_reps_; }
    float totalTimedS() const { return total_timed_s_; }

    // Feed one sample. `valid == false` is ignored, which is how a failed I2C
    // read becomes a gap rather than a spike at zero.
    void onSample(const ActivitySample& sample);

    // HR contact at the time the window closes. Only consulted when the window
    // is otherwise still: a still band with contact is a resting participant, a
    // still band without it is a band on a table. Left unknown (the default)
    // the aggregator assumes worn, so a caller that forgets to report contact
    // errs towards a harmless false "idle" and never towards a silent omission.
    void setHrContact(bool contact);

    // Close the open window right now. The frame builder cuts on its own 5 s
    // tick, so one frame carries exactly one window: without this, a tick that
    // lands a few milliseconds before the sample boundary would hand the same
    // window to two frames and the server would count its reps twice.
    // Returns false when the window had too little coverage to describe.
    bool cut(uint32_t now_ms);

    // Copy the most recently closed window, if one has not been taken yet.
    // Returns false when nothing new closed; `out` is untouched then.
    bool takeWindow(ActivityWindow& out);

    // Quiet-baseline ENMO: the noise floor measured while the band was still,
    // used as the intensity deadband. Callers may seed it from a session
    // calibration; otherwise the first still window teaches it.
    float quietEnmo() const { return quiet_enmo_; }
    void setQuietEnmo(float enmo_g);

    // Last accepted rep, for logging.
    float lastRepAmplitudeG() const { return last_rep_amp_g_; }
    float lastRepPeriodS() const { return last_rep_period_s_; }

    // Personal baseline for the current exercise. Restore a stored one after
    // setAssignment(); read it back at the end of a set to persist it. Passing
    // an invalid baseline clears it.
    QualityBaseline baseline() const;
    void setBaseline(const QualityBaseline& baseline);

private:
    enum class RepState : uint8_t { Idle, Trough, Peak };

    struct RepTracker {
        RepState state = RepState::Idle;
        uint32_t start_ms = 0;
        float min_g = 0.0f;
        float max_g = 0.0f;
        uint8_t count = 0;
    };

    // Per accepted rep, in arrival order. The ring is small (six) because a
    // quality score over more than ~20 s of reps describes the set, not now.
    struct RepRecord {
        float amp_g = 0.0f;
        float period_s = 0.0f;
        float curvature = 0.0f;
        uint32_t completed_ms = 0;
        float wave[40] = {};
    };

    bool closeWindow(uint32_t now_ms);
    bool decideWorn() const;
    void feedTracker(RepTracker& tracker, float m, float h, uint32_t now_ms, bool primary);
    void pushSegment(float m);
    void finalizeRep(float period_s, uint32_t now_ms);
    void computeQuality(ActivityWindow& window, uint32_t now_ms);
    void updateBaseline(float amp_med_g, float curvature_med);

    uint32_t window_ms_ = kDefaultWindowMs;

    // Gravity low-pass state, one transposed-direct-form-II pair per axis. The
    // coefficients are compile-time constants in activity.cpp (0.08 Hz, fs 25).
    float g_z1_[3] = {};
    float g_z2_[3] = {};
    // Movement band-pass state (0.15-2.5 Hz) on the vertical channel.
    float mov_hp_z1_ = 0.0f;
    float mov_hp_z2_ = 0.0f;
    float mov_lp_z1_ = 0.0f;
    float mov_lp_z2_ = 0.0f;
    bool primed_ = false;

    uint32_t window_start_ms_ = 0;
    uint32_t window_samples_ = 0;
    float sum_enmo_ = 0.0f;
    uint32_t active_samples_ = 0;
    float max_gyro_dps_ = 0.0f;

    // Measured noise floor of the gravity-removed channel, tracked from quiet
    // samples only (see onSample).
    float lin_floor_ = 0.0f;
    uint32_t floor_samples_ = 0;
    bool floor_init_ = false;

    float quiet_enmo_ = 0.0f;  // 0 until a still window (or a seed) sets it
    bool hr_contact_ = false;
    bool hr_contact_known_ = false;

    // Rep detection (ACTIVITY_SCORING §5).
    RepGate gate_ = RepGate::Off;
    float band_min_s_ = 0.0f;
    float band_max_s_ = 0.0f;
    float env_abs_ = 0.0f;  // envelope of |m|, drives the hysteresis threshold
    bool env_init_ = false;
    RepTracker primary_{};
    RepTracker secondary_{};
    float last_rep_amp_g_ = 0.0f;
    float last_rep_period_s_ = 0.0f;

    // Hold/timed seconds (§5.5): samples in the open window that matched the
    // mode, turned into seconds at close.
    TimedMode timed_ = TimedMode::None;
    uint32_t timed_samples_ = 0;

    // Totals for the current assignment (see totalReps()).
    uint16_t total_reps_ = 0;
    float total_timed_s_ = 0.0f;

    // Quality (§6, §7).
    RepRecord reps_[6];
    uint32_t rep_fill_ = 0;
    float seg_buf_[160] = {};
    uint32_t seg_len_ = 0;
    QualityBaseline baseline_{};
    uint8_t calibration_reps_ = 0;
    float calibration_amp_[3] = {};
    float calibration_curv_[3] = {};

    ActivityWindow pending_{};
    bool have_pending_ = false;
};

}  // namespace band
