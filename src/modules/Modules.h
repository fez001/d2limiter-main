#pragma once

#include "config/Config.h"
#include "core/PacketProvider.h"
#include "input/HotkeyService.h"
#include "run/SwapFrameTiming.h"
#include "system/Win32Automation.h"

#include <chrono>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include "system/FrameLimiter.h"
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

namespace vermillion::modules {

// Worker threads a module starts (replays, timed sequences, ship skip). They
// are kept and joined instead of detached, so no thread can outlive the
// module it uses. join_all() also raises stopping(), which long waits check
// so that exit doesn't wait out a whole sequence.
class BackgroundTasks {
public:
    BackgroundTasks() = default;
    BackgroundTasks(const BackgroundTasks&) = delete;
    BackgroundTasks& operator=(const BackgroundTasks&) = delete;
    ~BackgroundTasks() { join_all(); }

    template <typename Fn>
    void spawn(Fn&& fn) {
        auto done = std::make_shared<std::atomic_bool>(false);
        std::thread thread([work = std::forward<Fn>(fn), done]() mutable {
            try {
                work();
            } catch (...) {
                // An escaping exception would call std::terminate.
            }
            done->store(true);
        });
        std::scoped_lock lock(mutex_);
        reap_locked();
        tasks_.push_back(Task{std::move(thread), std::move(done)});
    }

    // Raises stopping() and waits for every task, including any a task
    // starts while this runs.
    void join_all() {
        stopping_.store(true);
        for (;;) {
            std::vector<Task> tasks;
            {
                std::scoped_lock lock(mutex_);
                tasks.swap(tasks_);
            }
            if (tasks.empty()) {
                return;
            }
            for (auto& task : tasks) {
                if (task.thread.joinable() && task.thread.get_id() != std::this_thread::get_id()) {
                    task.thread.join();
                } else if (task.thread.joinable()) {
                    task.thread.detach();  // joining itself would deadlock
                }
            }
        }
    }

    [[nodiscard]] bool stopping() const { return stopping_.load(); }

private:
    struct Task {
        std::thread thread;
        std::shared_ptr<std::atomic_bool> done;
    };

