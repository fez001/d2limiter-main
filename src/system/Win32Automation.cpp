#include "system/Win32Automation.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <TlHelp32.h>
#include <mmsystem.h>  // timeBeginPeriod (excluded by WIN32_LEAN_AND_MEAN)

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <mutex>
#include <utility>
#include <vector>

namespace vermillion::system {

HighResolutionTimer::HighResolutionTimer() {
    timeBeginPeriod(1);
}

HighResolutionTimer::~HighResolutionTimer() {
    timeEndPeriod(1);
}

namespace {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
constexpr DWORD CREATE_WAITABLE_TIMER_HIGH_RESOLUTION = 0x00000002;
#endif
}  // namespace

PreciseWaiter::PreciseWaiter() {
    timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    high_resolution_ = timer_ != nullptr;
    if (!timer_) {
        // Before Windows 10 1803: a plain timer (1 ms steps while the caller
        // holds timeBeginPeriod(1)).
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
}

PreciseWaiter::~PreciseWaiter() {
    if (timer_) {
        CloseHandle(static_cast<HANDLE>(timer_));
    }
}

bool PreciseWaiter::wait_until(std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& keep_going) {
    using clock = std::chrono::steady_clock;
    // What is left to spin after the timer fires: the high-resolution timer
    // lands within ~0.5 ms, a plain one within ~1-2 ms.
    const auto spin = high_resolution_ ? std::chrono::microseconds(600) : std::chrono::microseconds(2500);
    constexpr auto kSlice = std::chrono::milliseconds(10);  // how often keep_going is re-read
    while (keep_going.load()) {
        const auto left = deadline - clock::now();
        if (left <= clock::duration::zero()) {
            return true;
        }
        if (left > spin) {
            const auto sleep = std::min<clock::duration>(left - spin, kSlice);
            if (timer_) {
                LARGE_INTEGER due{};
                // Relative, in 100 ns units (negative = relative).
                due.QuadPart = -std::max<long long>(
                    1, std::chrono::duration_cast<std::chrono::duration<long long, std::ratio<1, 10000000>>>(sleep)
                           .count());
                if (SetWaitableTimerEx(static_cast<HANDLE>(timer_), &due, 0, nullptr, nullptr, nullptr, 0)) {
                    WaitForSingleObject(static_cast<HANDLE>(timer_), INFINITE);
                    continue;
                }
            }
            Sleep(1);
        } else {
            SwitchToThread();
        }
    }
    return false;
}

namespace {

bool is_extended_virtual_key(int virtual_key) {
    switch (virtual_key) {
    case VK_INSERT:
    case VK_DELETE:
    case VK_HOME:
    case VK_END:
    case VK_PRIOR:
    case VK_NEXT:
    case VK_LEFT:
    case VK_UP:
    case VK_RIGHT:
    case VK_DOWN:
    case VK_NUMLOCK:
    case VK_DIVIDE:
    case VK_RCONTROL:
    case VK_RMENU:
        return true;
    default:
        return false;
    }
}

} // namespace

std::optional<unsigned long> Win32Automation::find_process_id(const std::wstring& process_name) {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);

    std::optional<unsigned long> result;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, process_name.c_str()) == 0) {
                result = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return result;
}

bool Win32Automation::is_process_running(const std::wstring& process_name) {
    return find_process_id(process_name).has_value();
}

bool Win32Automation::is_process_foreground(const std::wstring& process_name) {
    const HWND foreground = GetForegroundWindow();
    if (!foreground) {
        return false;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(foreground, &pid);
    if (pid == 0) {
        return false;
    }

    // The foreground window's own process name, remembered per pid for a
    // couple of seconds (pids are reused, so not forever). This used to walk
    // every process on the PC on each call, which the ship skip search did
    // ~60 times a second and every Witness / 7500 Shot press paid for.
    struct Cached {
        DWORD pid = 0;
        std::wstring name;
        ULONGLONG at = 0;
        bool match = false;
    };
    thread_local Cached cached;
    const ULONGLONG now = GetTickCount64();
    if (cached.pid == pid && cached.name == process_name && now - cached.at < 2000) {
        return cached.match;
    }

    bool match = false;
    bool known = false;
    if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[MAX_PATH * 2];
        DWORD size = static_cast<DWORD>(std::size(path));
        if (QueryFullProcessImageNameW(process, 0, path, &size)) {
            const wchar_t* file = path;
            for (const wchar_t* p = path; *p; ++p) {
                if (*p == L'\\' || *p == L'/') {
                    file = p + 1;
                }
            }
            match = _wcsicmp(file, process_name.c_str()) == 0;
            known = true;
        }
        CloseHandle(process);
    }
    if (!known) {
        // Couldn't open it: fall back to the process list.
        const auto process_id = find_process_id(process_name);
        match = process_id.has_value() && pid == *process_id;
    }
    cached = Cached{pid, process_name, now, match};
    return match;
}

