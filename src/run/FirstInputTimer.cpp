#include "run/FirstInputTimer.h"

#include <algorithm>

namespace vermillion::run {

void FirstInputTimer::set_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (enabled_ == enabled) {
        return;
    }
    enabled_ = enabled;
    if (!enabled_) {
        reset_locked();
    }
}

bool FirstInputTimer::enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return enabled_;
}

void FirstInputTimer::toggle_arm() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled_) {
        return;
    }
    if (state_ == FirstInputState::Idle) {
        state_ = FirstInputState::Armed;
        wait_quiet_ = true;
        frozen_ms_ = 0;
    } else {
        reset_locked();
    }
}

void FirstInputTimer::toggle_pause() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled_) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (state_ == FirstInputState::Running) {
        frozen_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_).count();
        state_ = FirstInputState::Paused;
    } else if (state_ == FirstInputState::Paused) {
        // Shift the start back so the clock carries on from where it stopped.
        start_ = now - std::chrono::milliseconds(std::max<long long>(0, frozen_ms_));
        state_ = FirstInputState::Running;
    }
}

void FirstInputTimer::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled_) {
        return;
    }
    reset_locked();
}

void FirstInputTimer::tick(bool input_down, bool game_focused) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled_ || state_ != FirstInputState::Armed) {
        return;
    }
    if (wait_quiet_) {
        // The release of the arm combo is tracked regardless of focus, so
        // arming from the app and tabbing into the game still works.
        if (!input_down) {
            wait_quiet_ = false;
        }
        return;
    }
    if (input_down && game_focused) {
        state_ = FirstInputState::Running;
        start_ = std::chrono::steady_clock::now();
        frozen_ms_ = 0;
    }
}

FirstInputSnapshot FirstInputTimer::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    FirstInputSnapshot out;
    out.enabled = enabled_;
    out.state = state_;
    if (state_ == FirstInputState::Running) {
        out.elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_).count();
    } else {
        out.elapsed_ms = frozen_ms_;
    }
    return out;
}

bool FirstInputTimer::armed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return enabled_ && state_ == FirstInputState::Armed;
}

bool FirstInputTimer::busy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return enabled_ && (state_ == FirstInputState::Armed || state_ == FirstInputState::Running);
}

void FirstInputTimer::reset_locked() {
    state_ = FirstInputState::Idle;
    wait_quiet_ = false;
    frozen_ms_ = 0;
    start_ = {};
}

}  // namespace vermillion::run
