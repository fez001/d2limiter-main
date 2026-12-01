#include "run/RunTimer.h"

#include "system/AtomicFile.h"

#include <algorithm>
#include <fstream>
#include <sstream>

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

namespace vermillion::run {
namespace {

// How long to wait for the Bungie API to publish a clear after the activity
// ends. It lands a little after you reach orbit, and ClearTracker's fast-poll
// window is what shortens that; the ceiling is generous because a lapse here
// silently drops a legitimate personal best.
constexpr auto kConfirmWindow = std::chrono::seconds(120);
// How long the finished result stays on screen before the timer goes idle.
constexpr auto kResultLinger = std::chrono::seconds(20);
// A presence snapshot can be stale, which would otherwise seed a run with an
// absurd head start. Anything past this is treated as unknown.
constexpr long long kMaxStartOffsetMs = 6LL * 60 * 60 * 1000;

std::string to_utf8(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()),
                                         nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), out.data(), size,
                        nullptr, nullptr);
    return out;
}

std::wstring from_utf8(const std::string& value) {
    if (value.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()),
                                         nullptr, 0);
    if (size <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), out.data(), size);
    return out;
}

int clear_total(const bungie::ClearSnapshot& snapshot) {
    // -1 means "not known yet"; treat that as no information rather than as a
    // count, or the baseline would look like a decrease once real data lands.
    if (!snapshot.ok || snapshot.raid_clears < 0 || snapshot.dungeon_clears < 0) {
        return -1;
    }
    return snapshot.raid_clears + snapshot.dungeon_clears;
}

}  // namespace

RunTimer::RunTimer(interception::InterceptionManager& manager, bungie::PresenceTracker& presence,
                   bungie::ClearTracker& clears)
    : manager_(manager), presence_(presence), clears_(clears) {}

void RunTimer::set_storage_path(const std::filesystem::path& config_path) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::filesystem::path path = config_path;
    path.replace_filename(L"BobLimt.runs");
    storage_ = path;
    load_records();
}

long long RunTimer::elapsed_now() const {
    if (steady_start_ == std::chrono::steady_clock::time_point{}) {
        return 0;
    }
    const auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - steady_start_)
                           .count();
    return start_offset_ms_ + std::max<long long>(0, delta);
}

const RunRecord* RunTimer::record_for(const std::wstring& activity) const {
    const auto it = std::find_if(records_.begin(), records_.end(),
                                 [&](const RunRecord& r) { return r.activity == activity; });
    return it == records_.end() ? nullptr : &*it;
}

void RunTimer::begin_run(const bungie::PresenceSnapshot& presence) {
    activity_ = presence.activity;
    splits_ms_.clear();
    final_ms_ = 0;
    is_new_pb_ = false;

    // Anchor to Bungie's activity start so the clock is right even though we
    // may be noticing it several seconds late.
    start_offset_ms_ = 0;
    if (presence.activity_started != std::chrono::system_clock::time_point{}) {
        const auto offset = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now() - presence.activity_started)
                                .count();
        if (offset > 0 && offset < kMaxStartOffsetMs) {
            start_offset_ms_ = offset;
        }
    }
    steady_start_ = std::chrono::steady_clock::now();

    // Baseline the load counter so the entry load is not a split.
    last_generation_ = 0;
    if (auto* provider = manager_.tcp_30000()) {
        last_generation_ = provider->instance_generation();
    }

    clears_baseline_ = clear_total(clears_.snapshot());
    phase_ = RunPhase::Running;
}

void RunTimer::end_run() {
    final_ms_ = elapsed_now();
    phase_ = RunPhase::Confirming;
    confirm_until_ = std::chrono::steady_clock::now() + kConfirmWindow;
    // Ask for the fast-poll window: the clear shows up in the API shortly after
    // the player reaches orbit, and without this we would wait for the idle poll.
    clears_.request_refresh(true);
}

void RunTimer::confirm_completed() {
    is_new_pb_ = false;
    const RunRecord* existing = record_for(activity_);
    if (existing == nullptr || final_ms_ < existing->best_ms) {
        is_new_pb_ = true;
        store_record(activity_, final_ms_, splits_ms_);
    }
    phase_ = RunPhase::Finished;
    finished_until_ = std::chrono::steady_clock::now() + kResultLinger;
}

void RunTimer::reset_to_idle() {
    phase_ = RunPhase::Idle;
    activity_.clear();
    splits_ms_.clear();
    start_offset_ms_ = 0;
    steady_start_ = {};
    final_ms_ = 0;
    is_new_pb_ = false;
    clears_baseline_ = -1;
}

