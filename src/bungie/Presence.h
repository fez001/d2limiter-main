#pragma once

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vermillion::config {
struct Config;
}

namespace vermillion::bungie {

// Posted to the notify window whenever a fresh presence snapshot is ready.
constexpr UINT kPresenceUpdatedMessage = WM_APP + 62;

// One fireteam member. emblem_bytes holds the raw (PNG/JPG) emblem icon as
// downloaded from bungie.net; the UI thread decodes + caches it by emblem_url so
// GDI+ bitmap objects never cross threads. emblem_bytes may be null if the icon
// could not be fetched.
struct PresenceMember {
    std::wstring name;       // Bungie global display name, e.g. "PookieBear#7476"
    std::string emblem_url;  // absolute bungie.net icon URL (cache key for the UI)
    std::shared_ptr<const std::vector<unsigned char>> emblem_bytes;
};

struct PresenceSnapshot {
    bool configured = false;  // a Bungie ID is set in config
    bool loading = false;     // a lookup is in flight and we have nothing yet
    bool ok = false;          // last lookup succeeded
    bool in_activity = false; // currently in an activity (live timer should run)
    // "Dungeon: The Shattered Throne" style label; empty when not in an activity.
    std::wstring activity;
    // UTC instant the current activity started; used to tick the mm:ss timer
    // locally. Zero when not in an activity.
    std::chrono::system_clock::time_point activity_started{};
    // Fireteam members (live party when available, else last activity's roster).
    std::shared_ptr<const std::vector<PresenceMember>> members;
    std::wstring status;  // short human message for the card (errors / idle)
};

// Background poller for the local player's current activity + fireteam, built on
// the public Bungie API (API key only, no OAuth) the same way ClearTracker is.
// Live fireteam comes from the Transitory component when the player's privacy is
// public; otherwise it falls back to the most recent completed activity's PGCR,
// which is always public.
class PresenceTracker {
public:
    explicit PresenceTracker(config::Config& config);
    ~PresenceTracker();

    PresenceTracker(const PresenceTracker&) = delete;
    PresenceTracker& operator=(const PresenceTracker&) = delete;

    void start(HWND notify_window);
    void stop();
    void settings_changed();
    [[nodiscard]] PresenceSnapshot snapshot() const;

private:
    struct Settings {
        std::string bungie_id;
        bool enabled = true;
    };

    void worker_loop();
    void copy_settings_from_config();
    PresenceSnapshot refresh_now(const Settings& settings);

    config::Config& config_;
    HWND notify_window_ = nullptr;
    mutable std::mutex mutex_;
    std::thread worker_;
    Settings settings_;
    PresenceSnapshot snapshot_;
    bool stopping_ = false;
    bool refresh_requested_ = true;
    // Cached membership so we don't re-search by Bungie name every poll.
    int membership_type_ = 0;
    std::string membership_id_;
};

} // namespace vermillion::bungie
