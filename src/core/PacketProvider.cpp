#include "core/PacketProvider.h"

#include "log/PacketLog.h"
#include "core/TcpReordering.h"
#include "core/Tuning.h"
#include "modules/Modules.h"
#include "system/Win32Automation.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <iterator>
#include <numeric>
#include <optional>
#include <thread>

namespace vermillion::core {

namespace {

// Per-connection packet history is retained for the modules' look-back logic
// (reconnect detection, resync, readonly checks). The deepest live look-back is
// 100 packets, so keeping the most recent 512 leaves a 5x margin while
// bounding memory over a long session; trim in batches once it reaches 2x that.
constexpr std::size_t kConnectionHistoryMax = 512;
constexpr std::size_t kConnectionHistoryTrimAt = kConnectionHistoryMax * 2;
// Connections with no packet for this long are dropped from the history (and
// their delay bookkeeping), so a long session with many short-lived peers
// doesn't keep every one of them in memory. Far beyond every look-back
// window (5s / 20s) and the 27k untick replay check (5s).
constexpr auto kIdleConnectionAge = std::chrono::seconds(120);
constexpr auto kPruneEvery = std::chrono::seconds(10);
// Most subscribers a provider has; the per-packet snapshot fits on the stack.
constexpr std::size_t kInlineSubscribers = 16;

// Bumped by delay_packet on the calling thread. receive() compares it around
// allow_packet: a blocked packet a module handed to the delay queue will be
// sent by the queue, so it must not also go into the TCP held cache (where a
// later 30k / 7500 untick would replay it early or a second time).
thread_local std::uint64_t t_delay_count = 0;

// When a packet really arrived. created_at moves with delays and replays.
TimePoint arrival_time(const Packet& packet) {
    return packet.captured_at != TimePoint{} ? packet.captured_at : packet.created_at;
}

// " (+N ms after untick)" for the timing log, empty before the first untick.
std::string since_untick() {
    const long long at = tuning::last_pve_untick_ms();
    if (at == 0) {
        return {};
    }
    return " (+" + std::to_string(tuning::now_ms() - at) + " ms after untick)";
}

// " (+N ms after Reconnect, +M ms after untick)", each part only within a
// minute of that event.
std::string since_marks() {
    std::string out;
    const long long now = tuning::now_ms();
    const auto add = [&](long long at, const char* what) {
        if (at != 0 && now - at <= 60000) {
            out += out.empty() ? " (+" : ", +";
            out += std::to_string(now - at) + " ms after " + what;
        }
    };
    add(tuning::last_reconnect_ms(), "Reconnect");
    add(tuning::last_pve_untick_ms(), "untick");
    return out.empty() ? out : out + ")";
}

std::string ms_between(TimePoint from, TimePoint to) {
    return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count());
}

template <typename Duration>
bool elapsed_more_than(TimePoint from, Duration duration) {
    if (from == TimePoint{}) {
        return true;
    }
    return Clock::now() - from > duration;
}

} // namespace

PacketProviderBase::PacketProviderBase(std::string provider_name, std::uint16_t provider_port_start, std::uint16_t provider_port_end, bool is_tcp)
    : name_(std::move(provider_name)),
      port_start_(provider_port_start),
      port_end_(provider_port_end),
      tcp_(is_tcp) {}

const std::string& PacketProviderBase::name() const {
    return name_;
}

std::uint16_t PacketProviderBase::port_start() const {
    return port_start_;
}

std::uint16_t PacketProviderBase::port_end() const {
    return port_end_;
}

bool PacketProviderBase::tcp() const {
    return tcp_;
}

bool PacketProviderBase::enabled() const {
    std::scoped_lock lock(mutex_);
    return !subscribers_.empty();
}

void PacketProviderBase::subscribe(modules::PacketModuleBase& module) {
    std::scoped_lock lock(mutex_);
    if (std::find(subscribers_.begin(), subscribers_.end(), &module) == subscribers_.end()) {
        subscribers_.push_back(&module);
    }
}

void PacketProviderBase::unsubscribe(modules::PacketModuleBase& module) {
    std::scoped_lock lock(mutex_);
    subscribers_.erase(std::remove(subscribers_.begin(), subscribers_.end(), &module), subscribers_.end());
}

void PacketProviderBase::set_transmitter(IPacketTransmitter* transmitter) {
    std::scoped_lock lock(mutex_);
    transmitter_ = transmitter;
}

