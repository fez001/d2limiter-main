#include <utility>
#include "core/Tuning.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace vermillion::tuning {
namespace {

// Originals. A key that is missing or unreadable falls back to these.
constexpr int kDefaultUntickResendMs = 0;
constexpr int kDefaultStallMs = 1500;
constexpr int kDefaultFilterMs = 1000;
constexpr int kDefaultInstanceSlowMs = 6000;

std::atomic<int> g_untick_resend_ms{kDefaultUntickResendMs};
std::atomic<int> g_stall_ms{kDefaultStallMs};
std::atomic<int> g_filter_ms{kDefaultFilterMs};
std::atomic<bool> g_kick_handshake{false};
std::atomic<int> g_instance_slow_ms{kDefaultInstanceSlowMs};
std::atomic<bool> g_instance_slow_flush{false};
std::atomic<bool> g_timing{false};

std::atomic<long long> g_reconnect_at{0};
std::atomic<long long> g_pve_untick_at{0};

std::filesystem::path g_ini;
std::filesystem::path g_log;
std::filesystem::path g_folder;
std::mutex g_log_mutex;

std::thread g_watcher;
std::mutex g_stop_mutex;
std::condition_variable g_stop_cv;
bool g_stopping = false;

constexpr const char* kTemplate =
    "; BobLimt tuning. Saved changes apply within a second, no restart needed.\n"
    "; Delete a line (or the whole file) to go back to the original value.\n"
    "\n"
    "; 3074: on a buffered untick, resend only block-held packets from the last\n"
    "; N ms and drop the older backlog. 0 = resend everything (original).\n"
    "; Try 1000-2000. DL/UL Slow packets are never dropped by this.\n"
    "pve_untick_resend_ms=0\n"
    "\n"
    "; 3074: a resync stalled on small packets gets nudged after this many ms.\n"
    "; Original 1500. Try 300-800.\n"
    "pve_resync_stall_ms=1500\n"
    "\n"
    "; 3074: how long after a resync starts inbound traffic is narrowed to the\n"
    "; handshake packets. Original 1000.\n"
    "pve_resync_filter_ms=1000\n"
    "\n"
    "; 3074, experimental: on untick, resend the newest reconnect request seen\n"
    "; for each live server. 0 = off (original), 1 = on.\n"
    "pve_untick_kick_handshake=0\n"
    "\n"
    "; 30k Slow: how long each inbound packet is held. Original 6000.\n"
    "; Keep it at least as long as your hold, or data arrives mid-hold.\n"
    "instance_slow_delay_ms=6000\n"
    "\n"
    "; 30k Slow: on untick, send everything still held at once (in order,\n"
    "; duplicate copies dropped) instead of each packet waiting out its delay.\n"
    "; 0 = off (original: up to instance_slow_delay_ms of catch-up), 1 = on.\n"
    "instance_slow_flush_on_untick=0\n"
    "\n"
    "; 1 = write untick / resync / reconnect timings to BobLimt.timing.log.\n"
    "timing_log=0\n";

std::string trim(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

int read_int(const std::string& text, int fallback, int low, int high) {
    try {
        std::size_t used = 0;
        const int value = std::stoi(text, &used);
        if (used == 0) {
            return fallback;
        }
        return std::clamp(value, low, high);
    } catch (...) {
        return fallback;
    }
}

void load() {
    int untick = kDefaultUntickResendMs;
    int stall = kDefaultStallMs;
    int filter = kDefaultFilterMs;
    bool kick = false;
    int slow = kDefaultInstanceSlowMs;
    bool slow_flush = false;
    bool timing = false;

    std::ifstream input(g_ini);
    std::string line;
    while (input && std::getline(input, line)) {
        line = trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') {
            continue;
        }
        const auto equals = line.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        std::string key = trim(line.substr(0, equals));
        const std::string value = trim(line.substr(equals + 1));
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

        if (key == "pve_untick_resend_ms") untick = read_int(value, untick, 0, 60000);
        else if (key == "pve_resync_stall_ms") stall = read_int(value, stall, 0, 10000);
        else if (key == "pve_resync_filter_ms") filter = read_int(value, filter, 0, 10000);
        else if (key == "pve_untick_kick_handshake") kick = read_int(value, 0, 0, 1) != 0;
        else if (key == "instance_slow_delay_ms") slow = read_int(value, slow, 0, 60000);
        else if (key == "instance_slow_flush_on_untick") slow_flush = read_int(value, 0, 0, 1) != 0;
        else if (key == "timing_log") timing = read_int(value, 0, 0, 1) != 0;
    }

    g_untick_resend_ms.store(untick, std::memory_order_relaxed);
    g_stall_ms.store(stall, std::memory_order_relaxed);
    g_filter_ms.store(filter, std::memory_order_relaxed);
    g_kick_handshake.store(kick, std::memory_order_relaxed);
    g_instance_slow_ms.store(slow, std::memory_order_relaxed);
    g_instance_slow_flush.store(slow_flush, std::memory_order_relaxed);
    g_timing.store(timing, std::memory_order_relaxed);
}

void watch() {
    std::filesystem::file_time_type seen{};
    bool have_seen = false;
    std::unique_lock lock(g_stop_mutex);
    while (!g_stopping) {
        std::error_code ec;
        const auto stamp = std::filesystem::last_write_time(g_ini, ec);
        if (!ec && (!have_seen || stamp != seen)) {
            seen = stamp;
            have_seen = true;
            lock.unlock();
            load();
            lock.lock();
        } else if (ec && have_seen) {
            // File removed: back to the originals.
            have_seen = false;
            lock.unlock();
            load();
            lock.lock();
        }
        g_stop_cv.wait_for(lock, std::chrono::seconds(1), [] { return g_stopping; });
    }
}

}  // namespace

