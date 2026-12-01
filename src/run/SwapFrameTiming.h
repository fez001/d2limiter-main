#pragma once

// Click delay tuner. While BobLimt's own vanilla swap clicks the loadouts
// (Swaps > Timing > Click delay tuner), Destiny's frames are recorded (DXGI Present
// times, see system::PresentTrace) and lined up with each click.
//
// The game reads a click on the first frame that starts after it, so a click
// has registered once that frame is finished: the 2nd frame presented after
// the click (Frames per click sets how many). Swapping a loadout costs frame
// time, so how long that takes changes with your FPS and with the loadout. A
// Click delay shorter than that sends the next click before the game has
// taken the last one; longer only wastes time.
//
// Reading a click is not the same as equipping the loadout: an equip shows
// up as one long frame while the game reloads gear. When those are seen, the
// suggestion is the time until the loadout had equipped instead (per
// loadout, since heavier loadouts take longer). Either way it is the time
// nearly every click needed (90th percentile over the last 10 swaps).
//
// Pure logic, no Windows calls: the swap passes timestamps in. Tested in
// tests/swap_frame_timing_tests.cpp.

#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace vermillion::run {

struct SwapClickSample {
    std::int64_t at = 0;  // performance counter ticks, right after the click
    int position = 0;     // position in the click order (per-loadout entry)
    int loadout = 0;
};

struct SwapFrameInput {
    std::string profile;
    std::vector<SwapClickSample> clicks;  // cycle clicks, in order
    std::vector<std::int64_t> frames;     // Present times, same clock, sorted
    std::int64_t frequency = 1;           // ticks per second
    std::size_t order_size = 0;
    int click_delay_ms = 0;
    int duration_ms = 0;
    bool per_click_delays = false;
    int frames_needed = 2;
};

struct ClickFrames {
    int position = 0;
    int loadout = 0;
    double gap_ms = -1.0;     // to the next cycle click; -1 for the last one
    double ready_ms = -1.0;   // to the frame that finishes taking the click; -1 = not seen
    double worst_frame_ms = 0.0;  // longest frame from the click to ready
    int frames_in_gap = 0;    // frames presented before the next click
    bool early = false;       // next click came before ready
    // Equip: the first long frame (gear reloading) that starts after the
    // click and before the next one (up to kEquipWindowMs for the last
    // click). equip_ms runs from the click to the end of that frame; -1 = no
    // equip frame seen.
    double equip_ms = -1.0;
    double equip_frame_ms = 0.0;
    bool moved_on = false;    // next click came with no equip frame seen yet
};

enum class FrameStatus {
    Ok,
    NoFrames,       // nothing from Destiny (not admin, ETW refused, wrong window)
    ClockMismatch,  // frames came, but their times don't line up with the clicks
};

struct SwapFrameReport {
    std::string profile;
    FrameStatus status = FrameStatus::NoFrames;
    bool have_frames = false;  // status == Ok
    double frame_ms = 0.0;     // median frame time over the click cycle
    double equip_threshold_ms = 0.0;  // frames this long or longer count as an equip
    int equipped_clicks = 0;
    int moved_on_clicks = 0;
    double fps = 0.0;            // over the click cycle
    double worst_frame_ms = 0.0;
    std::vector<ClickFrames> clicks;
    int early_clicks = 0;
};

struct DelaySuggestion {
    int swaps = 0;
    int samples = 0;
    int click_delay_ms = 0;              // 0 = not enough data
    std::vector<int> position_delays;    // per-loadout entries, index = position
    int ending_ms = 0;                   // wait before the ending loadout's clicks
    int fastest_ms = 0;                  // median ready time, for reference
    int clicks_in_duration = 0;          // with the suggested Click delay
    // The suggestion is the time until the loadout equipped when at least
    // kMinEquipSamples equips were seen; otherwise the time until the click
    // was read (input_delay_ms).
    bool based_on_equip = false;
    int equip_samples = 0;
    int equip_typical_ms = 0;            // median click-to-equipped
    int input_delay_ms = 0;              // 9 in 10 clicks read by then
    static constexpr int kMinEquipSamples = 3;
    // click_delay_ms is 0 until at least this many clicks were measured.
    static constexpr int kMinSamples = 6;
};

[[nodiscard]] SwapFrameReport analyze_swap_frames(const SwapFrameInput& input);

// What the Swaps page shows for a profile.
struct TunerResult {
    FrameStatus status = FrameStatus::NoFrames;  // last swap
    bool have_frames = false;  // last swap
    double fps = 0.0;          // last swap
    double worst_frame_ms = 0.0;
    int clicks = 0;
    int early_clicks = 0;
    int equipped_clicks = 0;  // last swap
    int moved_on_clicks = 0;  // last swap
    DelaySuggestion suggestion;  // over the kept swaps
};

// Last swaps per profile (by name), for the suggestion. Shared by the swap
// thread (add) and the Swaps page (latest / clear). Thread safe.
class SwapFrameHistory {
public:
    // Adds the report and returns the suggestion from the last 10 on that
    // profile.
    DelaySuggestion add(const SwapFrameReport& report, std::size_t order_size, int duration_ms);
    [[nodiscard]] bool latest(const std::string& profile, TunerResult& out) const;
    void clear(const std::string& profile);
    // Bumped on every add / clear, so the page knows to repaint.
    [[nodiscard]] unsigned revision() const;

private:
    mutable std::mutex mutex_;
    std::map<std::string, std::deque<SwapFrameReport>> history_;
    std::map<std::string, TunerResult> latest_;
    unsigned revision_ = 0;
};

[[nodiscard]] SwapFrameHistory& swap_frame_history();

[[nodiscard]] DelaySuggestion suggest_delays(const std::deque<SwapFrameReport>& history, std::size_t order_size,
                                             int duration_ms);
[[nodiscard]] std::string format_swap_frames(const SwapFrameInput& input, const SwapFrameReport& report,
                                             const DelaySuggestion& suggestion);

}  // namespace vermillion::run