void PacketProviderBase::receive(std::shared_ptr<Packet> packet) {
    if (!packet) {
        return;
    }

    packet->source_provider = this;
    packet->created_at = Clock::now();
    if (packet->captured_at == TimePoint{}) {
        packet->captured_at = packet->created_at;
    }
    if (!packet->has_divert_address) {
        packet->direction = packet->source.port >= port_start_ && packet->source.port <= port_end_
                                ? Direction::Inbound
                                : Direction::Outbound;
        packet->refresh_remote_address();
    }

    // Tally traffic for the overlay's network monitor. Cheap: we already hold
    // the packet here, so this is a single relaxed add on the hot path.
    if (packet->outbound()) {
        bytes_outbound_.fetch_add(packet->length(), std::memory_order_relaxed);
    } else {
        bytes_inbound_.fetch_add(packet->length(), std::memory_order_relaxed);
    }

    store_packet(packet);

    const auto delays_before = t_delay_count;
    const bool allowed = allow_packet(*packet);
    if (allowed) {
        send_packet(packet);
    } else {
        packet_log::record(name_, *packet, allowed);
        bytes_blocked_.fetch_add(packet->length(), std::memory_order_relaxed);
        if (tcp_ && t_delay_count == delays_before) {
            TcpReordering::on_block(packet);
        }
    }
}

bool PacketProviderBase::allow_packet(Packet& packet) {
    // Snapshot the subscribers onto the stack (no heap allocation per packet),
    // then run them without holding the lock.
    std::array<modules::PacketModuleBase*, kInlineSubscribers> inline_subscribers{};
    std::vector<modules::PacketModuleBase*> overflow;
    std::size_t count = 0;
    {
        std::scoped_lock lock(mutex_);
        count = subscribers_.size();
        if (count <= inline_subscribers.size()) {
            std::copy(subscribers_.begin(), subscribers_.end(), inline_subscribers.begin());
        } else {
            overflow = subscribers_;
        }
    }

    auto* const* list = overflow.empty() ? inline_subscribers.data() : overflow.data();
    for (std::size_t i = 0; i < count; ++i) {
        if (list[i] && !list[i]->allow_packet(packet)) {
            return false;
        }
    }

    return true;
}

