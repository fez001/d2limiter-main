#include "input/HotkeyService.h"

#include <algorithm>

namespace vermillion::input {

HotkeyService::HotkeyService() = default;

HotkeyService::~HotkeyService() {
    stop();
}

bool HotkeyService::start() {
    running_ = true;
    return true;
}

void HotkeyService::stop() {
    running_ = false;
}

void HotkeyService::add_listener(Callback callback) {
    std::scoped_lock lock(mutex_);
    callbacks_.push_back(std::move(callback));
}

void HotkeyService::raise_for_test(const std::vector<core::KeyCode>& keys) {
    notify(keys);
}

void HotkeyService::notify(const std::vector<core::KeyCode>& keys) {
    std::vector<Callback> callbacks;
    {
        std::scoped_lock lock(mutex_);
        callbacks = callbacks_;
    }

    for (const auto& callback : callbacks) {
        callback(keys);
    }
}

bool contains_hotkey(const std::vector<core::KeyCode>& pressed, const std::vector<core::KeyCode>& hotkey) {
    if (hotkey.empty() || pressed.size() < hotkey.size()) {
        return false;
    }

    return std::all_of(hotkey.begin(), hotkey.end(), [&](core::KeyCode key) {
        return std::find(pressed.begin(), pressed.end(), key) != pressed.end();
    });
}

} // namespace vermillion::input
