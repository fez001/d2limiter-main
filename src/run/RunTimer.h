#pragma once

// Automatic run timer with splits.
//
// Nothing here needs a keybind: the three transitions a run is made of are
// already observable.
//
//   start  - PresenceSnapshot::in_activity goes true. The clock is anchored to
//            activity_started (the instant Bungie reports), not to when we
//            noticed, so a presence poll landing up to 10s late does not skew
//            the elapsed time.
//   split  - Tcp30000Provider::instance_generation() bumps. That counter is
//            documented to tick once per NEW load and deliberately not on a
//            reconnect to the same instance, which makes it the encounter
//            boundary signal. The generation at run start is taken as the
//            baseline, so the load that carried you INTO the activity is never
//            counted as a split.
//   end    - in_activity goes false.
//
// A run that ends is not automatically a finished run: leaving early, wiping
// out, or being kicked all end the activity too, and treating those as results
// would let a two-minute abandon become the personal best. So an ended run
// enters a confirming phase, asks ClearTracker for its fast-poll window, and
// only counts as completed if the player's clear count actually goes up. If the
// window lapses without one, the run is discarded and the record is untouched.

#include "bungie/ClearTracker.h"
#include "bungie/Presence.h"
#include "interception/InterceptionManager.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace vermillion::run {

enum class RunPhase {
    Idle = 0,        // not in an activity
    Running = 1,     // clock live
    Confirming = 2,  // activity ended, waiting to see whether it was a clear
    Finished = 3     // confirmed clear; the result is on screen
};

// One personal best: the total, plus the split times it was made of so a live
// run can be compared segment by segment.
struct RunRecord {
    std::wstring activity;
    long long best_ms = 0;
    std::vector<long long> splits_ms;
};

struct RunSnapshot {
    RunPhase phase = RunPhase::Idle;
    std::wstring activity;
    long long elapsed_ms = 0;  // live while Running, the final total afterwards
    int split_count = 0;
    long long last_split_ms = 0;
    // Comparison against the stored best for this activity. has_pb is false the
    // first time an activity is ever run.
    bool has_pb = false;
    long long pb_ms = 0;
    // Live run minus the best run at the same point (negative = ahead). Only
    // meaningful when has_pb.
    long long delta_ms = 0;
    bool is_new_pb = false;
};

class RunTimer {
public:
    RunTimer(interception::InterceptionManager& manager, bungie::PresenceTracker& presence,
             bungie::ClearTracker& clears);

    RunTimer(const RunTimer&) = delete;
    RunTimer& operator=(const RunTimer&) = delete;

    // Records live next to the config. Loads whatever is already there.
    void set_storage_path(const std::filesystem::path& config_path);

    // Advance the state machine. Cheap — two snapshots and an atomic read — so
    // it is safe on the main 50ms tick. Split resolution is one tick.
    void tick();

    [[nodiscard]] RunSnapshot snapshot() const;
    // True while a run is live or its result is still being shown, which the
    // overlay uses to decide whether to repaint at frame rate.
    [[nodiscard]] bool busy() const;
    // Abandon the current run without recording it.
    void discard();

    // Master switch, pushed from Config::run_timer_enabled. Off means tick()
    // does nothing and any live run is dropped unrecorded; the overlay widget
    // only ever displays this state.
    void set_enabled(bool enabled);
    [[nodiscard]] bool enabled() const;

private:
    void begin_run(const bungie::PresenceSnapshot& presence);
    void end_run();
    void confirm_completed();
    void reset_to_idle();
    [[nodiscard]] long long elapsed_now() const;
    [[nodiscard]] const RunRecord* record_for(const std::wstring& activity) const;
    void store_record(const std::wstring& activity, long long total_ms,
                      const std::vector<long long>& splits);
    void load_records();
    void save_records() const;

    interception::InterceptionManager& manager_;
    bungie::PresenceTracker& presence_;
    bungie::ClearTracker& clears_;

    mutable std::mutex mutex_;
    std::filesystem::path storage_;

    bool enabled_ = true;
    RunPhase phase_ = RunPhase::Idle;
    std::wstring activity_;
    // Elapsed the activity already had when we first saw it, from
    // activity_started. Added to the monotonic delta below.
    long long start_offset_ms_ = 0;
    std::chrono::steady_clock::time_point steady_start_{};
    std::vector<long long> splits_ms_;
    std::uint64_t last_generation_ = 0;

    long long final_ms_ = 0;
    bool is_new_pb_ = false;
    // Clear totals when the run started, so a completion can be recognised as
    // an increase rather than an absolute value.
    int clears_baseline_ = -1;
    std::chrono::steady_clock::time_point confirm_until_{};
    std::chrono::steady_clock::time_point finished_until_{};

    std::vector<RunRecord> records_;
};

}  // namespace vermillion::run