void PacketProviderBase::store_packet(const std::shared_ptr<Packet>& packet) {
    if (!packet) {
        return;
    }

    queue_count_.fetch_add(1, std::memory_order_relaxed);

    {
        std::scoped_lock lock(mutex_);
        auto& history = connections_[packet->remote_address()];
        history.push_back(packet);
        // Bound the per-connection history so a multi-hour session can't grow
        // without limit (the high-rate 3074 flow would otherwise retain every
        // packet for the whole session). Trimming in batches keeps the retained
        // tail far deeper than any consumer reads, so behavior is unchanged.
        if (history.size() > kConnectionHistoryTrimAt) {
            history.erase(history.begin(), history.end() - static_cast<std::ptrdiff_t>(kConnectionHistoryMax));
        }

        // Now and then, forget connections that have gone quiet.
        const auto now = Clock::now();
        if (now - last_prune_ > kPruneEvery) {
            last_prune_ = now;
            const auto cutoff = now - kIdleConnectionAge;
            // The newest connection always stays, however quiet: Reconnect
            // falls back to it when nothing has been seen for a while.
            const std::vector<std::shared_ptr<Packet>>* newest = nullptr;
            for (const auto& [address, packets] : connections_) {
                if (!packets.empty() && (newest == nullptr || packets.back()->created_at > newest->back()->created_at)) {
                    newest = &packets;
                }
            }
            for (auto it = connections_.begin(); it != connections_.end();) {
                if (&it->second != newest && (it->second.empty() || it->second.back()->created_at < cutoff)) {
                    it = connections_.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = last_delays_.begin(); it != last_delays_.end();) {
                it = it->second < cutoff ? last_delays_.erase(it) : std::next(it);
            }
        }
    }

    if (tcp_) {
        TcpReordering::on_new_packet(*packet);
    }
}

void PacketProviderBase::send_packet(const std::shared_ptr<Packet>& packet, bool force) {
    if (!packet) {
        return;
    }

    // Claim the packet: of two threads sending the same held packet (say the
    // receive thread's resync and a Reinject press) only one sends it.
    const bool was_sent = packet->is_sent.exchange(true);
    if (!force && was_sent) {
        return;
    }

    if (tcp_) {
        TcpReordering::on_pass(*packet);
    }

    // transmit() writes seq/ack into the raw bytes right before checksumming.
    auto* const transmitter = transmitter_.load();
    if (transmitter && !packet->raw_packet.empty()) {
        if (!transmitter->transmit(*packet)) {
            packet->is_sent = was_sent;  // not sent after all
            return;
        }
    }

    packet->is_saved = false;
    packet->delayed = false;
}

void PacketProviderBase::delay_packet(const std::shared_ptr<Packet>& packet,
                                      std::chrono::milliseconds delay,
                                      bool add_from_latest,
                                      bool same_direction) {
    if (!packet) {
        return;
    }

    // Every caller hands over a fresh clone it no longer uses; only copy the
    // packet when someone else still holds it.
    auto clone = packet.use_count() == 1 ? packet : packet->clone();
    clone->delayed = true;
    ++t_delay_count;

    std::size_t evicted = 0;
    {
        std::scoped_lock lock(mutex_);

        if (delay_queue_.size() > kDelayQueueMax) {
            // Full: evict the oldest block-held packets first (the untick
            // backlog slice would drop those anyway), so Slow packets, which
            // are promised a release, survive a long block on the same port.
            // The queue is in arrival order and block-held packets sit at the
            // front, so the scan normally stops early.
            std::size_t block_held = 0;
            for (const auto& queued : delay_queue_) {
                if (queued->block_held && ++block_held == kDelayQueueTrim) {
                    break;
                }
            }
            if (block_held > 0) {
                std::size_t removed = 0;
                delay_queue_.erase(std::remove_if(delay_queue_.begin(), delay_queue_.end(),
                                                  [&](const std::shared_ptr<Packet>& queued) {
                                                      if (removed < block_held && queued->block_held) {
                                                          ++removed;
                                                          return true;
                                                      }
                                                      return false;
                                                  }),
                                   delay_queue_.end());
            }
            const std::size_t rest = kDelayQueueTrim - block_held;
            delay_queue_.erase(delay_queue_.begin(), delay_queue_.begin() + static_cast<std::ptrdiff_t>(rest));
            evicted = kDelayQueueTrim;
        }

        const auto now = Clock::now();
        const auto delay_key = packet->remote_address() + (packet->inbound() ? "1" : "0");
        if (add_from_latest) {
            // Queue behind the most recently queued packet of this connection
            // (and direction); a burst arriving within 10ms of the previous
            // delay is spaced 10ms apart rather than by the full delay.
            std::shared_ptr<Packet> latest;
            for (auto it = delay_queue_.rbegin(); it != delay_queue_.rend(); ++it) {
                const auto& candidate = *it;
                if (candidate->remote_address() != packet->remote_address()) {
                    continue;
                }
                if (same_direction && candidate->direction != packet->direction) {
                    continue;
                }
                latest = candidate;
                break;
            }
            const auto found = last_delays_.find(delay_key);
            if (found != last_delays_.end() && now - found->second < std::chrono::milliseconds(10)) {
                delay = std::chrono::milliseconds(10);
            }
            clone->created_at = (latest ? latest->created_at : clone->created_at) + delay;
        } else {
            clone->created_at += delay;
        }

        last_delays_[delay_key] = now;
        delay_queue_.push_back(clone);
    }

    if (evicted != 0 && tuning::timing_enabled()) {
        tuning::log_timing(name_ + " delay queue full (" + std::to_string(kDelayQueueMax) + "): dropped " +
                           std::to_string(evicted) + " oldest held packets");
    }
}

void PacketProviderBase::clear_delay_queue(const std::string& address, bool send_saved, int replay_delay_ms) {
    auto selected = take_delay_queue(address);
    if (send_saved) {
        replay_packets(std::move(selected), replay_delay_ms);
    }
}

std::vector<std::shared_ptr<Packet>> PacketProviderBase::take_delay_queue(const std::string& address) {
    std::vector<std::shared_ptr<Packet>> selected;
    std::scoped_lock lock(mutex_);
    auto selected_for_address = [&](const std::shared_ptr<Packet>& packet) {
        return address.empty() || packet->remote_address() == address;
    };

    for (const auto& packet : delay_queue_) {
        if (selected_for_address(packet)) {
            selected.push_back(packet);
        }
    }

    delay_queue_.erase(
        std::remove_if(delay_queue_.begin(), delay_queue_.end(), selected_for_address),
        delay_queue_.end());
    return selected;
}

std::vector<std::shared_ptr<Packet>> PacketProviderBase::take_delayed_if(
    const std::function<bool(const Packet&)>& select) {
    std::vector<std::shared_ptr<Packet>> taken;
    std::scoped_lock lock(mutex_);
    for (const auto& packet : delay_queue_) {
        if (select(*packet)) {
            taken.push_back(packet);
        }
    }
    delay_queue_.erase(std::remove_if(delay_queue_.begin(), delay_queue_.end(),
                                      [&](const auto& packet) { return select(*packet); }),
                       delay_queue_.end());
    return taken;
}

std::size_t PacketProviderBase::count_delayed_if(const std::function<bool(const Packet&)>& select,
                                                 TimePoint* latest_due) const {
    std::size_t count = 0;
    TimePoint latest{};
    std::scoped_lock lock(mutex_);
    for (const auto& packet : delay_queue_) {
        if (select(*packet)) {
            ++count;
            latest = std::max(latest, packet->created_at);
        }
    }
    if (latest_due != nullptr) {
        *latest_due = latest;
    }
    return count;
}

void PacketProviderBase::replay_packets(std::vector<std::shared_ptr<Packet>> packets, int replay_delay_ms) {
    // Arrival order, not release order: a block-held packet is due 35s after
    // capture and a Slow one about 1s after, so sorting by release time sent
    // newer Slow packets ahead of older block-held ones.
    std::stable_sort(packets.begin(), packets.end(), [](const auto& lhs, const auto& rhs) {
        return arrival_time(*lhs) < arrival_time(*rhs);
    });

    // A spaced replay (27K buffer release: 10 ms apart) needs 1 ms timers, or
    // Windows stretches each gap to ~15.6 ms (and only got it right when the
    // FPS cap or a swap happened to be raising the timer at the same time).
    std::optional<system::HighResolutionTimer> precise_gaps;
    if (replay_delay_ms > 0 && packets.size() > 1) {
        precise_gaps.emplace();
    }
    for (auto& packet : packets) {
        packet->created_at = Clock::now();
        store_packet(packet);
        send_packet(packet, true);
        if (replay_delay_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(replay_delay_ms));
        }
    }
}