bool Win32Automation::suspend_process(const std::wstring& process_name) {
    const auto process_id = find_process_id(process_name);
    if (!process_id.has_value()) {
        return false;
    }

    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return false;
    }

    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    bool touched = false;

    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID != *process_id) {
                continue;
            }

            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
            if (!thread) {
                continue;
            }

            SuspendThread(thread);
            CloseHandle(thread);
            touched = true;
        } while (Thread32Next(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return touched;
}

bool Win32Automation::resume_process(const std::wstring& process_name) {
    const auto process_id = find_process_id(process_name);
    if (!process_id.has_value()) {
        return false;
    }

    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return false;
    }

    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    bool touched = false;

    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID != *process_id) {
                continue;
            }

            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
            if (!thread) {
                continue;
            }

            // Down to zero, but a failed call returns (DWORD)-1, which the
            // old "> 0" test read as "still suspended" and looped on forever.
            for (int i = 0; i < 128; ++i) {
                const DWORD previous = ResumeThread(thread);
                if (previous == static_cast<DWORD>(-1) || previous <= 1) {
                    break;
                }
            }
            CloseHandle(thread);
            touched = true;
        } while (Thread32Next(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return touched;
}

void Win32Automation::set_cursor(int x, int y) {
    SetCursorPos(x, y);
}

namespace {

INPUT mouse_input(DWORD flags) {
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = flags;
    return input;
}

}  // namespace

// SendInput rather than mouse_event / keybd_event: a press and its release go
// in one call, so no other input can land between them.
void Win32Automation::left_click() {
    INPUT inputs[2] = {mouse_input(MOUSEEVENTF_LEFTDOWN), mouse_input(MOUSEEVENTF_LEFTUP)};
    SendInput(2, inputs, sizeof(INPUT));
}

void Win32Automation::left_click_at(int x, int y) {
    set_cursor(x, y);
    left_click();
}

void Win32Automation::left_mouse_down() {
    INPUT input = mouse_input(MOUSEEVENTF_LEFTDOWN);
    SendInput(1, &input, sizeof(INPUT));
}

void Win32Automation::left_mouse_up() {
    INPUT input = mouse_input(MOUSEEVENTF_LEFTUP);
    SendInput(1, &input, sizeof(INPUT));
}

void Win32Automation::key_press(int virtual_key) {
    const BYTE vk = static_cast<BYTE>(virtual_key);
    const BYTE scan = static_cast<BYTE>(MapVirtualKeyW(static_cast<UINT>(virtual_key), MAPVK_VK_TO_VSC));
    const DWORD extended = is_extended_virtual_key(virtual_key) ? KEYEVENTF_EXTENDEDKEY : 0;
    INPUT inputs[2]{};
    for (int i = 0; i < 2; ++i) {
        inputs[i].type = INPUT_KEYBOARD;
        inputs[i].ki.wVk = vk;
        inputs[i].ki.wScan = scan;
        inputs[i].ki.dwFlags = extended | (i == 1 ? KEYEVENTF_KEYUP : 0);
        inputs[i].ki.dwExtraInfo = kSyntheticKeyTag;  // the hook skips these
    }
    SendInput(2, inputs, sizeof(INPUT));
}

std::optional<Rgb> Win32Automation::pixel_color(int x, int y) {
    HDC dc = GetDC(nullptr);
    if (!dc) {
        return std::nullopt;
    }

    const COLORREF color = GetPixel(dc, x, y);
    ReleaseDC(nullptr, dc);
    if (color == CLR_INVALID) {
        return std::nullopt;
    }

    return Rgb{
        static_cast<std::uint8_t>(GetRValue(color)),
        static_cast<std::uint8_t>(GetGValue(color)),
        static_cast<std::uint8_t>(GetBValue(color))
    };
}

std::vector<std::optional<Rgb>> Win32Automation::sample_pixels(const std::vector<std::pair<int, int>>& points) {
    std::vector<std::optional<Rgb>> out(points.size(), std::nullopt);
    if (points.empty()) {
        return out;
    }

    HDC dc = GetDC(nullptr);
    if (!dc) {
        return out;
    }

    // Points on the same row are read with one 1-pixel-tall BitBlt of that
    // row's span, instead of one GetPixel (a separate desktop read) per point.
    // A 6x4 grid is 4 reads instead of 24.
    std::vector<std::size_t> order(points.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) { return points[a].second < points[b].second; });

    int widest = 1;
    for (std::size_t i = 0; i < order.size();) {
        std::size_t j = i;
        int lo = points[order[i]].first;
        int hi = lo;
        while (j < order.size() && points[order[j]].second == points[order[i]].second) {
            lo = std::min(lo, points[order[j]].first);
            hi = std::max(hi, points[order[j]].first);
            ++j;
        }
        widest = std::max(widest, hi - lo + 1);
        i = j;
    }

    HDC memory = CreateCompatibleDC(dc);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = widest;
    info.bmiHeader.biHeight = -1;  // top-down, one row
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = memory ? CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    HGDIOBJ old = (bitmap && bits) ? SelectObject(memory, bitmap) : nullptr;

    for (std::size_t i = 0; i < order.size();) {
        const int y = points[order[i]].second;
        std::size_t j = i;
        int lo = points[order[i]].first;
        int hi = lo;
        while (j < order.size() && points[order[j]].second == y) {
            lo = std::min(lo, points[order[j]].first);
            hi = std::max(hi, points[order[j]].first);
            ++j;
        }
        const bool strip = old != nullptr && BitBlt(memory, 0, 0, hi - lo + 1, 1, dc, lo, y, SRCCOPY) != FALSE;
        if (strip) {
            GdiFlush();
        }
        for (std::size_t k = i; k < j; ++k) {
            const auto [x, py] = points[order[k]];
            if (strip) {
                const auto value = static_cast<const std::uint32_t*>(bits)[x - lo];
                out[order[k]] = Rgb{static_cast<std::uint8_t>((value >> 16) & 0xFF),
                                    static_cast<std::uint8_t>((value >> 8) & 0xFF),
                                    static_cast<std::uint8_t>(value & 0xFF)};
            } else {
                // Fallback: the old per-point read.
                const COLORREF color = GetPixel(dc, x, py);
                if (color != CLR_INVALID) {
                    out[order[k]] = Rgb{static_cast<std::uint8_t>(GetRValue(color)),
                                        static_cast<std::uint8_t>(GetGValue(color)),
                                        static_cast<std::uint8_t>(GetBValue(color))};
                }
            }
        }
        i = j;
    }

    if (old) {
        SelectObject(memory, old);
    }
    if (bitmap) {
        DeleteObject(bitmap);
    }
    if (memory) {
        DeleteDC(memory);
    }
    ReleaseDC(nullptr, dc);
    return out;
}

