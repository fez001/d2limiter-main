#include "run/SwapFrameTiming.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <sstream>

namespace vermillion::run {

namespace {

constexpr std::size_t kHistory = 10;
constexpr std::size_t kPositions = 20;  // per-loadout entries (kSwapClickPositions)
constexpr int kFirstClickMs = 50;       // vanilla first click, after the cycle starts

double percentile(std::vector<double> values, double fraction) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const double rank = fraction * static_cast<double>(values.size() - 1);
    const auto low = static_cast<std::size_t>(std::floor(rank));
    const auto high = std::min(values.size() - 1, low + 1);
    return values[low] + (values[high] - values[low]) * (rank - static_cast<double>(low));
}

// Never casts something out of int range (that once turned a bad
// measurement into a 1 ms suggestion).
int ceil_ms(double value) {
    if (!(value > 0.0)) {
        return 1;
    }
    return static_cast<int>(std::ceil(std::min(value, 100000.0) - 1e-9));
}

// A click can't take longer than this to register; anything above means the
// measurement is broken, not that the game is slow.
constexpr double kMaxReadyMs = 1000.0;
// How long after the last cycle click to look for its equip frame.
constexpr double kEquipWindowMs = 400.0;
// Lowest Click delay ever suggested.
constexpr int kMinSuggestedMs = 5;

std::string fixed(double value, int decimals = 1) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.*f", decimals, value);
    return text;
}

std::string join(const std::vector<int>& values) {
    std::string out;
    for (std::size_t i = 0; i < values.size(); ++i) {
        out += (i > 0 ? "," : "") + std::to_string(values[i]);
    }
    return out;
}

std::string clock_stamp() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char text[64];
    std::snprintf(text, sizeof(text), "%04d-%02d-%02d %02d:%02d:%02d", local.tm_year + 1900, local.tm_mon + 1,
                  local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
    return text;
}

}  // namespace

