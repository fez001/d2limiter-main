#include "modules/Modules.h"

#include "core/TcpReordering.h"
#include "core/Tuning.h"
#include "run/SwapFrameTiming.h"
#include "system/FrameLimiter.h"
#include "system/Win32Automation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>

namespace vermillion::modules {

namespace {

ActivationCallback g_activation_callback;

bool recent(core::TimePoint time, std::chrono::seconds window) {
    return time != core::TimePoint{} && core::Clock::now() - time < window;
}

// The newest payload packet in one direction that was actually delivered.
// Packets a module blocked never reached the other side, so a reset built from
// one would carry a sequence number the receiver doesn't expect yet and be
// ignored (the game then only notices the dead connection after a timeout).
std::shared_ptr<core::Packet> last_delivered_payload_packet(const std::vector<std::shared_ptr<core::Packet>>& packets,
                                                            bool inbound) {
    for (auto it = packets.rbegin(); it != packets.rend(); ++it) {
        if ((*it)->inbound() == inbound && (*it)->length() != 0 && (*it)->is_sent) {
            return *it;
        }
    }
    return {};
}

// Reference client value for the dialogue-start marker on the Tcp30000
// connection (payload length, not total wire length). Matching on length alone
// only means something while armed to a real load — see arm_ship_skip_search.
constexpr std::size_t kDialogueStartLength = 114;
// How long to give the client to settle into a new instance before arming the
// search, when Load Manipulation isn't already handling this load.
constexpr auto kShipSkipArmDelay = std::chrono::milliseconds(2000);

// Empties the inbound packets the 30k modules held (TcpReordering's blocked
// cache for every :300xx connection), re-sending them in order when `send` is
// set. FIN/RST are never re-sent: a replayed reset codes the instance.
// Sends (or, send false, drops) the TCP packets held in the reorder cache for
// connections whose remote address contains `port_filter` (":300" = 30k,
// ":750" = 7500). Returns how many there were.
std::size_t replay_held_tcp(const char* port_filter, bool send) {
    // Taken out under the cache lock, sent after it is released. Each
    // connection's packets go out in sequence order (they were held in arrival
    // order), so the client takes them in one pass instead of acking gaps.
    auto held = core::TcpReordering::take_remote_blocked(port_filter);
    std::stable_sort(held.begin(), held.end(), [](const auto& lhs, const auto& rhs) {
        if (lhs->remote_address() != rhs->remote_address()) {
            return lhs->remote_address() < rhs->remote_address();
        }
        // Wrap-safe: compare by signed distance.
        return static_cast<std::int32_t>(lhs->seq_num.value_or(0) - rhs->seq_num.value_or(0)) < 0;
    });
    for (auto& packet : held) {
        packet->created_at = core::Clock::now();
        // Preserve captured sequence/ACK values throughout replay.
        packet->delayed = true;
        if (!packet->source_provider) continue;
        packet->source_provider->store_packet(packet);
        if (send && !core::has_flag(packet->flags, core::TcpFlag::Fin) && !core::has_flag(packet->flags, core::TcpFlag::Rst)) {
            packet->source_provider->send_packet(packet, true);
        }
    }
    return held.size();
}

void replay_held_30k(bool send) {
    const std::size_t count = replay_held_tcp(":300", send);
    if (tuning::timing_enabled()) {
        tuning::log_timing("30k untick: replaying " + std::to_string(count) + " held packets" +
                           (send ? "" : " (buffer off: dropped)"));
    }
}

// tuning.ini backlog slice: drops block-held packets captured longer ago than
// pve_untick_resend_ms (0 = keep all). Slow-delayed packets always stay.
// Returns how many were dropped.
std::size_t trim_block_backlog(std::vector<std::shared_ptr<core::Packet>>& queued) {
    const int keep_ms = tuning::pve_untick_resend_ms();
    if (keep_ms <= 0) {
        return 0;
    }
    const auto before = queued.size();
    const auto cutoff = core::Clock::now() - std::chrono::milliseconds(keep_ms);
    queued.erase(std::remove_if(queued.begin(), queued.end(),
                                [&](const std::shared_ptr<core::Packet>& packet) {
                                    return packet->block_held && packet->captured_at != core::TimePoint{} &&
                                           packet->captured_at < cutoff;
                                }),
                 queued.end());
    return before - queued.size();
}

} // namespace

void set_activation_callback(ActivationCallback callback) {
    g_activation_callback = std::move(callback);
}

PacketModuleBase::PacketModuleBase(std::string module_name,
                                   std::string module_display_name,
                                   bool module_togglable,
                                   std::vector<core::PacketProviderBase*> module_providers)
    : name_(std::move(module_name)),
      display_name_(std::move(module_display_name)),
      togglable_(module_togglable),
      providers_(std::move(module_providers)) {}

PacketModuleBase::~PacketModuleBase() {
    // No virtual calls here (toggle() is pure virtual and the derived part is
    // already gone): just stop the workers and leave the providers. The
    // InterceptionManager unticks every module before destroying it.
    tasks_.join_all();
    for (auto* provider : providers_) {
        if (provider) {
            provider->unsubscribe(*this);
        }
    }
}

void PacketModuleBase::join_background() {
    tasks_.join_all();
}

const std::string& PacketModuleBase::name() const {
    return name_;
}

const std::string& PacketModuleBase::display_name() const {
    return display_name_;
}

bool PacketModuleBase::enabled() const {
    return is_enabled_;
}

bool PacketModuleBase::activated() const {
    return is_activated_;
}

bool PacketModuleBase::togglable() const {
    return togglable_;
}

std::chrono::milliseconds PacketModuleBase::active_duration() const {
    const auto started = start_time_.load();
    if (!is_activated_ || started == core::TimePoint{}) {
        return std::chrono::milliseconds(0);
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(core::Clock::now() - started);
}

core::TimePoint PacketModuleBase::activated_at() const {
    return activated_at_.load();
}

core::TimePoint PacketModuleBase::deactivated_at() const {
    return deactivated_at_.load();
}

void PacketModuleBase::start_listening() {
    if (is_enabled_) {
        return;
    }

    is_enabled_ = true;
    for (auto* provider : providers_) {
        if (provider) {
            provider->subscribe(*this);
        }
    }
}

void PacketModuleBase::stop_listening() {
    if (!is_enabled_) {
        return;
    }

    if (is_activated_ && togglable_) {
        force_disable();
    }

    for (auto* provider : providers_) {
        if (provider) {
            provider->unsubscribe(*this);
        }
    }

    is_enabled_ = false;
}

bool PacketModuleBase::allow_packet(core::Packet& packet) {
    return !packet.is_sent;
}

void PacketModuleBase::force_enable() {
    if (!is_activated_) {
        toggle();
    }
}

void PacketModuleBase::force_disable() {
    if (is_activated_) {
        toggle();
    }
}

bool PacketModuleBase::keybind_checks() const {
    if (!is_enabled_) {
        return false;
    }

    const auto latest_trigger = latest_trigger_.load();
    if (latest_trigger != core::TimePoint{} &&
        core::Clock::now() - latest_trigger < std::chrono::milliseconds(250)) {
        return false;
    }

    return true;
}

void PacketModuleBase::mark_activated(bool value) {
    // exchange: two threads switching it at once can't both see a change.
    if (is_activated_.exchange(value) == value) {
        return;
    }

    if (value) {
        const auto now = core::Clock::now();
        start_time_ = now;
        activated_at_ = now;
        deactivated_at_ = core::TimePoint{};
        if (g_activation_callback) {
            g_activation_callback(*this);
        }
    } else {
        deactivated_at_ = core::Clock::now();
    }
}

PveModule::PveModule(core::XboxProvider& provider, const config::PveSettings& settings)
    : PacketModuleBase("PVE", "3074", true, {&provider}),
      xbox_(provider),
      buffer_(settings.buffer),
      auto_resync_(settings.auto_resync) {}

void PveModule::toggle() {
    toggle_inbound(!inbound_);
}

bool PveModule::allow_packet(core::Packet& packet) {
    if (!PacketModuleBase::allow_packet(packet)) {
        return false;
    }

    if (!is_activated_) {
        return true;
    }

    if (packet.is_pve_questionable_reconnect_request()) {
        return false;
    }

    if (packet.inbound()) {
        if (inbound_) {
            if (buffer_) {
                auto held = packet.clone();
                held->block_held = true;
                xbox_.delay_packet(held, std::chrono::seconds(35));
            }
            return false;
        }

        if (slow_inbound_) {
            xbox_.delay_packet(packet.clone(), std::chrono::seconds(1), true, true);
            return false;
        }
    } else {
        if (outbound_) {
            if (buffer_) {
                auto held = packet.clone();
                held->block_held = true;
                xbox_.delay_packet(held, std::chrono::seconds(35));
            }
            return false;
        }

        if (slow_outbound_) {
            xbox_.delay_packet(packet.clone(), std::chrono::seconds(1), true, true);
            return false;
        }
    }

    return true;
}

void PveModule::toggle_inbound(bool value) {
    switch_to(inbound_, value);
}

void PveModule::toggle_outbound(bool value) {
    switch_to(outbound_, value);
}

void PveModule::toggle_slow_inbound(bool value) {
    switch_to(slow_inbound_, value);
}

void PveModule::toggle_slow_outbound(bool value) {
    switch_to(slow_outbound_, value);
}

bool PveModule::inbound() const { return inbound_; }
bool PveModule::outbound() const { return outbound_; }
bool PveModule::slow_inbound() const { return slow_inbound_; }
bool PveModule::slow_outbound() const { return slow_outbound_; }
bool PveModule::buffer() const { return buffer_; }
bool PveModule::auto_resync() const { return auto_resync_; }

void PveModule::set_buffer(bool value) { buffer_ = value; }
void PveModule::set_auto_resync(bool value) { auto_resync_ = value; }

void PveModule::switch_to(std::atomic_bool& target, bool value) {
    const bool inbound = inbound_;
    const bool outbound = outbound_;
    const bool slow_inbound = slow_inbound_;
    const bool slow_outbound = slow_outbound_;
    const bool previous = target.exchange(value);
    if (previous == value) {
        return;
    }

    if (target && !is_activated_) {
        mark_activated(true);
    } else if (!inbound_ && !outbound_ && !slow_inbound_ && !slow_outbound_ && is_activated_) {
        mark_activated(false);
        flush_after_untick();
    }

    // Block and Slow of the same direction are exclusive: ticking one unticks
    // the other.
    if (!inbound && inbound_) {
        slow_inbound_ = false;
    }
    if (!outbound && outbound_) {
        slow_outbound_ = false;
    }
    if (!slow_inbound && slow_inbound_) {
        inbound_ = false;
    }
    if (!slow_outbound && slow_outbound_) {
        outbound_ = false;
    }

    // A Block direction went off while the module stays on (Block -> Slow, or
    // one direction unticked with another still ticked): send what that Block
    // held now instead of leaving it on its 35s timer. A full untick was
    // already handled by flush_after_untick above.
    if (is_activated_) {
        if (inbound && !inbound_) {
            release_block_held(core::Direction::Inbound);
        }
        if (outbound && !outbound_) {
            release_block_held(core::Direction::Outbound);
        }
    }
}

void PveModule::release_block_held(core::Direction direction) {
    auto held = xbox_.take_delayed_if([direction](const core::Packet& packet) {
        return packet.block_held && packet.direction == direction;
    });
    if (held.empty()) {
        return;
    }
    const char* side = direction == core::Direction::Inbound ? "DL" : "UL";
    const std::size_t total = held.size();
    if (!buffer_) {
        if (tuning::timing_enabled()) {
            tuning::log_timing(std::string("3074 ") + side + " block off: buffering off, dropped " +
                               std::to_string(total));
        }
        return;
    }
    const std::size_t dropped = trim_block_backlog(held);
    const std::size_t resent = held.size();
    xbox_.replay_packets(std::move(held), 0);
    if (tuning::timing_enabled()) {
        tuning::log_timing(std::string("3074 ") + side + " block off: resent " + std::to_string(resent) +
                           ", dropped " + std::to_string(dropped) + " (slice " +
                           std::to_string(tuning::pve_untick_resend_ms()) + " ms)");
    }
}

void PveModule::flush_after_untick() {
    // Flush the shared queue: sent when buffering is on, dropped otherwise.
    // With every tuning.ini value at its default this is exactly the
    // original clear_delay_queue({}, buffer_, 0).
    tuning::mark_pve_untick();
    auto queued = xbox_.take_delay_queue();
    const std::size_t total = queued.size();
    if (!buffer_) {
        if (tuning::timing_enabled()) {
            tuning::log_timing("3074 untick: buffering off, dropped " + std::to_string(total));
        }
        return;
    }

    // Backlog slice: block-held packets older than the window are dropped so
    // the handshake isn't buried under stale traffic. Slow-delayed packets
    // always go out.
    const int keep_ms = tuning::pve_untick_resend_ms();
    trim_block_backlog(queued);
    const std::size_t resent = queued.size();
    xbox_.replay_packets(std::move(queued), 0);

    int kicked = 0;
    if (tuning::pve_untick_kick_handshake()) {
        kicked = xbox_.resend_latest_reconnect_requests();
    }
    if (tuning::timing_enabled()) {
        tuning::log_timing("3074 untick: resent " + std::to_string(resent) + ", dropped " +
                           std::to_string(total - resent) + " (slice " + std::to_string(keep_ms) +
                           " ms), handshake kick " + std::to_string(kicked));
    }
}

PvpModule::PvpModule(core::PlayersProvider& provider, const config::PvpSettings& settings)
    : PacketModuleBase("PVP", "27k", true, {&provider}),
      players_(provider),
      buffer_(settings.buffer),
      auto_resync_(settings.auto_resync) {}

void PvpModule::toggle() {
    toggle_inbound(!inbound_);
}

bool PvpModule::allow_packet(core::Packet& packet) {
    if (!PacketModuleBase::allow_packet(packet)) {
        return false;
    }
    return decide(packet);
}

bool PvpModule::decide(core::Packet& packet) {
    if (!is_activated_) {
        return true;
    }

    const auto& address = packet.remote_address();
    // The read-only check looks at the newest 50 packets only; copying the
    // whole connection history here ran on every 27k packet while ticked.
    if (core::is_readonly_player_connection(players_.connection_tail(address, 50))) {
        return true;
    }

    bool breathe = false;
    if (auto_resync_) {
        std::scoped_lock breathe_lock(breathe_mutex_);
        const auto found = breathe_connections_.find(address);
        breathe = found != breathe_connections_.end();
        if (breathe && core::Clock::now() - found->second > std::chrono::seconds(5)) {
            breathe = false;
            disable_breathe(address);
        }
    }

    if (breathe) {
        if (packet.outbound() && packet.length() > 1175 && packet.length() < 1195) {
            {
                std::scoped_lock breathe_lock(breathe_mutex_);
                disable_breathe(address);
            }
            if (!outbound_) {
                if (buffer_) players_.delay_packet(packet.clone(), std::chrono::minutes(30));
                return false;
            }
        }

        if (packet.inbound() && packet.length() > 1100 && packet.length() < 1300) {
            {
                std::scoped_lock breathe_lock(breathe_mutex_);
                disable_breathe(address);
            }
            if (!inbound_) {
                if (buffer_) players_.delay_packet(packet.clone(), std::chrono::minutes(30));
                return false;
            }
        }

        return true;
    }

    bool result = false;
    if (packet.outbound()) {
        if (packet.length() == 1300) {
            // The 1300-byte outbound packet is the resync trigger: it must pass
            // through and arm the breathe state so the connection re-syncs
            // instead of dumping the buffered backlog raw on untick.
            players_.clear_delay_queue(packet.remote_address());
            {
                std::scoped_lock breathe_lock(breathe_mutex_);
                breathe_connections_[address] = core::Clock::now();
            }
            result = true;
        } else {
            result = !outbound_;
        }
    } else {
        result = !inbound_;
    }

    if (!result && buffer_) {
        players_.delay_packet(packet.clone(), std::chrono::minutes(30));
    }

    return result;
}

void PvpModule::toggle_inbound(bool value) {
    const bool previous = inbound_;
    inbound_ = value;
    update_activation_after_switch(previous, inbound_);
}

void PvpModule::toggle_outbound(bool value) {
    const bool previous = outbound_;
    outbound_ = value;
    update_activation_after_switch(previous, outbound_);
}

bool PvpModule::inbound() const { return inbound_; }
bool PvpModule::outbound() const { return outbound_; }
bool PvpModule::buffer() const { return buffer_; }
bool PvpModule::auto_resync() const { return auto_resync_; }

void PvpModule::set_buffer(bool value) { buffer_ = value; }
void PvpModule::set_auto_resync(bool value) { auto_resync_ = value; }

void PvpModule::update_activation_after_switch(bool previous, bool current) {
    if (previous == current) {
        return;
    }

    if (current && !is_activated_) {
        {
            std::scoped_lock breathe_lock(breathe_mutex_);
            breathe_connections_.clear();
        }
        mark_activated(true);
    } else if (!inbound_ && !outbound_ && is_activated_) {
        // Deactivate first: the paced replay is 10ms per buffered packet, so
        // after a long hold it kept the badge up (and the hotkey thread
        // blocked) for many seconds. Queues are taken now; only the sending
        // runs in the background.
        mark_activated(false);
        std::vector<std::vector<std::shared_ptr<core::Packet>>> replays;
        if (buffer_) {
            for (const auto& address : players_.connection_addresses()) {
                const auto connection = players_.connection_tail(address, 1);
                if (!connection.empty() && recent(connection.back()->created_at, std::chrono::seconds(5))) {
                    replays.push_back(players_.take_delay_queue(address));
                }
            }
        }
        players_.clear_delay_queue();
        if (!replays.empty()) {
            tasks_.spawn([this, replays = std::move(replays)]() mutable {
                for (auto& packets : replays) {
                    players_.replay_packets(std::move(packets), 10);
                }
            });
        }
    }
}

// Caller holds breathe_mutex_.
void PvpModule::disable_breathe(const std::string& key) {
    const auto found = breathe_connections_.find(key);
    if (found == breathe_connections_.end()) {
        return;
    }

    const auto time = found->second;
    for (auto it = breathe_connections_.begin(); it != breathe_connections_.end();) {
        const auto diff = time > it->second ? time - it->second : it->second - time;
        if (diff < std::chrono::milliseconds(5)) {
            it = breathe_connections_.erase(it);
        } else {
            ++it;
        }
    }
}

ApiModule::ApiModule(core::Tcp7500Provider& provider)
    : PacketModuleBase("API Block", "7500", true, {&provider}),
      provider_(provider),
      self_disable_(true),
      buffer_(true) {
    // Buffer and auto-resync (self-disable on inbound RST) are always on for the
    // 7500 module; not configurable and not exposed in the UI.
}

void ApiModule::toggle() {
    mark_activated(!is_activated_);

    if (is_activated_) {
        captured_ = false;
        return;
    }

    for (auto& packet : core::TcpReordering::take_remote_blocked(":750")) {
        packet->created_at = core::Clock::now();
        // Preserve captured sequence/ACK values throughout replay.
        packet->delayed = true;
        if (!packet->source_provider) continue;
        packet->source_provider->store_packet(packet);
        if (buffer_) {
            packet->source_provider->send_packet(packet, true);
        }
    }
}

bool ApiModule::allow_packet(core::Packet& packet) {
    if (!PacketModuleBase::allow_packet(packet)) {
        return false;
    }

    if (!is_activated_) {
        return true;
    }

    if (packet.inbound() && core::has_flag(packet.flags, core::TcpFlag::Rst) && self_disable_) {
        force_disable();
        return true;
    }

    const auto cache_guard = core::TcpReordering::lock();
    auto& cache = core::TcpReordering::cache_for(packet.remote_address());
    if (!captured_ && !cache.remote.blocked.empty()) {
        const auto last = std::max_element(cache.remote.blocked.begin(), cache.remote.blocked.end(), [](const auto& lhs, const auto& rhs) {
            return lhs->created_at < rhs->created_at;
        });

        if (last != cache.remote.blocked.end() && packet.created_at - (*last)->created_at > std::chrono::milliseconds(100)) {
            captured_ = true;
        }
    }

    if (packet.inbound()) {
        if (!captured_ && core::has_flag(packet.flags, core::TcpFlag::Psh) && packet.length() > 0) {
            return false;
        }

        const auto blocked_same_seq = std::any_of(cache.remote.blocked.begin(), cache.remote.blocked.end(), [&](const auto& candidate) {
            return candidate->seq_num == packet.seq_num;
        });

        if (captured_ && blocked_same_seq) {
            return false;
        }
    }

    return true;
}

bool ApiModule::buffer() const { return buffer_; }
bool ApiModule::self_disable() const { return self_disable_; }

InstanceModule::InstanceModule(core::Tcp30000Provider& provider, const config::InstanceSettings& settings)
    : PacketModuleBase("30k", "30k", true, {&provider}),
      provider_(provider),
      buffer_(settings.buffer) {}

void InstanceModule::toggle() {
    if (!is_activated_) {
        mark_activated(true);
        return;
    }

    {
        // Under the cache lock: see Tcp30000Provider::hold_if_frozen.
        const auto guard = core::TcpReordering::lock();
        mark_activated(false);
    }
    replay_held_30k(buffer_);
}

bool InstanceModule::allow_packet(core::Packet& packet) {
    if (!PacketModuleBase::allow_packet(packet)) {
        return false;
    }

    if (!is_activated_) {
        return true;
    }

    // Match vermillion's `p.Length == 0` (total wire length), NOT payload size.
    // Using payload size here let 0-payload control packets (RST/FIN/ACK) pass
    // through while 30k was active, so the server's reset reached the client and
    // coded the instance. raw_packet is the full captured wire buffer.
    if (packet.outbound() || packet.raw_packet.empty()) {
        return true;
    }

    if (packet.length() == 73) {
        return true;
    }

    // Freeze the instance: hold every inbound packet until 30k is unticked, then
    // reinject the backlog in toggle(). We deliberately do NOT auto-release on a
    // timer here. A timed release re-delivers the server's held RST/FIN a few
    // seconds later and codes the instance — the exact failure 5cf753e fixed for
    // the pass-through path — and it thaws the freeze on its own. The held
    // backlog lives in TcpReordering's cache (populated by on_block when we
    // return false) and toggle() replays it (payload only, FIN/RST dropped) when
    // buffer_ is on, matching the 7500 module and vermillion's instance freeze.
    return false;
}

bool InstanceModule::buffer() const { return buffer_; }

void InstanceModule::set_buffer(bool value) { buffer_ = value; }

InstanceLongModule::InstanceLongModule(core::Tcp30000Provider& provider, const bool& auto_resync)
    : PacketModuleBase("Load Manipulation", "Load", true, {&provider}),
      provider_(provider),
      auto_resync_(auto_resync) {}

void InstanceLongModule::toggle() {
    mark_activated(!is_activated_);
}

bool InstanceLongModule::allow_packet(core::Packet& packet) {
    if (!PacketModuleBase::allow_packet(packet)) {
        return false;
    }

    if (!is_activated_) {
        return true;
    }

    if (packet.outbound() || packet.length() == 0) {
        return true;
    }

    static constexpr std::array<std::size_t, 3> bypass = {73, 53, 52};
    if (auto_resync_ && std::find(bypass.begin(), bypass.end(), packet.length()) != bypass.end()) {
        return true;
    }

    provider_.delay_packet(packet.clone(), std::chrono::seconds(6));
    return false;
}

void InstanceLongModule::stop_listening() {
    mark_activated(false);
    PacketModuleBase::stop_listening();
}

Instance30kSlowModule::Instance30kSlowModule(core::Tcp30000Provider& provider, const bool& auto_resync)
    : PacketModuleBase("30k Slow", "30k Slow", true, {&provider}),
      provider_(provider),
      auto_resync_(auto_resync) {}

void Instance30kSlowModule::toggle() {
    mark_activated(!is_activated_);
    if (is_activated_) {
        return;
    }

    const auto held_by_slow = [](const core::Packet& packet) { return packet.instance_slow_held; };
    if (!tuning::instance_slow_flush_on_untick()) {
        // Original behaviour: each held packet still waits out its delay.
        if (tuning::timing_enabled()) {
            core::TimePoint last_due{};
            const auto count = provider_.count_delayed_if(held_by_slow, &last_due);
            const auto left = count == 0 ? 0
                                         : std::max<long long>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                      last_due - core::Clock::now())
                                                                      .count());
            tuning::log_timing("30k Slow untick: " + std::to_string(count) +
                               " held packets still releasing, caught up in " + std::to_string(left) + " ms");
        }
        return;
    }