void PacketProviderBase::drain_due_delayed_packets() {
    std::vector<std::shared_ptr<Packet>> due;
    const auto now = Clock::now();
    {
        std::scoped_lock lock(mutex_);
        for (const auto& packet : delay_queue_) {
            if (packet->created_at <= now) {
                due.push_back(packet);
            }
        }

        delay_queue_.erase(
            std::remove_if(delay_queue_.begin(), delay_queue_.end(), [&](const auto& packet) {
                return packet->created_at <= now;
            }),
            delay_queue_.end());
    }

    // Release oldest-due first, as the reference DelayPoll does.
    std::stable_sort(due.begin(), due.end(), [](const auto& lhs, const auto& rhs) {
        return lhs->created_at < rhs->created_at;
    });
    for (auto& packet : due) {
        if (hold_released(packet)) {
            continue;
        }
        store_packet(packet);
        send_packet(packet);
    }
}

bool PacketProviderBase::hold_released(const std::shared_ptr<Packet>& /*packet*/) {
    return false;
}

std::vector<std::shared_ptr<Packet>> PacketProviderBase::connection_copy(const std::string& address) const {
    std::scoped_lock lock(mutex_);
    const auto found = connections_.find(address);
    if (found == connections_.end()) {
        return {};
    }
    return found->second;
}

std::vector<std::shared_ptr<Packet>> PacketProviderBase::connection_tail(const std::string& address,
                                                                         std::size_t count) const {
    std::scoped_lock lock(mutex_);
    const auto found = connections_.find(address);
    if (found == connections_.end()) {
        return {};
    }
    const auto& history = found->second;
    const auto first = history.size() > count ? history.end() - static_cast<std::ptrdiff_t>(count) : history.begin();
    return std::vector<std::shared_ptr<Packet>>(first, history.end());
}

std::vector<std::string> PacketProviderBase::connection_addresses() const {
    std::vector<std::string> values;
    std::scoped_lock lock(mutex_);
    values.reserve(connections_.size());
    for (const auto& [address, packets] : connections_) {
        (void)packets;
        values.push_back(address);
    }
    return values;
}

std::size_t PacketProviderBase::queue_size() const {
    return queue_count_.load(std::memory_order_relaxed);
}

std::size_t PacketProviderBase::delay_size() const {
    std::scoped_lock lock(mutex_);
    return delay_queue_.size();
}

bool XboxProvider::ResyncInfo::inbound_active() const {
    return last_end_inbound < last_start;
}

bool XboxProvider::ResyncInfo::outbound_active() const {
    return last_end_outbound < last_start;
}