void start(const std::filesystem::path& folder) {
    if (g_watcher.joinable()) {
        return;
    }
    g_folder = folder;
    g_ini = folder / "tuning.ini";
    g_log = folder / "BobLimt.timing.log";
    std::error_code ec;
    if (!std::filesystem::exists(g_ini, ec)) {
        std::ofstream out(g_ini, std::ios::trunc);
        out << kTemplate;
    }
    load();
    {
        std::scoped_lock lock(g_stop_mutex);
        g_stopping = false;
    }
    g_watcher = std::thread(watch);
}

void stop() {
    {
        std::scoped_lock lock(g_stop_mutex);
        g_stopping = true;
    }
    g_stop_cv.notify_all();
    if (g_watcher.joinable()) {
        g_watcher.join();
    }
}

std::filesystem::path app_folder() { return g_folder; }

int pve_untick_resend_ms() { return g_untick_resend_ms.load(std::memory_order_relaxed); }
int pve_resync_stall_ms() { return g_stall_ms.load(std::memory_order_relaxed); }
int pve_resync_filter_ms() { return g_filter_ms.load(std::memory_order_relaxed); }
bool pve_untick_kick_handshake() { return g_kick_handshake.load(std::memory_order_relaxed); }
int instance_slow_delay_ms() { return g_instance_slow_ms.load(std::memory_order_relaxed); }
bool instance_slow_flush_on_untick() { return g_instance_slow_flush.load(std::memory_order_relaxed); }
bool timing_enabled() { return g_timing.load(std::memory_order_relaxed); }

void log_timing(const std::string& line) {
    if (!timing_enabled() || g_log.empty()) {
        return;
    }
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    const auto millis =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    std::tm local{};
    localtime_s(&local, &seconds);
    char stamp[32];
    std::snprintf(stamp, sizeof(stamp), "%02d:%02d:%02d.%03lld", local.tm_hour, local.tm_min, local.tm_sec,
                  static_cast<long long>(millis));

    std::scoped_lock lock(g_log_mutex);
    std::ofstream out(g_log, std::ios::app);
    out << stamp << "  " << line << "\n";
}

long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void mark_reconnect() { g_reconnect_at.store(now_ms(), std::memory_order_relaxed); }
long long last_reconnect_ms() { return g_reconnect_at.load(std::memory_order_relaxed); }
void mark_pve_untick() { g_pve_untick_at.store(now_ms(), std::memory_order_relaxed); }
long long last_pve_untick_ms() { return g_pve_untick_at.load(std::memory_order_relaxed); }

}  // namespace vermillion::tuning