    // Flush: send everything 30k Slow still holds now, the way the normal
    // release would (arrival order, still marked delayed), just without the
    // wait. Exact duplicate copies (server retransmissions of the same
    // segment) go once; the client would discard the extras anyway.
    auto held = provider_.take_delayed_if(held_by_slow);
    std::stable_sort(held.begin(), held.end(), [](const auto& lhs, const auto& rhs) {
        return lhs->captured_at < rhs->captured_at;
    });
    std::set<std::tuple<std::string, std::uint32_t, std::size_t>> seen;
    std::size_t duplicates = 0;
    std::size_t frozen = 0;
    for (auto& packet : held) {
        if (packet->seq_num.has_value() &&
            !seen.emplace(packet->remote_address(), *packet->seq_num, packet->payload.size()).second) {
            ++duplicates;
            continue;
        }
        // 30k block still ticked: hand it to the freeze instead of leaking it.
        if (provider_.hold_if_frozen(packet)) {
            ++frozen;
            continue;
        }
        packet->created_at = core::Clock::now();
        provider_.store_packet(packet);
        provider_.send_packet(packet);
    }
    if (tuning::timing_enabled()) {
        tuning::log_timing("30k Slow untick: flushed " + std::to_string(held.size() - duplicates - frozen) +
                           " held packets now (" + std::to_string(duplicates) + " duplicate copies dropped, " +
                           std::to_string(frozen) + " kept by the 30k block)");
    }
}

