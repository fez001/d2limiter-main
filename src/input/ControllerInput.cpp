#include "input/ControllerInput.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace vermillion::pad {
namespace {

// Same layout as XINPUT_STATE, declared here so the XInput DLL can be loaded
// at runtime (no Xinput.lib, works on every Windows version).
struct PadState {
    DWORD packet;
    WORD buttons;
    BYTE left_trigger;
    BYTE right_trigger;
    SHORT thumb_lx;
    SHORT thumb_ly;
    SHORT thumb_rx;
    SHORT thumb_ry;
};
static_assert(sizeof(PadState) == 16, "PadState must match XINPUT_STATE");

using GetStateFn = DWORD(WINAPI*)(DWORD, PadState*);

constexpr DWORD kMaxPads = 4;
// Triggers count as pressed at kTriggerPress (of 255: a deliberate pull, not
// a rest) and stay pressed until they drop below kTriggerRelease. The gap
// stops a trigger hovering at the threshold from firing a bind repeatedly.
constexpr BYTE kTriggerPress = 96;
constexpr BYTE kTriggerRelease = 64;

bool trigger_down(BYTE value, bool was_down) {
    return value >= (was_down ? kTriggerRelease : kTriggerPress);
}
constexpr auto kPollInterval = std::chrono::milliseconds(4);
// Asking XInput about an empty slot is slow, so empty slots are only
// rechecked now and then.
constexpr auto kRescanInterval = std::chrono::milliseconds(1500);

GetStateFn load_xinput() {
    for (const wchar_t* name : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"}) {
        if (HMODULE module = LoadLibraryW(name)) {
            if (auto fn = reinterpret_cast<GetStateFn>(GetProcAddress(module, "XInputGetState"))) {
                return fn;
            }
            FreeLibrary(module);
        }
    }
    return nullptr;
}

// ---- PlayStation pads, read straight from HID ------------------------------
//
// Steam Input's Xbox emulation is only visible inside the game it launches,
// so a PlayStation pad never shows up in XInput for us. Its raw HID reports
// are readable by any process though (the device is opened shared, the game
// keeps full use of it).

constexpr DWORD kSonyVendor = 0x054C;
constexpr std::size_t kReportBuffer = 1024;  // larger than any report (DS4 Bluetooth: 547)

enum class PadKind { DualShock4, DualSense, DualSenseEdge };

// Indexed by ControllerInput::pad_name_ (0 = nothing connected).
constexpr const wchar_t* kPadNames[] = {
    L"",
    L"Xbox controller",
    L"DualShock 4 (USB)",
    L"DualShock 4 (Bluetooth)",
    L"DualSense (USB)",
    L"DualSense (Bluetooth)",
    L"DualSense Edge (USB)",
    L"DualSense Edge (Bluetooth)",
};
constexpr int kNameXbox = 1;

int pad_name_index(PadKind kind, bool bluetooth) {
    const int base = kind == PadKind::DualShock4 ? 2 : kind == PadKind::DualSense ? 4 : 6;
    return base + (bluetooth ? 1 : 0);
}

bool sony_pad_kind(DWORD product, PadKind& kind) {
    switch (product) {
        case 0x05C4:  // DualShock 4
        case 0x09CC:  // DualShock 4 (2nd gen)
        case 0x0BA0:  // DualShock 4 USB wireless adapter
            kind = PadKind::DualShock4;
            return true;
        case 0x0CE6:
            kind = PadKind::DualSense;
            return true;
        case 0x0DF2:
            kind = PadKind::DualSenseEdge;
            return true;
        default:
            return false;
    }
}

struct HidPad {
    std::wstring path;
    PadKind kind = PadKind::DualShock4;
    bool bluetooth = false;
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE event = nullptr;
    OVERLAPPED overlapped{};
    std::array<BYTE, kReportBuffer> buffer{};
    std::uint32_t mask = 0;     // buttons in the newest report
    std::uint32_t presses = 0;  // buttons that went down in any report since last collected
    bool reading = false;       // a read is queued and hasn't been collected yet
};

// Where the three button bytes and the two analog triggers sit in a report.
// `full` reports carry the DualSense-only buttons in the third button byte;
// in the short ones those bits are a counter.
struct ReportLayout {
    std::size_t buttons;
    std::size_t left_trigger;
    std::size_t right_trigger;
    bool full;
};

bool report_layout(const HidPad& pad, BYTE report_id, ReportLayout& layout) {
    if (pad.kind == PadKind::DualShock4) {
        if (report_id == 0x01) {  // USB, and Bluetooth before the full mode is switched on
            layout = {5, 8, 9, false};
            return true;
        }
        if (report_id == 0x11) {  // Bluetooth full report
            layout = {7, 10, 11, false};
            return true;
        }
        return false;
    }
    if (report_id == 0x31) {  // DualSense Bluetooth full report
        layout = {9, 6, 7, true};
        return true;
    }
    if (report_id == 0x01) {
        // USB report, or the short Bluetooth report (DualShock 4 layout).
        layout = pad.bluetooth ? ReportLayout{5, 8, 9, false} : ReportLayout{8, 5, 6, true};
        return true;
    }
    return false;
}

void parse_report(HidPad& pad, DWORD length) {
    ReportLayout layout{};
    if (length < 1 || !report_layout(pad, pad.buffer[0], layout)) {
        return;
    }
    if (length <= layout.buttons + 2 || length <= layout.left_trigger || length <= layout.right_trigger) {
        return;
    }
    const BYTE b0 = pad.buffer[layout.buttons];
    const BYTE b1 = pad.buffer[layout.buttons + 1];
    const BYTE b2 = pad.buffer[layout.buttons + 2];

    std::uint32_t mask = 0;
    // D-pad is a hat: 0 = up, then clockwise in 45 degree steps, 8 = released.
    static constexpr std::uint32_t kHat[8] = {kDpadUp,   kDpadUp | kDpadRight,  kDpadRight, kDpadDown | kDpadRight,
                                              kDpadDown, kDpadDown | kDpadLeft, kDpadLeft,  kDpadUp | kDpadLeft};
    const BYTE hat = b0 & 0x0F;
    if (hat < 8) {
        mask |= kHat[hat];
    }
    if (b0 & 0x10) mask |= kX;  // Square
    if (b0 & 0x20) mask |= kA;  // Cross
    if (b0 & 0x40) mask |= kB;  // Circle
    if (b0 & 0x80) mask |= kY;  // Triangle
    if (b1 & 0x01) mask |= kLeftBumper;   // L1
    if (b1 & 0x02) mask |= kRightBumper;  // R1
    if (b1 & 0x10) mask |= kBack;         // Share / Create
    if (b1 & 0x20) mask |= kStart;        // Options
    if (b1 & 0x40) mask |= kLeftStick;    // L3
    if (b1 & 0x80) mask |= kRightStick;   // R3
    if (b2 & 0x01) mask |= kHome;      // PS button
    if (b2 & 0x02) mask |= kTouchpad;  // touchpad click
    if (layout.full) {
        if (b2 & 0x04) mask |= kMute;
        if (pad.kind == PadKind::DualSenseEdge) {
            if (b2 & 0x10) mask |= kLeftFn;
            if (b2 & 0x20) mask |= kRightFn;
            if (b2 & 0x40) mask |= kLeftPaddle;
            if (b2 & 0x80) mask |= kRightPaddle;
        }
    }
    // L2 / R2 by how far they are pulled, same thresholds as the Xbox triggers.
    if (trigger_down(pad.buffer[layout.left_trigger], (pad.mask & kLeftTrigger) != 0)) mask |= kLeftTrigger;
    if (trigger_down(pad.buffer[layout.right_trigger], (pad.mask & kRightTrigger) != 0)) mask |= kRightTrigger;
    // Presses are collected per report, so a tap that starts and ends between
    // two polls of this thread still counts.
    pad.presses |= mask & ~pad.mask;
    pad.mask = mask;
}

void close_pad(HidPad& pad) {
    if (pad.file != INVALID_HANDLE_VALUE) {
        // Make sure no read is still writing into this pad before it is freed.
        if (pad.reading) {
            CancelIo(pad.file);
            DWORD ignored = 0;
            GetOverlappedResult(pad.file, &pad.overlapped, &ignored, TRUE);
            pad.reading = false;
        }
        CloseHandle(pad.file);
        pad.file = INVALID_HANDLE_VALUE;
    }
    if (pad.event != nullptr) {
        CloseHandle(pad.event);
        pad.event = nullptr;
    }
}

// Queues the next report read. False when the pad has gone.
bool begin_read(HidPad& pad) {
    ResetEvent(pad.event);
    pad.overlapped = OVERLAPPED{};
    pad.overlapped.hEvent = pad.event;
    // Finished at once or still pending: either way the next pump collects it.
    pad.reading = ReadFile(pad.file, pad.buffer.data(), static_cast<DWORD>(pad.buffer.size()), nullptr,
                           &pad.overlapped) ||
                  GetLastError() == ERROR_IO_PENDING;
    return pad.reading;
}

// Takes every report that has arrived since the last call (the newest wins).
// False when the pad has gone.
bool pump_pad(HidPad& pad) {
    for (int i = 0; i < 64; ++i) {
        DWORD length = 0;
        if (!GetOverlappedResult(pad.file, &pad.overlapped, &length, FALSE)) {
            if (GetLastError() == ERROR_IO_INCOMPLETE) {
                return true;  // nothing new yet
            }
            pad.reading = false;  // the read ended with an error: pad is gone
            return false;
        }
        pad.reading = false;
        parse_report(pad, length);
        if (!begin_read(pad)) {
            return false;
        }
    }
    return true;
}

// Opens PlayStation pads that aren't open yet.
void scan_hid_pads(std::vector<std::unique_ptr<HidPad>>& pads) {
    UINT count = 0;
    if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || count == 0) {
        return;
    }
    std::vector<RAWINPUTDEVICELIST> devices(count);
    const UINT found = GetRawInputDeviceList(devices.data(), &count, sizeof(RAWINPUTDEVICELIST));
    if (found == static_cast<UINT>(-1)) {
        return;
    }
    for (UINT i = 0; i < found; ++i) {
        if (devices[i].dwType != RIM_TYPEHID) {
            continue;
        }
        RID_DEVICE_INFO info{};
        info.cbSize = sizeof(info);
        UINT info_size = sizeof(info);
        if (GetRawInputDeviceInfoW(devices[i].hDevice, RIDI_DEVICEINFO, &info, &info_size) == static_cast<UINT>(-1)) {
            continue;
        }
        PadKind kind{};
        if (info.hid.dwVendorId != kSonyVendor || !sony_pad_kind(info.hid.dwProductId, kind)) {
            continue;
        }
        // The gamepad itself (generic desktop page; game pad or joystick).
        if (info.hid.usUsagePage != 0x01 || (info.hid.usUsage != 0x05 && info.hid.usUsage != 0x04)) {
            continue;
        }

        UINT name_length = 0;
        GetRawInputDeviceInfoW(devices[i].hDevice, RIDI_DEVICENAME, nullptr, &name_length);
        if (name_length == 0) {
            continue;
        }
        std::wstring path(name_length, L'\0');
        if (GetRawInputDeviceInfoW(devices[i].hDevice, RIDI_DEVICENAME, path.data(), &name_length) ==
            static_cast<UINT>(-1)) {
            continue;
        }
        path.resize(std::wcslen(path.c_str()));
        if (std::any_of(pads.begin(), pads.end(), [&](const auto& pad) { return pad->path == path; })) {
            continue;
        }

        auto pad = std::make_unique<HidPad>();
        pad->path = path;
        pad->kind = kind;
        // Bluetooth HID devices carry the Bluetooth HID service id in their path.
        std::wstring lowered = path;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                       [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
        pad->bluetooth = lowered.find(L"00001124-0000-1000-8000-00805f9b34fb") != std::wstring::npos ||
                         lowered.find(L"bthenum") != std::wstring::npos;
        // Shared open: the game (and Steam) keep reading the pad as before.
        pad->file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OVERLAPPED, nullptr);
        if (pad->file == INVALID_HANDLE_VALUE) {
            continue;
        }
        pad->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (pad->event == nullptr || !begin_read(*pad)) {
            close_pad(*pad);
            continue;
        }
        pads.push_back(std::move(pad));
    }
}

