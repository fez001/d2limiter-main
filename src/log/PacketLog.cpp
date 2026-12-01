#include "log/PacketLog.h"

#include "core/Packet.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

namespace vermillion::packet_log {
namespace {

constexpr std::size_t kMaxQueued = 20000;

struct Event {
    std::chrono::system_clock::time_point time;
    std::string port;
    bool inbound = false;
    bool tcp = false;
    std::uint16_t source_port = 0;
    std::uint16_t destination_port = 0;
    std::size_t length = 0;
    std::size_t payload = 0;
    bool allowed = false;
    std::string flags;
    std::uint32_t seq = 0;
    std::uint32_t ack = 0;
    bool has_seq = false;
    bool has_ack = false;
};

struct State {
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Event> queue;
    std::thread worker;
    bool stopping = false;
    std::filesystem::path folder;
};

State& state() {
    static State instance;
    return instance;
}

std::atomic_bool g_enabled{false};
std::atomic<std::uint64_t> g_written{0};
std::atomic<std::uint64_t> g_dropped{0};

std::string port_label(const std::string& provider) {
    if (provider == "Xbox") return "3074";
    if (provider == "Players") return "27k";
    if (provider == "30000") return "30k";
    if (provider == "7500") return "7500";
    return provider;
}

std::tm local_tm(std::chrono::system_clock::time_point time) {
    const std::time_t t = std::chrono::system_clock::to_time_t(time);
    std::tm out{};
    localtime_s(&out, &t);
    return out;
}

std::string day_stamp(std::chrono::system_clock::time_point time) {
    const std::tm tm = local_tm(time);
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return buffer;
}

std::string time_stamp(std::chrono::system_clock::time_point time) {
    const std::tm tm = local_tm(time);
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count() % 1000;
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec,
                  static_cast<int>(ms));
    return buffer;
}

void write_batch(std::vector<Event>& batch, const std::filesystem::path& folder) {
    if (batch.empty() || folder.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);

    std::string current_day;
    std::ofstream out;
    for (const auto& event : batch) {
        const std::string day = day_stamp(event.time);
        if (day != current_day) {
            out.close();
            current_day = day;
            const auto path = folder / ("packets-" + day + ".csv");
            const bool fresh = !std::filesystem::exists(path, ec) || std::filesystem::file_size(path, ec) == 0;
            out.open(path, std::ios::app);
            if (out && fresh) {
                out << "time,port,direction,protocol,source_port,destination_port,length,payload,action,"
                       "tcp_flags,seq,ack\n";
            }
        }
        if (!out) {
            continue;
        }
        out << time_stamp(event.time) << ',' << event.port << ',' << (event.inbound ? "in" : "out") << ','
            << (event.tcp ? "tcp" : "udp") << ',' << event.source_port << ',' << event.destination_port << ','
            << event.length << ',' << event.payload << ',' << (event.allowed ? "pass" : "block") << ','
            << event.flags << ',';
        if (event.has_seq) {
            out << event.seq;
        }
        out << ',';
        if (event.has_ack) {
            out << event.ack;
        }
        out << '\n';
        g_written.fetch_add(1, std::memory_order_relaxed);
    }
    out.flush();
}

void worker_loop() {
    auto& s = state();
    std::vector<Event> batch;
    while (true) {
        std::filesystem::path folder;
        bool stopping = false;
        {
            std::unique_lock lock(s.mutex);
            s.wake.wait_for(lock, std::chrono::milliseconds(500),
                            [&] { return s.stopping || s.queue.size() >= 512; });
            stopping = s.stopping;
            batch.assign(std::make_move_iterator(s.queue.begin()), std::make_move_iterator(s.queue.end()));
            s.queue.clear();
            folder = s.folder;
        }
        write_batch(batch, folder);
        batch.clear();
        if (stopping) {
            return;
        }
    }
}

}  // namespace

void start(const std::filesystem::path& app_directory) {
    auto& s = state();
    std::lock_guard lock(s.mutex);
    s.folder = app_directory / "PacketLogs";
    if (s.worker.joinable()) {
        return;
    }
    s.stopping = false;
    s.worker = std::thread(worker_loop);
}

void stop() {
    auto& s = state();
    {
        std::lock_guard lock(s.mutex);
        s.stopping = true;
    }
    s.wake.notify_all();
    if (s.worker.joinable()) {
        s.worker.join();
    }
}

void set_enabled(bool value) {
    g_enabled.store(value, std::memory_order_relaxed);
}

bool enabled() {
    return g_enabled.load(std::memory_order_relaxed);
}

std::filesystem::path folder() {
    auto& s = state();
    std::lock_guard lock(s.mutex);
    return s.folder;
}

std::uint64_t written_count() {
    return g_written.load(std::memory_order_relaxed);
}

void record(const std::string& provider_name, const core::Packet& packet, bool allowed) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    Event event;
    event.time = std::chrono::system_clock::now();
    event.port = port_label(provider_name);
    event.inbound = packet.inbound();
    event.tcp = packet.protocol == core::Protocol::Tcp;
    event.source_port = packet.source.port;
    event.destination_port = packet.destination.port;
    event.length = packet.raw_packet.empty() ? packet.payload.size() : packet.raw_packet.size();
    event.payload = packet.payload.size();
    event.allowed = allowed;
    if (event.tcp) {
        const std::pair<core::TcpFlag, const char*> names[] = {
            {core::TcpFlag::Syn, "SYN"}, {core::TcpFlag::Ack, "ACK"}, {core::TcpFlag::Psh, "PSH"},
            {core::TcpFlag::Fin, "FIN"}, {core::TcpFlag::Rst, "RST"}, {core::TcpFlag::Urg, "URG"}};
        for (const auto& [flag, name] : names) {
            if (core::has_flag(packet.flags, flag)) {
                if (!event.flags.empty()) {
                    event.flags += '|';
                }
                event.flags += name;
            }
        }
    }
    event.has_seq = packet.seq_num.has_value();
    event.has_ack = packet.ack_num.has_value();
    event.seq = packet.seq_num.value_or(0);
    event.ack = packet.ack_num.value_or(0);

    auto& s = state();
    bool wake = false;
    {
        std::lock_guard lock(s.mutex);
        if (!s.worker.joinable() || s.stopping) {
            return;
        }
        if (s.queue.size() >= kMaxQueued) {
            g_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        s.queue.push_back(std::move(event));
        wake = s.queue.size() >= 512;
    }
    if (wake) {
        s.wake.notify_one();
    }
}

}  // namespace vermillion::packet_log