bool XboxProvider::ResyncInfo::active() const {
    return inbound_active() || outbound_active();
}

XboxProvider::XboxProvider()
    : PacketProviderBase("Xbox", 3074, 3074, false) {}

void XboxProvider::set_pve_module(modules::PveModule* module) {
    pve_module_ = module;
}

bool XboxProvider::resync_enabled() const {
    const auto module_wants = [](const modules::PveModule* module) {
        return module && (module->auto_resync() || module->slow_inbound() || module->slow_outbound());
    };
    return module_wants(pve_module_);
}

std::vector<std::shared_ptr<Packet>> XboxProvider::recent_packets(const std::string& address) const {
    // The reference keeps only the last BufferSeconds of each connection and
    // reads its newest 100 packets; mirror both limits.
    // 400 newest is far more than 100 within the window ever needs; copying
    // the whole history here ran on every packet during a resync.
    auto connection = connection_tail(address, 400);
    const auto cutoff = Clock::now() - std::chrono::seconds(buffer_seconds_);
    connection.erase(
        std::remove_if(connection.begin(), connection.end(), [&](const auto& candidate) {
            return candidate->created_at < cutoff;
        }),
        connection.end());
    if (connection.size() > 100) {
        connection.erase(connection.begin(), connection.end() - 100);
    }
    return connection;
}

bool XboxProvider::allow_packet(Packet& packet) {
    const auto id = packet.pve_id();
    if (!id.has_value()) {
        return true;
    }

    // Forget servers not heard from for a while (same ages as the history).
    const auto now = packet.created_at;
    if (now - last_resync_prune_ > kPruneEvery) {
        last_resync_prune_ = now;
        const auto cutoff = now - kIdleConnectionAge;
        for (auto it = resyncs_.begin(); it != resyncs_.end();) {
            // A resync left open on a server gone quiet for this long can't
            // finish (the look-back only reads the last few seconds).
            it = it->second.last_seen < cutoff ? resyncs_.erase(it) : std::next(it);
        }
    }

    auto& resync = resyncs_[packet.remote_address()];
    resync.last_seen = now;
    const bool pve_resync_enabled = resync_enabled();

    if (*id < 4 && !resync.active() && pve_resync_enabled) {
        resync.last_start = Clock::now();
        if (tuning::timing_enabled()) {
            tuning::log_timing("3074 resync start " + packet.remote_address() + since_untick());
        }
    }

    if ((packet.inbound() && resync.inbound_active()) || (packet.outbound() && resync.outbound_active())) {
        auto source = recent_packets(packet.remote_address());
        source.erase(
            std::remove_if(source.begin(), source.end(), [&](const auto& candidate) {
                return candidate->created_at < resync.last_start;
            }),
            source.end());

        if (packet.inbound() && resync.inbound_active()) {
            std::vector<std::shared_ptr<Packet>> inbound;
            std::copy_if(source.begin(), source.end(), std::back_inserter(inbound), [](const auto& candidate) {
                return candidate->inbound();
            });

            if (*id < 5) {
                return true;
            }

            if (*id > 40 &&
                (packet.length() == 233 || std::none_of(source.begin(), source.end(), [](const auto& p) { return p->length() == 233; })) &&
                packet.created_at - resync.last_start < std::chrono::milliseconds(tuning::pve_resync_filter_ms())) {
                return packet.length() == 42 || packet.length() == 128 || packet.length() == 136 || packet.length() == 233;
            }

            if (packet.length() == 1258) {
                return true;
            }

            if (inbound.size() > 1) {
                // Inbound resync stalled on small packets: push out the first
                // held outbound packet to get it moving again. Once per resync
                // (it used to fire on every small packet while stalled), and
                // never while 3074 UL / UL Slow is ticked: those hold outbound
                // on purpose, so sending one would leak the hold.
                if (!resync.outbound_active() && resync.nudged_at < resync.last_start && inbound.size() > 2 &&
                    packet.created_at - resync.last_start > std::chrono::milliseconds(tuning::pve_resync_stall_ms()) &&
                    std::all_of(inbound.end() - 3, inbound.end(), [](const auto& p) { return p->length() < 52; })) {
                    resync.nudged_at = packet.created_at;
                    const bool ul_held = pve_module_ && (pve_module_->outbound() || pve_module_->slow_outbound());
                    std::string outcome;
                    if (ul_held) {
                        outcome = "skipped (UL ticked)";
                    } else {
                        const auto unsent = std::find_if(source.begin(), source.end(), [](const auto& p) {
                            return p->outbound() && !p->is_sent;
                        });
                        if (unsent != source.end()) {
                            send_packet(*unsent);
                            outcome = "sent a held " + std::to_string((*unsent)->length()) + " byte packet";
                        } else {
                            outcome = "nothing held to send";
                        }
                    }
                    if (tuning::timing_enabled()) {
                        tuning::log_timing("3074 resync stall nudge " + packet.remote_address() + " after " +
                                           ms_between(resync.last_start, packet.created_at) + " ms: " + outcome +
                                           since_untick());
                    }
                }
                if (inbound[inbound.size() - 2]->length() != 1258 && packet.is_pve_service()) {
                    return true;
                }
            }

            resync.last_end_inbound = packet.created_at;
            if (tuning::timing_enabled()) {
                tuning::log_timing("3074 resync done inbound " + packet.remote_address() + " after " +
                                   ms_between(resync.last_start, packet.created_at) + " ms" + since_untick());
            }
            clear_delay_queue(packet.remote_address());
            return true;
        }

        if (packet.outbound() && resync.outbound_active()) {
            if (*id < 5 || packet.is_pve_questionable_reconnect_request() || packet.is_pve_service() || packet.length() == 1258) {
                return true;
            }

            resync.last_end_outbound = packet.created_at;
            if (tuning::timing_enabled()) {
                tuning::log_timing("3074 resync done outbound " + packet.remote_address() + " after " +
                                   ms_between(resync.last_start, packet.created_at) + " ms" + since_untick());
            }
            clear_delay_queue(packet.remote_address());
            return true;
        }
    } else if (pve_resync_enabled && packet.is_pve_reconnect_request()) {
        const auto connection = recent_packets(packet.remote_address());
        std::vector<std::shared_ptr<Packet>> same_direction;
        std::copy_if(connection.begin(), connection.end(), std::back_inserter(same_direction), [&](const auto& candidate) {
            return candidate->direction == packet.direction;
        });

        if (same_direction.size() > 1) {
            const auto& previous = same_direction[same_direction.size() - 2];
            if (previous->is_pve_reconnect_request() && previous->length() != packet.length()) {
                if (!previous->is_sent) {
                    send_packet(previous);
                }
                resync.last_start = Clock::now();
                if (tuning::timing_enabled()) {
                    tuning::log_timing("3074 resync start (reconnect request) " + packet.remote_address() +
                                       since_untick());
                }
                return true;
            }
        }
    }

    return PacketProviderBase::allow_packet(packet);
}