bool Instance30kSlowModule::allow_packet(core::Packet& packet) {
    if (!PacketModuleBase::allow_packet(packet)) {
        return false;
    }

    if (!is_activated_) {
        return true;
    }

    // Only delay inbound payload packets; outbound and empty (control) packets pass.
    if (packet.outbound() || packet.length() == 0) {
        return true;
    }

    static constexpr std::array<std::size_t, 3> bypass = {73, 53, 52};
    if (auto_resync_ && std::find(bypass.begin(), bypass.end(), packet.length()) != bypass.end()) {
        return true;
    }

    // Hold time comes from tuning.ini (default 6000ms, the original).
    auto held = packet.clone();
    held->instance_slow_held = true;
    provider_.delay_packet(held, std::chrono::milliseconds(tuning::instance_slow_delay_ms()));
    return false;
}

void Instance30kSlowModule::stop_listening() {
    mark_activated(false);
    PacketModuleBase::stop_listening();
}

InstanceSuperModule::InstanceSuperModule(core::Tcp30000Provider& provider, const int& stall_ms)
    : PacketModuleBase("Super 30k", "Super 30k", true, {&provider}),
      provider_(provider),
      stall_ms_(stall_ms) {}

void InstanceSuperModule::toggle() {
    const bool activating = !is_activated_;
    mark_activated(activating);
    if (activating) {
        blocking_ = true;
        passthrough_count_ = 0;
        block_cycle_end_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1000, stall_ms_));
    }
}

bool InstanceSuperModule::allow_packet(core::Packet& packet) {
    if (!PacketModuleBase::allow_packet(packet)) {
        return false;
    }

    if (!is_activated_ || packet.inbound()) {
        return true;
    }

    // Cycle between a zero-window stall and a short window=1 passthrough burst
    // so the connection keeps getting throttled without looking fully dead.
    const auto now = std::chrono::steady_clock::now();
    if (blocking_) {
        if (block_cycle_end_.load() < now) {
            blocking_ = false;
            passthrough_count_ = 0;
        }
    } else if (passthrough_count_ >= 3) {
        blocking_ = true;
        block_cycle_end_ = now + std::chrono::milliseconds(std::max(1000, stall_ms_ - 1000));
    }

    packet.set_tcp_window(blocking_ ? 0 : 1);
    if (!blocking_) {
        ++passthrough_count_;
    }

    return true;
}

void InstanceSuperModule::stop_listening() {
    mark_activated(false);
    PacketModuleBase::stop_listening();
}

ReconnectModule::ReconnectModule(core::PacketProviderBase& provider, std::string name, std::string display_name)
    : PacketModuleBase(std::move(name), std::move(display_name), false, {&provider}),
      provider_(provider) {}

void ReconnectModule::toggle() {
    if (name() == "Reconnect") {
        tuning::mark_reconnect();
    }
    mark_activated(true);
    bool injected = false;
    std::string newest_address;
    core::TimePoint newest_time{};

    for (const auto& address : provider_.connection_addresses()) {
        // Only the newest packet decides; inject() reads the full history.
        const auto connection = provider_.connection_tail(address, 1);
        if (!connection.empty() && connection.back()->created_at > newest_time) {
            newest_time = connection.back()->created_at;
            newest_address = address;
        }
        if (!connection.empty() && recent(connection.back()->created_at, std::chrono::seconds(10))) {
            injected = inject(address) || injected;
        }
    }

    if (!injected && !newest_address.empty()) {
        injected = inject(newest_address);
    }
    if (tuning::timing_enabled()) {
        tuning::log_timing(name() + (injected ? ": resets sent" : ": no live connection to reset"));
    }

    mark_activated(false);
}

bool ReconnectModule::inject(const std::string& address) {
    const auto connection = provider_.connection_copy(address);
    auto outbound = last_delivered_payload_packet(connection, false);
    auto inbound = last_delivered_payload_packet(connection, true);
    // Fire whichever directions we captured rather than requiring both, and send
    // each reset twice for redundancy against a dropped packet on flaky networks.
    if (!outbound && !inbound) {
        return false;
    }

    const auto fire = [&](const std::shared_ptr<core::Packet>& base) {
        if (!base) {
            return;
        }
        for (int i = 0; i < 2; ++i) {
            auto rst = base->build_same_direction_control(core::TcpFlag::Rst | core::TcpFlag::Ack);
            if (!rst) return;
            provider_.store_packet(rst);
            provider_.send_packet(rst, true);
        }
    };
    fire(outbound);
    fire(inbound);
    return true;
}

PauserModule::PauserModule()
    : PacketModuleBase("GamePauser", "Game Pause", true, {}) {}

void PauserModule::toggle() {
    mark_activated(!is_activated_);
    if (is_activated_) {
        // Balanced and crash guarded (see system::GamePause).
        if (!system::GamePause::pause(L"destiny2.exe")) {
            mark_activated(false);
        }
    } else {
        system::GamePause::resume();
    }
}

ReinjectModule::ReinjectModule(core::XboxProvider& xbox, core::PacketProviderBase& players,
                               const config::Config& config)
    : PacketModuleBase("Reinject", "Reinject", false, {&xbox}),
      xbox_(xbox),
      players_(players),
      config_(config) {}

void ReinjectModule::send_held(int ports) {
    // 3074 and 27K: their buffered packets, in arrival order, no spacing.
    if (ports & config::kReinject3074) {
        xbox_.clear_delay_queue("", true, 0);
    }
    if (ports & config::kReinject27k) {
        players_.clear_delay_queue("", true, 0);
    }
    // 30K and 7500: what 30K Block / 7500 are holding (their held caches).
    // 30K Slow, Super 30K and Load Manipulation keep their own delays.
    if (ports & config::kReinject30k) {
        replay_held_tcp(":300", true);
    }
    if (ports & config::kReinject7500) {
        replay_held_tcp(":750", true);
    }
}

void ReinjectModule::toggle() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true)) {
        return;  // a reinject is already running
    }

    // Badge on for exactly as long as it sends.
    unsigned generation = 0;
    {
        std::scoped_lock lock(badge_mutex_);
        generation = ++badge_generation_;
        mark_activated(true);
    }
    const int duration_ms = std::clamp(config_.reinject_duration_ms, 0, 2000);
    const int ports = config_.reinject_ports;  // read once per press
    tasks_.spawn([this, duration_ms, ports, generation] {
        // 1 ms timers so "every 10 ms" is 10 ms, not ~15.6 ms.
        std::optional<system::HighResolutionTimer> precise_loop;
        if (duration_ms > 0) {
            precise_loop.emplace();
        }
        const auto start = std::chrono::steady_clock::now();
        const auto end = start + std::chrono::milliseconds(duration_ms);
        // Release everything now; with a duration, keep releasing whatever
        // the ticked ports catch every 10 ms until it's over, so traffic
        // flows for that long while every port stays ticked.
        send_held(ports);
        while (std::chrono::steady_clock::now() < end) {
            std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(
                std::chrono::milliseconds(10), end - std::chrono::steady_clock::now()));
            send_held(ports);
        }
        // Sending is over: a new press works from here.
        running_ = false;
        if (duration_ms == 0) {
            // A single release is instant; blink the badge so it shows.
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        std::scoped_lock lock(badge_mutex_);
        if (badge_generation_ == generation) {
            mark_activated(false);
        }
    });
}

