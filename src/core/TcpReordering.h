#pragma once

#include "core/Packet.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vermillion::core {

enum class TcpSide {
    Local,
    Remote
};

struct TcpCacheSide {
    bool has_seq = false;
    bool has_ack = false;
    std::uint32_t high_seq = 0;
    std::uint32_t high_ack = 0;
    std::uint32_t last_length = 0;
    std::vector<std::shared_ptr<Packet>> blocked;
    std::uint32_t dropped = 0;
};

struct TcpCache {
    TcpCacheSide local;
    TcpCacheSide remote;
    // Last packet seen on this connection; idle entries with nothing held
    // are pruned (see on_new_packet).
    TimePoint last_used{};
};

// One cache shared by every TCP provider (7500, 30000): their receive and
// delay threads plus the UI thread's module toggles all reach it, so every
// access goes through lock(). on_new_packet / on_block / on_pass take it
// themselves; code that reads cache_for() directly must hold it.
class TcpReordering {
public:
    static void on_new_packet(Packet& packet);
    static void on_block(const std::shared_ptr<Packet>& packet);
    static void on_pass(Packet& packet);
    [[nodiscard]] static std::unique_lock<std::recursive_mutex> lock();
    // Caller holds lock().
    static TcpCache& cache_for(const std::string& remote_address);
    // Empties the held inbound packets of every connection whose address
    // contains `port_marker` (":750", ":300") and hands them back, so they can
    // be replayed after the lock is released.
    [[nodiscard]] static std::vector<std::shared_ptr<Packet>> take_remote_blocked(std::string_view port_marker);

private:
    static std::unordered_map<std::string, TcpCache>& cache();
    static TcpCacheSide& side(TcpCache& cache, TcpSide side);
    // Caller holds lock(). Every 10s, drops connections idle for 120s that
    // hold nothing.
    static void prune_idle(TimePoint now);
};

} // namespace vermillion::core
