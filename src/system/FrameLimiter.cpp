#include "system/FrameLimiter.h"
#include "system/Win32Automation.h"

#include <Windows.h>
#include <TlHelp32.h>
#include <mmsystem.h>  // timeBeginPeriod (excluded by WIN32_LEAN_AND_MEAN)
#include <evntrace.h>
#include <evntcons.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <cstdlib>
#include <cwchar>
#include <memory>
#include <mutex>
#include <thread>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vermillion::system {
namespace {

using Clock = std::chrono::steady_clock;

constexpr DWORD kProcessSuspendResume = 0x0800;  // PROCESS_SUSPEND_RESUME
constexpr auto kFindEvery = std::chrono::milliseconds(500);
constexpr auto kThreadRefreshEvery = std::chrono::milliseconds(1000);

using NtProcessFn = LONG(NTAPI*)(HANDLE);

NtProcessFn nt_suspend() {
    static const auto fn =
        reinterpret_cast<NtProcessFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSuspendProcess"));
    return fn;
}

NtProcessFn nt_resume() {
    static const auto fn =
        reinterpret_cast<NtProcessFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtResumeProcess"));
    return fn;
}

// --- crash guard ----------------------------------------------------------
// What is paused right now, in memory shared with the watchdog. Only the
// limiter thread writes it. Each entry is written right after its pause
// succeeds and removed right after its resume, so if BobLimt dies at any
// point the watchdog resumes exactly the pauses still outstanding (at worst
// one that was just resumed, which is a no-op).
struct PauseRecord {
    static constexpr LONG kMaxThreads = 1024;
    // FPS Cap (limiter thread only).
    volatile LONG whole;  // 1: a whole-process suspend of `pid` is outstanding
    volatile DWORD pid;
    volatile LONG count;  // tids[0..count) are suspended threads of `pid`
    DWORD tids[kMaxThreads];
    // Game Pause (written under its own mutex). Same rules.
    volatile DWORD game_pid;
    volatile LONG game_count;
    DWORD game_tids[kMaxThreads];
};

PauseRecord* g_record = nullptr;  // null if the watchdog couldn't start
std::once_flag g_watchdog_once;

void start_watchdog() {
    SECURITY_ATTRIBUTES inherit{};
    inherit.nLength = sizeof(inherit);
    inherit.bInheritHandle = TRUE;
    HANDLE mapping =
        CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, sizeof(PauseRecord), nullptr);
    if (!mapping) {
        return;
    }
    auto* record = static_cast<PauseRecord*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(PauseRecord)));
    if (!record) {
        CloseHandle(mapping);
        return;
    }
    HANDLE self = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &self, SYNCHRONIZE, TRUE,
                         0)) {
        UnmapViewOfFile(record);
        CloseHandle(mapping);
        return;
    }

    wchar_t exe[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    bool started = false;
    if (length > 0 && length < MAX_PATH) {
        std::wstring command = L"\"" + std::wstring(exe) + L"\" --fps-watchdog " +
                               std::to_wstring(reinterpret_cast<std::uintptr_t>(self)) + L" " +
                               std::to_wstring(reinterpret_cast<std::uintptr_t>(mapping));
        // Inherit only these two handles (not WinDivert's or anything else).
        HANDLE inherited[2] = {self, mapping};
        SIZE_T list_size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &list_size);
        std::vector<std::uint8_t> list_memory(list_size);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list_memory.data());
        if (list_size > 0 && InitializeProcThreadAttributeList(list, 1, 0, &list_size)) {
            if (UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited),
                                          nullptr, nullptr)) {
                STARTUPINFOEXW startup{};
                startup.StartupInfo.cb = sizeof(startup);
                startup.lpAttributeList = list;
                PROCESS_INFORMATION process{};
                if (CreateProcessW(exe, command.data(), nullptr, nullptr, TRUE,
                                   EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr,
                                   &startup.StartupInfo, &process)) {
                    CloseHandle(process.hThread);
                    CloseHandle(process.hProcess);
                    started = true;
                }
            }
            DeleteProcThreadAttributeList(list);
        }
    }
    CloseHandle(self);  // the watchdog has its own copy
    if (!started) {
        UnmapViewOfFile(record);
        CloseHandle(mapping);
        return;
    }
    // The mapping stays open (and mapped) for the life of BobLimt, but later
    // child processes (steamfix.bat, Destiny's launcher) don't inherit it.
    SetHandleInformation(mapping, HANDLE_FLAG_INHERIT, 0);
    g_record = record;
}