int XboxProvider::resend_latest_reconnect_requests() {
    int sent = 0;
    const auto recent_cutoff = Clock::now() - std::chrono::seconds(5);
    for (const auto& address : connection_addresses()) {
        const auto tail = connection_tail(address, 100);
        if (tail.empty() || tail.back()->created_at < recent_cutoff) {
            continue;  // not a live server
        }
        for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
            const auto& candidate = *it;
            if (candidate->outbound() && candidate->is_pve_reconnect_request() && !candidate->raw_packet.empty()) {
                auto copy = candidate->clone();
                copy->delayed = false;
                copy->created_at = Clock::now();
                store_packet(copy);
                send_packet(copy, true);
                ++sent;
                break;
            }
        }
    }
    return sent;
}

void XboxProvider::observe_for_timing(const Packet& packet) {
    const auto id = packet.pve_id();
    if (!id.has_value()) {
        return;
    }
    const int dir = packet.inbound() ? 0 : 1;
    const char* dir_name = dir == 0 ? "inbound" : "outbound";
    const auto now = Clock::now();
    std::string line;
    {
        std::scoped_lock lock(observed_mutex_);
        if (observed_.size() > 64) {
            observed_.clear();  // bounded; servers seen long ago don't matter
        }
        const auto [it, is_new] = observed_.try_emplace(packet.remote_address());
        auto& server = it->second;
        if (is_new) {
            line = "observed 3074: first packet from " + packet.remote_address() + since_marks();
        }
        if (*id < 4 && !server.restarting[dir]) {
            server.restarting[dir] = true;
            server.restart_at[dir] = now;
            if (!is_new) {
                line = std::string("observed 3074: ") + dir_name + " sequence restart " + packet.remote_address() +
                       since_marks();
            }
        } else if (server.restarting[dir] && *id >= 5 && !packet.is_pve_reconnect_request() &&
                   !packet.is_pve_service() && packet.length() != 1258) {
            server.restarting[dir] = false;
            line = std::string("observed 3074: ") + dir_name + " regular traffic " + packet.remote_address() + " " +
                   ms_between(server.restart_at[dir], now) + " ms after its restart" + since_marks();
        }
    }
    if (!line.empty()) {
        tuning::log_timing(line);
    }
}