SwapFrameReport analyze_swap_frames(const SwapFrameInput& input) {
    SwapFrameReport report;
    report.profile = input.profile;
    const auto& frames = input.frames;
    const auto& clicks = input.clicks;
    const double per_tick_ms = 1000.0 / static_cast<double>(std::max<std::int64_t>(1, input.frequency));
    const auto ms = [&](std::int64_t from, std::int64_t to) { return static_cast<double>(to - from) * per_tick_ms; };
    const std::size_t needed = static_cast<std::size_t>(std::clamp(input.frames_needed, 1, 10));

    if (clicks.empty()) {
        return report;
    }
    const auto first_after = [&](std::int64_t at) {
        return static_cast<std::size_t>(std::lower_bound(frames.begin(), frames.end(), at) - frames.begin());
    };
    // The frames have to surround the clicks (the trace starts before the
    // inventory opens and is read until after the last click), on the same
    // clock. Frames that are all before or all after the clicks, or far from
    // them, mean the two clocks don't match: nothing is measured then.
    if (frames.size() < 2) {
        report.status = FrameStatus::NoFrames;
    } else if (frames.front() > clicks.front().at || frames.back() < clicks.back().at ||
               ms(frames.front(), clicks.front().at) > 10000.0 || ms(clicks.back().at, frames.back()) > 10000.0) {
        report.status = FrameStatus::ClockMismatch;
    } else {
        report.status = FrameStatus::Ok;
    }
    report.have_frames = report.status == FrameStatus::Ok;

    std::int64_t span_end = clicks.back().at;
    for (std::size_t i = 0; i < clicks.size(); ++i) {
        ClickFrames out;
        out.position = clicks[i].position;
        out.loadout = clicks[i].loadout;
        const std::int64_t at = clicks[i].at;
        const std::size_t first = first_after(at);
        if (i + 1 < clicks.size()) {
            const std::int64_t next = clicks[i + 1].at;
            out.gap_ms = ms(at, next);
            out.frames_in_gap = static_cast<int>(first_after(next) - first);
        }
        const std::size_t ready = first + needed - 1;
        if (report.have_frames && ready < frames.size() && ms(at, frames[ready]) > 0.0 &&
            ms(at, frames[ready]) <= kMaxReadyMs) {
            out.ready_ms = ms(at, frames[ready]);
            span_end = std::max(span_end, frames[ready]);
            for (std::size_t f = first > 0 ? first : 1; f <= ready; ++f) {
                out.worst_frame_ms = std::max(out.worst_frame_ms, ms(frames[f - 1], frames[f]));
            }
            out.early = out.gap_ms >= 0.0 && out.gap_ms < out.ready_ms;
            report.early_clicks += out.early ? 1 : 0;
        }
        report.clicks.push_back(out);
    }

    if (report.have_frames) {
        // Equip frames: a long frame (gear reloading) that starts after the
        // click and before the next click. One that spans a click belongs
        // to the click before it, since it started first.
        std::vector<double> all_intervals;
        for (std::size_t f = first_after(clicks.front().at) + 1; f < frames.size(); ++f) {
            if (frames[f - 1] > clicks.back().at) {
                break;
            }
            all_intervals.push_back(ms(frames[f - 1], frames[f]));
        }
        const double typical = percentile(all_intervals, 0.5);
        report.equip_threshold_ms = typical > 0.0 ? std::max(typical * 1.8, typical + 12.0) : 0.0;
        for (std::size_t i = 0; i < clicks.size() && report.equip_threshold_ms > 0.0; ++i) {
            auto& out = report.clicks[i];
            const std::int64_t at = clicks[i].at;
            const bool last = i + 1 == clicks.size();
            const std::int64_t window_end =
                last ? at + static_cast<std::int64_t>(kEquipWindowMs / per_tick_ms) : clicks[i + 1].at;
            for (std::size_t f = first_after(at) + 1; f < frames.size() && frames[f - 1] < window_end; ++f) {
                const double length = ms(frames[f - 1], frames[f]);
                if (length >= report.equip_threshold_ms) {
                    out.equip_ms = ms(at, frames[f]);
                    out.equip_frame_ms = length;
                    break;
                }
            }
            if (out.equip_ms >= 0.0) {
                ++report.equipped_clicks;
            } else if (!last) {
                out.moved_on = true;
                ++report.moved_on_clicks;
            }
        }

        const std::size_t from = first_after(clicks.front().at);
        const std::size_t to = static_cast<std::size_t>(
            std::upper_bound(frames.begin(), frames.end(), span_end) - frames.begin());
        if (to > from + 1) {
            const double span = ms(frames[from], frames[to - 1]);
            report.fps = span > 0.0 ? 1000.0 * static_cast<double>(to - from - 1) / span : 0.0;
            std::vector<double> intervals;
            for (std::size_t f = from + 1; f < to; ++f) {
                intervals.push_back(ms(frames[f - 1], frames[f]));
                report.worst_frame_ms = std::max(report.worst_frame_ms, intervals.back());
            }
            report.frame_ms = percentile(intervals, 0.5);
        }
    }
    return report;
}

