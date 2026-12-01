#pragma once

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace vermillion::config {
struct Config;
}

namespace vermillion::bungie {

constexpr UINT kClearTrackerUpdatedMessage = WM_APP + 61;

// Days since 1970-01-01 for a civil (proleptic Gregorian) date (Howard
// Hinnant's algorithm). The clear history is keyed by local-calendar day index
// so the tracker and the UI heatmap agree on which bucket a clear lands in.
constexpr int days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int>(doe) - 719468;
}

struct DayClears {
    int raid = 0;
    int dungeon = 0;
};

// Completed raid/dungeon counts per local-calendar day (key = days_from_civil).
// Shared immutably with the UI through the snapshot so copies are refcount-cheap.
using ClearHistory = std::map<int, DayClears>;

struct ClearSnapshot {
    bool configured = false;
    bool loading = false;
    bool ok = false;
    int raid_clears = -1;
    int dungeon_clears = -1;
    std::wstring player;
    std::wstring status;
    std::wstring notification_title;
    std::wstring notification_time;
    std::string notification_icon;
    std::chrono::steady_clock::time_point notification_until{};
    // Per-day clear history for the dashboard heatmap; null until first built.
    std::shared_ptr<const ClearHistory> history;
};

class ClearTracker {
public:
    explicit ClearTracker(config::Config& config);
    ~ClearTracker();

    ClearTracker(const ClearTracker&) = delete;
    ClearTracker& operator=(const ClearTracker&) = delete;

    void start(HWND notify_window);
    void stop();
    void settings_changed();
    // watch_for_clear: enter a short fast-poll window so a freshly finished
    // activity's clear is picked up within seconds (it lands in the Bungie API
    // a little after you reach orbit), instead of waiting for the idle poll.
    void request_refresh(bool watch_for_clear = false);
    [[nodiscard]] ClearSnapshot snapshot() const;

private:
    struct Settings {
        std::string bungie_id;
        bool notifications = true;
    };

    struct LookupResult {
        bool ok = false;
        int membership_type = 0;
        int raid_clears = -1;
        int dungeon_clears = -1;
        std::string membership_id;
        std::string player;
        std::string latest_clear_time;
        std::string latest_clear_type;
        std::string error;
        std::shared_ptr<const ClearHistory> history;
    };

    void worker_loop();
    void copy_settings_from_config();
    void publish_status(const ClearSnapshot& snapshot);
    [[nodiscard]] LookupResult refresh_now(const Settings& settings, bool build_history);

    config::Config& config_;
    HWND notify_window_ = nullptr;
    mutable std::mutex mutex_;
    std::thread worker_;
    Settings settings_;
    ClearSnapshot snapshot_;
    bool stopping_ = false;
    bool refresh_requested_ = true;
    bool connection_notice_pending_ = false;
    int last_seen_raid_clears_ = -1;
    int last_seen_dungeon_clears_ = -1;
    std::chrono::steady_clock::time_point watch_until_{};
    // Heatmap history is rebuilt on connect, after a fresh clear, and otherwise
    // at most every 30 minutes so it does not hammer the Bungie API each poll.
    bool history_loaded_ = false;
    bool history_rebuild_pending_ = false;
    std::chrono::steady_clock::time_point history_built_{};
};

} // namespace vermillion::bungie
