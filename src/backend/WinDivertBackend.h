#pragma once

#include "core/PacketProvider.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <chrono>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vermillion::backend {

class WinDivertBackend final : public core::IPacketTransmitter {
public:
    WinDivertBackend();
    ~WinDivertBackend() override;

    WinDivertBackend(const WinDivertBackend&) = delete;
    WinDivertBackend& operator=(const WinDivertBackend&) = delete;

    bool start(const std::vector<std::unique_ptr<core::PacketProviderBase>>& providers);
    void stop();
    // Unloads the WinDivert kernel driver (service "WinDivert") so it isn't
    // left loaded after BobLimt exits. Call only once every handle is closed
    // (after stop()). Best effort: if another program still has the driver
    // open it stays loaded. Returns true when it's no longer running.
    static bool stop_driver();
    bool transmit(core::Packet& packet) override;

    [[nodiscard]] bool running() const;
    [[nodiscard]] std::string last_error() const;

private:
    struct Api {
        using OpenFn = HANDLE(WINAPI*)(const char*, int, short, unsigned long long);
        using RecvFn = BOOL(WINAPI*)(HANDLE, void*, unsigned int, unsigned int*, void*);
        using SendFn = BOOL(WINAPI*)(HANDLE, const void*, unsigned int, unsigned int*, const void*);
        using CloseFn = BOOL(WINAPI*)(HANDLE);
        using CalcChecksumsFn = BOOL(WINAPI*)(void*, unsigned int, void*, unsigned long long);
        using SetParamFn = BOOL(WINAPI*)(HANDLE, int, unsigned long long);
        using ShutdownFn = BOOL(WINAPI*)(HANDLE, int);

        HMODULE module = nullptr;
        OpenFn open = nullptr;
        RecvFn recv = nullptr;
        SendFn send = nullptr;
        CloseFn close = nullptr;
        CalcChecksumsFn calc_checksums = nullptr;
        SetParamFn set_param = nullptr;  // optional
        ShutdownFn shutdown = nullptr;   // optional (WinDivert 2.x)
    };

    struct Worker {
        core::PacketProviderBase* provider = nullptr;
        // Atomic: the receive thread reads it each loop while stop() retires it.
        std::atomic<HANDLE> handle{INVALID_HANDLE_VALUE};
        std::thread recv_thread;
        std::thread delay_thread;
    };

    // A socket on one of the watched ports. Ports only (no addresses): the
    // local port already pins the socket on this PC for its protocol.
    struct FlowKey {
        std::uint8_t protocol = 0;
        std::uint16_t local_port = 0;
        std::uint16_t remote_port = 0;

        bool operator==(const FlowKey& other) const;
    };

    struct FlowKeyHash {
        std::size_t operator()(const FlowKey& key) const;
    };

    bool load_api();
    // Watches which process opens each connection on the watched ports, so
    // other programs' traffic (Steam uses 27015-27050 too) is passed through
    // untouched instead of reaching the modules. Best effort: if it can't
    // open, everything on the ports is treated as Destiny's, as before.
    bool open_flow_tracker();
    // Whether `pid` is Destiny (cached; a process snapshot on a miss).
    // nullopt when the process is already gone.
    std::optional<bool> is_destiny_pid(unsigned long pid);
    bool open_worker(core::PacketProviderBase& provider);
    void flow_loop();
    void receive_loop(Worker& worker);
    void delay_loop(Worker& worker);
    // Sends a packet we couldn't parse back out unchanged, so it isn't lost.
    void pass_through(Worker& worker, std::uint8_t* data, unsigned int length,
                      std::array<std::uint8_t, 128>& address);
    [[nodiscard]] std::string filter_for(const core::PacketProviderBase& provider) const;
    // True when the packet belongs to a connection another program opened.
    [[nodiscard]] bool packet_is_foreign(const core::Packet& packet) const;
    [[nodiscard]] std::shared_ptr<core::Packet> parse_packet(const std::uint8_t* data,
                                                             std::size_t length,
                                                             const std::array<std::uint8_t, 128>& address) const;
    void set_error_from_last_error(const std::string& prefix);
    void set_error(std::string message);

    Api api_;
    std::atomic_bool running_{false};
    // Guards workers_. Sends take it shared, so the four ports' threads can
    // send at the same time; only adding and removing workers is exclusive.
    mutable std::shared_mutex workers_mutex_;
    mutable std::mutex error_mutex_;
    mutable std::mutex flow_mutex_;
    std::atomic<HANDLE> flow_handle_{INVALID_HANDLE_VALUE};
    std::thread flow_thread_;
    // Connections on the watched ports opened by other programs (guarded by
    // flow_mutex_); the count lets the per-packet check skip the lock when
    // there are none.
    std::unordered_set<FlowKey, FlowKeyHash> foreign_flows_;
    std::atomic<std::size_t> foreign_count_{0};
    // Flow thread only: pid -> is Destiny, and when it was last cleared.
    std::unordered_map<unsigned long, bool> pid_cache_;
    std::chrono::steady_clock::time_point pid_cache_cleared_{};
    std::vector<std::unique_ptr<Worker>> workers_;
    std::string last_error_;
};

} // namespace vermillion::backend