void XboxProvider::store_packet(const std::shared_ptr<Packet>& packet) {
    PacketProviderBase::store_packet(packet);
    if (!packet->delayed && tuning::timing_enabled()) {
        observe_for_timing(*packet);
    }

    const auto now = Clock::now();
    std::scoped_lock lock(instance_mutex_);
    if (last_packet_ == TimePoint{} || now - last_packet_ > std::chrono::seconds(10)) {
        instance_started_ = now;
    }
    last_packet_ = now;
}

std::chrono::milliseconds XboxProvider::instance_duration() const {
    std::scoped_lock lock(instance_mutex_);
    if (last_packet_ == TimePoint{} || elapsed_more_than(last_packet_, std::chrono::seconds(10))) {
        return std::chrono::milliseconds(0);
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - instance_started_);
}

PlayersProvider::PlayersProvider()
    : PacketProviderBase("Players", 27015, 27205, false) {}

Tcp7500Provider::Tcp7500Provider()
    : PacketProviderBase("7500", 7500, 7509, true) {}

Tcp30000Provider::Tcp30000Provider()
    : PacketProviderBase("30000", 30000, 30009, true) {
    buffer_seconds_ = 20;
}

void Tcp30000Provider::store_packet(const std::shared_ptr<Packet>& packet) {
    PacketProviderBase::store_packet(packet);

    // Delay-queue clones re-enter here when they drain, six seconds stale by
    // then. Letting them drive the instance clock can resurrect an instance
    // that already ended (a drained payload packet counts as a valid start),
    // so only live captures feed the tracking below.
    if (packet->delayed) {
        return;
    }

    const auto now = Clock::now();
    std::scoped_lock lock(instance_mutex_);

    // Timing log: how long after a Reconnect press the game opens its new
    // instance connection, and when instance data flows again.
    if (tuning::timing_enabled()) {
        const long long pressed = tuning::last_reconnect_ms();
        const long long since = tuning::now_ms() - pressed;
        if (pressed != 0 && since <= 60000) {
            const bool syn = has_flag(packet->flags, TcpFlag::Syn) && !has_flag(packet->flags, TcpFlag::Ack);
            if (syn && packet->outbound() && reconnect_logged_.exchange(pressed) != pressed) {
                tuning::log_timing("Reconnect: game opened a new 30k connection " + std::to_string(since) +
                                   " ms after the press");
                reconnect_awaiting_data_ = true;
            } else if (packet->inbound() && !packet->payload.empty() && reconnect_awaiting_data_.exchange(false)) {
                tuning::log_timing("Reconnect: first instance data " + std::to_string(since) + " ms after the press");
            }
        }
    }

    if (packet->outbound() && packet->length() == 100) {
        last_100_outbound_ = now;
    }

    if (has_flag(packet->flags, TcpFlag::Rst)) {
        last_rst_detected_ = now;
        const bool intentional = packet->outbound() && last_100_outbound_ != TimePoint{} &&
                                 now - last_100_outbound_ <= std::chrono::seconds(1);
        if (intentional) {
            end_instance();
            // Open the suppression window so leaked protection packets that
            // dribble in after the reset can't immediately restart the timer.
            last_intentional_end_ = now;
        }
        return;
    }

    if (packet->inbound() && has_flag(packet->flags, TcpFlag::Fin)) {
        end_instance();
        return;
    }

    // Decide whether this packet may begin (or restart) an instance. A bare
    // SYN always qualifies; outside the post-end suppression window a payload
    // packet does too. Inside that window only a bare SYN counts, so stray
    // payload packets leaking in after an intentional end stay suppressed.
    const bool valid_start = is_valid_instance_start(*packet, now);

    if (last_packet_ == TimePoint{}) {
        if (valid_start) {
            start_instance(*packet, now);
        }
        return;
    }

    const auto gap = std::chrono::duration<double>(now - last_packet_).count();
    if (gap > current_cutoff_seconds()) {
        if (valid_start) {
            start_instance(*packet, now);
        }
        return;
    }

    // A bare SYN aimed at a server we are not already connected to, while the
    // old instance still looks alive, means we missed the teardown (a plain
    // RST teardown keeps the 30s grace refreshed right through a transition):
    // treat it as the boundary of the next load instead of ignoring it.
    const bool bare_syn = has_flag(packet->flags, TcpFlag::Syn) && !has_flag(packet->flags, TcpFlag::Ack);
    if (bare_syn && packet->outbound() && packet->remote_address() != instance_address_) {
        start_instance(*packet, now);
        return;
    }

    // Within an active instance, only payload advances the timer (unchanged
    // behaviour: bare control packets do not keep an instance alive).
    if (!packet->payload.empty()) {
        last_packet_ = now;
    }
}