namespace {

// Waits until `deadline` with `lock` held (released while sleeping). Raises
// the timer resolution to 1 ms for the wait, so the condition variable sleeps
// to within 2 ms of the deadline and only the last 2 ms are yielded (it used
// to yield-spin the last 20 ms of every wait). Returns false as soon as
// `cancelled()` is true (checked under the lock; notify `wake` to cut a sleep
// short).
template <typename Cancelled>
bool precise_wait_until(std::unique_lock<std::mutex>& lock, std::condition_variable& wake,
                        std::chrono::steady_clock::time_point deadline, Cancelled cancelled) {
    using clock = std::chrono::steady_clock;
    constexpr auto kSpin = std::chrono::milliseconds(2);
    const system::HighResolutionTimer precise;
    while (!cancelled()) {
        const auto left = deadline - clock::now();
        if (left <= clock::duration::zero()) {
            return true;
        }
        if (left > kSpin) {
            wake.wait_for(lock, left - kSpin);
        } else {
            lock.unlock();
            std::this_thread::yield();
            lock.lock();
        }
    }
    return false;
}

}  // namespace

WitnessButtonsModule::WitnessButtonsModule(PacketModuleBase& api, PveModule& pve, const config::Config& config)
    : PacketModuleBase("WitnessButtons", "Witness Buttons", true, {}),
      api_(api),
      pve_(pve),
      config_(config) {}

void WitnessButtonsModule::toggle() {
    std::unique_lock lock(mutex_);
    if (is_activated_) {
        cancel_locked();
        lock.unlock();
        wake_.notify_all();
        return;
    }
    // Escape and the clicks go to whatever window is in front.
    if (!system::Win32Automation::is_process_foreground(L"destiny2.exe")) {
        return;
    }
    const auto generation = ++generation_;
    mark_activated(true);
    lock.unlock();
    tasks_.spawn([this, generation] { run(generation); });
}

void WitnessButtonsModule::cancel_locked() {
    ++generation_;
    if (holding_api_) {
        holding_api_ = false;
        api_.force_disable();
    }
    if (holding_ul_) {
        holding_ul_ = false;
        pve_.toggle_outbound(false);
    }
    mark_activated(false);
}

template <typename Action>
bool WitnessButtonsModule::step(std::uint64_t generation, Action&& action) {
    std::scoped_lock lock(mutex_);
    if (generation_ != generation) {
        return false;
    }
    action();
    return true;
}

bool WitnessButtonsModule::wait_ms(int ms, std::uint64_t generation) {
    return wait_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, ms)), generation);
}

bool WitnessButtonsModule::wait_until(std::chrono::steady_clock::time_point deadline, std::uint64_t generation) {
    std::unique_lock lock(mutex_);
    return precise_wait_until(lock, wake_, deadline, [&] { return generation_ != generation; });
}

void WitnessButtonsModule::run(std::uint64_t generation) {
    constexpr int kVkEscape = 0x1B;
    // Read once so a settings change mid-run can't mix the two orders.
    const bool use_7500 = config_.witness_use_7500;
    // 1-3, back to back. With 7500: tick 7500, left click, Escape.
    // Without: tick 3074 UL, Escape.
    if (!step(generation, [&] {
            if (use_7500) {
                if (!api_.activated()) {
                    api_.force_enable();
                }
                holding_api_ = true;
                system::Win32Automation::left_click();
                system::Win32Automation::key_press(kVkEscape);
            } else {
                pve_.toggle_outbound(true);
                holding_ul_ = true;
                system::Win32Automation::key_press(kVkEscape);
            }
        })) {
        return;
    }
    if (use_7500) {
        // 4: 7500 unticks Witness7500Ms after Escape, and 3074 UL ticks
        // WitnessUlLeadMs before that (right after Escape if the lead is as
        // long as the hold or longer). Both from the same moment, so the gap
        // between them is exact.
        const int hold_ms = std::max(0, config_.witness_7500_ms);
        const int lead_ms = std::clamp(config_.witness_ul_lead_ms, 0, hold_ms);
        const auto escape = std::chrono::steady_clock::now();
        if (!wait_until(escape + std::chrono::milliseconds(hold_ms - lead_ms), generation) || !step(generation, [&] {
                pve_.toggle_outbound(true);
                holding_ul_ = true;
            })) {
            return;
        }
        if (!wait_until(escape + std::chrono::milliseconds(hold_ms), generation) || !step(generation, [&] {
                holding_api_ = false;
                api_.force_disable();
            })) {
            return;
        }
    }
    // 5: three clicks, each after its own wait (the first counts from the
    // 7500 untick, or from Escape without 7500).
    for (const int wait : {config_.witness_click1_ms, config_.witness_click2_ms, config_.witness_click3_ms}) {
        if (!wait_ms(wait, generation) || !step(generation, [] { system::Win32Automation::left_click(); })) {
            return;
        }
    }
    // 6: untick 3074 UL; done.
    step(generation, [&] {
        holding_ul_ = false;
        pve_.toggle_outbound(false);
        mark_activated(false);
    });
}

FpsCapModule::FpsCapModule(const config::Config& config)
    : PacketModuleBase("FpsCap", "FPS Cap", true, {}),
      limiter_(L"destiny2.exe", [&config] { return config.fps_cap; }, [&config] { return config.fps_cap_game_fps; },
               [&config] { return config.fps_cap_auto; }) {}

void FpsCapModule::toggle() {
    mark_activated(!is_activated_);
    used_ = true;
    if (is_activated_) {
        limiter_.start();
    } else {
        limiter_.stop();  // resumes Destiny if it's mid-pause
    }
}

void FpsCapModule::stop_listening() {
    // Also on exit: never leave Destiny paused or capped.
    mark_activated(false);
    limiter_.stop();
    PacketModuleBase::stop_listening();
}

std::wstring FpsCapModule::status() const {
    return used_ ? limiter_.status() : std::wstring{};
}

Shot7500Module::Shot7500Module(PacketModuleBase& api, const config::Config& config)
    : PacketModuleBase("Shot7500", "7500 Shot", true, {}), api_(api), config_(config) {}

void Shot7500Module::toggle() {
    std::unique_lock lock(mutex_);
    // Still running: stop now. Releases the mouse button and unticks 7500 if
    // either is still pending. Also what stop_listening / the limiter do.
    if (is_activated_) {
        cancel_locked();
        lock.unlock();
        wake_.notify_all();
        return;
    }
    // Only runs while 7500 is ticked (by its own bind); otherwise does nothing.
    if (!api_.activated()) {
        return;
    }
    // Button down first; both times count from that moment, like the
    // recording (untick 39 ms after the click, click held 304 ms).
    const bool click = system::Win32Automation::is_process_foreground(L"destiny2.exe");
    if (click) {
        system::Win32Automation::left_mouse_down();
        holding_mouse_ = true;
    }
    pending_untick_ = true;
    const auto down = std::chrono::steady_clock::now();
    const auto untick_at = down + std::chrono::milliseconds(std::max(0, config_.shot_7500_untick_ms));
    const auto release_at = click ? down + std::chrono::milliseconds(std::max(0, config_.shot_7500_hold_ms)) : untick_at;
    const auto generation = ++generation_;
    mark_activated(true);
    lock.unlock();
    tasks_.spawn([this, generation, untick_at, release_at] {
        std::unique_lock lock(mutex_);
        const auto current = [&] { return generation_ != generation; };
        const auto untick = [&] {
            pending_untick_ = false;
            api_.force_disable();
        };
        const auto release = [&] {
            if (holding_mouse_) {
                holding_mouse_ = false;
                system::Win32Automation::left_mouse_up();
            }
        };
        // Whichever is due first goes first (hold can be set shorter than the
        // untick time).
        const bool untick_first = untick_at <= release_at;
        if (!precise_wait_until(lock, wake_, untick_first ? untick_at : release_at, current)) {
            return;
        }
        untick_first ? untick() : release();
        if (!precise_wait_until(lock, wake_, untick_first ? release_at : untick_at, current)) {
            return;
        }
        untick_first ? release() : untick();
        mark_activated(false);
    });
}

void Shot7500Module::cancel_locked() {
    ++generation_;
    if (holding_mouse_) {
        holding_mouse_ = false;
        system::Win32Automation::left_mouse_up();
    }
    if (pending_untick_) {
        pending_untick_ = false;
        api_.force_disable();
    }
    mark_activated(false);
}

void WitnessButtonsModule::stop_listening() {
    {
        std::scoped_lock lock(mutex_);
        if (is_activated_) {
            cancel_locked();
        }
    }
    wake_.notify_all();
    PacketModuleBase::stop_listening();
}

SwapModule::SwapModule(PveModule& pve,
                       PvpModule& pvp,
                       core::XboxProvider& xbox,
                       core::Tcp30000Provider& tcp_30000,
                       InstanceLongModule& load_manip,
                       const config::Config& config,
                       const std::vector<config::SwapProfile>& profiles)
    : PacketModuleBase("Swap", "Swap", false, {&xbox, &tcp_30000}),
      pve_(pve),
      pvp_(pvp),
      tcp_30000_(tcp_30000),
      load_manip_(load_manip),
      config_(config),
      profiles_(profiles),
      snapshot_(profiles),
      snapshot_revision_(config::g_swap_profiles_revision.load()) {}

void SwapModule::sync_profiles() {
    const unsigned revision = config::g_swap_profiles_revision.load(std::memory_order_relaxed);
    if (revision == snapshot_revision_) {
        return;
    }
    auto copy = profiles_;  // copied outside the lock: this is the thread that edits them
    std::scoped_lock lock(snapshot_mutex_);
    snapshot_ = std::move(copy);
    snapshot_revision_ = revision;
}

void SwapModule::toggle() {
    execute_swap(0);
}

bool SwapModule::allow_packet(core::Packet& packet) {
    if (!config_.ship_skip_enabled) {
        return true;
    }

    if (!PacketModuleBase::allow_packet(packet)) {
        return true;
    }

    // A new load (bare SYN or fresh payload start, per Tcp30000Provider's own
    // heuristic) re-arms the search. Comparing-and-swapping the last-seen value
    // keeps this race-free across the xbox/30000 capture threads that both call
    // into this module.
    const auto generation = tcp_30000_.instance_generation();
    if (last_generation_.exchange(generation) != generation) {
        arm_ship_skip_search();
    }

    if (ship_skip_armed_.load() &&
        packet.inbound() &&
        packet.source_provider == &tcp_30000_ &&
        packet.length() == kDialogueStartLength) {
        ship_skip_armed_ = false;
        // Off the capture thread: focusing Destiny may wait a moment.
        if (!tasks_.stopping()) {
            tasks_.spawn([this] { fire_ship_skip(); });
        }
    }

    return true;
}