void undo_thread_pauses(DWORD pid, volatile const LONG& recorded_count, const DWORD* tids) {
    const LONG recorded = recorded_count;  // read the volatile once
    const LONG count = std::clamp<LONG>(recorded, 0, PauseRecord::kMaxThreads);
    for (LONG i = 0; i < count; ++i) {
        if (HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_QUERY_LIMITED_INFORMATION, FALSE, tids[i])) {
            // A thread id can be reused once the game is gone: only resume it
            // if it still belongs to the same process.
            if (GetProcessIdOfThread(thread) == pid) {
                ResumeThread(thread);
            }
            CloseHandle(thread);
        }
    }
}

// Watchdog side: undo every pause still recorded.
void undo_pauses(const PauseRecord& record) {
    if (const DWORD game_pid = record.game_pid; game_pid != 0) {
        undo_thread_pauses(game_pid, record.game_count, record.game_tids);
    }
    const DWORD pid = record.pid;
    if (pid == 0) {
        return;
    }
    if (record.whole != 0) {
        if (HANDLE process = OpenProcess(kProcessSuspendResume, FALSE, pid)) {
            if (const auto resume = nt_resume()) {
                resume(process);
            }
            CloseHandle(process);
        }
    }
    undo_thread_pauses(pid, record.count, record.tids);
}

DWORD find_process(const std::wstring& exe) {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    DWORD pid = 0;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, exe.c_str()) == 0) {
                pid = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return pid;
}

// Waits until `deadline` on a high-resolution waitable timer, spinning only
// for the last fraction of a millisecond (it used to spin the last 3 ms of
// every wait on this time-critical thread, twice per cap period). Returns
// false as soon as `running` goes false.
bool wait_until(PreciseWaiter& waiter, Clock::time_point deadline, const std::atomic<bool>& running) {
    return waiter.wait_until(deadline, running);
}

// --- FPS measurement --------------------------------------------------------
// Counts the game's DXGI Present calls through a real-time ETW session on the
// Microsoft-Windows-DXGI provider (event 42 = Present start), the same source
// PresentMon uses. Nothing touches the game process. Events can arrive up to
// about a second late (ETW buffers), so FPS is taken from the events' own
// timestamps, never from when they arrive.
constexpr wchar_t kTraceName[] = L"BobLimt FPS Cap";
constexpr GUID kDxgiProvider = {0xCA11C036, 0x0102, 0x4A2D, {0xA6, 0xAD, 0xF0, 0x3C, 0xFE, 0xD5, 0xD3, 0xC9}};
constexpr USHORT kDxgiPresentStart = 42;
#ifndef PROCESS_TRACE_MODE_RAW_TIMESTAMP
#define PROCESS_TRACE_MODE_RAW_TIMESTAMP 0x00001000  // evntrace.h
#endif
#ifndef EVENT_FILTER_TYPE_PID
#define EVENT_FILTER_TYPE_PID (0x80000004)  // evntprov.h; missing from some SDKs
#endif

struct TraceProperties {
    EVENT_TRACE_PROPERTIES base;
    wchar_t name[64];
};

void init_properties(TraceProperties& properties) {
    std::memset(&properties, 0, sizeof(properties));
    properties.base.Wnode.BufferSize = sizeof(TraceProperties);
    properties.base.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    properties.base.Wnode.ClientContext = 1;  // QueryPerformanceCounter timestamps
    properties.base.LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    properties.base.BufferSize = 4;  // KB: small buffers reach us sooner
    properties.base.FlushTimer = 1;  // s
    properties.base.LoggerNameOffset = offsetof(TraceProperties, name);
}

// Stops the session by name: a stale one left by a crash, or ours.
void stop_trace_session(const wchar_t* name = kTraceName) {
    TraceProperties properties;
    init_properties(properties);
    ControlTraceW(0, name, &properties.base, EVENT_TRACE_CONTROL_STOP);
}

// The swap click timing session: its own name, so it never stops FPS Cap's.
constexpr wchar_t kSwapTraceName[] = L"BobLimt Swap Timing";

