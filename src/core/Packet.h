#pragma once

#include "core/Types.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <array>
#include <atomic>

namespace vermillion::core {

class PacketProviderBase;

// A bool that several threads may read and write (receive, delay and UI
// threads all touch the same history packets). Copyable, so Packet keeps its
// copy / clone semantics.
class SharedFlag {
public:
    SharedFlag(bool value = false) : value_(value) {}  // NOLINT: implicit on purpose
    SharedFlag(const SharedFlag& other) : value_(other.value_.load()) {}
    SharedFlag& operator=(const SharedFlag& other) {
        value_.store(other.value_.load());
        return *this;
    }
    SharedFlag& operator=(bool value) {
        value_.store(value);
        return *this;
    }
    operator bool() const { return value_.load(); }  // NOLINT: implicit on purpose
    // Sets the flag, returning what it was.
    bool exchange(bool value) { return value_.exchange(value); }

private:
    std::atomic_bool value_;
};

class Packet {
public:
    Protocol protocol = Protocol::Udp;
    Direction direction = Direction::Outbound;
    Endpoint source;
    Endpoint destination;
    std::vector<std::uint8_t> payload;
    TimePoint created_at = Clock::now();
    PacketProviderBase* source_provider = nullptr;

    SharedFlag delayed = false;
    SharedFlag is_saved = false;
    SharedFlag is_sent = false;
    // When the packet was first captured. created_at moves (delays, replays);
    // this doesn't, so a backlog can be trimmed by real age.
    TimePoint captured_at{};
    // Held by a 3074 block with buffering (not a Slow delay): the only
    // packets the untick backlog slice may drop.
    bool block_held = false;
    // Held by 30k Slow (not Load Manipulation, which shares the queue): the
    // only packets its flush-on-untick may send early.
    bool instance_slow_held = false;
    // Hold capture (log/Capture): which captured packet this is (copies and
    // clones keep it; packets BobLimt builds have 0).
    std::uint64_t trace_id = 0;

    std::optional<std::uint32_t> seq_num;
    std::optional<std::uint32_t> ack_num;
    TcpFlag flags = TcpFlag::None;
    std::vector<std::uint8_t> raw_packet;
    alignas(8) std::array<std::uint8_t, 128> divert_address{};
    bool has_divert_address = false;
    std::size_t ip_header_offset = 0;
    std::size_t transport_header_offset = 0;
    std::size_t payload_offset = 0;
    std::size_t ip_header_length = 0;
    std::size_t transport_header_length = 0;

private:
    std::string remote_key_;

public:
    Packet() = default;
    Packet(Protocol protocol, Direction direction, Endpoint source, Endpoint destination, std::vector<std::uint8_t> payload);

    [[nodiscard]] bool inbound() const;
    [[nodiscard]] bool outbound() const;
    [[nodiscard]] std::size_t length() const;
    // "ip:port" of the far end. Built once (constructor / refresh) rather than
    // on every call: it keys every per-connection map on the hot path.
    [[nodiscard]] const std::string& remote_address() const { return remote_key_; }
    // Rebuild remote_address() after direction or endpoints change.
    void refresh_remote_address();
    [[nodiscard]] std::shared_ptr<Packet> clone() const;
    [[nodiscard]] std::shared_ptr<Packet> build_same_direction_control(TcpFlag flag) const;
    [[nodiscard]] std::string tcp_flags_string() const;
    void sync_raw_tcp_fields();
    // Writes the TCP window size field directly into raw_packet. The checksum
    // is recalculated by the backend at send time, so no follow-up call is
    // needed here. No-op for non-TCP packets or an undersized buffer.
    void set_tcp_window(std::uint16_t window);

    [[nodiscard]] bool is_outbound_shot() const;
    [[nodiscard]] bool is_inbound_shot() const;
    [[nodiscard]] bool is_pve_reconnect_request() const;
    [[nodiscard]] bool is_pve_questionable_reconnect_request() const;
    [[nodiscard]] bool is_pve_service() const;
    [[nodiscard]] std::optional<std::uint32_t> pve_id() const;
};

bool is_new_player_connection(const std::vector<std::shared_ptr<Packet>>& packets);
bool is_readonly_player_connection(const std::vector<std::shared_ptr<Packet>>& packets);

} // namespace vermillion::core
