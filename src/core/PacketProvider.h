#pragma once

#include "core/Packet.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vermillion::modules {
class PacketModuleBase;
class PveModule;
}

namespace vermillion::core {

class IPacketTransmitter {
public:
    virtual ~IPacketTransmitter() = default;
    virtual bool transmit(Packet& packet) = 0;
};

class PacketProviderBase {
public:
    PacketProviderBase(std::string name, std::uint16_t port_start, std::uint16_t port_end, bool tcp);
    virtual ~PacketProviderBase() = default;

    [[nodiscard]] const std::string& name() const;
    [[nodiscard]] std::uint16_t port_start() const;
    [[nodiscard]] std::uint16_t port_end() const;
    [[nodiscard]] bool tcp() const;
    [[nodiscard]] bool enabled() const;

    void subscribe(modules::PacketModuleBase& module);
    void unsubscribe(modules::PacketModuleBase& module);
    void set_transmitter(IPacketTransmitter* transmitter);

    void receive(std::shared_ptr<Packet> packet);
    virtual bool allow_packet(Packet& packet);
    virtual void store_packet(const std::shared_ptr<Packet>& packet);
    virtual void send_packet(const std::shared_ptr<Packet>& packet, bool force = false);

    void delay_packet(const std::shared_ptr<Packet>& packet,
                      std::chrono::milliseconds delay = std::chrono::seconds(1),
                      bool add_from_latest = false,
                      bool same_direction = false);
    void clear_delay_queue(const std::string& address = {}, bool send_saved = false, int replay_delay_ms = 25);
    // clear_delay_queue in two halves, so a caller can pull a queue out now and
    // pace its replay on another thread.
    [[nodiscard]] std::vector<std::shared_ptr<Packet>> take_delay_queue(const std::string& address = {});
    void replay_packets(std::vector<std::shared_ptr<Packet>> packets, int replay_delay_ms = 25);
    // Removes and returns the queued packets `select` picks.
    [[nodiscard]] std::vector<std::shared_ptr<Packet>> take_delayed_if(
        const std::function<bool(const Packet&)>& select);
    // How many queued packets `select` picks; `latest_due` (optional) gets the
    // latest release time among them.
    [[nodiscard]] std::size_t count_delayed_if(const std::function<bool(const Packet&)>& select,
                                               TimePoint* latest_due = nullptr) const;
    void drain_due_delayed_packets();
    // Called for each packet the delay queue releases; return true to keep it
    // back (the override then owns the packet). Default: send it.
    virtual bool hold_released(const std::shared_ptr<Packet>& packet);

    [[nodiscard]] std::vector<std::shared_ptr<Packet>> connection_copy(const std::string& address) const;
    // Only the newest `count` packets of a connection: what the look-back
    // checks read, without copying the whole history per packet.
    [[nodiscard]] std::vector<std::shared_ptr<Packet>> connection_tail(const std::string& address,
                                                                       std::size_t count) const;
    [[nodiscard]] std::vector<std::string> connection_addresses() const;
    [[nodiscard]] std::size_t queue_size() const;
    [[nodiscard]] std::size_t delay_size() const;

    // Cumulative byte totals seen by this provider, split by direction. Updated
    // on the existing per-packet path (one relaxed atomic add), so reading these
    // and differencing over time gives a live UL/DL rate with no extra capture.
    [[nodiscard]] std::uint64_t bytes_inbound() const { return bytes_inbound_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t bytes_outbound() const { return bytes_outbound_.load(std::memory_order_relaxed); }
    // Cumulative bytes this provider has blocked (allow_packet returned false).
    // Seeded from config at startup so the total persists across sessions.
    [[nodiscard]] std::uint64_t bytes_blocked() const { return bytes_blocked_.load(std::memory_order_relaxed); }
    void set_bytes_blocked(std::uint64_t value) { bytes_blocked_.store(value, std::memory_order_relaxed); }

protected:
    std::string name_;
    std::uint16_t port_start_ = 0;
    std::uint16_t port_end_ = 0;
    bool tcp_ = false;
    int buffer_seconds_ = 5;

    std::atomic<std::uint64_t> bytes_inbound_{0};
    std::atomic<std::uint64_t> bytes_outbound_{0};
    std::atomic<std::uint64_t> bytes_blocked_{0};

    // Most packets the delay queue keeps; past it the oldest are evicted
    // (block-held first, see delay_packet).
    static constexpr std::size_t kDelayQueueMax = 2048;
    static constexpr std::size_t kDelayQueueTrim = 16;

    mutable std::mutex mutex_;
    // Total packets ever stored (what queue_size() reports). A plain counter so
    // we no longer retain a shared_ptr to every packet just to count them.
    std::atomic<std::size_t> queue_count_{0};
    std::unordered_map<std::string, std::vector<std::shared_ptr<Packet>>> connections_;
    // Deque: the queue is trimmed from the front once it is full.
    std::deque<std::shared_ptr<Packet>> delay_queue_;
    // Last sweep for connections that went quiet (see store_packet).
    TimePoint last_prune_ = TimePoint{};
    // When each "address + direction" last had a packet delayed; a delay that
    // follows within 10ms is chained 10ms after the previous one instead.
    std::unordered_map<std::string, TimePoint> last_delays_;
    std::vector<modules::PacketModuleBase*> subscribers_;
    // Read on every send from several threads while the backend sets it.
    std::atomic<IPacketTransmitter*> transmitter_{nullptr};
};

class XboxProvider final : public PacketProviderBase {
public:
    struct ResyncInfo {
        TimePoint last_start = TimePoint{};
        TimePoint last_end_inbound = TimePoint{};
        TimePoint last_end_outbound = TimePoint{};
        // Last packet seen for this server; idle entries are pruned.
        TimePoint last_seen = TimePoint{};
        // When the stall nudge last fired; it fires at most once per resync
        // (i.e. only while this is before last_start).
        TimePoint nudged_at = TimePoint{};

