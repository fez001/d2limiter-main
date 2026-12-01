#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vermillion::system {

struct Rgb {
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
};

// A copied block of screen pixels (top-down, 32-bit BGRX). Coordinates passed
// to at() are screen coordinates; points outside the block return nullopt.
struct PixelRegion {
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
    std::vector<std::uint32_t> pixels;

    [[nodiscard]] std::optional<Rgb> at(int x, int y) const {
        const int cx = x - left;
        const int cy = y - top;
        if (cx < 0 || cy < 0 || cx >= width || cy >= height) {
            return std::nullopt;
        }
        const auto value = pixels[static_cast<std::size_t>(cy) * static_cast<std::size_t>(width) +
                                  static_cast<std::size_t>(cx)];
        return Rgb{static_cast<std::uint8_t>((value >> 16) & 0xFF),
                   static_cast<std::uint8_t>((value >> 8) & 0xFF),
                   static_cast<std::uint8_t>(value & 0xFF)};
    }
};

// While one of these exists, Windows timers and sleeps run at 1 ms resolution
// instead of the default ~15.6 ms, so a sleep_for(10ms) takes ~10 ms, not ~16.
// Held for the length of a swap; Windows restores the old resolution when the
// last one goes away.
class HighResolutionTimer {
public:
    HighResolutionTimer();
    ~HighResolutionTimer();
    HighResolutionTimer(const HighResolutionTimer&) = delete;
    HighResolutionTimer& operator=(const HighResolutionTimer&) = delete;
};

// Sleeps to an exact steady_clock deadline without burning a core. Uses a
// high-resolution waitable timer (Windows 10 1803+, ~0.5 ms accurate) and
// only spins for the last fraction of a millisecond; on older Windows it falls
// back to a normal waitable timer plus a slightly longer spin. One per thread:
// the timer handle is not shared.
class PreciseWaiter {
public:
    PreciseWaiter();
    ~PreciseWaiter();
    PreciseWaiter(const PreciseWaiter&) = delete;
    PreciseWaiter& operator=(const PreciseWaiter&) = delete;

    // Returns true at the deadline, false as soon as `keep_going` reads false
    // (checked at least every 10 ms while sleeping).
    bool wait_until(std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& keep_going);
    [[nodiscard]] bool high_resolution() const { return high_resolution_; }

private:
    void* timer_ = nullptr;  // HANDLE
    bool high_resolution_ = false;
};

class Win32Automation {
public:
    // dwExtraInfo stamped on every key key_press() sends, so the app's own
    // keyboard hook can tell its synthetic presses apart from the player's
    // (e.g. a swap's F1 press must not fire one of the player's binds).
    static constexpr std::uintptr_t kSyntheticKeyTag = 0x424F424C;

    static bool is_process_running(const std::wstring& process_name);
    // Whether the foreground window belongs to `process_name`. Reads the
    // foreground window's own process name (one OpenProcess) instead of
    // walking every process, so it is cheap enough for polling loops.
    static bool is_process_foreground(const std::wstring& process_name);
    static bool suspend_process(const std::wstring& process_name);
    static bool resume_process(const std::wstring& process_name);
    static void set_cursor(int x, int y);
    static void left_click();
    static void left_click_at(int x, int y);
    static void left_mouse_down();
    static void left_mouse_up();
    static void key_press(int virtual_key);
    static std::optional<Rgb> pixel_color(int x, int y);
    // Sample many points using a single device context (far cheaper than calling
    // pixel_color per point, which opens/closes a DC each time).
    static std::vector<std::optional<Rgb>> sample_pixels(const std::vector<std::pair<int, int>>& points);
    // Copy a screen rectangle in one BitBlt; much cheaper than sampling the
    // same points one GetPixel at a time. Empty region on failure.
    static PixelRegion capture_region(int left, int top, int width, int height);
    static std::pair<int, int> primary_screen_size();
    [[nodiscard]] static bool left_mouse_down_now();
    // Restores and brings the process's main window to the foreground.
    static bool focus_process_window(const std::wstring& process_name);

private:
    static std::optional<unsigned long> find_process_id(const std::wstring& process_name);
};

} // namespace vermillion::system
