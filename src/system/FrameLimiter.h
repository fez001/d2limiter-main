#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace vermillion::system {

// Game Pause: suspends every thread of the game once and resumes exactly
// those, so it never upsets anyone else's suspend count (FPS Cap's pauses
// included). Covered by the same crash guard as FPS Cap: if BobLimt dies
// while the game is paused, the watchdog resumes it. Thread safe.
class GamePause {
public:
    // False when the game isn't running or no thread could be paused.
    static bool pause(const std::wstring& exe);
    // Resumes what pause() paused; no-op when nothing is paused.
    static void resume();
    [[nodiscard]] static bool paused();
};

// The game's frame times (DXGI Present calls, same ETW source as FPS Cap's
// auto tune, in its own session) while a swap clicks, so each click can be
// lined up with the frames that followed it. Timestamps are
// QueryPerformanceCounter ticks, the same clock as now().
class PresentTrace {
public:
    PresentTrace();
    ~PresentTrace();
    PresentTrace(const PresentTrace&) = delete;
    PresentTrace& operator=(const PresentTrace&) = delete;

    // Traces the foreground window's process. False if ETW refused (BobLimt
    // not elevated) or there's no foreground window.
    bool start_for_foreground();
    // Adds the frames seen so far to `frames` (sorted), waiting up to 700 ms
    // for one at or after `until` to arrive.
    void collect(std::vector<std::int64_t>& frames, std::int64_t until);
    void stop();  // joins the trace thread

    [[nodiscard]] static std::int64_t now();
    [[nodiscard]] static std::int64_t frequency();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool started_ = false;
};

// A live FPS cap from outside the game, no injection: every cap period
// (1000 / cap ms) the game runs for about one of its own frames
// (1000 / game_fps ms) and is paused for the rest, so it renders about one
// frame per period. Tune game_fps to the FPS the game gets uncapped. Works on
// any GPU. Pauses use the same thread suspend as Game Pause (whole-process
// suspend when Windows allows it), always balanced, so Game Pause still works
// alongside it and the game is never left paused when the limiter stops.
//
// Crash guard: the first start() launches a watchdog (a copy of BobLimt run
// with --fps-watchdog) and every pause is recorded in memory shared with it.
// If BobLimt dies for any reason (crash, Task Manager, kill), the watchdog
// resumes exactly what was still paused, then exits. It exits by itself when
// BobLimt closes normally.
class FrameLimiter {
public:
    using Read = std::function<int()>;
    using ReadFlag = std::function<bool()>;

    // `cap`, `game_fps` and `auto_tune` are read every period, so changes
    // apply live. With auto_tune on, the game's real FPS is measured (Windows
    // event tracing of its DXGI Present calls, like PresentMon: nothing is
    // injected) and the run time per period is adjusted until the measured
    // FPS sits on the cap; game_fps is then only the starting point.
    FrameLimiter(std::wstring exe, Read cap, Read game_fps, ReadFlag auto_tune);
    ~FrameLimiter();
    FrameLimiter(const FrameLimiter&) = delete;
    FrameLimiter& operator=(const FrameLimiter&) = delete;

    void start();
    // Resumes the game if it's paused, then returns.
    void stop();
    [[nodiscard]] bool running() const { return running_.load(); }
    [[nodiscard]] std::wstring status() const;

    // Entry point of the watchdog process (main() calls this when started
    // with --fps-watchdog <parent handle> <record handle>). Returns the exit
    // code.
    static int run_watchdog(const char* parent_handle, const char* record_handle);

private:
    void run();
    void set_status(std::wstring text);

    const std::wstring exe_;
    const Read cap_;
    const Read game_fps_;
    const ReadFlag auto_tune_;
    std::mutex control_mutex_;  // start / stop
    std::atomic<bool> running_{false};
    std::thread thread_;  // guarded by control_mutex_
    mutable std::mutex status_mutex_;
    std::wstring status_;  // guarded by status_mutex_
    // Last run time auto tune used, a fallback if a tick can't measure a
    // frame time in its first moment. Only run() touches these (one run at a
    // time).
    double learned_run_s_ = 0.0;
    int learned_cap_ = 0;
};

}  // namespace vermillion::system