void RunTimer::tick() {
    if (!enabled()) {
        return;
    }
    const auto presence = presence_.snapshot();
    const auto clears = clears_.snapshot();

    std::lock_guard<std::mutex> lock(mutex_);

    const bool in_activity = presence.ok && presence.in_activity && !presence.activity.empty();

    switch (phase_) {
    case RunPhase::Idle:
        if (in_activity) {
            begin_run(presence);
        }
        break;

    case RunPhase::Running: {
        if (!in_activity) {
            end_run();
            break;
        }
        // A different activity without passing through orbit (rare, but a
        // director launch can do it) restarts rather than mis-attributing.
        if (presence.activity != activity_) {
            begin_run(presence);
            break;
        }
        if (auto* provider = manager_.tcp_30000()) {
            const std::uint64_t generation = provider->instance_generation();
            if (generation != last_generation_) {
                last_generation_ = generation;
                splits_ms_.push_back(elapsed_now());
            }
        }
        break;
    }

    case RunPhase::Confirming: {
        const int total = clear_total(clears);
        // A clear landed: the run really was finished.
        if (total >= 0 && clears_baseline_ >= 0 && total > clears_baseline_) {
            confirm_completed();
            break;
        }
        // Straight back into another activity — the previous one is unresolved,
        // so drop it rather than let it linger against the new run.
        if (in_activity) {
            begin_run(presence);
            break;
        }
        if (std::chrono::steady_clock::now() >= confirm_until_) {
            reset_to_idle();  // abandoned: records untouched
        }
        break;
    }

    case RunPhase::Finished:
        if (in_activity) {
            begin_run(presence);
            break;
        }
        if (std::chrono::steady_clock::now() >= finished_until_) {
            reset_to_idle();
        }
        break;
    }
}

RunSnapshot RunTimer::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);

    RunSnapshot out{};
    out.phase = phase_;
    out.activity = activity_;
    out.split_count = static_cast<int>(splits_ms_.size());
    out.last_split_ms = splits_ms_.empty() ? 0 : splits_ms_.back();
    out.elapsed_ms = phase_ == RunPhase::Running ? elapsed_now() : final_ms_;
    out.is_new_pb = is_new_pb_;

    if (const RunRecord* record = record_for(activity_)) {
        out.has_pb = true;
        out.pb_ms = record->best_ms;
        if (phase_ == RunPhase::Running) {
            // Compare at the last split reached, which is the only point where
            // the two runs are known to be at the same place. Before the first
            // split there is nothing meaningful to compare.
            const std::size_t index = splits_ms_.size();
            if (index > 0 && index <= record->splits_ms.size()) {
                out.delta_ms = splits_ms_.back() - record->splits_ms[index - 1];
            }
        } else {
            out.delta_ms = out.elapsed_ms - record->best_ms;
        }
    }
    return out;
}

bool RunTimer::busy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return phase_ != RunPhase::Idle;
}

void RunTimer::discard() {
    std::lock_guard<std::mutex> lock(mutex_);
    reset_to_idle();
}

void RunTimer::set_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (enabled_ == enabled) {
        return;
    }
    enabled_ = enabled;
    if (!enabled_) {
        reset_to_idle();
    }
}

bool RunTimer::enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return enabled_;
}

void RunTimer::store_record(const std::wstring& activity, long long total_ms,
                            const std::vector<long long>& splits) {
    const auto it = std::find_if(records_.begin(), records_.end(),
                                 [&](const RunRecord& r) { return r.activity == activity; });
    if (it == records_.end()) {
        records_.push_back(RunRecord{activity, total_ms, splits});
    } else {
        it->best_ms = total_ms;
        it->splits_ms = splits;
    }
    save_records();
}

// One record per line, tab-delimited: activity, best, then comma-separated
// splits. Activity labels come from Bungie and contain spaces and colons but
// never tabs, so this needs no escaping. Kept out of the main config because the
// config reader is a flat key scanner with no way to express a variable-length
// list, and because run history has no business in the cross-device sync blob.
void RunTimer::load_records() {
    records_.clear();
    if (storage_.empty()) {
        return;
    }
    std::ifstream file(storage_);
    if (!file) {
        return;
    }

    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const std::size_t first = line.find('\t');
        if (first == std::string::npos) {
            continue;
        }
        const std::size_t second = line.find('\t', first + 1);

        RunRecord record{};
        record.activity = from_utf8(line.substr(0, first));
        const std::string best = line.substr(
            first + 1, second == std::string::npos ? std::string::npos : second - first - 1);
        try {
            record.best_ms = std::stoll(best);
        } catch (...) {
            continue;
        }
        if (record.activity.empty() || record.best_ms <= 0) {
            continue;
        }
        if (second != std::string::npos) {
            std::istringstream splits(line.substr(second + 1));
            std::string value;
            while (std::getline(splits, value, ',')) {
                try {
                    record.splits_ms.push_back(std::stoll(value));
                } catch (...) {
                }
            }
        }
        records_.push_back(std::move(record));
    }
}

void RunTimer::save_records() const {
    if (storage_.empty()) {
        return;
    }
    std::ostringstream file;
    file << "# BobLimt run records: activity <tab> best_ms <tab> split_ms,split_ms,...\n";
    for (const RunRecord& record : records_) {
        file << to_utf8(record.activity) << '\t' << record.best_ms << '\t';
        for (std::size_t i = 0; i < record.splits_ms.size(); ++i) {
            if (i != 0) {
                file << ',';
            }
            file << record.splits_ms[i];
        }
        file << '\n';
    }
    system::write_file_atomically(storage_, file.str());
}

}  // namespace vermillion::run