// Button names follow the pad in use. Sticky: once a PlayStation pad has been
// the only controller, names stay PlayStation (also after it is unplugged)
// until an Xbox-style pad shows up.
std::atomic_bool g_playstation_names{false};

struct NamedButton {
    std::uint32_t bit;
    const wchar_t* name;
    const wchar_t* playstation;
};

// Display order: shoulders and triggers first (what people hold), then the
// face buttons, D-pad, sticks and the two small buttons.
constexpr NamedButton kNames[] = {
    {kLeftBumper, L"LB", L"L1"},     {kRightBumper, L"RB", L"R1"},  {kLeftTrigger, L"LT", L"L2"},
    {kRightTrigger, L"RT", L"R2"},   {kA, L"A", L"Cross"},          {kB, L"B", L"Circle"},
    {kX, L"X", L"Square"},           {kY, L"Y", L"Triangle"},       {kDpadUp, L"Up", L"Up"},
    {kDpadDown, L"Down", L"Down"},   {kDpadLeft, L"Left", L"Left"}, {kDpadRight, L"Right", L"Right"},
    {kLeftStick, L"LS", L"L3"},      {kRightStick, L"RS", L"R3"},   {kBack, L"View", L"Share"},
    {kStart, L"Menu", L"Options"},   {kHome, L"Home", L"PS"},       {kTouchpad, L"Touchpad", L"Touchpad"},
    {kMute, L"Mute", L"Mute"},       {kLeftPaddle, L"L Paddle", L"L Paddle"},
    {kRightPaddle, L"R Paddle", L"R Paddle"},                       {kLeftFn, L"Fn L", L"Fn L"},
    {kRightFn, L"Fn R", L"Fn R"},
};

}  // namespace

