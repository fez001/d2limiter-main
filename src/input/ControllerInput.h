#pragma once

// Controller binds. One background thread reads Xbox-style controllers
// through XInput and PlayStation controllers (DualShock 4, DualSense,
// DualSense Edge; USB or Bluetooth) straight from their HID reports. Nothing
// is consumed: the game sees every button press as usual.
//
// PlayStation buttons use the same bits as their Xbox positions (Cross = A,
// Circle = B, Square = X, Triangle = Y, L1/R1 = LB/RB, L2/R2 = LT/RT,
// Share/Create = View, Options = Menu), so a bind works on either pad.

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace vermillion::pad {

// Button bits. The low 16 match XINPUT_GAMEPAD_*; the triggers are analog, so
// they get bits of their own, as do the PlayStation-only buttons.
inline constexpr std::uint32_t kDpadUp = 0x0001;
inline constexpr std::uint32_t kDpadDown = 0x0002;
inline constexpr std::uint32_t kDpadLeft = 0x0004;
inline constexpr std::uint32_t kDpadRight = 0x0008;
inline constexpr std::uint32_t kStart = 0x0010;  // Menu / Options
inline constexpr std::uint32_t kBack = 0x0020;   // View / Share / Create
inline constexpr std::uint32_t kLeftStick = 0x0040;
inline constexpr std::uint32_t kRightStick = 0x0080;
inline constexpr std::uint32_t kLeftBumper = 0x0100;
inline constexpr std::uint32_t kRightBumper = 0x0200;
inline constexpr std::uint32_t kHome = 0x0400;  // PS button
inline constexpr std::uint32_t kA = 0x1000;
inline constexpr std::uint32_t kB = 0x2000;
inline constexpr std::uint32_t kX = 0x4000;
inline constexpr std::uint32_t kY = 0x8000;
inline constexpr std::uint32_t kLeftTrigger = 0x10000;
inline constexpr std::uint32_t kRightTrigger = 0x20000;
inline constexpr std::uint32_t kTouchpad = 0x40000;      // touchpad click
inline constexpr std::uint32_t kMute = 0x80000;          // DualSense mute button
inline constexpr std::uint32_t kLeftPaddle = 0x100000;   // DualSense Edge back buttons
inline constexpr std::uint32_t kRightPaddle = 0x200000;
inline constexpr std::uint32_t kLeftFn = 0x400000;       // DualSense Edge Fn buttons
inline constexpr std::uint32_t kRightFn = 0x800000;

// "LB + A" style name for a button mask; empty for 0. Uses PlayStation names
// ("L1 + Cross") once a PlayStation pad has been the controller in use.
[[nodiscard]] std::wstring combo_name(std::uint32_t mask);
// Number of buttons in a mask.
[[nodiscard]] int button_count(std::uint32_t mask);

class ControllerInput {
public:
    ControllerInput() = default;
    ~ControllerInput();
    ControllerInput(const ControllerInput&) = delete;
    ControllerInput& operator=(const ControllerInput&) = delete;

    // Starts polling. Safe to call more than once.
    void start();
    void stop();

    // Controllers can be read (always true once the reader has started).
    [[nodiscard]] bool available() const;
    // At least one controller is plugged in.
    [[nodiscard]] bool connected() const;
    // What is connected, e.g. "DualSense (Bluetooth)"; empty when nothing is.
    [[nodiscard]] const wchar_t* pad_name() const;
    // Buttons held right now, every controller combined.
    [[nodiscard]] std::uint32_t held() const;
    // Buttons that went down since the last take_presses() call. The reader
    // thread detects each press itself, so a tap shorter than the caller's
    // tick, and a second tap right after a release, are both reported.
    // Clears what it returns.
    std::uint32_t take_presses();
    // Every button that was down at any point since the last take_seen()
    // call (for recording a combo). Clears what it returns.
    std::uint32_t take_seen();
    // Posts `message` to `window` whenever a button goes down, so binds can
    // run at once. nullptr turns it off.
    void set_wake(HWND window, UINT message);

private:
    void run();

    std::thread worker_;
    std::atomic_bool running_{false};
    std::atomic_bool available_{false};
    std::atomic_bool connected_{false};
    std::atomic<int> pad_name_{0};
    std::atomic<std::uint32_t> held_{0};
    std::atomic<std::uint32_t> presses_{0};
    std::atomic<std::uint32_t> seen_{0};
    std::atomic<HWND> wake_window_{nullptr};
    std::atomic<UINT> wake_message_{0};
};

// The one controller reader the whole app shares.
[[nodiscard]] ControllerInput& input();

}  // namespace vermillion::pad