class FpsMeter {
public:
    // raw_timestamps: events carry raw QueryPerformanceCounter values. Without
    // it ETW hands them over converted to system time (FILETIME), which only
    // works for measuring gaps between frames, not for lining them up with
    // QueryPerformanceCounter readings taken in BobLimt.
    explicit FpsMeter(const wchar_t* name = kTraceName, bool raw_timestamps = false)
        : name_(name), raw_timestamps_(raw_timestamps) {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        frequency_ = frequency.QuadPart > 0 ? frequency.QuadPart : 1;
    }
    ~FpsMeter() { stop(); }
    FpsMeter(const FpsMeter&) = delete;
    FpsMeter& operator=(const FpsMeter&) = delete;

    bool start() {
        stop_trace_session(name_);
        TraceProperties properties;
        init_properties(properties);
        TRACEHANDLE session = 0;
        if (StartTraceW(&session, name_, &properties.base) != ERROR_SUCCESS) {
            return false;
        }
        session_ = session;
        if (!enable_provider(0)) {
            stop();
            return false;
        }
        EVENT_TRACE_LOGFILEW log{};
        log.LoggerName = const_cast<LPWSTR>(name_);
        log.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD |
                               (raw_timestamps_ ? PROCESS_TRACE_MODE_RAW_TIMESTAMP : 0);
        log.EventRecordCallback = &FpsMeter::on_event;
        log.Context = this;
        trace_ = OpenTraceW(&log);
        if (trace_ == INVALID_PROCESSTRACE_HANDLE) {
            stop();
            return false;
        }
        const TRACEHANDLE trace = trace_;
        thread_ = std::thread([trace] {
            TRACEHANDLE handle = trace;
            ProcessTrace(&handle, 1, nullptr, nullptr);  // returns when the trace closes
        });
        return true;
    }

    void stop() {
        if (session_ != 0) {
            TraceProperties properties;
            init_properties(properties);
            ControlTraceW(session_, nullptr, &properties.base, EVENT_TRACE_CONTROL_STOP);
            session_ = 0;
        }
        if (trace_ != INVALID_PROCESSTRACE_HANDLE) {
            CloseTrace(trace_);
            trace_ = INVALID_PROCESSTRACE_HANDLE;
        }
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    // Hands buffered events to us now instead of when a buffer fills or the
    // 1 s flush timer fires, so frames arrive within a few ms.
    void flush() {
        if (session_ != 0) {
            TraceProperties properties;
            init_properties(properties);
            ControlTraceW(session_, nullptr, &properties.base, EVENT_TRACE_CONTROL_FLUSH);
        }
    }

    void set_pid(DWORD pid) {
        pid_.store(pid);
        // Re-enable with the new pid as a filter, so Windows drops every
        // other process's DXGI events before they reach us.
        if (session_ != 0 && pid != 0) {
            enable_provider(pid);
        }
        std::scoped_lock lock(mutex_);
        pending_.clear();
    }

    // Moves the frame timestamps (QPC ticks) that arrived since the last call
    // into `out`.
    void take(std::vector<std::int64_t>& out) {
        std::scoped_lock lock(mutex_);
        out.insert(out.end(), pending_.begin(), pending_.end());
        pending_.clear();
    }

    [[nodiscard]] std::int64_t frequency() const { return frequency_; }

private:
    // Turns the DXGI provider on for the session. With a pid, only that
    // process's events are delivered (EVENT_FILTER_TYPE_PID, Windows 8.1+);
    // if Windows refuses the filter it falls back to every process, which
    // on_event filters by pid as before.
    bool enable_provider(DWORD pid) {
        if (pid != 0) {
            EVENT_FILTER_DESCRIPTOR filter{};
            filter.Ptr = reinterpret_cast<ULONGLONG>(&pid);
            filter.Size = sizeof(pid);
            filter.Type = EVENT_FILTER_TYPE_PID;
            ENABLE_TRACE_PARAMETERS parameters{};
            parameters.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
            parameters.EnableFilterDesc = &filter;
            parameters.FilterDescCount = 1;
            if (EnableTraceEx2(session_, &kDxgiProvider, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_INFORMATION,
                               ~0ULL, 0, 0, &parameters) == ERROR_SUCCESS) {
                return true;
            }
        }
        return EnableTraceEx2(session_, &kDxgiProvider, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_INFORMATION,
                              ~0ULL, 0, 0, nullptr) == ERROR_SUCCESS;
    }

    static void WINAPI on_event(PEVENT_RECORD record) {
        auto* self = static_cast<FpsMeter*>(record->UserContext);
        const auto& header = record->EventHeader;
        if (header.EventDescriptor.Id != kDxgiPresentStart || header.ProcessId != self->pid_.load() ||
            !IsEqualGUID(header.ProviderId, kDxgiProvider)) {
            return;
        }
        std::scoped_lock lock(self->mutex_);
        if (self->pending_.size() < 20000) {  // only if nobody reads for ages
            self->pending_.push_back(header.TimeStamp.QuadPart);
        }
    }

    const wchar_t* name_;
    bool raw_timestamps_ = false;
    TRACEHANDLE session_ = 0;
    TRACEHANDLE trace_ = INVALID_PROCESSTRACE_HANDLE;
    std::thread thread_;
    std::atomic<DWORD> pid_{0};
    std::int64_t frequency_ = 1;
    std::mutex mutex_;
    std::vector<std::int64_t> pending_;  // guarded by mutex_
};

// Pauses / resumes one process. Every pause is matched by exactly one resume
// of what it paused, so other suspends (Game Pause) keep their count.
class Pauser {
public:
    ~Pauser() { release(); }