std::wstring combo_name(std::uint32_t mask) {
    const bool playstation = g_playstation_names.load(std::memory_order_relaxed);
    std::wstring out;
    for (const auto& button : kNames) {
        if ((mask & button.bit) != 0) {
            if (!out.empty()) {
                out += L" + ";
            }
            out += playstation ? button.playstation : button.name;
        }
    }
    return out;
}

int button_count(std::uint32_t mask) {
    int count = 0;
    for (; mask != 0; mask &= mask - 1) {
        ++count;
    }
    return count;
}

ControllerInput::~ControllerInput() {
    stop();
}

void ControllerInput::start() {
    if (running_.exchange(true)) {
        return;
    }
    worker_ = std::thread([this] { run(); });
}

void ControllerInput::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

bool ControllerInput::available() const {
    return available_.load(std::memory_order_relaxed);
}

bool ControllerInput::connected() const {
    return connected_.load(std::memory_order_relaxed);
}

std::uint32_t ControllerInput::held() const {
    return held_.load(std::memory_order_relaxed);
}

const wchar_t* ControllerInput::pad_name() const {
    const int index = pad_name_.load(std::memory_order_relaxed);
    return kPadNames[index >= 0 && index < static_cast<int>(std::size(kPadNames)) ? index : 0];
}