void SwapModule::fire_ship_skip() {
    if (!system::Win32Automation::is_process_foreground(L"destiny2.exe")) {
        if (!config_.ship_skip_force_focus || !system::Win32Automation::focus_process_window(L"destiny2.exe")) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    // Background thread: swap from the snapshot, never the live list the UI
    // may be editing right now.
    std::optional<config::SwapProfile> profile;
    {
        std::scoped_lock lock(snapshot_mutex_);
        const auto index = static_cast<std::size_t>(config::kShipSkipSwapProfileIndex);
        if (index < snapshot_.size()) {
            profile = snapshot_[index];
        }
    }
    if (profile) {
        start_swap(std::move(*profile));
    }
}

void SwapModule::run_visual_ship_skip(std::uint64_t epoch) {
    using namespace std::chrono;
    if (config_.ship_skip_force_focus && !system::Win32Automation::is_process_foreground(L"destiny2.exe")) {
        system::Win32Automation::focus_process_window(L"destiny2.exe");
    }

    const auto [width, height] = system::Win32Automation::primary_screen_size();
    std::vector<std::pair<int, int>> points;
    for (const double fy : {0.15, 0.38, 0.62, 0.85}) {
        for (const double fx : {0.10, 0.26, 0.42, 0.58, 0.74, 0.90}) {
            points.emplace_back(static_cast<int>(width * fx), static_cast<int>(height * fy));
        }
    }

    // The skip fires on the screen fading to black after the load has shown
    // something else, so a load that is already black when the search starts
    // doesn't trigger straight away. Two black samples in a row are needed.
    const auto deadline = steady_clock::now() + milliseconds(std::max(1000, config_.ship_skip_search_ms));
    bool seen_picture = false;
    int black_streak = 0;
    while (steady_clock::now() < deadline && ship_skip_epoch_.load() == epoch && config_.ship_skip_enabled &&
           !tasks_.stopping()) {
        if (system::Win32Automation::is_process_foreground(L"destiny2.exe")) {
            const auto samples = system::Win32Automation::sample_pixels(points);
            int black = 0;
            for (const auto& sample : samples) {
                if (sample && std::max({sample->r, sample->g, sample->b}) <= 16) {
                    ++black;
                }
            }
            if (black * 100 >= static_cast<int>(points.size()) * 85) {
                if (seen_picture && ++black_streak >= 2) {
                    fire_ship_skip();
                    return;
                }
            } else {
                seen_picture = true;
                black_streak = 0;
            }
        }
        std::this_thread::sleep_for(milliseconds(16));
    }
}

bool SwapModule::ship_skip_wait(std::chrono::steady_clock::duration duration, std::uint64_t epoch) const {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (ship_skip_epoch_.load() == epoch && !tasks_.stopping()) {
        const auto left = deadline - std::chrono::steady_clock::now();
        if (left <= std::chrono::steady_clock::duration::zero()) {
            return true;
        }
        std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(left, std::chrono::milliseconds(50)));
    }
    return false;
}

void SwapModule::arm_ship_skip_search() {
    const auto epoch = ship_skip_epoch_.fetch_add(1) + 1;
    ship_skip_armed_ = false;
    if (tasks_.stopping()) {
        return;
    }

    tasks_.spawn([this, epoch] {
        if (load_manip_.activated()) {
            if (!ship_skip_wait(std::chrono::milliseconds(50), epoch)) {
                return;
            }
            while (load_manip_.activated()) {
                if (!ship_skip_wait(std::chrono::milliseconds(250), epoch)) {
                    return;
                }
            }
        } else if (!ship_skip_wait(kShipSkipArmDelay, epoch)) {
            return;  // superseded by a newer load before we finished arming
        }

        if (config_.ship_skip_visual) {
            run_visual_ship_skip(epoch);
            return;
        }

        ship_skip_armed_ = true;
        ship_skip_wait(std::chrono::milliseconds(std::max(1000, config_.ship_skip_search_ms)), epoch);

        if (ship_skip_epoch_.load() == epoch) {
            ship_skip_armed_ = false;  // window elapsed with no match
        }
    });
}

void SwapModule::stop_listening() {
    // Supersede any ship skip search so its thread ends now.
    ship_skip_epoch_.fetch_add(1);
    ship_skip_armed_ = false;
    PacketModuleBase::stop_listening();
}

void SwapModule::execute_swap(std::size_t profile_index) {
    if (profile_index >= profiles_.size()) {
        return;
    }
    if (is_swapping_.load()) {
        // Pressed again while a swap runs: cancel it, like Witness Buttons.
        // Not within the first 250 ms, so a bouncy key or a double tap of the
        // bind doesn't cancel the swap it just started.
        const auto started = std::chrono::steady_clock::time_point(
            std::chrono::steady_clock::duration(swap_started_.load()));
        if (std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(250)) {
            cancel_requested_ = true;
        }
        return;
    }
    start_swap(profiles_[profile_index]);
}

void SwapModule::set_message(std::wstring text) {
    std::scoped_lock lock(message_mutex_);
    message_ = std::move(text);
    message_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);
}

void SwapModule::start_swap(config::SwapProfile profile) {
    bool expected = false;
    if (!is_swapping_.compare_exchange_strong(expected, true)) {
        return;
    }

    if (tasks_.stopping() || !system::Win32Automation::is_process_running(L"destiny2.exe")) {
        is_swapping_ = false;
        return;
    }
    // The swap is clicks and key presses: with Destiny not in front they
    // would land in whatever window is (ship skip focuses Destiny first when
    // force focus is on).
    if (!system::Win32Automation::is_process_foreground(L"destiny2.exe")) {
        set_message(L"Game not focused");
        is_swapping_ = false;
        return;
    }
    // K3 counts swaps on the watch pixel; without one it can only stall for
    // 5 s (with the ports held) and then give up.
    if (!profile.vanilla_mode && profile.watch_x == 0 && profile.watch_y == 0) {
        set_message(L"Set watch pixel");
        is_swapping_ = false;
        return;
    }

    cancel_requested_ = false;
    swap_started_ = std::chrono::steady_clock::now().time_since_epoch().count();
    tasks_.spawn([this, profile = std::move(profile)] {
        mark_activated(true);
        execute_swap_sequence(profile);
        mark_activated(false);
        is_swapping_ = false;
    });
}

bool SwapModule::swapping() const {
    return is_swapping_.load();
}

SwapProgress SwapModule::progress() const {
    SwapProgress progress{
        swap_progress_active_.load(),
        swap_progress_counter_enabled_.load(),
        swap_progress_current_.load(),
        swap_progress_target_.load(),
        swap_progress_elapsed_ms_.load(),
        {},
    };
    std::scoped_lock lock(message_mutex_);
    if (!message_.empty() && std::chrono::steady_clock::now() < message_until_) {
        progress.message = message_;
    }
    return progress;
}

namespace {

// Loadout slot geometry for the pixel click checks, in 1080p pixels (scaled by
// game height). The captured click point is somewhere inside the slot, so the
// hover check watches a band of square rings rather than one exact border.
constexpr int kSlotProbeHalf1080 = 52;
constexpr int kHoverRingMin1080 = 28;
constexpr int kHoverRingMax1080 = 48;
constexpr int kHoverRingStep1080 = 4;
constexpr int kBlinkCoreHalf1080 = 18;
constexpr auto kHoverCap = std::chrono::milliseconds(60);
constexpr auto kBlinkCap = std::chrono::milliseconds(300);
// A ring point counts as lit border once every channel clears this; kept a
// little under pure white because the border is anti-aliased at some sizes.
constexpr int kBorderWhite = 180;
// Mean brightness jump across the slot core that counts as the equip flash.
constexpr int kBlinkLumaJump = 35;

bool is_border_white(const system::Rgb& c) {
    return c.r >= kBorderWhite && c.g >= kBorderWhite && c.b >= kBorderWhite;
}

int luminance(const system::Rgb& c) {
    return (c.r * 299 + c.g * 587 + c.b * 114) / 1000;
}

// Per-loadout delay for a click position (0 = not set).
int position_delay_ms(const config::SwapProfile& profile, int position) {
    if (!profile.per_click_delays || position < 0 || position >= config::kSwapClickPositions) {
        return 0;
    }
    return std::max(0, profile.click_delays[static_cast<std::size_t>(position)]);
}

// Square ring of points at `half` pixels from the centre, ~8 per side.
void append_ring(std::vector<std::pair<int, int>>& points, int cx, int cy, int half) {
    const int step = std::max(1, half / 4);
    for (int offset = -half; offset <= half; offset += step) {
        points.emplace_back(cx + offset, cy - half);
        points.emplace_back(cx + offset, cy + half);
        points.emplace_back(cx - half, cy + offset);
        points.emplace_back(cx + half, cy + offset);
    }
}

} // namespace

namespace {
struct SwapCancelled {};
}  // namespace

void SwapModule::swap_sleep(std::chrono::steady_clock::duration duration) const {
    // Short waits (click delays) stay a single sleep so their timing is as
    // before; longer ones are cut into slices that check for shutdown.
    constexpr auto kSlice = std::chrono::milliseconds(20);
    const auto cancelled = [this] { return tasks_.stopping() || cancel_requested_.load(); };
    if (cancelled()) {
        throw SwapCancelled{};
    }
    if (duration <= kSlice) {
        std::this_thread::sleep_for(duration);
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + duration;
    for (;;) {
        const auto left = deadline - std::chrono::steady_clock::now();
        if (left <= std::chrono::steady_clock::duration::zero()) {
            return;
        }
        std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(left, kSlice));
        if (cancelled()) {
            throw SwapCancelled{};
        }
    }
}

void SwapModule::swap_sleep_until(system::PreciseWaiter& waiter,
                                  std::chrono::steady_clock::time_point deadline) const {
    // Like swap_sleep, but to an exact moment: a high-resolution timer and a
    // sub-millisecond spin instead of sleep_for's 1-2 ms overshoot. Checks
    // for cancel / shutdown at least every 20 ms.
    static const std::atomic<bool> kKeepGoing{true};
    for (;;) {
        if (tasks_.stopping() || cancel_requested_.load()) {
            throw SwapCancelled{};
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return;
        }
        waiter.wait_until(std::min(deadline, now + std::chrono::milliseconds(20)), kKeepGoing);
    }
}