PixelRegion Win32Automation::capture_region(int left, int top, int width, int height) {
    PixelRegion region;
    if (width <= 0 || height <= 0) {
        return region;
    }

    HDC screen = GetDC(nullptr);
    if (!screen) {
        return region;
    }
    HDC memory = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;  // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = memory ? CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (bitmap && bits) {
        HGDIOBJ old = SelectObject(memory, bitmap);
        if (BitBlt(memory, 0, 0, width, height, screen, left, top, SRCCOPY)) {
            GdiFlush();
            const auto* source = static_cast<const std::uint32_t*>(bits);
            region.left = left;
            region.top = top;
            region.width = width;
            region.height = height;
            region.pixels.assign(source, source + static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
        }
        SelectObject(memory, old);
    }
    if (bitmap) {
        DeleteObject(bitmap);
    }
    if (memory) {
        DeleteDC(memory);
    }
    ReleaseDC(nullptr, screen);
    return region;
}

bool Win32Automation::left_mouse_down_now() {
    return (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
}

bool Win32Automation::focus_process_window(const std::wstring& process_name) {
    const auto pid = find_process_id(process_name);
    if (!pid) {
        return false;
    }

    struct Search {
        DWORD pid = 0;
        HWND hwnd = nullptr;
    } search{static_cast<DWORD>(*pid), nullptr};
    EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            auto* state = reinterpret_cast<Search*>(param);
            DWORD owner = 0;
            GetWindowThreadProcessId(hwnd, &owner);
            if (owner == state->pid && IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == nullptr) {
                state->hwnd = hwnd;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    if (!search.hwnd) {
        return false;
    }

    if (IsIconic(search.hwnd)) {
        ShowWindow(search.hwnd, SW_RESTORE);
    }
    // Windows only lets the foreground owner hand focus away, so borrow its
    // input queue for the switch.
    const DWORD self_thread = GetCurrentThreadId();
    const DWORD foreground_thread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    const bool attached = foreground_thread != 0 && foreground_thread != self_thread &&
                          AttachThreadInput(self_thread, foreground_thread, TRUE);
    SetForegroundWindow(search.hwnd);
    BringWindowToTop(search.hwnd);
    if (attached) {
        AttachThreadInput(self_thread, foreground_thread, FALSE);
    }
    if (GetForegroundWindow() != search.hwnd) {
        // Fallback: a synthetic Alt tap also satisfies the foreground rules.
        key_press(VK_MENU);
        SetForegroundWindow(search.hwnd);
    }
    return GetForegroundWindow() == search.hwnd;
}

std::pair<int, int> Win32Automation::primary_screen_size() {
    return {GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
}

} // namespace vermillion::system