std::uint32_t ControllerInput::take_presses() {
    return presses_.exchange(0, std::memory_order_acq_rel);
}

std::uint32_t ControllerInput::take_seen() {
    return seen_.exchange(0, std::memory_order_acq_rel);
}

void ControllerInput::run() {
    // XInput covers Xbox-style pads; PlayStation pads are read from HID below.
    // Either works without the other.
    const GetStateFn get_state = load_xinput();
    available_.store(true, std::memory_order_relaxed);
    std::vector<std::unique_ptr<HidPad>> hid_pads;

    // A plain 4ms sleep really lasts ~15.6ms at Windows' default timer
    // resolution. A high-resolution waitable timer (Windows 10 1803+) gives
    // this thread a real 4ms poll without changing the timer resolution for
    // the rest of the app. Older Windows falls back to the sleep.
    constexpr DWORD kHighResolutionTimer = 0x00000002;  // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    HANDLE poll_timer = CreateWaitableTimerExW(nullptr, nullptr, kHighResolutionTimer, TIMER_ALL_ACCESS);
    const auto wait_poll = [&] {
        if (poll_timer != nullptr) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(
                std::chrono::duration_cast<std::chrono::microseconds>(kPollInterval).count() * 10);  // 100ns units
            if (SetWaitableTimer(poll_timer, &due, 0, nullptr, nullptr, FALSE) &&
                WaitForSingleObject(poll_timer, INFINITE) == WAIT_OBJECT_0) {
                return;
            }
        }
        std::this_thread::sleep_for(kPollInterval);
    };

    std::array<bool, kMaxPads> present{};
    std::array<std::uint32_t, kMaxPads> slot_mask{};  // last buttons per XInput slot
    auto last_scan = std::chrono::steady_clock::time_point{};
    while (running_.load(std::memory_order_relaxed)) {
        const auto now = std::chrono::steady_clock::now();
        const bool rescan = now - last_scan >= kRescanInterval;
        if (rescan) {
            last_scan = now;
        }

        std::uint32_t mask = 0;     // held now, every controller combined
        std::uint32_t presses = 0;  // went down since the last poll, on any one controller
        bool any = false;
        for (DWORD slot = 0; get_state != nullptr && slot < kMaxPads; ++slot) {
            if (!present[slot] && !rescan) {
                continue;
            }
            PadState state{};
            if (get_state(slot, &state) != ERROR_SUCCESS) {
                present[slot] = false;
                slot_mask[slot] = 0;
                continue;
            }
            present[slot] = true;
            any = true;
            // 0xF3FF: the documented XInput buttons only.
            std::uint32_t buttons = state.buttons & 0xF3FFu;
            if (trigger_down(state.left_trigger, (slot_mask[slot] & kLeftTrigger) != 0)) {
                buttons |= kLeftTrigger;
            }
            if (trigger_down(state.right_trigger, (slot_mask[slot] & kRightTrigger) != 0)) {
                buttons |= kRightTrigger;
            }
            presses |= buttons & ~slot_mask[slot];
            slot_mask[slot] = buttons;
            mask |= buttons;
        }
        const bool any_xinput = any;

        // PlayStation pads: look for new ones now and then, read the rest.
        if (rescan) {
            scan_hid_pads(hid_pads);
        }
        int name = any_xinput ? kNameXbox : 0;
        for (auto it = hid_pads.begin(); it != hid_pads.end();) {
            HidPad& pad = **it;
            if (pump_pad(pad)) {
                mask |= pad.mask;
                presses |= pad.presses;
                pad.presses = 0;
                any = true;
                name = pad_name_index(pad.kind, pad.bluetooth);  // more specific than "Xbox controller"
                ++it;
            } else {
                close_pad(pad);  // unplugged or switched off
                it = hid_pads.erase(it);
            }
        }
        if (any_xinput) {
            g_playstation_names.store(false, std::memory_order_relaxed);
        } else if (!hid_pads.empty()) {
            g_playstation_names.store(true, std::memory_order_relaxed);
        }

        connected_.store(any, std::memory_order_relaxed);
        pad_name_.store(name, std::memory_order_relaxed);
        held_.store(mask, std::memory_order_relaxed);
        if ((mask | presses) != 0) {
            seen_.fetch_or(mask | presses, std::memory_order_acq_rel);
        }
        if (presses != 0) {
            presses_.fetch_or(presses, std::memory_order_acq_rel);
            if (HWND window = wake_window_.load(std::memory_order_acquire)) {
                PostMessageW(window, wake_message_.load(std::memory_order_relaxed), 0, 0);
            }
        }
        wait_poll();
    }
    if (poll_timer != nullptr) {
        CloseHandle(poll_timer);
    }
    for (auto& pad : hid_pads) {
        close_pad(*pad);
    }
    held_.store(0, std::memory_order_relaxed);
    presses_.store(0, std::memory_order_relaxed);
    seen_.store(0, std::memory_order_relaxed);
    connected_.store(false, std::memory_order_relaxed);
    pad_name_.store(0, std::memory_order_relaxed);
}

void ControllerInput::set_wake(HWND window, UINT message) {
    wake_message_.store(message, std::memory_order_relaxed);
    wake_window_.store(window, std::memory_order_release);
}

ControllerInput& input() {
    static ControllerInput instance;
    return instance;
}

}  // namespace vermillion::pad
