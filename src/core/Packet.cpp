#include "core/Packet.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <sstream>

namespace vermillion::core {

namespace {

constexpr std::array<int, 1> kInboundReconnectLengths = {58};
constexpr std::array<int, 9> kPlayerReconnectLengths = {1300, 100, 315, 305, 306, 307, 308, 309, 310};
constexpr std::array<int, 3> kPveReconnectLengths = {42, 128, 136};
constexpr std::array<int, 9> kPveServiceLengths = {36, 42, 43, 51, 57, 64, 128, 136, 233};
constexpr int kPveReconnectRequestLength = 1166;

template <typename Container>
bool contains_length(const Container& values, std::size_t length) {
    return std::find(values.begin(), values.end(), static_cast<int>(length)) != values.end();
}

void write_be16(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
    bytes[offset + 1] = static_cast<std::uint8_t>(value & 0xFF);
}

void write_be32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::uint8_t>((value >> 24) & 0xFF);
    bytes[offset + 1] = static_cast<std::uint8_t>((value >> 16) & 0xFF);
    bytes[offset + 2] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
    bytes[offset + 3] = static_cast<std::uint8_t>(value & 0xFF);
}

std::optional<std::uint32_t> ipv4_from_string(const std::string& address) {
    std::uint32_t result = 0, part = 0;
    int dots = 0, digits = 0;
    for (char ch : address) {
        if (ch == '.') {
            if (digits == 0 || ++dots > 3) return std::nullopt;
            result = (result << 8) | part;
            part = 0;
            digits = 0;
        } else if (ch >= '0' && ch <= '9') {
            if (++digits > 3) return std::nullopt;
            part = part * 10 + static_cast<std::uint32_t>(ch - '0');
            if (part > 255) return std::nullopt;
        } else {
            return std::nullopt;
        }
    }
    if (dots != 3 || digits == 0) return std::nullopt;
    return (result << 8) | part;
}

std::uint8_t flags_to_tcp_bits(TcpFlag flags) {
    std::uint8_t bits = 0;
    if (has_flag(flags, TcpFlag::Fin)) bits |= 0x01;
    if (has_flag(flags, TcpFlag::Syn)) bits |= 0x02;
    if (has_flag(flags, TcpFlag::Rst)) bits |= 0x04;
    if (has_flag(flags, TcpFlag::Psh)) bits |= 0x08;
    if (has_flag(flags, TcpFlag::Ack)) bits |= 0x10;
    if (has_flag(flags, TcpFlag::Urg)) bits |= 0x20;
    return bits;
}

} // namespace

Packet::Packet(Protocol packet_protocol, Direction packet_direction, Endpoint packet_source, Endpoint packet_destination, std::vector<std::uint8_t> packet_payload)
    : protocol(packet_protocol),
      direction(packet_direction),
      source(std::move(packet_source)),
      destination(std::move(packet_destination)),
      payload(std::move(packet_payload)) {
    refresh_remote_address();
}

bool Packet::inbound() const {
    return direction == Direction::Inbound;
}

bool Packet::outbound() const {
    return direction == Direction::Outbound;
}

std::size_t Packet::length() const {
    return payload.size();
}

void Packet::refresh_remote_address() {
    const auto& endpoint = inbound() ? source : destination;
    remote_key_.clear();
    remote_key_.reserve(endpoint.address.size() + 6);
    remote_key_ += endpoint.address;
    remote_key_ += ':';
    remote_key_ += std::to_string(endpoint.port);
}

std::shared_ptr<Packet> Packet::clone() const {
    auto packet = std::make_shared<Packet>(*this);
    packet->created_at = created_at;
    packet->is_sent = false;
    packet->is_saved = false;
    return packet;
}

std::shared_ptr<Packet> Packet::build_same_direction_control(TcpFlag flag) const {
    const auto source_ip = ipv4_from_string(source.address);
    const auto destination_ip = ipv4_from_string(destination.address);
    // This builder only supports IPv4. Fail closed instead of emitting an
    // IPv4 packet with zero addresses for IPv6 or malformed input.
    if (protocol != Protocol::Tcp || !source_ip || !destination_ip) return {};
    auto packet = std::make_shared<Packet>(*this);
    if (packet->seq_num.has_value() && has_flag(flag, TcpFlag::Rst)) {
        *packet->seq_num += static_cast<std::uint32_t>(payload.size());
    }
    packet->payload.clear();
    packet->raw_packet.assign(40, 0);
    packet->protocol = Protocol::Tcp;
    packet->flags = flag;
    packet->trace_id = 0;
    packet->delayed = false;
    packet->is_sent = false;
    packet->is_saved = false;
    packet->ip_header_offset = 0;
    packet->transport_header_offset = 20;
    packet->payload_offset = 40;
    packet->ip_header_length = 20;
    packet->transport_header_length = 20;

    auto& raw = packet->raw_packet;
    raw[0] = 0x45;
    raw[1] = 0;
    write_be16(raw, 2, static_cast<std::uint16_t>(raw.size()));
    write_be16(raw, 4, 0);
    write_be16(raw, 6, 0);
    raw[8] = 128;
    raw[9] = 6;

    write_be32(raw, 12, *source_ip);
    write_be32(raw, 16, *destination_ip);
    write_be16(raw, 20, packet->source.port);
    write_be16(raw, 22, packet->destination.port);
    write_be32(raw, 24, packet->seq_num.value_or(0));
    write_be32(raw, 28, packet->ack_num.value_or(0));
    raw[32] = 5 << 4;
    raw[33] = flags_to_tcp_bits(packet->flags);
    write_be16(raw, 34, 64240);
    return packet;
}