    // Finds the process (if not held already). False while it isn't running.
    bool acquire(const std::wstring& exe) {
        if (pid_ != 0) {
            if (process_ && WaitForSingleObject(process_, 0) != WAIT_OBJECT_0) {
                return true;
            }
            if (!process_) {
                // No handle to watch: re-check by name, at most twice a second.
                const auto now = Clock::now();
                if (now - last_find_ < kFindEvery) {
                    return true;
                }
                last_find_ = now;
                if (find_process(exe) == pid_) {
                    return true;
                }
            }
            release();  // it exited: look for a new one
        }
        const auto now = Clock::now();
        if (now - last_find_ < kFindEvery) {
            return false;
        }
        last_find_ = now;
        const DWORD pid = find_process(exe);
        if (pid == 0) {
            return false;
        }
        pid_ = pid;
        // Whole-process suspend when Windows grants it; otherwise per thread
        // (what Game Pause does). SYNCHRONIZE alone still tells us it exited.
        process_ = OpenProcess(kProcessSuspendResume | SYNCHRONIZE, FALSE, pid);
        whole_ = process_ != nullptr && nt_suspend() != nullptr && nt_resume() != nullptr;
        if (g_record) {
            g_record->pid = pid;
        }
        if (!process_) {
            process_ = OpenProcess(SYNCHRONIZE, FALSE, pid);
        }
        last_refresh_ = {};
        return true;
    }

    // True if anything was paused.
    bool pause() {
        if (whole_) {
            if (nt_suspend()(process_) >= 0) {
                whole_paused_ = true;
                if (g_record) {
                    InterlockedExchange(&g_record->whole, 1);
                }
                return true;
            }
            whole_ = false;  // refused: per thread from now on
        }
        refresh_threads();
        for (const auto& [tid, thread] : threads_) {
            // With the crash guard on, a thread is only paused if it can be
            // recorded (so the watchdog can always undo it).
            if (g_record && static_cast<LONG>(paused_.size()) >= PauseRecord::kMaxThreads) {
                break;
            }
            if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
                if (g_record) {
                    g_record->tids[paused_.size()] = tid;
                    InterlockedExchange(&g_record->count, static_cast<LONG>(paused_.size() + 1));
                }
                paused_.push_back(thread);
            }
        }
        return !paused_.empty();
    }

    void resume() {
        if (whole_paused_) {
            nt_resume()(process_);
            whole_paused_ = false;
            if (g_record) {
                InterlockedExchange(&g_record->whole, 0);
            }
        }
        // Newest first, so the record always lists exactly the ones left.
        while (!paused_.empty()) {
            ResumeThread(paused_.back());
            paused_.pop_back();
            if (g_record) {
                InterlockedExchange(&g_record->count, static_cast<LONG>(paused_.size()));
            }
        }
    }

    [[nodiscard]] bool whole_process() const { return whole_; }
    [[nodiscard]] DWORD pid() const { return pid_; }