    // Caller holds mutex_. Joins finished tasks so the list stays short.
    void reap_locked() {
        for (auto it = tasks_.begin(); it != tasks_.end();) {
            if (it->done->load()) {
                if (it->thread.joinable()) {
                    it->thread.join();
                }
                it = tasks_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::mutex mutex_;
    std::vector<Task> tasks_;
    std::atomic_bool stopping_{false};
};

class PacketModuleBase {
public:
    PacketModuleBase(std::string name, std::string display_name, bool togglable, std::vector<core::PacketProviderBase*> providers);
    virtual ~PacketModuleBase();

    [[nodiscard]] const std::string& name() const;
    [[nodiscard]] const std::string& display_name() const;
    [[nodiscard]] bool enabled() const;
    [[nodiscard]] bool activated() const;
    [[nodiscard]] bool togglable() const;
    [[nodiscard]] std::chrono::milliseconds active_duration() const;
    [[nodiscard]] core::TimePoint activated_at() const;
    [[nodiscard]] core::TimePoint deactivated_at() const;

    virtual void start_listening();
    virtual void stop_listening();
    virtual void toggle() = 0;
    virtual bool allow_packet(core::Packet& packet);
    void force_enable();
    void force_disable();
    // Waits for this module's worker threads. Call after stop_listening and
    // before the module (or anything its threads use) is destroyed.
    void join_background();

protected:
    bool keybind_checks() const;
    void mark_activated(bool value);

    std::string name_;
    std::string display_name_;
    bool togglable_ = false;
    // Read by the capture threads and the overlay while hotkey, controller,
    // UI and worker threads change them: atomic.
    std::atomic_bool is_enabled_{false};
    std::atomic_bool is_activated_{false};
    std::atomic<core::TimePoint> start_time_{core::TimePoint{}};
    std::atomic<core::TimePoint> activated_at_{core::TimePoint{}};
    std::atomic<core::TimePoint> deactivated_at_{core::TimePoint{}};
    std::atomic<core::TimePoint> latest_trigger_{core::TimePoint{}};
    std::vector<core::PacketProviderBase*> providers_;
    BackgroundTasks tasks_;
};

using ActivationCallback = std::function<void(const PacketModuleBase&)>;

void set_activation_callback(ActivationCallback callback);

class PveModule final : public PacketModuleBase {
public:
    PveModule(core::XboxProvider& provider, const config::PveSettings& settings);

    void toggle() override;
    bool allow_packet(core::Packet& packet) override;
    void toggle_inbound(bool value);
    void toggle_outbound(bool value);
    void toggle_slow_inbound(bool value);
    void toggle_slow_outbound(bool value);

    [[nodiscard]] bool inbound() const;
    [[nodiscard]] bool outbound() const;
    [[nodiscard]] bool slow_inbound() const;
    [[nodiscard]] bool slow_outbound() const;
    [[nodiscard]] bool buffer() const;
    [[nodiscard]] bool auto_resync() const;

    void set_buffer(bool value);
    void set_auto_resync(bool value);

private:
    void switch_to(std::atomic_bool& target, bool value);
    // Full untick: resend (or drop) what the 3074 queue holds, applying the
    // tuning.ini backlog slice and handshake kick.
    void flush_after_untick();
    // One Block direction turned off while the module stays on: resend (or
    // drop, buffering off) what it held, with the same backlog slice.
    void release_block_held(core::Direction direction);

    core::XboxProvider& xbox_;
    std::atomic_bool inbound_{false};
    std::atomic_bool outbound_{false};
    std::atomic_bool slow_inbound_{false};
    std::atomic_bool slow_outbound_{false};
    std::atomic_bool buffer_{true};
    std::atomic_bool auto_resync_{true};
};

class PvpModule final : public PacketModuleBase {
public:
    PvpModule(core::PlayersProvider& provider, const config::PvpSettings& settings);

    void toggle() override;
    bool allow_packet(core::Packet& packet) override;
    void toggle_inbound(bool value);
    void toggle_outbound(bool value);

    [[nodiscard]] bool inbound() const;
    [[nodiscard]] bool outbound() const;
    [[nodiscard]] bool buffer() const;
    [[nodiscard]] bool auto_resync() const;

    void set_buffer(bool value);
    void set_auto_resync(bool value);

private:
    // The 27K hold logic: true = let the packet through.
    bool decide(core::Packet& packet);
    void update_activation_after_switch(bool previous, bool current);
    void disable_breathe(const std::string& key);

    core::PlayersProvider& players_;
    std::atomic_bool inbound_{false};
    std::atomic_bool outbound_{false};
    std::atomic_bool buffer_{true};
    std::atomic_bool auto_resync_{true};
    std::unordered_map<std::string, core::TimePoint> breathe_connections_;  // guarded by breathe_mutex_
    std::mutex breathe_mutex_;
};

class ApiModule final : public PacketModuleBase {
public:
    explicit ApiModule(core::Tcp7500Provider& provider);

    void toggle() override;
    bool allow_packet(core::Packet& packet) override;

    [[nodiscard]] bool buffer() const;
    [[nodiscard]] bool self_disable() const;

private:
    core::Tcp7500Provider& provider_;
    std::atomic_bool self_disable_{true};
    std::atomic_bool buffer_{true};
    std::atomic_bool captured_{false};
};

class InstanceModule final : public PacketModuleBase {
public:
    InstanceModule(core::Tcp30000Provider& provider, const config::InstanceSettings& settings);

    void toggle() override;
    bool allow_packet(core::Packet& packet) override;
    // stop_listening is the base one: it unticks (replaying the held packets)
    // and leaves the shared 30k delay queue, which belongs to 30k Slow and
    // Load Manipulation, alone.

    [[nodiscard]] bool buffer() const;
    void set_buffer(bool value);

private:
    core::Tcp30000Provider& provider_;
    std::atomic_bool buffer_{true};
};

class InstanceLongModule final : public PacketModuleBase {
public:
    // auto_resync points into Config so a change applies without a restart.
    InstanceLongModule(core::Tcp30000Provider& provider, const bool& auto_resync);

    void toggle() override;
    bool allow_packet(core::Packet& packet) override;
    void stop_listening() override;

private:
    core::Tcp30000Provider& provider_;
    const bool& auto_resync_;
};

// Manual-toggle "30k Slow": delays inbound 30k instance traffic by 6s, optionally
// letting control/keepalive packets (lengths 73/53/52) bypass so the instance can
// re-sync. Same packet logic as InstanceLongModule but a plain user toggle with no
// auto-arm/timeout (those belong to Load Manipulation).
class Instance30kSlowModule final : public PacketModuleBase {
public:
    Instance30kSlowModule(core::Tcp30000Provider& provider, const bool& auto_resync);

    void toggle() override;
    bool allow_packet(core::Packet& packet) override;
    void stop_listening() override;

private:
    core::Tcp30000Provider& provider_;
    const bool& auto_resync_;
};

// Manual-toggle "Super 30k": instead of blocking/delaying inbound traffic like
// the other 30k modules, this clamps the TCP window size on outbound 30k
// packets — mostly a zero-window stall, with brief window=1 passthrough
// bursts so the connection doesn't look fully dead. Ported from a reference
// tool's "Version 4" logic (its own history shows several abandoned variants).
class InstanceSuperModule final : public PacketModuleBase {
public:
    InstanceSuperModule(core::Tcp30000Provider& provider, const int& stall_ms);

    void toggle() override;
    bool allow_packet(core::Packet& packet) override;
    void stop_listening() override;

private:
    core::Tcp30000Provider& provider_;
    const int& stall_ms_;
    std::atomic_bool blocking_{true};
    std::atomic<int> passthrough_count_{0};
    std::atomic<std::chrono::steady_clock::time_point> block_cycle_end_{std::chrono::steady_clock::time_point{}};
};

// One-shot pulse that resets the provider's recent connections so the game
// opens new ones: "Reconnect" on 30k, "Weasel" on 7500.
class ReconnectModule final : public PacketModuleBase {
public:
    explicit ReconnectModule(core::PacketProviderBase& provider, std::string name = "Reconnect",
                             std::string display_name = "Reconnect");
    void toggle() override;

private:
    bool inject(const std::string& address);
    core::PacketProviderBase& provider_;
};

// "FPS Cap": while ticked, Destiny is held at config FpsCap FPS live, from
// outside the game (system::FrameLimiter: it pauses Destiny for the part of
// each frame period it would otherwise spend rendering extra frames). Any GPU,
// no injection. FpsCapAuto measures Destiny's real FPS and tunes the run
// time to hold the cap; FpsCapGameFps (the FPS Destiny gets uncapped) is the
// starting point, or the fixed setting with auto tune off. All read live. Unticking, or closing BobLimt, stops it and resumes Destiny. Works with
// the limiter off.
class FpsCapModule final : public PacketModuleBase {
public:
    explicit FpsCapModule(const config::Config& config);

    void toggle() override;
    void stop_listening() override;
    // What it's doing, for the Modules page ("" before the first use).
    [[nodiscard]] std::wstring status() const;

private:
    system::FrameLimiter limiter_;
    bool used_ = false;
};

// "7500 Shot": does nothing unless 7500 is ticked (by its own bind). With
// 7500 ticked, a press holds the left mouse button down (shoots), unticks 7500
// Shot7500UntickMs after the button went down, and releases the button
// Shot7500HoldMs after it went down. The button is only pressed if Destiny is
// in front (7500 still unticks). Pressing again while it runs stops it early:
// the button is released and 7500 unticked straight away.
class Shot7500Module final : public PacketModuleBase {
public:
    Shot7500Module(PacketModuleBase& api, const config::Config& config);

    void toggle() override;

private:
    // Caller holds mutex_.
    void cancel_locked();

    PacketModuleBase& api_;
    const config::Config& config_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::uint64_t generation_ = 0;  // guarded by mutex_
    bool holding_mouse_ = false;    // guarded by mutex_
    bool pending_untick_ = false;   // guarded by mutex_
};

// "Witness Buttons": one press runs the sequence once. Tick 7500, left
// click, press Escape; Witness7500Ms after Escape untick 7500, with 3074 UL
// ticked WitnessUlLeadMs before that; then three left
// clicks at the cursor, each after its own wait (counted from the step
// before); then untick 3074 UL. With WitnessUse7500 off: tick 3074 UL, press
// Escape, the same three clicks, untick 3074 UL. Pressing it again while it runs cancels it and
// unticks whatever it still has ticked. Does nothing unless Destiny is in front.
class WitnessButtonsModule final : public PacketModuleBase {
public:
    WitnessButtonsModule(PacketModuleBase& api, PveModule& pve, const config::Config& config);

    void toggle() override;
    void stop_listening() override;

private:
    void run(std::uint64_t generation);
    // Runs `action` under the lock if this run is still current.
    template <typename Action>
    bool step(std::uint64_t generation, Action&& action);
    // Waits `ms` (precise to about a millisecond); false if cancelled.
    bool wait_ms(int ms, std::uint64_t generation);
    bool wait_until(std::chrono::steady_clock::time_point deadline, std::uint64_t generation);
    // Caller holds mutex_. Stops the run and unticks what it still holds.
    void cancel_locked();

    PacketModuleBase& api_;
    PveModule& pve_;
    const config::Config& config_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::uint64_t generation_ = 0;  // guarded by mutex_
    bool holding_api_ = false;      // guarded by mutex_
    bool holding_ul_ = false;       // guarded by mutex_
};

// One-shot pulse: flush the Xbox (3074) provider's delay queue, reinjecting all
// buffered PVE packets at once. Not a toggle — each trigger fires once and the
// badge flashes briefly to acknowledge it.
// "Reinject": one press sends what the chosen ports (ReinjectPorts) are
// holding without unticking anything: 3074 / 27K buffered packets, 30K Block /
// 7500 held packets.
// With ReinjectDurationMs (0-2000) it keeps doing that every 10 ms for that
// long, so traffic flows through for that time while the ports stay ticked.
// 0 = a single release. The badge is on for exactly that long (a single
// release blinks it for 100 ms), and a new press works as soon as the
// sending stops.
class ReinjectModule final : public PacketModuleBase {
public:
    ReinjectModule(core::XboxProvider& xbox, core::PacketProviderBase& players, const config::Config& config);
    void toggle() override;

private:
    void send_held(int ports);

    core::XboxProvider& xbox_;
    core::PacketProviderBase& players_;
    const config::Config& config_;
    std::atomic_bool running_{false};
    // Badge on/off is done under this lock, and only by the press that owns
    // it (newest generation), so an older press's blink can't switch off a
    // newer press's badge.
    std::mutex badge_mutex_;
    unsigned badge_generation_ = 0;
};

class PauserModule final : public PacketModuleBase {
public:
    PauserModule();
    void toggle() override;
};

// Live "current/target, elapsed" state for the overlay's swap counter HUD,
// published from the swap thread and polled by the render thread. Each field
// is an independently-atomic snapshot, not a locked struct read: a briefly
// stale combination of fields is harmless for a HUD readout.
struct SwapProgress {
    bool active = false;
    // Mirrors the running profile's swap_counter_enabled, so the overlay can
    // decide whether to draw the readout without needing to know which
    // profile is currently swapping.
    bool counter_enabled = false;
    int current = 0;
    int target = 0;
    long long elapsed_ms = 0;
    // Why the last swap stopped early ("Stalled at 12/20", "Swap cancelled"),
    // shown in the counter box for a few seconds. Empty otherwise.
    std::wstring message;
};

class SwapModule final : public PacketModuleBase {
public:
    SwapModule(PveModule& pve,
               PvpModule& pvp,
               core::XboxProvider& xbox,
               core::Tcp30000Provider& tcp_30000,
               InstanceLongModule& load_manip,
               const config::Config& config,
               const std::vector<config::SwapProfile>& profiles);

    void toggle() override;
    bool allow_packet(core::Packet& packet) override;
    void stop_listening() override;
    // UI thread only: reads the live profile list.
    void execute_swap(std::size_t profile_index = 0);
    // UI thread only: refreshes the copy of the profiles that background
    // threads (ship skip) swap from, if they were saved since the last call.
    void sync_profiles();
    [[nodiscard]] bool swapping() const;
    [[nodiscard]] SwapProgress progress() const;

private:
    using CoordinateMap = std::unordered_map<int, std::pair<int, int>>;

    struct ClickTarget {
        int loadout = 0;
        int x = 0;
        int y = 0;
        int position = 0;  // index in the click order (for per-loadout delays)
    };

    // Watches for a new Tcp30000Provider instance generation (a real load), then
    // arms the length-114 dialogue-start match for a limited window. Waits out
    // Load Manipulation first if it's active, mirroring the reference client so
    // the two don't fight over the same load. epoch supersedes a stale arm/window
    // pair when a newer load starts before the old one resolves.
    void arm_ship_skip_search();
    // Visual dialogue-skip trigger: within the search window, waits for the
    // screen to go from not-black to mostly black, then fires the Skip profile.
    void run_visual_ship_skip(std::uint64_t epoch);
    // Fires the Skip profile, focusing Destiny first when it's in the
    // background and force focus is on (otherwise a background skip is
    // dropped). Blocks briefly while focusing, so call off the capture thread.
    void fire_ship_skip();
    void execute_swap_sequence(const config::SwapProfile& profile);
    // Starts the swap thread for `profile` (already copied by the caller).
    void start_swap(config::SwapProfile profile);
    // Sleeps like std::this_thread::sleep_for, but throws SwapCancelled
    // (caught by execute_swap_sequence, which then releases its ports) when
    // BobLimt is shutting down.
    void swap_sleep(std::chrono::steady_clock::duration duration) const;
    // Precise version, to a deadline (the vanilla click schedule).
    void swap_sleep_until(system::PreciseWaiter& waiter, std::chrono::steady_clock::time_point deadline) const;
    // Sleeps up to `duration`; false as soon as `epoch` is superseded or
    // BobLimt is shutting down.
    bool ship_skip_wait(std::chrono::steady_clock::duration duration, std::uint64_t epoch) const;
    // Holds or releases the profile's upload and/or download ports.
    void set_ports(const config::SwapProfile& profile, bool upload, bool download, bool value);
    // Enabled loadouts in slot order, or the profile's custom order, resolved
    // to click points (captured slot first, then the resolution default).
    [[nodiscard]] std::vector<ClickTarget> click_targets(const config::SwapProfile& profile) const;
    // Click delay tuner: lines the swap's clicks up with Destiny's frames and
    // appends the result to BobLimt.swap-timing.txt.
    // Appends to BobLimt.swap-timing.txt next to the exe.
    void append_swap_timing(const std::string& text);
    void write_frame_report(const config::SwapProfile& profile, std::size_t order_size, system::PresentTrace& trace,
                            const std::vector<run::SwapClickSample>& clicks);
    [[nodiscard]] std::optional<std::pair<int, int>> resolve_coordinates(const config::SwapProfile& profile,
                                                                         int loadout,
                                                                         const CoordinateMap& defaults) const;
    // Resolution the game is assumed to run at: the configured override, or
    // the primary monitor.
    [[nodiscard]] std::pair<int, int> game_size() const;
    // Pixel click checks around a loadout slot (see SwapProfile::hover_check
    // and blink_check). Both give up after a short cap.
    [[nodiscard]] system::PixelRegion capture_slot(const ClickTarget& target) const;
    bool wait_for_hover(const ClickTarget& target, const system::PixelRegion& before) const;
    // Watches the slot for a white flash after a click, re-clicking until one
    // is seen or the cap runs out.
    void confirm_blink(const ClickTarget& target, std::chrono::milliseconds recheck) const;
    bool wait_for_loadout_menu(int max_ms) const;
    void press_loadouts_key() const;
    bool is_inventory_open() const;
    bool is_loadout_menu_open() const;
    // Resolution-independent check for the fixed dark-grey command bar the
    // Character/inventory screen draws across the bottom of the screen (holds
    // "Toggle: Vault / Gear Stats / Dismiss"). Unlike the top banner, its colour
    // is the same for every player regardless of emblem. Used to wait for the
    // menu to actually open instead of relying on a fixed delay.
    bool menu_bar_present() const;
    // Poll menu_bar_present() until the bar appears or max_ms elapses. Returns
    // immediately once detected, so it adds no delay on fast machines.
    bool wait_for_menu(int max_ms) const;
    static bool is_menu_gray(system::Rgb color);
    CoordinateMap loadout_coordinates() const;
    static bool color_close(system::Rgb actual, system::Rgb expected, int tolerance);

    PveModule& pve_;
    PvpModule& pvp_;
    core::Tcp30000Provider& tcp_30000_;
    InstanceLongModule& load_manip_;
    const config::Config& config_;
    // The live list: owned and edited by the UI thread, read only there.
    const std::vector<config::SwapProfile>& profiles_;
    // What background threads read instead (see sync_profiles).
    mutable std::mutex snapshot_mutex_;
    std::vector<config::SwapProfile> snapshot_;
    unsigned snapshot_revision_ = 0;
    std::atomic_bool is_swapping_{false};
    std::atomic<std::uint64_t> last_generation_{0};
    std::atomic<std::uint64_t> ship_skip_epoch_{0};
    std::atomic_bool ship_skip_armed_{false};
    std::atomic_bool swap_progress_active_{false};
    std::atomic_bool swap_progress_counter_enabled_{false};
    std::atomic<int> swap_progress_current_{0};
    std::atomic<int> swap_progress_target_{0};
    std::atomic<long long> swap_progress_elapsed_ms_{0};
    // A second press of a swap bind while one runs cancels it (ports are
    // released at once). Checked by swap_sleep.
    std::atomic_bool cancel_requested_{false};
    std::atomic<std::chrono::steady_clock::rep> swap_started_{0};
    // Last early-stop reason and until when it is shown.
    void set_message(std::wstring text);
    mutable std::mutex message_mutex_;
    std::wstring message_;
    std::chrono::steady_clock::time_point message_until_{};
};

} // namespace vermillion::modules