std::string Packet::tcp_flags_string() const {
    std::ostringstream out;
    if (seq_num.has_value()) {
        out << "SEQ " << *seq_num << ' ';
    }
    if (has_flag(flags, TcpFlag::Ack)) {
        out << "ACK " << (ack_num.has_value() ? std::to_string(*ack_num) : "0") << ' ';
    }
    if (has_flag(flags, TcpFlag::Psh)) out << "PSH ";
    if (has_flag(flags, TcpFlag::Fin)) out << "FIN ";
    if (has_flag(flags, TcpFlag::Syn)) out << "SYN ";
    if (has_flag(flags, TcpFlag::Urg)) out << "URG ";
    if (has_flag(flags, TcpFlag::Rst)) out << "RST ";
    auto value = out.str();
    if (!value.empty() && value.back() == ' ') {
        value.pop_back();
    }
    return value;
}

bool Packet::is_outbound_shot() const {
    return outbound() && length() >= 1205 && length() <= 1235;
}

bool Packet::is_inbound_shot() const {
    return inbound() && length() >= 1205 && length() <= 1235;
}

bool Packet::is_pve_reconnect_request() const {
    return contains_length(kPveReconnectLengths, length());
}

bool Packet::is_pve_questionable_reconnect_request() const {
    return outbound() && length() == kPveReconnectRequestLength;
}

bool Packet::is_pve_service() const {
    return contains_length(kPveServiceLengths, length());
}

std::optional<std::uint32_t> Packet::pve_id() const {
    if (payload.size() < 4) {
        return std::nullopt;
    }

    return (static_cast<std::uint32_t>(payload[0]) << 24) |
           (static_cast<std::uint32_t>(payload[1]) << 16) |
           (static_cast<std::uint32_t>(payload[2]) << 8) |
           static_cast<std::uint32_t>(payload[3]);
}

void Packet::sync_raw_tcp_fields() {
    if (protocol != Protocol::Tcp || raw_packet.empty() || transport_header_offset + 20 > raw_packet.size()) {
        return;
    }

    if (seq_num.has_value()) {
        write_be32(raw_packet, transport_header_offset + 4, *seq_num);
    }
    if (ack_num.has_value()) {
        write_be32(raw_packet, transport_header_offset + 8, *ack_num);
    }
    raw_packet[transport_header_offset + 13] = flags_to_tcp_bits(flags);

    if (ip_header_length >= 20 && raw_packet.size() >= ip_header_offset + 20) {
        write_be16(raw_packet, ip_header_offset + 2, static_cast<std::uint16_t>(raw_packet.size() - ip_header_offset));
    }
}

void Packet::set_tcp_window(std::uint16_t window) {
    if (protocol != Protocol::Tcp || raw_packet.empty() || transport_header_offset + 20 > raw_packet.size()) {
        return;
    }

    write_be16(raw_packet, transport_header_offset + 14, window);
}

bool is_new_player_connection(const std::vector<std::shared_ptr<Packet>>& packets) {
    auto reconnect_like = [](const std::shared_ptr<Packet>& packet) {
        return contains_length(kPlayerReconnectLengths, packet->length()) ||
               contains_length(kInboundReconnectLengths, packet->length());
    };

    if (packets.size() < 5) {
        return std::all_of(packets.begin(), packets.end(), reconnect_like);
    }

    const bool first_four = std::all_of(packets.begin(), packets.begin() + 4, reconnect_like);
    const bool rest_blocked = std::all_of(packets.begin() + 4, packets.end(), [](const std::shared_ptr<Packet>& packet) {
        return !packet->is_sent;
    });

    return first_four && rest_blocked;
}

bool is_readonly_player_connection(const std::vector<std::shared_ptr<Packet>>& packets) {
    const std::size_t start = packets.size() > 50 ? packets.size() - 50 : 0;
    return std::all_of(packets.begin() + static_cast<std::ptrdiff_t>(start), packets.end(), [](const std::shared_ptr<Packet>& packet) {
        return packet->inbound() && packet->length() < 100;
    });
}

} // namespace vermillion::core