    void release() {
        resume();
        close_threads();
        if (process_) {
            CloseHandle(process_);
            process_ = nullptr;
        }
        pid_ = 0;
        whole_ = false;
    }

private:
    // Thread handles are kept open between pauses and the list is refreshed
    // once a second (only while running), so a pause is just the suspends.
    void refresh_threads() {
        const auto now = Clock::now();
        if (now - last_refresh_ < kThreadRefreshEvery) {
            return;
        }
        last_refresh_ = now;
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) {
            return;
        }
        std::unordered_map<DWORD, HANDLE> fresh;
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        if (Thread32First(snapshot, &entry)) {
            do {
                if (entry.th32OwnerProcessID != pid_) {
                    continue;
                }
                const auto existing = threads_.find(entry.th32ThreadID);
                if (existing != threads_.end()) {
                    fresh.emplace(existing->first, existing->second);
                    threads_.erase(existing);
                } else if (HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID)) {
                    fresh.emplace(entry.th32ThreadID, thread);
                }
            } while (Thread32Next(snapshot, &entry));
        }
        CloseHandle(snapshot);
        close_threads();  // the ones that are gone
        threads_ = std::move(fresh);
    }

    void close_threads() {
        for (const auto& [tid, thread] : threads_) {
            CloseHandle(thread);
        }
        threads_.clear();
    }

    DWORD pid_ = 0;
    HANDLE process_ = nullptr;
    bool whole_ = false;
    bool whole_paused_ = false;
    std::unordered_map<DWORD, HANDLE> threads_;
    std::vector<HANDLE> paused_;
    Clock::time_point last_find_{};
    Clock::time_point last_refresh_{};
};

// Game Pause state, guarded by g_game_pause_mutex.
std::mutex g_game_pause_mutex;
std::vector<HANDLE> g_game_paused;  // threads it suspended, once each

}  // namespace

struct PresentTrace::Impl {
    FpsMeter meter{kSwapTraceName, true};
    std::int64_t qpc_ref = 0;
    std::int64_t filetime_ref = 0;
};

PresentTrace::PresentTrace() : impl_(std::make_unique<Impl>()) {}

PresentTrace::~PresentTrace() { stop(); }

bool PresentTrace::start_for_foreground() {
    DWORD pid = 0;
    if (HWND window = GetForegroundWindow()) {
        GetWindowThreadProcessId(window, &pid);
    }
    if (pid == 0 || !impl_->meter.start()) {
        return false;
    }
    impl_->meter.set_pid(pid);
    // Reference pair for the fallback in collect().
    FILETIME file_time{};
    GetSystemTimePreciseAsFileTime(&file_time);
    impl_->qpc_ref = now();
    impl_->filetime_ref = (static_cast<std::int64_t>(file_time.dwHighDateTime) << 32) | file_time.dwLowDateTime;
    started_ = true;
    return true;
}

void PresentTrace::collect(std::vector<std::int64_t>& frames, std::int64_t until) {
    if (!started_) {
        return;
    }
    // Events reach us late (ETW buffers): flush and wait, up to 700 ms, for a
    // frame past `until`.
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::milliseconds(700);
    for (;;) {
        impl_->meter.flush();
        impl_->meter.take(frames);
        if ((!frames.empty() && frames.back() >= until) || std::chrono::steady_clock::now() >= give_up) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::sort(frames.begin(), frames.end());
    // Raw timestamps should make these QueryPerformanceCounter ticks. If
    // Windows still handed over system time (a FILETIME: far from any
    // counter reading), convert with the pair taken at start.
    if (!frames.empty()) {
        const std::int64_t freq = frequency();
        const std::int64_t hour = freq * 3600;
        const std::int64_t current = now();
        if (frames.back() > current + hour || frames.front() < current - 24 * hour) {
            for (auto& frame : frames) {
                const double seconds = static_cast<double>(frame - impl_->filetime_ref) / 1e7;
                frame = impl_->qpc_ref + static_cast<std::int64_t>(std::llround(seconds * static_cast<double>(freq)));
            }
        }
    }
}

void PresentTrace::stop() {
    if (started_) {
        impl_->meter.stop();
        started_ = false;
    }
}

std::int64_t PresentTrace::now() {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

std::int64_t PresentTrace::frequency() {
    LARGE_INTEGER value{};
    QueryPerformanceFrequency(&value);
    return value.QuadPart > 0 ? value.QuadPart : 1;
}

bool GamePause::pause(const std::wstring& exe) {
    std::scoped_lock lock(g_game_pause_mutex);
    if (!g_game_paused.empty()) {
        return true;  // already paused
    }
    std::call_once(g_watchdog_once, start_watchdog);
    const DWORD pid = find_process(exe);
    if (pid == 0) {
        return false;
    }
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return false;
    }
    if (g_record) {
        g_record->game_count = 0;
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_record->game_pid), static_cast<LONG>(pid));
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID != pid) {
                continue;
            }
            // With the crash guard on, only pause what it can record.
            if (g_record && static_cast<LONG>(g_game_paused.size()) >= PauseRecord::kMaxThreads) {
                break;
            }
            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
            if (!thread) {
                continue;
            }
            if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
                CloseHandle(thread);
                continue;
            }
            if (g_record) {
                g_record->game_tids[g_game_paused.size()] = entry.th32ThreadID;
                InterlockedExchange(&g_record->game_count, static_cast<LONG>(g_game_paused.size() + 1));
            }
            g_game_paused.push_back(thread);  // kept open: the id can't be reused meanwhile
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    if (g_game_paused.empty() && g_record) {
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_record->game_pid), 0);
    }
    return !g_game_paused.empty();
}