DelaySuggestion suggest_delays(const std::deque<SwapFrameReport>& history, std::size_t order_size,
                               int duration_ms) {
    DelaySuggestion out;
    std::vector<double> all;
    std::vector<double> ending;
    std::vector<std::vector<double>> before(kPositions);
    std::vector<double> equips;
    std::vector<double> equip_ending;
    std::vector<std::vector<double>> equip_before(kPositions);
    for (const auto& report : history) {
        if (!report.have_frames) {
            continue;
        }
        ++out.swaps;
        const auto& clicks = report.clicks;
        for (std::size_t i = 0; i < clicks.size(); ++i) {
            if (clicks[i].equip_ms >= 0.0) {
                equips.push_back(clicks[i].equip_ms);
                if (i + 1 < clicks.size()) {
                    const auto next = static_cast<std::size_t>(clicks[i + 1].position);
                    if (next < kPositions) {
                        equip_before[next].push_back(clicks[i].equip_ms);
                    }
                } else {
                    equip_ending.push_back(clicks[i].equip_ms);
                }
            }
            if (clicks[i].ready_ms < 0.0) {
                continue;
            }
            all.push_back(clicks[i].ready_ms);
            // The wait before the next click is that click's own entry.
            if (i + 1 < clicks.size()) {
                const auto next = static_cast<std::size_t>(clicks[i + 1].position);
                if (next < kPositions) {
                    before[next].push_back(clicks[i].ready_ms);
                }
            } else {
                ending.push_back(clicks[i].ready_ms);
            }
        }
    }
    out.samples = static_cast<int>(all.size());
    if (out.samples < DelaySuggestion::kMinSamples) {
        return out;  // not enough yet: no suggestion rather than a guess
    }
    // Floor: never below one frame (a click can't register faster than the
    // game draws) and never below kMinSuggestedMs.
    double frame_ms = 0.0;
    for (const auto& report : history) {
        if (report.have_frames) {
            frame_ms = std::max(frame_ms, report.frame_ms);
        }
    }
    const int floor_ms = std::max(kMinSuggestedMs, ceil_ms(frame_ms));
    const auto floored = [&](double value) { return std::max(floor_ms, ceil_ms(value)); };
    out.input_delay_ms = floored(percentile(all, 0.9));
    out.fastest_ms = floored(percentile(all, 0.5));
    out.equip_samples = static_cast<int>(equips.size());
    out.based_on_equip = out.equip_samples >= DelaySuggestion::kMinEquipSamples;
    // Per loadout: its own equip time where one was seen, else its read time.
    const auto pick = [&](const std::vector<double>& equip, const std::vector<double>& input) {
        if (out.based_on_equip && !equip.empty()) {
            return floored(percentile(equip, 0.9));
        }
        return input.empty() ? 0 : floored(percentile(input, 0.9));
    };
    if (out.based_on_equip) {
        out.click_delay_ms = floored(percentile(equips, 0.9));
        out.equip_typical_ms = floored(percentile(equips, 0.5));
    } else {
        out.click_delay_ms = out.input_delay_ms;
    }
    out.ending_ms = pick(equip_ending, ending);
    const std::size_t size = std::min(kPositions, std::max<std::size_t>(order_size, 1));
    out.position_delays.assign(size, 0);
    for (std::size_t p = 0; p < size; ++p) {
        out.position_delays[p] = pick(equip_before[p], before[p]);
    }
    // Fixed schedule: clicks at 50, 50+D, ... while inside the Duration.
    out.clicks_in_duration =
        duration_ms > kFirstClickMs
            ? static_cast<int>((duration_ms - kFirstClickMs + out.click_delay_ms - 1) / out.click_delay_ms)
            : 1;
    return out;
}

DelaySuggestion SwapFrameHistory::add(const SwapFrameReport& report, std::size_t order_size, int duration_ms) {
    std::scoped_lock lock(mutex_);
    auto& history = history_[report.profile];
    history.push_back(report);
    while (history.size() > kHistory) {
        history.pop_front();
    }
    auto suggestion = suggest_delays(history, order_size, duration_ms);
    TunerResult result;
    result.status = report.status;
    result.have_frames = report.have_frames;
    result.fps = report.fps;
    result.worst_frame_ms = report.worst_frame_ms;
    result.clicks = static_cast<int>(report.clicks.size());
    result.early_clicks = report.early_clicks;
    result.equipped_clicks = report.equipped_clicks;
    result.moved_on_clicks = report.moved_on_clicks;
    result.suggestion = suggestion;
    latest_[report.profile] = result;
    ++revision_;
    return suggestion;
}

bool SwapFrameHistory::latest(const std::string& profile, TunerResult& out) const {
    std::scoped_lock lock(mutex_);
    const auto found = latest_.find(profile);
    if (found == latest_.end()) {
        return false;
    }
    out = found->second;
    return true;
}

void SwapFrameHistory::clear(const std::string& profile) {
    std::scoped_lock lock(mutex_);
    history_.erase(profile);
    latest_.erase(profile);
    ++revision_;
}

unsigned SwapFrameHistory::revision() const {
    std::scoped_lock lock(mutex_);
    return revision_;
}

SwapFrameHistory& swap_frame_history() {
    static SwapFrameHistory history;
    return history;
}