void SwapModule::execute_swap_sequence(const config::SwapProfile& profile) {
    // 1 ms timer resolution for the whole swap: every wait in it (click
    // delay, settles, ending waits) now takes the time set, not the next
    // ~15.6 ms step up.
    const system::HighResolutionTimer precise_waits;
    const auto targets = click_targets(profile);
    if (targets.empty()) {
        return;
    }

    const bool holds_3074 = profile.ul_3074 || profile.dl_3074;
    const bool holds_27k = profile.ul_27k || profile.dl_27k;
    const bool original_pve_buffer = pve_.buffer();
    const bool original_pvp_buffer = pvp_.buffer();
    if (profile.auto_disable_buffering) {
        if (holds_3074) {
            pve_.set_buffer(false);
        }
        if (holds_27k) {
            pvp_.set_buffer(false);
        }
    }

    set_ports(profile, true, true, true);

    // Moves onto a slot, optionally waiting for its hover border to light up
    // so the click lands on a slot the game has registered as hovered.
    const auto aim = [&](const ClickTarget& target) {
        system::PixelRegion before;
        if (profile.hover_check) {
            before = capture_slot(target);
        }
        system::Win32Automation::set_cursor(target.x, target.y);
        if (profile.hover_check) {
            wait_for_hover(target, before);
        }
    };

    bool ending_handled = false;
    // Vanilla timing log line, finished once the ending clicks are done.
    std::string vanilla_log;
    bool completed = false;
    // Click delay tuner (Timing > Click delay tuner): Destiny's frames are
    // traced while the cycle clicks, and each click's time is kept, so the
    // report after the swap can tell how long each click took to register.
    // Started before the navigation so it is running by the first click.
    // When the last vanilla cycle click was made (zero = none).
    std::chrono::steady_clock::time_point last_cycle_click{};
    // How long the cursor stays on a slot after clicking it before moving on.
    constexpr auto kCursorHold = std::chrono::milliseconds(35);
    const auto swap_sleep_until_plain = [&](std::chrono::steady_clock::time_point deadline) {
        const auto left = deadline - std::chrono::steady_clock::now();
        if (left > std::chrono::steady_clock::duration::zero()) {
            swap_sleep(std::chrono::duration_cast<std::chrono::milliseconds>(left) + std::chrono::milliseconds(1));
        }
    };
    std::optional<system::PresentTrace> frame_trace;
    std::vector<run::SwapClickSample> frame_clicks;
    if (profile.vanilla_mode && profile.fps_tune) {
        frame_trace.emplace();
        static_cast<void>(frame_trace->start_for_foreground());  // no frames -> the report says so
    }
    try {
        // Open inventory when needed, then always run the configured navigation
        // sequence. The loadouts pixel check must not skip settle or key presses.
        if (!is_inventory_open()) {
            system::Win32Automation::key_press(static_cast<int>(config::kLoadoutInventoryKey));
        }
        swap_sleep(std::chrono::milliseconds(std::max(0, profile.pause_delay_ms)));
        press_loadouts_key();
        swap_sleep(std::chrono::milliseconds(std::max(0, profile.loadout_delay_ms)));
        const auto defaults = loadout_coordinates();
        const auto ending = profile.ending_loadout > 0
            ? resolve_coordinates(profile, profile.ending_loadout, defaults)
            : std::nullopt;

        if (profile.vanilla_mode) {
            // Vanilla: the original blind click cycle. swap_count is read
            // directly as the cycle duration in milliseconds; no pixel
            // watching, no counter, no advanced delay.
            //
            // Clicks are on a fixed schedule from the start (first click
            // 50 ms in, then every Click delay) and each wait is precise, so
            // the Duration you set gives the same number of clicks every
            // time. It used to sleep "delay" after each click, so every click
            // added its own overshoot (fewer clicks than set), and in the last
            // Click delay before the end it stopped sleeping but kept looping:
            // a burst of back-to-back clicks right before the ending.
            system::PreciseWaiter waiter;
            const auto click_duration = std::chrono::milliseconds(std::max(1, profile.swap_count));
            const auto click_delay = std::chrono::milliseconds(std::max(1, profile.swap_delay_ms));
            const auto click_started = std::chrono::steady_clock::now();
            const auto click_end = click_started + click_duration;
            std::size_t current_loadout = 0;
            int clicks = 0;
            std::chrono::steady_clock::time_point first_click_at{};
            std::chrono::steady_clock::time_point last_click_at{};
            std::chrono::milliseconds max_late{0};  // latest a click came after its slot
            const auto click = [&](const ClickTarget& target) {
                system::Win32Automation::left_click();
                last_click_at = std::chrono::steady_clock::now();
                last_cycle_click = last_click_at;
                if (frame_trace) {
                    frame_clicks.push_back(
                        run::SwapClickSample{system::PresentTrace::now(), target.position, target.loadout});
                }
                if (clicks++ == 0) {
                    first_click_at = last_click_at;
                }
            };

            if (profile.per_click_delays) {
                // Per-loadout delays: sit on each loadout for its own time,
                // then click. Unset entries use Click delay (50 ms for the
                // very first click, as before).
                for (;;) {
                    const auto& target = targets[current_loadout];
                    const int own = position_delay_ms(profile, target.position);
                    const auto wait = own > 0 ? std::chrono::milliseconds(own)
                                    : clicks == 0 ? std::chrono::milliseconds(50)
                                                  : click_delay;
                    // The wait runs from the previous click. The cursor stays
                    // on the slot just clicked for kCursorHold of it (Destiny
                    // reads the cursor once a frame: moving away straight after
                    // a click can drop it), then moves to this one.
                    const auto due = (clicks == 0 ? std::chrono::steady_clock::now() : last_click_at) + wait;
                    if (clicks > 0 && due >= click_end) {
                        break;
                    }
                    if (clicks > 0) {
                        swap_sleep_until(waiter, std::min(due, last_click_at + kCursorHold));
                    }
                    aim(target);
                    swap_sleep_until(waiter, due);
                    click(target);
                    if (profile.blink_check) {
                        confirm_blink(target, wait);
                    }
                    current_loadout = (current_loadout + 1) % targets.size();
                }
            } else {
                auto due = click_started + std::chrono::milliseconds(50);
                aim(targets[current_loadout]);
                for (;;) {
                    swap_sleep_until(waiter, due);
                    if (clicks > 0) {
                        aim(targets[current_loadout]);
                    }
                    click(targets[current_loadout]);
                    max_late = std::max(max_late, std::chrono::duration_cast<std::chrono::milliseconds>(last_click_at - due));
                    if (profile.blink_check) {
                        confirm_blink(targets[current_loadout], click_delay);
                    }
                    current_loadout = (current_loadout + 1) % targets.size();
                    due += click_delay;
                    // Same rule as before: a click only happens while it is
                    // inside the Duration.
                    if (due >= click_end) {
                        break;
                    }
                    // Fell behind (hover / blink checks): carry on from now
                    // rather than firing the missed clicks back to back.
                    const auto now = std::chrono::steady_clock::now();
                    if (now > due) {
                        due = now;
                    }
                }
            }
            if (tuning::timing_enabled()) {
                const auto span = std::chrono::duration_cast<std::chrono::milliseconds>(last_click_at - first_click_at);
                vanilla_log = "Swap (vanilla): " + std::to_string(clicks) + " cycle clicks over " +
                              std::to_string(targets.size()) + " loadouts in the order, first to last " +
                              std::to_string(span.count()) + " ms, latest click " +
                              std::to_string(max_late.count()) + " ms behind schedule (Duration " +
                              std::to_string(click_duration.count()) + " ms, Click delay " +
                              std::to_string(click_delay.count()) + " ms" +
                              (profile.hover_check ? ", hover check" : "") +
                              (profile.blink_check ? ", blink check" : "") + ")";
            }
        } else {
            // The -1 warm-up remains uncounted. Reserve ending assigns the final
            // count to the ending phase, rather than adding it after N swaps.
            const int swap_count = std::max(1, profile.swap_count);
            const bool reserve_ending = profile.weird_ending && ending.has_value();
            const int cycle_goal = swap_count - (reserve_ending ? 1 : 0);
            const auto click_delay = std::chrono::milliseconds(std::max(1, profile.swap_delay_ms));
            if (reserve_ending && std::none_of(targets.begin(), targets.end(), [&](const ClickTarget& target) {
                    return target.loadout != profile.ending_loadout;
                })) {
                set_message(L"Needs 2 loadouts");  // reserved ending: nothing else to cycle
                throw std::runtime_error("Reserved ending needs a different cycling loadout");
            }
            const auto loop_started = std::chrono::steady_clock::now();
            int watch_changes = -1;
            bool watching = false;
            int last_click_x = 0;
            std::optional<system::Rgb> watch_last;
            std::optional<std::chrono::steady_clock::time_point> watch_started;

            auto elapsed_since_start = [&] { return std::chrono::steady_clock::now() - loop_started; };
            auto last_change = loop_started;
            auto stalled = [&] { return std::chrono::steady_clock::now() - last_change >= std::chrono::seconds(5); };
            auto should_stop = [&] { return watch_changes >= cycle_goal || stalled(); };
            auto colors_differ = [](const system::Rgb& a, const system::Rgb& b) {
                return a.r != b.r || a.g != b.g || a.b != b.b;
            };

            // Sleeps ms, then (once watching is armed) samples the watch pixel
            // and counts a change against the last-seen color, mirroring the
            // source tool's opportunistic per-sleep sampling instead of a
            // fixed cadence.
            auto sleep_and_watch = [&](std::chrono::milliseconds ms) {
                swap_sleep(ms);
                if (!watching) {
                    return;
                }
                const auto color = system::Win32Automation::pixel_color(profile.watch_x, profile.watch_y);
                if (color.has_value()) {
                    if (watch_last.has_value() && colors_differ(*color, *watch_last)) {
                        ++watch_changes;
                        last_change = std::chrono::steady_clock::now();
                    }
                    watch_last = color;
                }
                if (!watch_started.has_value()) {
                    watch_started = std::chrono::steady_clock::now();
                }
                const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now() - *watch_started)
                                             .count() +
                                         360;
                swap_progress_current_ = std::clamp(watch_changes, 0, swap_count);
                swap_progress_elapsed_ms_ = elapsed_ms;
            };

            swap_progress_target_ = swap_count;
            swap_progress_current_ = 0;
            swap_progress_elapsed_ms_ = 0;
            swap_progress_counter_enabled_ = profile.swap_counter_enabled;
            swap_progress_active_ = true;

            while (!should_stop()) {
                for (const auto& target : targets) {
                    if (should_stop()) {
                        break;
                    }

                    if (reserve_ending && target.loadout == profile.ending_loadout &&
                        watch_changes >= cycle_goal - 1) {
                        continue;
                    }

                    aim(target);

                    // Re-sync the watch baseline right before this click so a
                    // stale reading from earlier in the cycle can't register
                    // as a spurious change once watching is armed.
                    watch_last = system::Win32Automation::pixel_color(profile.watch_x, profile.watch_y);

                    const bool forced_normal_delay = (target.x == last_click_x);
                    last_click_x = target.x;

                    const int own_delay = position_delay_ms(profile, target.position);
                    const auto this_delay = own_delay > 0 ? std::chrono::milliseconds(own_delay) : click_delay;
                    if (profile.advanced_delay && !profile.per_click_delays && !forced_normal_delay) {
                        sleep_and_watch(std::chrono::milliseconds(15));
                        if (should_stop()) break;
                        const auto test_started = std::chrono::steady_clock::now();
                        const auto baseline = system::Win32Automation::pixel_color(profile.watch_x, profile.watch_y);
                        for (;;) {
                            const auto current = system::Win32Automation::pixel_color(profile.watch_x, profile.watch_y);
                            const bool changed = current.has_value() && baseline.has_value() &&
                                                  colors_differ(*current, *baseline);
                            if (changed || std::chrono::steady_clock::now() - test_started >= std::chrono::milliseconds(50)) {
                                system::Win32Automation::left_mouse_down();
                                sleep_and_watch(std::chrono::milliseconds(5));
                                system::Win32Automation::left_mouse_up();
                                break;
                            }
                            swap_sleep(std::chrono::milliseconds(1));
                        }
                        // The source tool fires one more standard click right
                        // after the precisely-timed one; kept for fidelity.
                        if (!should_stop()) system::Win32Automation::left_click();
                    } else {
                        sleep_and_watch(this_delay / 2);
                        if (should_stop()) break;
                        system::Win32Automation::left_mouse_down();
                        sleep_and_watch(this_delay / 2);
                        system::Win32Automation::left_mouse_up();
                    }

                    if (profile.blink_check && !should_stop()) {
                        confirm_blink(target, this_delay);
                    }
                }

                if (elapsed_since_start() >= std::chrono::milliseconds(200)) {
                    watching = true;
                }
            }

            if (watch_changes < cycle_goal) {
                set_message(L"Stalled at " + std::to_wstring(std::max(0, watch_changes)) + L"/" +
                            std::to_wstring(swap_count));
                throw std::runtime_error("Swap watch point stalled before the requested count");
            }
            if (ending.has_value()) {
                ending_handled = true;
                system::Win32Automation::set_cursor(ending->first, ending->second);
                // The ending burst (built-in or Custom ending). The counter
                // stays active throughout.
                const auto delays = config::ending_click_waits(profile);
                bool first_ending_click = true;
                for (const auto delay : delays) {
                    if (first_ending_click) {
                        // Let the previous swap settle without attributing its
                        // late changes to the ending loadout.
                        swap_sleep(std::chrono::milliseconds(delay));
                        watch_last = system::Win32Automation::pixel_color(profile.watch_x, profile.watch_y);
                        first_ending_click = false;
                    } else {
                        sleep_and_watch(std::chrono::milliseconds(delay));
                    }
                    system::Win32Automation::left_click();
                }
                // Close immediately after the last ending click when enabled.
            }
            swap_progress_active_ = false;
        }

        if (ending.has_value() && !ending_handled) {
            // Leave the cursor on the last cycle click's slot for a couple of
            // frames first: moving straight to the ending loadout made Destiny
            // read that click on the ending slot, so the last swap (e.g. back
            // to the first loadout) never happened.
            if (last_cycle_click.time_since_epoch().count() != 0) {
                swap_sleep_until_plain(last_cycle_click + kCursorHold);
            }
            system::Win32Automation::set_cursor(ending->first, ending->second);
            const auto delays = config::ending_click_waits(profile);
            for (const auto delay : delays) {
                swap_sleep(std::chrono::milliseconds(delay));
                system::Win32Automation::left_click();
            }
            if (!vanilla_log.empty()) {
                vanilla_log += ", then " + std::to_string(delays.size()) + " ending clicks on loadout " +
                               std::to_string(profile.ending_loadout);
            }
        }
        if (!vanilla_log.empty()) {
            tuning::log_timing(vanilla_log);
        }

        if (profile.close_inventory) {
            system::Win32Automation::key_press(static_cast<int>(config::kLoadoutInventoryKey));
        }
        completed = true;
    } catch (const SwapCancelled&) {
        // BobLimt is closing, or the bind was pressed again. It may have
        // stopped between a button down and its up: never leave the left
        // button held.
        swap_progress_active_ = false;
        system::Win32Automation::left_mouse_up();
        if (!tasks_.stopping()) {
            set_message(L"Swap cancelled");
        }
    } catch (...) {
        swap_progress_active_ = false;
    }

    if (completed && !tasks_.stopping()) {
        // As the reference: UL is released after the untick delay, then DL
        // after its own extra delay on top of that. Outside the try, so the
        // shutdown check is done by hand: on exit both go at once.
        const auto pause = [this](int ms) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, ms));
            while (!tasks_.stopping() && !cancel_requested_.load() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(
                    deadline - std::chrono::steady_clock::now(), std::chrono::milliseconds(20)));
            }
        };
        pause(profile.untick_delay_ms);
        set_ports(profile, true, false, false);
        pause(profile.dl_untick_delay_ms);
        set_ports(profile, false, true, false);
    } else {
        set_ports(profile, true, true, false);
    }

    if (profile.auto_disable_buffering) {
        if (holds_3074) {
            pve_.set_buffer(original_pve_buffer);
        }
        if (holds_27k) {
            pvp_.set_buffer(original_pvp_buffer);
        }
    }

    if (frame_trace && !tasks_.stopping()) {
        if (completed && !frame_clicks.empty()) {
            // After the ports are released, so waiting for the last frames
            // to arrive never holds the swap up.
            write_frame_report(profile, targets.size(), *frame_trace, frame_clicks);
        } else {
            // Say why there is nothing, instead of leaving no trace at all.
            append_swap_timing("Swap \"" + profile.name + "\": " +
                               (completed ? std::string("no cycle clicks were made")
                                          : std::string("stopped before the end (cancelled or failed)")) +
                               ", nothing measured.\n\n");
        }
    }
}