void GamePause::resume() {
    std::scoped_lock lock(g_game_pause_mutex);
    // Newest first, so the record always lists exactly the ones left.
    while (!g_game_paused.empty()) {
        ResumeThread(g_game_paused.back());
        CloseHandle(g_game_paused.back());
        g_game_paused.pop_back();
        if (g_record) {
            InterlockedExchange(&g_record->game_count, static_cast<LONG>(g_game_paused.size()));
        }
    }
    if (g_record) {
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_record->game_pid), 0);
    }
}

bool GamePause::paused() {
    std::scoped_lock lock(g_game_pause_mutex);
    return !g_game_paused.empty();
}

FrameLimiter::FrameLimiter(std::wstring exe, Read cap, Read game_fps, ReadFlag auto_tune)
    : exe_(std::move(exe)), cap_(std::move(cap)), game_fps_(std::move(game_fps)), auto_tune_(std::move(auto_tune)) {}

FrameLimiter::~FrameLimiter() {
    stop();
}

void FrameLimiter::start() {
    std::scoped_lock lock(control_mutex_);
    if (running_.load()) {
        return;
    }
    std::call_once(g_watchdog_once, start_watchdog);
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(true);
    thread_ = std::thread([this] { run(); });
}

void FrameLimiter::stop() {
    std::scoped_lock lock(control_mutex_);
    running_.store(false);
    if (thread_.joinable()) {
        thread_.join();  // run() resumes the game before it returns
    }
}

std::wstring FrameLimiter::status() const {
    std::scoped_lock lock(status_mutex_);
    return status_;
}

void FrameLimiter::set_status(std::wstring text) {
    std::scoped_lock lock(status_mutex_);
    status_ = std::move(text);
}