void Tcp30000Provider::start_instance(const Packet& packet, TimePoint now) {
    const bool bare_syn = has_flag(packet.flags, TcpFlag::Syn) && !has_flag(packet.flags, TcpFlag::Ack);
    const auto address = packet.remote_address();
    // A bare SYN to a brand-new server is the next load. A SYN back to the
    // same server is the game reconnecting to the instance it was already in
    // (Reconnect module, error recovery) — unless the player intentionally
    // left the activity first, in which case even a same-server SYN is a new
    // load. Payload-based starts (e.g. the app launching mid-activity) never
    // count as a new load.
    const bool new_load = bare_syn && packet.outbound() &&
                          (address != instance_address_ || in_post_end_suppression_window(now));
    instance_start_ = now;
    last_packet_ = now;
    instance_address_ = address;
    if (new_load) {
        instance_generation_.fetch_add(1, std::memory_order_relaxed);
    }
}

std::uint64_t Tcp30000Provider::instance_generation() const {
    return instance_generation_.load(std::memory_order_relaxed);
}

void Tcp30000Provider::set_freeze_active(std::function<bool()> active) {
    freeze_active_ = std::move(active);
}

bool Tcp30000Provider::hold_if_frozen(const std::shared_ptr<Packet>& packet) {
    // Only what the block itself would hold: inbound, not its 73 bypass, and
    // with a sequence number so the replay can order it.
    if (!packet || !packet->instance_slow_held || !packet->inbound() || packet->length() == 73 ||
        !packet->seq_num.has_value() || !freeze_active_) {
        return false;
    }
    // Checked and cached under the cache lock; the block's untick flips its
    // state under the same lock, so a packet can't slip in after its replay.
    const auto guard = TcpReordering::lock();
    if (!freeze_active_()) {
        return false;
    }
    TcpReordering::on_block(packet);
    return true;
}

bool Tcp30000Provider::hold_released(const std::shared_ptr<Packet>& packet) {
    return hold_if_frozen(packet);
}

std::chrono::milliseconds Tcp30000Provider::instance_duration() const {
    std::scoped_lock lock(instance_mutex_);
    if (instance_start_ == TimePoint{} || last_packet_ == TimePoint{}) {
        return std::chrono::milliseconds(0);
    }

    const auto gap = std::chrono::duration<double>(Clock::now() - last_packet_).count();
    if (gap > current_cutoff_seconds()) {
        return std::chrono::milliseconds(0);
    }

    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - instance_start_);
}

bool Tcp30000Provider::has_active_instance() const {
    return instance_duration().count() != 0;
}

double Tcp30000Provider::current_cutoff_seconds() const {
    // No RST seen yet: the normal period. (Checked explicitly: with the
    // monotonic clock the epoch is boot time, not 1970.)
    if (last_rst_detected_ == TimePoint{}) {
        return kReconnectNormalPeriodSec;
    }
    const auto since_rst = std::chrono::duration<double>(Clock::now() - last_rst_detected_).count();
    return since_rst <= kReconnectGracePeriodSec ? kReconnectGracePeriodSec : kReconnectNormalPeriodSec;
}

bool Tcp30000Provider::in_post_end_suppression_window(TimePoint now) const {
    if (last_intentional_end_ == TimePoint{}) {
        return false;
    }
    return std::chrono::duration<double>(now - last_intentional_end_).count() <= kSuppressionWindowSec;
}

bool Tcp30000Provider::is_valid_instance_start(const Packet& packet, TimePoint now) const {
    const bool bare_syn = has_flag(packet.flags, TcpFlag::Syn) && !has_flag(packet.flags, TcpFlag::Ack);
    if (in_post_end_suppression_window(now)) {
        return bare_syn;
    }
    if (!packet.payload.empty()) {
        return true;
    }
    return bare_syn;
}

void Tcp30000Provider::end_instance() {
    instance_start_ = TimePoint{};
    last_packet_ = TimePoint{};
}

} // namespace vermillion::core