        [[nodiscard]] bool inbound_active() const;
        [[nodiscard]] bool outbound_active() const;
        [[nodiscard]] bool active() const;
    };

    XboxProvider();
    void set_pve_module(modules::PveModule* module);
    bool allow_packet(Packet& packet) override;
    // Experimental handshake kick (tuning.ini pve_untick_kick_handshake):
    // resends the newest outbound reconnect request of every server heard from
    // in the last 5s. Returns how many were sent.
    int resend_latest_reconnect_requests();
    void store_packet(const std::shared_ptr<Packet>& packet) override;
    [[nodiscard]] std::chrono::milliseconds instance_duration() const;

private:
    [[nodiscard]] bool resync_enabled() const;
    // The connection's packets from the last buffer_seconds_, newest 100 only.
    [[nodiscard]] std::vector<std::shared_ptr<Packet>> recent_packets(const std::string& address) const;

    modules::PveModule* pve_module_ = nullptr;
    std::unordered_map<std::string, ResyncInfo> resyncs_;
    TimePoint last_resync_prune_ = TimePoint{};

    // Timing log, observe-only (independent of the resync gate): per server,
    // whether each direction is mid sequence-restart and since when.
    struct ObservedServer {
        bool restarting[2] = {false, false};  // [0] inbound, [1] outbound
        TimePoint restart_at[2] = {};
    };
    std::mutex observed_mutex_;
    std::unordered_map<std::string, ObservedServer> observed_;
    void observe_for_timing(const Packet& packet);
    // Written by the receive / delay / replay threads, read by the overlay.
    mutable std::mutex instance_mutex_;
    TimePoint instance_started_ = TimePoint{};  // guarded by instance_mutex_
    TimePoint last_packet_ = TimePoint{};       // guarded by instance_mutex_
    mutable std::chrono::milliseconds last_duration_{0};
};

class PlayersProvider final : public PacketProviderBase {
public:
    PlayersProvider();
};

class Tcp7500Provider final : public PacketProviderBase {
public:
    Tcp7500Provider();
};

class Tcp30000Provider final : public PacketProviderBase {
public:
    Tcp30000Provider();
    void store_packet(const std::shared_ptr<Packet>& packet) override;
    [[nodiscard]] std::chrono::milliseconds instance_duration() const;
    [[nodiscard]] bool has_active_instance() const;
    // Monotonic counter that bumps once per NEW load: a bare SYN to a server
    // we were not already connected to (or any bare SYN right after an
    // intentional leave). Reconnects back to the same instance server do not
    // bump it, so consumers can key one-shot actions (auto load manipulation)
    // off generation changes instead of watching has_active_instance() flicker.
    [[nodiscard]] std::uint64_t instance_generation() const;
    // Reports whether the 30k block (freeze) is ticked.
    void set_freeze_active(std::function<bool()> active);
    // While the 30k block is ticked, a packet 30k Slow is letting go is moved
    // into the block's held cache instead of being sent, so the freeze isn't
    // leaked; the block's untick replays it. Returns true when it was kept.
    bool hold_if_frozen(const std::shared_ptr<Packet>& packet);
    bool hold_released(const std::shared_ptr<Packet>& packet) override;

private:
    std::function<bool()> freeze_active_;

    [[nodiscard]] double current_cutoff_seconds() const;
    // (Re)start the instance clock from this packet and bump the generation
    // when the packet signals a genuinely new load rather than a reconnect.
    void start_instance(const Packet& packet, TimePoint now);
    // True while we are inside the suppression window that follows an
    // intentional instance end. During this window only a fresh connection
    // (a bare SYN) is allowed to start a new instance.
    [[nodiscard]] bool in_post_end_suppression_window(TimePoint now) const;
    // Whether this packet is allowed to begin a new instance. Mirrors the
    // reference spec: a bare SYN always qualifies; outside the suppression
    // window a payload-bearing packet also qualifies.
    [[nodiscard]] bool is_valid_instance_start(const Packet& packet, TimePoint now) const;
    void end_instance();

    static constexpr double kSuppressionWindowSec = 8.0;
    static constexpr double kReconnectGracePeriodSec = 30.0;
    static constexpr double kReconnectNormalPeriodSec = 10.0;

    // Timing log: the Reconnect press already reported as reconnected (new
    // connection seen), and whether its first instance data is still awaited.
    std::atomic<long long> reconnect_logged_{0};
    std::atomic<bool> reconnect_awaiting_data_{false};

    // Guards the instance tracking below: store_packet runs on the receive,
    // delay and replay threads, instance_duration() on the overlay's. The
    // private helpers above expect it held.
    mutable std::mutex instance_mutex_;

    TimePoint last_rst_detected_ = TimePoint{};
    TimePoint last_100_outbound_ = TimePoint{};
    TimePoint last_packet_ = TimePoint{};
    TimePoint instance_start_ = TimePoint{};
    TimePoint last_intentional_end_ = TimePoint{};
    // Remote "ip:port" of the connection that started the current instance.
    // Deliberately survives end_instance() so a follow-up SYN back to the same
    // server reads as a reconnect, not a new load.
    std::string instance_address_;
    std::atomic<std::uint64_t> instance_generation_{0};
};

} // namespace vermillion::core