// Auto tune, the maths: Destiny only makes progress while it isn't paused,
// so for each frame BobLimt adds up how long Destiny actually ran since the
// previous frame (the overlap of that gap with its run windows). That is the
// game's real frame time at that moment, even across pauses. Running Destiny
// for exactly one frame time per period gives one frame per period, i.e. the
// cap. On a tick Destiny first runs uncapped for a moment (a few frames,
// ~20-50 ms) so the very first capped period already uses its real frame time
// (178 FPS -> 5.6 ms of every 33.3 ms at 30). After that every new frame
// updates the estimate (median of the last 9), and a slow correction on the
// measured FPS removes whatever bias is left; outside cap +-5 it corrects
// harder.
void FrameLimiter::run() {
    // 1 ms timer resolution only while capping; restored on the way out.
    timeBeginPeriod(1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    PreciseWaiter waiter;
    Pauser pauser;
    FpsMeter meter;
    const bool measuring = meter.start();
    const double hz = static_cast<double>(meter.frequency());
    const auto qpc_now = [] {
        LARGE_INTEGER value{};
        QueryPerformanceCounter(&value);
        return static_cast<std::int64_t>(value.QuadPart);
    };
    std::wstring shown;
    const auto show = [&](std::wstring text) {
        if (text != shown) {
            shown = text;
            set_status(std::move(text));
        }
    };
    const auto fixed = [](double value) {
        const long tenths = std::lround(std::max(0.0, value) * 10.0);
        return std::to_wstring(tenths / 10) + L"." + std::to_wstring(tenths % 10);
    };

    // --- auto tune state
    constexpr std::int64_t kOpen = INT64_MAX;
    std::deque<std::pair<std::int64_t, std::int64_t>> windows;  // [start, end) Destiny ran; end kOpen = now
    std::deque<double> samples;    // Destiny's running time per frame (s), newest last
    std::deque<std::int64_t> recent;  // frame times of the last second
    std::vector<std::int64_t> fresh;
    std::int64_t last_frame = 0;
    std::int64_t probe_started = 0;
    bool probing = true;
    double bias = 1.0;     // run time = bias * frame time
    int frames_since_bias = 0;

    const auto reset_tuning = [&] {
        windows.clear();
        samples.clear();
        recent.clear();
        fresh.clear();
        meter.take(fresh);  // frames from before this point don't count
        fresh.clear();
        last_frame = 0;
        probe_started = 0;
        probing = true;
        bias = 1.0;
        frames_since_bias = 0;
    };
    const auto ran_between = [&](std::int64_t from, std::int64_t to) {
        std::int64_t total = 0;
        for (const auto& [start, end] : windows) {
            const std::int64_t lo = std::max(from, start);
            const std::int64_t hi = std::min(to, end);
            if (hi > lo) {
                total += hi - lo;
            }
        }
        return static_cast<double>(total) / hz;
    };
    const auto absorb = [&] {
        fresh.clear();
        meter.take(fresh);
        std::sort(fresh.begin(), fresh.end());
        for (const std::int64_t frame : fresh) {
            // Only frames inside what we've tracked, in order.
            if (windows.empty() || frame < windows.front().first || frame <= last_frame) {
                continue;
            }
            if (last_frame != 0) {
                const double ran = ran_between(last_frame, frame);
                if (ran > 0.0002 && ran < 0.25) {
                    samples.push_back(ran);
                    if (samples.size() > 9) {
                        samples.pop_front();
                    }
                }
            }
            last_frame = frame;
            recent.push_back(frame);
            ++frames_since_bias;
        }
        while (!recent.empty() && recent.front() < last_frame - static_cast<std::int64_t>(hz)) {
            recent.pop_front();
        }
        // Run windows older than the oldest frame we still need.
        while (windows.size() > 1 && windows.front().second != kOpen && windows.front().second < last_frame) {
            windows.pop_front();
        }
    };
    const auto frame_time = [&] {
        if (samples.empty()) {
            return 0.0;
        }
        std::vector<double> sorted(samples.begin(), samples.end());
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        return sorted[sorted.size() / 2];
    };
    const auto measured_fps = [&] {
        if (recent.size() < 3) {
            return -1.0;
        }
        const double span = static_cast<double>(recent.back() - recent.front()) / hz;
        return span > 0.0 ? static_cast<double>(recent.size() - 1) / span : -1.0;
    };

    int last_cap = 0;
    int last_game_fps = 0;
    bool last_auto = false;
    DWORD last_pid = 0;
    Clock::time_point last_status_at{};

    while (running_.load()) {
        if (!pauser.acquire(exe_)) {
            show(L"waiting for Destiny");
            last_pid = 0;
            wait_until(waiter, Clock::now() + std::chrono::milliseconds(100), running_);
            continue;
        }
        const int cap = std::clamp(cap_(), 1, 1000);
        const int game_fps = std::clamp(game_fps_(), 1, 2000);
        const bool auto_tune = measuring && auto_tune_();
        if (pauser.pid() != last_pid || cap != last_cap || game_fps != last_game_fps || auto_tune != last_auto) {
            if (pauser.pid() != last_pid) {
                meter.set_pid(pauser.pid());
            }
            last_pid = pauser.pid();
            last_cap = cap;
            last_game_fps = game_fps;
            last_auto = auto_tune;
            reset_tuning();
        }
        const double period_s = 1.0 / cap;
        const double max_run_s = period_s * 0.95;  // always pause at least 5%
        const double min_run_s = 0.0002;

        // --- probe: run uncapped until a few real frame times are in.
        if (auto_tune && probing) {
            if (probe_started == 0) {
                probe_started = qpc_now();
                windows.push_back({probe_started, kOpen});
            }
            wait_until(waiter, Clock::now() + std::chrono::milliseconds(4), running_);
            meter.flush();
            absorb();
            const bool timed_out = qpc_now() - probe_started > static_cast<std::int64_t>(0.3 * hz);
            if (samples.size() >= 4 || timed_out) {
                probing = false;
                // The FPS check only counts capped frames: the probe's
                // uncapped ones would read as far over the cap.
                recent.clear();
                frames_since_bias = 0;
            }
            show(L"measuring Destiny's FPS");
            continue;
        }

        double run_s = 1.0 / game_fps;  // fixed mode, or until there's a frame time
        if (auto_tune) {
            const double frame = frame_time();
            if (frame > 0.0) {
                run_s = bias * frame;
            } else if (learned_run_s_ > 0.0 && learned_cap_ == cap) {
                run_s = learned_run_s_;
            }
        } else if (run_s >= period_s) {
            show(L"Your FPS is at or under the cap: nothing to hold back");
            wait_until(waiter, Clock::now() + std::chrono::milliseconds(100), running_);
            continue;
        }
        run_s = std::clamp(run_s, min_run_s, max_run_s);

        // --- one cycle: run, then pause for the rest of the period. Deadlines
        // are absolute so the cycle doesn't drift.
        const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(period_s));
        const auto run_for = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(run_s));
        const auto start = Clock::now();
        if (auto_tune && (windows.empty() || windows.back().second != kOpen)) {
            windows.push_back({qpc_now(), kOpen});
        }
        if (!wait_until(waiter, start + run_for, running_)) {
            break;
        }
        if (!pauser.pause()) {
            show(L"can't pause Destiny (access denied)");
            wait_until(waiter, Clock::now() + std::chrono::milliseconds(500), running_);
            continue;
        }
        if (auto_tune) {
            windows.back().second = qpc_now();
            meter.flush();  // this period's frames reach us during the pause
        }
        wait_until(waiter, start + period, running_);
        pauser.resume();

        double fps = -1.0;
        if (auto_tune) {
            absorb();
            fps = measured_fps();
            // Bias correction every 15 frames; harder outside cap +-5.
            if (fps > 0.0 && frames_since_bias >= 15) {
                frames_since_bias = 0;
                if (std::fabs(fps - cap) > 0.5) {
                    // ("far" / "near" are Windows macros, so not used as names.)
                    const bool off_band = std::fabs(fps - cap) > 5.0;
                    const double step =
                        std::clamp(std::pow(cap / fps, 0.4), off_band ? 0.8 : 0.93, off_band ? 1.25 : 1.07);
                    bias = std::clamp(bias * step, 0.4, 2.5);
                }
            }
            learned_run_s_ = run_s;
            learned_cap_ = cap;
        }

        // The status line is only read by the UI a few times a second:
        // don't build it (several string allocations) every cap period.
        const auto status_now = Clock::now();
        if (status_now - last_status_at < std::chrono::milliseconds(250)) {
            continue;
        }
        last_status_at = status_now;
        std::wstring text = L"capping at " + std::to_wstring(cap) + L" FPS";
        if (auto_tune) {
            if (fps > 0.0) {
                text += L", measured " + fixed(fps);
            }
            const double frame = frame_time();
            if (frame > 0.0) {
                text += L" (frame " + fixed(frame * 1000.0) + L" ms, runs " + fixed(run_s * 1000.0) + L" of " +
                        fixed(period_s * 1000.0) + L")";
                if (run_s >= max_run_s && fps > 0.0 && fps < cap - 1.0) {
                    text += L" - Destiny is under the cap on its own";
                }
            }
        } else if (!measuring && auto_tune_()) {
            text += L" (FPS can't be measured: using Your FPS)";
        }
        if (!pauser.whole_process()) {
            text += L" (per-thread pause)";
        }
        if (!g_record) {
            text += L" - crash guard didn't start";
        }
        show(std::move(text));
    }

    pauser.release();  // resumes anything still paused
    meter.stop();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    timeEndPeriod(1);
    set_status(L"off");
}

int FrameLimiter::run_watchdog(const char* parent_handle, const char* record_handle) {
    const auto parse = [](const char* text) {
        char* end = nullptr;
        const unsigned long long value = std::strtoull(text, &end, 10);
        return (end != text && *end == '\0') ? reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(value)) : nullptr;
    };
    const HANDLE parent = parse(parent_handle);
    const HANDLE mapping = parse(record_handle);
    if (!parent || !mapping) {
        return 1;
    }
    const auto* record =
        static_cast<const PauseRecord*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(PauseRecord)));
    if (!record) {
        return 1;
    }
    // Sleeps until BobLimt is gone (any way it goes), then cleans up.
    WaitForSingleObject(parent, INFINITE);
    undo_pauses(*record);
    stop_trace_session();  // the FPS measurement session, if BobLimt left it
    stop_trace_session(kSwapTraceName);
    UnmapViewOfFile(record);
    CloseHandle(mapping);
    CloseHandle(parent);
    return 0;
}

}  // namespace vermillion::system
