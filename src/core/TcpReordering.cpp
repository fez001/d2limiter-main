#include "core/TcpReordering.h"

#include <algorithm>

namespace vermillion::core {

namespace {

// RFC 1982 serial arithmetic: values less than half a sequence space ahead.
bool after(std::uint32_t value, std::uint32_t reference) {
    const auto distance = value - reference;
    return distance != 0 && distance < 0x80000000u;
}
// Same idle age / sweep interval as the providers' connection history.
constexpr auto kIdleCacheAge = std::chrono::seconds(120);
constexpr auto kPruneEvery = std::chrono::seconds(10);

TcpSide packet_side(const Packet& packet) {
    return packet.inbound() ? TcpSide::Remote : TcpSide::Local;
}

} // namespace

std::unique_lock<std::recursive_mutex> TcpReordering::lock() {
    static std::recursive_mutex mutex;
    return std::unique_lock<std::recursive_mutex>(mutex);
}

std::vector<std::shared_ptr<Packet>> TcpReordering::take_remote_blocked(std::string_view port_marker) {
    std::vector<std::shared_ptr<Packet>> held;
    const auto guard = lock();
    for (auto& [address, cache_value] : cache()) {
        if (address.find(port_marker) == std::string::npos) {
            continue;
        }
        auto& blocked = cache_value.remote.blocked;
        held.insert(held.end(), std::make_move_iterator(blocked.begin()), std::make_move_iterator(blocked.end()));
        blocked.clear();
    }
    return held;
}

std::unordered_map<std::string, TcpCache>& TcpReordering::cache() {
    static std::unordered_map<std::string, TcpCache> values;
    return values;
}

TcpCache& TcpReordering::cache_for(const std::string& remote_address) {
    return cache()[remote_address];
}

TcpCacheSide& TcpReordering::side(TcpCache& cache_value, TcpSide selected_side) {
    return selected_side == TcpSide::Local ? cache_value.local : cache_value.remote;
}

void TcpReordering::prune_idle(TimePoint now) {
    static TimePoint last_prune{};
    if (now - last_prune < kPruneEvery) {
        return;
    }
    last_prune = now;
    const auto cutoff = now - kIdleCacheAge;
    auto& values = cache();
    for (auto it = values.begin(); it != values.end();) {
        const auto& entry = it->second;
        // Never drop a connection that still has held packets: an untick
        // replays them.
        if (entry.last_used < cutoff && entry.local.blocked.empty() && entry.remote.blocked.empty()) {
            it = values.erase(it);
        } else {
            ++it;
        }
    }
}

void TcpReordering::on_new_packet(Packet& packet) {
    const auto guard = lock();
    // created_at is "now" for every packet reaching here (live capture,
    // drained delay, replay), so no extra clock read on the hot path.
    prune_idle(packet.created_at);
    if (packet.delayed) {
        return;
    }

    auto& cache_value = cache_for(packet.remote_address());
    cache_value.last_used = packet.created_at;
    auto& current = side(cache_value, packet_side(packet));

    // Zero is a valid wire value; only synthesize fields that are absent.
    if (!packet.seq_num.has_value() && current.has_seq) {
        packet.seq_num = current.high_seq + current.last_length;
    }
    if (!packet.ack_num.has_value() && has_flag(packet.flags, TcpFlag::Ack) && current.has_ack) {
        packet.ack_num = current.high_ack;
    }
}

void TcpReordering::on_block(const std::shared_ptr<Packet>& packet) {
    // Only inbound packets have a replay consumer. Retaining outbound clones
    // kept otherwise-idle connections alive forever.
    if (!packet || packet->outbound() || !packet->seq_num.has_value()) {
        return;
    }

    const auto guard = lock();
    auto& cache_value = cache_for(packet->remote_address());
    cache_value.last_used = packet->created_at;
    auto& current = side(cache_value, packet_side(*packet));

    const auto existing = std::find_if(current.blocked.begin(), current.blocked.end(), [&](const std::shared_ptr<Packet>& candidate) {
        return candidate->seq_num == packet->seq_num;
    });

    if (existing != current.blocked.end() && (*existing)->length() >= packet->length()) {
        return;
    }

    const auto min_seq = *packet->seq_num;
    const auto span = static_cast<std::uint32_t>(packet->length());

    current.blocked.erase(
        std::remove_if(current.blocked.begin(), current.blocked.end(), [&](const std::shared_ptr<Packet>& candidate) {
            const auto candidate_seq = candidate->seq_num.value_or(0);
            const auto offset = candidate_seq - min_seq;
            return offset <= span && candidate->length() <= span - offset;
        }),
        current.blocked.end());

    auto copy = packet->clone();
    copy->delayed = true;
    current.blocked.push_back(copy);
}

void TcpReordering::on_pass(Packet& packet) {
    if (packet.delayed) {
        return;
    }

    const auto guard = lock();
    auto& cache_value = cache_for(packet.remote_address());
    auto& current = side(cache_value, packet_side(packet));
    cache_value.last_used = packet.created_at;
    if (packet.seq_num.has_value()) {
        const auto seq = *packet.seq_num;
        const auto length = static_cast<std::uint32_t>(packet.length()) +
            (has_flag(packet.flags, TcpFlag::Syn) ? 1u : 0u) +
            (has_flag(packet.flags, TcpFlag::Fin) ? 1u : 0u);
        if (!current.has_seq || after(seq + length, current.high_seq + current.last_length)) {
            current.high_seq = seq;
            current.last_length = length;
            current.has_seq = true;
        }
    }
    if (has_flag(packet.flags, TcpFlag::Ack) && packet.ack_num.has_value()) {
        const auto ack = *packet.ack_num;
        if (!current.has_ack || after(ack, current.high_ack)) {
            current.high_ack = ack;
            current.has_ack = true;
        }
    }
}

} // namespace vermillion::core