void SwapModule::append_swap_timing(const std::string& text) {
    // app_folder() is BobLimt.exe's folder (set at start).
    const auto folder = tuning::app_folder();
    std::ofstream out(folder / "BobLimt.swap-timing.txt", std::ios::app);
    out << text;
    if (!out) {
        set_message(L"Can't write swap log");
    }
}

void SwapModule::write_frame_report(const config::SwapProfile& profile, std::size_t order_size,
                                    system::PresentTrace& trace,
                                    const std::vector<run::SwapClickSample>& clicks) {
    run::SwapFrameInput input;
    input.profile = profile.name;
    input.clicks = clicks;
    input.frequency = system::PresentTrace::frequency();
    input.order_size = order_size;
    input.click_delay_ms = profile.swap_delay_ms;
    input.duration_ms = profile.swap_count;
    input.per_click_delays = profile.per_click_delays;
    input.frames_needed = std::clamp(profile.fps_tune_frames, 1, 5);
    // Frames up to 450 ms past the last click: its equip frame can come
    // late (the tuner looks up to 400 ms after it).
    trace.collect(input.frames, clicks.back().at + input.frequency * 9 / 20);
    trace.stop();

    const auto report = run::analyze_swap_frames(input);
    const auto suggestion = run::swap_frame_history().add(report, order_size, input.duration_ms);
    const std::string text = run::format_swap_frames(input, report, suggestion);
    append_swap_timing(text);
    if (suggestion.click_delay_ms > 0) {
        // Short: the swap counter box is only ~195 px wide.
        set_message(L"Delay " + std::to_wstring(suggestion.click_delay_ms) + L" ms");
    }
}

