#pragma once

// First-input timer: a stopwatch the user arms with a keybind, which then
// starts itself on the first key or mouse press in Destiny.
//
// This is the single source of truth for the timer. MainWindow owns it, drives
// it from the keybinds and its own tick, and pushes the on/off switch from
// Config::first_input_timer_enabled. The overlay widget only reads snapshot();
// hiding the widget never changes what the timer does, and turning the timer
// off makes every keybind a no-op and drops it back to Idle.

#include <chrono>
#include <mutex>

namespace vermillion::run {

enum class FirstInputState {
    Idle = 0,     // stopped at 0
    Armed = 1,    // waiting for the first input
    Running = 2,  // clock live
    Paused = 3    // clock frozen
};

struct FirstInputSnapshot {
    bool enabled = false;
    FirstInputState state = FirstInputState::Idle;
    long long elapsed_ms = 0;  // live while Running, frozen while Paused
};

class FirstInputTimer {
public:
    FirstInputTimer() = default;
    FirstInputTimer(const FirstInputTimer&) = delete;
    FirstInputTimer& operator=(const FirstInputTimer&) = delete;

    void set_enabled(bool enabled);
    [[nodiscard]] bool enabled() const;

    // Keybind actions. All are ignored while disabled.
    // Idle -> Armed; anything else -> Idle (disarm / clear).
    void toggle_arm();
    // Running <-> Paused. Ignored when Idle or Armed.
    void toggle_pause();
    // Back to a stopped 0.
    void reset();

    // Advance the state machine. `input_down` is whether any key or mouse
    // button is held right now; `game_focused` gates the start so a click while
    // tabbed out can't trip it.
    void tick(bool input_down, bool game_focused);

    [[nodiscard]] FirstInputSnapshot snapshot() const;
    // Armed: the caller should tick fast so the start lands close to the press.
    [[nodiscard]] bool armed() const;
    // Armed or Running: something on screen is changing.
    [[nodiscard]] bool busy() const;

private:
    void reset_locked();

    mutable std::mutex mutex_;
    bool enabled_ = false;
    FirstInputState state_ = FirstInputState::Idle;
    // Set on arm: hold until every key is up, so the arm combo itself is not
    // taken as the first input.
    bool wait_quiet_ = false;
    std::chrono::steady_clock::time_point start_{};
    long long frozen_ms_ = 0;
};

}  // namespace vermillion::run
