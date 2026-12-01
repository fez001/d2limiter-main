#pragma once

#include "core/Types.h"

#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace vermillion::input {

class HotkeyService {
public:
    using Callback = std::function<void(const std::vector<core::KeyCode>&)>;

    HotkeyService();
    ~HotkeyService();

    HotkeyService(const HotkeyService&) = delete;
    HotkeyService& operator=(const HotkeyService&) = delete;

    bool start();
    void stop();
    void add_listener(Callback callback);
    void raise_for_test(const std::vector<core::KeyCode>& keys);

private:
    void notify(const std::vector<core::KeyCode>& keys);

    std::mutex mutex_;
    std::vector<Callback> callbacks_;
    bool running_ = false;
};

bool contains_hotkey(const std::vector<core::KeyCode>& pressed, const std::vector<core::KeyCode>& hotkey);

} // namespace vermillion::input