void SwapModule::press_loadouts_key() const {
    const int key = static_cast<int>(config::kLoadoutOpenKey);

    // Send five discrete presses after inventory has settled.
    for (int i = 0; i < 5; ++i) {
        system::Win32Automation::key_press(key);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
}
void SwapModule::set_ports(const config::SwapProfile& profile, bool upload, bool download, bool value) {
    // Reference order: 3074 UL, 27k UL, then 3074 DL.
    if (upload && profile.ul_3074) {
        pve_.toggle_outbound(value);
    }
    if (upload && profile.ul_27k) {
        pvp_.toggle_outbound(value);
    }
    if (download && profile.dl_3074) {
        pve_.toggle_inbound(value);
    }
    if (download && profile.dl_27k) {
        pvp_.toggle_inbound(value);
    }
}

std::optional<std::pair<int, int>> SwapModule::resolve_coordinates(const config::SwapProfile& profile,
                                                                   int loadout,
                                                                   const CoordinateMap& defaults) const {
    if (loadout < 1) {
        return std::nullopt;
    }
    const auto slot = static_cast<std::size_t>(loadout - 1);
    if (slot < profile.loadout_x.size() && (profile.loadout_x[slot] != 0 || profile.loadout_y[slot] != 0)) {
        return std::pair<int, int>{profile.loadout_x[slot], profile.loadout_y[slot]};
    }
    const auto found = defaults.find(loadout);
    if (found != defaults.end()) {
        return found->second;
    }
    return std::nullopt;
}

std::vector<SwapModule::ClickTarget> SwapModule::click_targets(const config::SwapProfile& profile) const {
    const std::vector<int> loadouts = config::swap_click_order(profile);

    const auto defaults = loadout_coordinates();
    std::vector<ClickTarget> targets;
    targets.reserve(loadouts.size());
    for (std::size_t i = 0; i < loadouts.size(); ++i) {
        if (const auto coords = resolve_coordinates(profile, loadouts[i], defaults)) {
            targets.push_back(ClickTarget{loadouts[i], coords->first, coords->second, static_cast<int>(i)});
        }
    }
    return targets;
}

std::pair<int, int> SwapModule::game_size() const {
    return system::Win32Automation::primary_screen_size();
}

system::PixelRegion SwapModule::capture_slot(const ClickTarget& target) const {
    const int height = std::max(1, game_size().second);
    const int half = std::max(8, kSlotProbeHalf1080 * height / 1080);
    return system::Win32Automation::capture_region(target.x - half, target.y - half, half * 2 + 1, half * 2 + 1);
}

bool SwapModule::wait_for_hover(const ClickTarget& target, const system::PixelRegion& before) const {
    if (before.pixels.empty()) {
        return false;
    }
    const int height = std::max(1, game_size().second);
    std::vector<std::pair<int, int>> ring;
    for (int half = kHoverRingMin1080; half <= kHoverRingMax1080; half += kHoverRingStep1080) {
        append_ring(ring, target.x, target.y, half * height / 1080);
    }

    // Points that were already white before hovering (icon art, or the
    // border of a neighbouring hovered slot) can't signal anything.
    std::vector<std::pair<int, int>> candidates;
    candidates.reserve(ring.size());
    for (const auto& point : ring) {
        const auto color = before.at(point.first, point.second);
        if (color.has_value() && !is_border_white(*color)) {
            candidates.push_back(point);
        }
    }
    if (candidates.empty()) {
        return false;
    }

    const auto started = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - started < kHoverCap) {
        const auto now = capture_slot(target);
        int lit = 0;
        for (const auto& point : candidates) {
            const auto color = now.at(point.first, point.second);
            if (color.has_value() && is_border_white(*color)) {
                ++lit;
            }
        }
        if (lit >= 4) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

void SwapModule::confirm_blink(const ClickTarget& target, std::chrono::milliseconds recheck) const {
    const int height = std::max(1, game_size().second);
    const int half = std::max(4, kBlinkCoreHalf1080 * height / 1080);
    const int step = std::max(1, half / 3);

    const auto core_luma = [&](const system::PixelRegion& region) {
        long long total = 0;
        int count = 0;
        for (int dy = -half; dy <= half; dy += step) {
            for (int dx = -half; dx <= half; dx += step) {
                if (const auto color = region.at(target.x + dx, target.y + dy)) {
                    total += luminance(*color);
                    ++count;
                }
            }
        }
        return count > 0 ? static_cast<int>(total / count) : -1;
    };

    const int baseline = core_luma(capture_slot(target));
    if (baseline < 0) {
        return;
    }

    const auto interval = std::max(recheck, std::chrono::milliseconds(15));
    const auto started = std::chrono::steady_clock::now();
    auto last_click = started;
    while (std::chrono::steady_clock::now() - started < kBlinkCap) {
        const int luma = core_luma(capture_slot(target));
        if (luma >= 0 && luma - baseline >= kBlinkLumaJump) {
            return;
        }
        if (std::chrono::steady_clock::now() - last_click >= interval) {
            system::Win32Automation::left_click();
            last_click = std::chrono::steady_clock::now();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

bool SwapModule::wait_for_loadout_menu(int max_ms) const {
    using namespace std::chrono;
    const auto start = steady_clock::now();
    do {
        if (is_loadout_menu_open()) {
            return true;
        }
        std::this_thread::sleep_for(milliseconds(6));
    } while (duration_cast<milliseconds>(steady_clock::now() - start).count() < max_ms);
    return false;
}

bool SwapModule::is_inventory_open() const {
    const auto [width, height] = game_size();
    const int x = width / 2;
    int y1 = 1035;
    int y2 = 1038;

    if (height == 1440) {
        y1 = 1380;
        y2 = 1381;
    } else if (width == 1920 && height == 1200) {
        y1 = 1095;
        y2 = 1097;
    } else if (height != 1080 && height > 0) {
        // Unmapped resolution: the bar sits at the same fraction of height.
        y1 = 1035 * height / 1080;
        y2 = y1 + std::max(1, 3 * height / 1080);
    }

    const system::Rgb expected{224, 224, 224};
    const auto pixel1 = system::Win32Automation::pixel_color(x, y1);
    const auto pixel2 = system::Win32Automation::pixel_color(x, y2);
    return (pixel1 && color_close(*pixel1, expected, 16)) && !(pixel2 && color_close(*pixel2, expected, 16));
}

bool SwapModule::is_loadout_menu_open() const {
    const auto [width, height] = game_size();
    std::pair<int, int> coord{77, 104};
    if (width == 2560 && height == 1440) {
        coord = {102, 139};
    } else if (width == 2560 && height == 1080) {
        coord = {425, 1049};
    } else if (width == 1920 && height == 1200) {
        coord = {107, 1102};
    } else if (!(width == 1920 && height == 1080) && height > 0) {
        // Unmapped resolution: scale the 1080p point by height, keeping it
        // inside the centred 16:9 area on wider screens.
        const int inset = std::max(0, (width - height * 16 / 9) / 2);
        coord = {inset + 77 * height / 1080, 104 * height / 1080};
    }

    const auto pixel = system::Win32Automation::pixel_color(coord.first, coord.second);
    return pixel && color_close(*pixel, system::Rgb{224, 224, 224}, 16);
}


bool SwapModule::is_menu_gray(system::Rgb c) {
    // The bottom command bar is a flat, neutral dark grey (~RGB 46,49,53) that is
    // the same for every player. Match a low-saturation mid-dark grey: reject the
    // near-black orbit/space background (too dark), white prompt text (too
    // bright), and anything coloured like an emblem or the planet (too saturated).
    const int r = c.r;
    const int g = c.g;
    const int b = c.b;
    const int mx = std::max({r, g, b});
    const int mn = std::min({r, g, b});
    return mx >= 34 && mx <= 92 && (mx - mn) <= 24;
}

bool SwapModule::menu_bar_present() const {
    const auto [width, height] = game_size();
    if (width <= 0 || height <= 0) {
        return false;
    }

    // Sample the empty stretches of the bottom command bar by fraction of the
    // screen so it works at any resolution. The left portion of the bar is clean
    // grey; we avoid the centre ("W Vault" prompt) and the right cluster of key
    // prompts. On the orbit screen these points are near-black space.
    static const double xs[] = {0.10, 0.18, 0.26, 0.34, 0.42};
    static const double ys[] = {0.965, 0.982};
    std::vector<std::pair<int, int>> points;
    points.reserve(10);
    for (const double fy : ys) {
        for (const double fx : xs) {
            points.emplace_back(static_cast<int>(width * fx), static_cast<int>(height * fy));
        }
    }

    const auto samples = system::Win32Automation::sample_pixels(points);
    int gray = 0;
    for (const auto& sample : samples) {
        if (sample && is_menu_gray(*sample)) {
            ++gray;
        }
    }
    return gray >= static_cast<int>(points.size() + 1) / 2;  // majority
}

bool SwapModule::wait_for_menu(int max_ms) const {
    using namespace std::chrono;
    const auto start = steady_clock::now();
    do {
        if (menu_bar_present()) {
            return true;
        }
        std::this_thread::sleep_for(milliseconds(6));
    } while (duration_cast<milliseconds>(steady_clock::now() - start).count() < max_ms);
    return false;
}

SwapModule::CoordinateMap SwapModule::loadout_coordinates() const {
    const auto [width, height] = game_size();
    if (width == 2560 && height == 1440) {
        return {{1, {190, 450}}, {2, {320, 450}}, {3, {190, 570}}, {4, {320, 570}}, {5, {190, 690}}, {6, {320, 690}}, {7, {190, 810}}, {8, {320, 810}}, {9, {190, 950}}, {10, {320, 950}}, {11, {190, 1070}}, {12, {320, 1070}}};
    }
    if (width == 2560 && height == 1080) {
        return {{1, {460, 340}}, {2, {560, 340}}, {3, {460, 440}}, {4, {560, 440}}, {5, {460, 530}}, {6, {560, 530}}, {7, {460, 630}}, {8, {560, 630}}, {9, {460, 730}}, {10, {560, 730}}, {11, {460, 830}}, {12, {560, 830}}};
    }
    // 3840x2160 has no map of its own: it used the 1440p map doubled (1440p
    // to 2160p is x1.5), which put the bottom row at y=2140, on the screen's
    // edge. It now scales the 1080p map by 2 like other 16:9 sizes below.
    if (width == 1920 && height == 1200) {
        return {{1, {140, 450}}, {2, {240, 450}}, {3, {140, 560}}, {4, {240, 560}}, {5, {140, 650}}, {6, {240, 650}}, {7, {140, 750}}, {8, {240, 750}}, {9, {140, 850}}, {10, {240, 850}}, {11, {140, 950}}, {12, {240, 950}}};
    }
    if (width == 1680 && height == 1050) {
        return {{1, {125, 395}}, {2, {210, 395}}, {3, {125, 475}}, {4, {210, 475}}, {5, {125, 555}}, {6, {210, 555}}, {7, {125, 635}}, {8, {210, 635}}, {9, {125, 715}}, {10, {210, 715}}, {11, {125, 795}}, {12, {210, 795}}};
    }
    if (width == 1600 && height == 900) {
        return {{1, {116, 283}}, {2, {216, 283}}, {3, {116, 383}}, {4, {216, 383}}, {5, {116, 473}}, {6, {216, 473}}, {7, {116, 573}}, {8, {216, 573}}, {9, {116, 673}}, {10, {216, 673}}, {11, {116, 773}}, {12, {216, 773}}};
    }
    if (width == 1280 && height == 1024) {
        // 4, 8 and 12 are the right-hand column (x=160); they were the
        // left-hand slot's x, so they clicked 3, 7 and 11 instead.
        return {{1, {95, 520}}, {2, {160, 520}}, {3, {95, 590}}, {4, {160, 590}}, {5, {95, 660}}, {6, {160, 660}}, {7, {95, 720}}, {8, {160, 720}}, {9, {95, 785}}, {10, {160, 785}}, {11, {95, 823}}, {12, {160, 823}}};
    }
    if (width == 1280 && height == 720) {
        return {{1, {95, 225}}, {2, {160, 225}}, {3, {95, 285}}, {4, {160, 285}}, {5, {95, 345}}, {6, {160, 345}}, {7, {95, 405}}, {8, {160, 405}}, {9, {95, 475}}, {10, {160, 475}}, {11, {95, 535}}, {12, {160, 535}}};
    }
    if (width > 0 && height > 0 && !(width == 1920 && height == 1080)) {
        // Unmapped resolution: scale the nearest-aspect map. 16:10-or-taller
        // screens (e.g. 2304x1440) scale the 1920x1200 map by width; 16:9 and
        // wider scale the 1080p map by height, inset to the centred 16:9 area.
        CoordinateMap base;
        double scale = 1.0;
        int inset = 0;
        if (width * 10 <= height * 16) {
            base = {{1, {140, 450}}, {2, {240, 450}}, {3, {140, 560}}, {4, {240, 560}}, {5, {140, 650}}, {6, {240, 650}}, {7, {140, 750}}, {8, {240, 750}}, {9, {140, 850}}, {10, {240, 850}}, {11, {140, 950}}, {12, {240, 950}}};
            scale = width / 1920.0;
        } else {
            base = {{1, {140, 340}}, {2, {240, 340}}, {3, {140, 440}}, {4, {240, 440}}, {5, {140, 530}}, {6, {240, 530}}, {7, {140, 630}}, {8, {240, 630}}, {9, {140, 730}}, {10, {240, 730}}, {11, {140, 830}}, {12, {240, 830}}};
            scale = height / 1080.0;
            inset = std::max(0, (width - height * 16 / 9) / 2);
        }
        for (auto& [loadout, point] : base) {
            point = {inset + static_cast<int>(std::lround(point.first * scale)),
                     static_cast<int>(std::lround(point.second * scale))};
        }
        return base;
    }
    return {{1, {140, 340}}, {2, {240, 340}}, {3, {140, 440}}, {4, {240, 440}}, {5, {140, 530}}, {6, {240, 530}}, {7, {140, 630}}, {8, {240, 630}}, {9, {140, 730}}, {10, {240, 730}}, {11, {140, 830}}, {12, {240, 830}}};
}

bool SwapModule::color_close(system::Rgb actual, system::Rgb expected, int tolerance) {
    return std::abs(static_cast<int>(actual.r) - static_cast<int>(expected.r)) <= tolerance &&
           std::abs(static_cast<int>(actual.g) - static_cast<int>(expected.g)) <= tolerance &&
           std::abs(static_cast<int>(actual.b) - static_cast<int>(expected.b)) <= tolerance;
}

} // namespace vermillion::modules