std::string format_swap_frames(const SwapFrameInput& input, const SwapFrameReport& report,
                               const DelaySuggestion& s) {
    std::ostringstream out;
    out << "=== " << clock_stamp() << "  Swap \"" << report.profile << "\": " << report.clicks.size()
        << " cycle clicks, Click delay " << input.click_delay_ms << " ms"
        << (input.per_click_delays ? " (per-loadout delays on)" : "") << ", Duration " << input.duration_ms
        << " ms ===\n";
    if (report.status == FrameStatus::NoFrames) {
        out << "No frames from Destiny were seen, so nothing could be measured. FPS reading needs BobLimt run\n"
               "as administrator and Destiny in front (same as FPS Cap's auto tune).\n\n";
        return out.str();
    }
    if (report.status == FrameStatus::ClockMismatch) {
        out << "Frames came in (" << input.frames.size() << "), but their times don't line up with the clicks, so\n"
               "nothing was measured. First frame " << input.frames.front() << ", last " << input.frames.back()
            << ", first click " << input.clicks.front().at << ", last click " << input.clicks.back().at
            << " (ticks at " << input.frequency << "/s).\n\n";
        return out.str();
    }
    out << "Destiny ran at " << fixed(report.fps) << " FPS during the clicks, longest frame "
        << fixed(report.worst_frame_ms) << " ms.\n";
    out << "Frames of " << fixed(report.equip_threshold_ms) << " ms or longer count as a loadout equipping.\n";
    out << "  pos  loadout   gap ms  read ms  equipped ms (frame)  frames\n";
    for (const auto& click : report.clicks) {
        char line[160];
        const std::string gap = click.gap_ms >= 0.0 ? fixed(click.gap_ms) : "-";
        const std::string ready = click.ready_ms >= 0.0 ? fixed(click.ready_ms) : "?";
        const std::string equip = click.equip_ms >= 0.0
            ? fixed(click.equip_ms) + " (" + fixed(click.equip_frame_ms, 0) + ")"
            : (click.moved_on ? "not before next" : "-");
        const std::string frames = click.gap_ms >= 0.0 ? std::to_string(click.frames_in_gap) : "-";
        std::snprintf(line, sizeof(line), "  %3d  %7d  %7s  %7s  %19s  %6s%s\n", click.position + 1, click.loadout,
                      gap.c_str(), ready.c_str(), equip.c_str(), frames.c_str(),
                      click.early ? "  next click before this one was read" : "");
        out << line;
    }
    if (report.moved_on_clicks > 0) {
        out << report.moved_on_clicks << " click" << (report.moved_on_clicks == 1 ? "" : "s")
            << " moved on before any equip frame showed up.\n";
    }
    if (report.early_clicks > 0) {
        out << report.early_clicks << " click" << (report.early_clicks == 1 ? "" : "s")
            << " came before the game had read the previous one.\n";
    }

    if (s.click_delay_ms == 0) {
        out << "\nNot enough measured clicks yet (" << s.samples << " of " << DelaySuggestion::kMinSamples
            << "): no suggestion.\n\n";
        return out.str();
    }
    out << "\nSuggested from " << s.samples << " clicks over the last " << s.swaps << " swap"
        << (s.swaps == 1 ? "" : "s") << " on this profile (" << input.frames_needed
        << " frames after each click):\n";
    if (s.based_on_equip) {
        out << "  Click delay " << s.click_delay_ms << " ms until equipped  (usually " << s.equip_typical_ms
            << " ms; " << s.click_delay_ms << " covers 9 in 10 of " << s.equip_samples << " equips seen)";
    } else {
        out << "  Click delay " << s.click_delay_ms << " ms  (a click is usually read in " << s.fastest_ms
            << " ms; " << s.click_delay_ms << " covers 9 in 10). Only " << s.equip_samples
            << " equip frames seen so far, so this is the time to read a click, not to equip.";
    }
    if (input.duration_ms > 0) {
        out << ", " << s.clicks_in_duration << " cycle clicks in your " << input.duration_ms << " ms Duration";
    }
    out << "\n";
    std::vector<int> entries = s.position_delays;
    if (!entries.empty()) {
        out << "  Per-loadout delays (Timing > Click confirms): " << join(entries) << "\n";
        if (s.ending_ms > 0) {
            entries.resize(kPositions + 1, 0);
            entries[kPositions] = s.ending_ms;
            out << "    with the ending wait (" << s.ending_ms << " ms) as the last entry: " << join(entries)
                << "\n";
        }
        out << "    Each is that loadout's own equip time where one was seen, else its read time. 0 = uses\n"
               "    Click delay. The first entry is also the wait before the very first click.\n";
    }
    out << "  Input only (clicks read, not equipped): " << s.input_delay_ms << " ms.\n\n";
    return out.str();
}

}  // namespace vermillion::run
