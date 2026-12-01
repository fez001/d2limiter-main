#include "backend/WinDivertBackend.h"

#include <TlHelp32.h>
#include <winsvc.h>  // excluded by WIN32_LEAN_AND_MEAN

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <iomanip>
#include <sstream>

namespace vermillion::backend {

namespace {

constexpr int kWinDivertLayerNetwork = 0;
constexpr int kWinDivertLayerFlow = 2;
constexpr unsigned long long kWinDivertFlagSniff = 0x0001;
constexpr unsigned long long kWinDivertFlagRecvOnly = 0x0004;
constexpr unsigned int kMaxPacketSize = 0xFFFF;
// WinDivert 2.x queue parameters (WINDIVERT_PARAM_*). Defaults are 4096
// packets / 2000 ms / 4 MB; a packet that waits longer or overflows the queue
// is dropped by the driver. Raised so a busy moment on a receive thread
// (CPU spike, a big replay) doesn't silently lose game packets.
constexpr int kParamQueueLength = 0;
constexpr int kParamQueueTime = 1;
constexpr int kParamQueueSize = 2;
constexpr unsigned long long kQueueLength = 16384;       // driver maximum
constexpr unsigned long long kQueueTimeMs = 4000;        // max 16000
constexpr unsigned long long kQueueSizeBytes = 33554432;  // 32 MB, driver maximum
constexpr std::uint8_t kFlowEstablished = 1;
constexpr std::uint8_t kFlowDeleted = 2;

struct FlowAddressData {
    std::uint64_t endpoint_id;
    std::uint64_t parent_endpoint_id;
    std::uint32_t process_id;
    std::uint32_t local_addr[4];
    std::uint32_t remote_addr[4];
    std::uint16_t local_port;
    std::uint16_t remote_port;
    std::uint8_t protocol;
};

struct DivertAddressView {
    std::int64_t timestamp;
    std::uint32_t layer : 8;
    std::uint32_t event : 8;
    std::uint32_t sniffed : 1;
    std::uint32_t outbound : 1;
    std::uint32_t loopback : 1;
    std::uint32_t impostor : 1;
    std::uint32_t ipv6 : 1;
    std::uint32_t ip_checksum : 1;
    std::uint32_t tcp_checksum : 1;
    std::uint32_t udp_checksum : 1;
    std::uint32_t reserved1 : 8;
    std::uint32_t reserved2;
    union {
        std::uint8_t reserved3[64];
        FlowAddressData flow;
    };
};

std::uint16_t read_be16(const std::uint8_t* data) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[0]) << 8) | data[1]);
}

std::uint32_t read_be32(const std::uint8_t* data) {
    return (static_cast<std::uint32_t>(data[0]) << 24) |
           (static_cast<std::uint32_t>(data[1]) << 16) |
           (static_cast<std::uint32_t>(data[2]) << 8) |
           static_cast<std::uint32_t>(data[3]);
}

// Hot path: called twice per packet. Format directly into a small stack buffer
// instead of an std::ostringstream (which heap-allocates and pulls in locale
// formatting). Output is byte-for-byte identical to the stream version.
std::string ipv4_to_string(const std::uint8_t* data) {
    char buffer[16];
    const int written = std::snprintf(buffer, sizeof(buffer), "%u.%u.%u.%u",
                                       static_cast<unsigned>(data[0]), static_cast<unsigned>(data[1]),
                                       static_cast<unsigned>(data[2]), static_cast<unsigned>(data[3]));
    return std::string(buffer, written > 0 ? static_cast<std::size_t>(written) : 0);
}

std::string ipv6_to_string(const std::uint8_t* data) {
    char buffer[40];
    int offset = 0;
    for (int i = 0; i < 8; ++i) {
        const auto part = static_cast<unsigned>((data[i * 2] << 8) | data[i * 2 + 1]);
        offset += std::snprintf(buffer + offset, sizeof(buffer) - static_cast<std::size_t>(offset),
                                i == 0 ? "%x" : ":%x", part);
    }
    return std::string(buffer, offset > 0 ? static_cast<std::size_t>(offset) : 0);
}

core::TcpFlag tcp_flags_from_bits(std::uint8_t bits) {
    core::TcpFlag flags = core::TcpFlag::None;
    if (bits & 0x01) flags |= core::TcpFlag::Fin;
    if (bits & 0x02) flags |= core::TcpFlag::Syn;
    if (bits & 0x04) flags |= core::TcpFlag::Rst;
    if (bits & 0x08) flags |= core::TcpFlag::Psh;
    if (bits & 0x10) flags |= core::TcpFlag::Ack;
    if (bits & 0x20) flags |= core::TcpFlag::Urg;
    return flags;
}

bool valid_handle(HANDLE handle) {
    return handle != nullptr && handle != INVALID_HANDLE_VALUE;
}

static_assert(sizeof(DivertAddressView) <= 128, "WINDIVERT_ADDRESS view must fit the address buffer");

// Copied out rather than reinterpret_cast, which would break aliasing rules.
DivertAddressView address_view(const std::array<std::uint8_t, 128>& address) {
    DivertAddressView view;
    std::memcpy(&view, address.data(), sizeof(view));
    return view;
}

bool address_outbound(const std::array<std::uint8_t, 128>& address) {
    return address_view(address).outbound != 0;
}

std::wstring lower_copy(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return value;
}

bool is_destiny_process_name(const std::wstring& name) {
    const auto lowered = lower_copy(name);
    return lowered == L"destiny2.exe" || lowered == L"destiny.exe";
}

bool is_target_port(std::uint16_t port) {
    return port == 3074 ||
           (port >= 27015 && port <= 27200) ||
           (port >= 7500 && port <= 7509) ||
           (port >= 30000 && port <= 30009);
}

} // namespace

WinDivertBackend::WinDivertBackend() = default;

WinDivertBackend::~WinDivertBackend() {
    stop();
    if (api_.module) {
        FreeLibrary(api_.module);
        api_.module = nullptr;
    }
}

bool WinDivertBackend::load_api() {
    if (api_.module) {
        return true;
    }

    api_.module = LoadLibraryW(L"WinDivert.dll");
    if (!api_.module) {
        set_error("WinDivert.dll was not found. Put WinDivert.dll and WinDivert64.sys beside the exe or on PATH.");
        return false;
    }

    api_.open = reinterpret_cast<Api::OpenFn>(GetProcAddress(api_.module, "WinDivertOpen"));
    api_.recv = reinterpret_cast<Api::RecvFn>(GetProcAddress(api_.module, "WinDivertRecv"));
    api_.send = reinterpret_cast<Api::SendFn>(GetProcAddress(api_.module, "WinDivertSend"));
    api_.close = reinterpret_cast<Api::CloseFn>(GetProcAddress(api_.module, "WinDivertClose"));
    api_.calc_checksums = reinterpret_cast<Api::CalcChecksumsFn>(GetProcAddress(api_.module, "WinDivertHelperCalcChecksums"));
    api_.set_param = reinterpret_cast<Api::SetParamFn>(GetProcAddress(api_.module, "WinDivertSetParam"));
    api_.shutdown = reinterpret_cast<Api::ShutdownFn>(GetProcAddress(api_.module, "WinDivertShutdown"));

    if (!api_.open || !api_.recv || !api_.send || !api_.close || !api_.calc_checksums) {
        set_error("WinDivert.dll is missing one or more required exports.");
        return false;
    }

    return true;
}

bool WinDivertBackend::FlowKey::operator==(const FlowKey& other) const {
    return protocol == other.protocol && local_port == other.local_port && remote_port == other.remote_port;
}

std::size_t WinDivertBackend::FlowKeyHash::operator()(const FlowKey& key) const {
    return (static_cast<std::size_t>(key.protocol) << 32) ^ (static_cast<std::size_t>(key.local_port) << 16) ^
           static_cast<std::size_t>(key.remote_port);
}

bool WinDivertBackend::start(const std::vector<std::unique_ptr<core::PacketProviderBase>>& providers) {
    if (running_) {
        return true;
    }

    if (!load_api()) {
        return false;
    }
    running_ = true;
    {
        std::unique_lock lock(workers_mutex_);
        workers_.clear();
    }
    {
        std::scoped_lock lock(flow_mutex_);
        foreign_flows_.clear();
        foreign_count_ = 0;
    }

    // The flow tracker (5.0.94) passed connections it judged to be another
    // program's straight through, never seen by the modules. Reconnect stopped
    // working from that version on (5.0.92 worked: its tracker never changed
    // where packets went), so it is off: every packet on the watched ports
    // goes to the modules again, as in 5.0.92. With no tracker,
    // packet_is_foreign() is always false.

    for (const auto& provider : providers) {
        if (!open_worker(*provider)) {
            const auto error = last_error();
            stop();
            set_error(error);
            return false;
        }
    }

    return true;
}

bool WinDivertBackend::stop_driver() {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager) {
        return false;
    }
    SC_HANDLE service = OpenServiceW(manager, L"WinDivert", SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!service) {
        const bool missing = GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST;  // never loaded / already gone
        CloseServiceHandle(manager);
        return missing;
    }
    SERVICE_STATUS status{};
    bool stopped = false;
    if (ControlService(service, SERVICE_CONTROL_STOP, &status)) {
        // The driver unloads once its last handle is gone; give it up to 2 s.
        for (int i = 0; i < 40; ++i) {
            if (status.dwCurrentState == SERVICE_STOPPED) {
                stopped = true;
                break;
            }
            Sleep(50);
            if (!QueryServiceStatus(service, &status)) {
                break;
            }
        }
    } else if (GetLastError() == ERROR_SERVICE_NOT_ACTIVE) {
        stopped = true;
    }
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    return stopped;
}

void WinDivertBackend::stop() {
    std::vector<HANDLE> retired;
    {
        // Exclusive: no transmit() is mid-send on a handle while it is retired.
        std::unique_lock lock(workers_mutex_);
        if (!running_ && workers_.empty() && !flow_thread_.joinable()) {
            return;
        }
        running_ = false;

        const auto retire = [&](HANDLE handle) {
            if (!api_.close || !valid_handle(handle)) {
                return;
            }
            if (api_.shutdown) {
                // Wakes the blocked receive call; the handle is closed only
                // after its thread has stopped using it.
                api_.shutdown(handle, 3 /* WINDIVERT_SHUTDOWN_BOTH */);
                retired.push_back(handle);
            } else {
                api_.close(handle);  // older DLL: closing is what wakes it
            }
        };
        retire(flow_handle_.exchange(INVALID_HANDLE_VALUE));
        for (auto& worker : workers_) {
            retire(worker->handle.exchange(INVALID_HANDLE_VALUE));
        }
    }

    if (flow_thread_.joinable()) {
        flow_thread_.join();
    }

    for (auto& worker : workers_) {
        if (worker->recv_thread.joinable()) {
            worker->recv_thread.join();
        }
        if (worker->delay_thread.joinable()) {
            worker->delay_thread.join();
        }
        if (worker->provider) {
            worker->provider->set_transmitter(nullptr);
        }
    }

    for (const HANDLE handle : retired) {
        api_.close(handle);
    }

    {
        std::unique_lock lock(workers_mutex_);
        workers_.clear();
    }
    {
        std::scoped_lock lock(flow_mutex_);
        foreign_flows_.clear();
        foreign_count_ = 0;
    }
}

bool WinDivertBackend::transmit(core::Packet& packet) {
    if (!running_ || !api_.send || packet.raw_packet.empty() || !packet.has_divert_address) {
        return false;
    }

    std::shared_lock lock(workers_mutex_);
    HANDLE handle = INVALID_HANDLE_VALUE;
    for (const auto& worker : workers_) {
        if (worker->provider == packet.source_provider) {
            handle = worker->handle.load();
            break;
        }
    }

    if (!valid_handle(handle)) {
        set_error("Unable to find WinDivert handle for packet provider.");
        return false;
    }

    packet.sync_raw_tcp_fields();
    api_.calc_checksums(packet.raw_packet.data(),
                        static_cast<unsigned int>(packet.raw_packet.size()),
                        packet.divert_address.data(),
                        0);

    unsigned int send_length = 0;
    const BOOL sent = api_.send(handle,
                               packet.raw_packet.data(),
                               static_cast<unsigned int>(packet.raw_packet.size()),
                               &send_length,
                               packet.divert_address.data());
    if (!sent) {
        set_error_from_last_error("WinDivertSend failed");
        return false;
    }
    return send_length == packet.raw_packet.size();
}

bool WinDivertBackend::running() const {
    return running_;
}

std::string WinDivertBackend::last_error() const {
    std::scoped_lock lock(error_mutex_);
    return last_error_;
}

std::optional<bool> WinDivertBackend::is_destiny_pid(unsigned long pid) {
    const auto now = std::chrono::steady_clock::now();
    // Pids are reused: forget them now and then.
    if (now - pid_cache_cleared_ > std::chrono::seconds(30) || pid_cache_.size() > 512) {
        pid_cache_.clear();
        pid_cache_cleared_ = now;
    }
    if (const auto found = pid_cache_.find(pid); found != pid_cache_.end()) {
        return found->second;
    }
    // A name snapshot instead of OpenProcess: it works for protected
    // processes too. Only runs for new pids on the watched ports, so rarely.
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    std::optional<bool> result;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == pid) {
                result = is_destiny_process_name(entry.szExeFile);
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    if (result) {
        pid_cache_[pid] = *result;
    }
    return result;
}

bool WinDivertBackend::open_flow_tracker() {
    // Flow layer, sniff only: it reports connections opening and closing and
    // never holds a packet.
    const HANDLE handle = api_.open("true", kWinDivertLayerFlow, 0, kWinDivertFlagSniff | kWinDivertFlagRecvOnly);
    if (!valid_handle(handle)) {
        set_error_from_last_error("WinDivertOpen failed for the flow tracker (other programs' traffic on the "
                                  "watched ports is not told apart)");
        return false;
    }
    flow_handle_ = handle;
    flow_thread_ = std::thread([this] { flow_loop(); });
    return true;
}

bool WinDivertBackend::open_worker(core::PacketProviderBase& provider) {
    auto worker = std::make_unique<Worker>();
    worker->provider = &provider;

    const auto filter = filter_for(provider);
    const HANDLE handle = api_.open(filter.c_str(), kWinDivertLayerNetwork, 0, 0);
    if (!valid_handle(handle)) {
        set_error_from_last_error("WinDivertOpen failed for " + provider.name());
        return false;
    }
    if (api_.set_param) {
        // Best effort: a refused value just leaves that default in place.
        api_.set_param(handle, kParamQueueLength, kQueueLength);
        api_.set_param(handle, kParamQueueTime, kQueueTimeMs);
        api_.set_param(handle, kParamQueueSize, kQueueSizeBytes);
    }
    worker->handle = handle;

    // Listed before its threads start, so a packet it receives can always find
    // its handle in transmit().
    Worker* raw = worker.get();
    {
        std::unique_lock lock(workers_mutex_);
        workers_.push_back(std::move(worker));
    }
    provider.set_transmitter(this);
    raw->recv_thread = std::thread([this, raw] { receive_loop(*raw); });
    raw->delay_thread = std::thread([this, raw] { delay_loop(*raw); });
    return true;
}

void WinDivertBackend::flow_loop() {
    while (running_) {
        alignas(8) std::array<std::uint8_t, 128> address{};
        unsigned int recv_length = 0;
        const HANDLE handle = flow_handle_.load();
        if (!valid_handle(handle) || !api_.recv(handle, nullptr, 0, &recv_length, address.data())) {
            if (running_) {
                set_error_from_last_error("WinDivertRecv failed for the flow tracker");
            }
            break;
        }

        const auto view = address_view(address);
        if ((view.flow.protocol != 6 && view.flow.protocol != 17) ||
            (!is_target_port(view.flow.local_port) && !is_target_port(view.flow.remote_port))) {
            continue;
        }

        FlowKey key;
        key.protocol = view.flow.protocol;
        key.local_port = view.flow.local_port;
        key.remote_port = view.flow.remote_port;

        if (view.event == kFlowEstablished) {
            // Unknown (the process already exited) counts as Destiny's: the
            // safe side, it's how every connection was treated before.
            const auto destiny = is_destiny_pid(static_cast<unsigned long>(view.flow.process_id));
            if (destiny.has_value() && !*destiny) {
                std::scoped_lock lock(flow_mutex_);
                foreign_flows_.insert(key);
                foreign_count_ = foreign_flows_.size();
            }
        } else if (view.event == kFlowDeleted) {
            std::scoped_lock lock(flow_mutex_);
            foreign_flows_.erase(key);
            foreign_count_ = foreign_flows_.size();
        }
    }
}

void WinDivertBackend::receive_loop(Worker& worker) {
    // Every game packet on a watched port waits in this thread until it is
    // re-sent, so it must not queue behind ordinary-priority work when the CPU
    // is busy (the game itself, overlay drawing). It sleeps in WinDivertRecv
    // whenever there is no traffic, so the raised priority costs nothing idle.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    std::array<std::uint8_t, kMaxPacketSize> packet_buffer{};
    while (running_) {
        alignas(8) std::array<std::uint8_t, 128> address{};
        unsigned int recv_length = 0;
        const HANDLE handle = worker.handle.load();
        const BOOL ok = valid_handle(handle) && api_.recv(handle,
                                  packet_buffer.data(),
                                  static_cast<unsigned int>(packet_buffer.size()),
                                  &recv_length,
                                  address.data());
        if (!ok) {
            if (running_) {
                set_error_from_last_error("WinDivertRecv failed for " + worker.provider->name());
            }
            break;
        }

        auto packet = parse_packet(packet_buffer.data(), recv_length, address);
        if (packet && packet_is_foreign(*packet)) {
            // Another program's connection (Steam, a browser...): straight
            // back out, unchanged, never seen by the modules.
            pass_through(worker, packet_buffer.data(), recv_length, address);
        } else if (packet) {
            packet->source_provider = worker.provider;
            worker.provider->receive(packet);
        } else {
            // Diverted means it's held: something we can't read (odd header,
            // truncated, unknown protocol) must still go back out.
            pass_through(worker, packet_buffer.data(), recv_length, address);
        }
    }
}

void WinDivertBackend::pass_through(Worker& worker, std::uint8_t* data, unsigned int length,
                                    std::array<std::uint8_t, 128>& address) {
    if (length == 0) {
        return;
    }
    // Unchanged bytes; the checksum pass is the same one transmit() does and
    // only fills in what the capture left to offload.
    api_.calc_checksums(data, length, address.data(), 0);
    unsigned int sent = 0;
    std::shared_lock lock(workers_mutex_);
    const HANDLE handle = worker.handle.load();
    if (!valid_handle(handle)) {
        return;
    }
    if (!api_.send(handle, data, length, &sent, address.data()) && running_) {
        set_error_from_last_error("WinDivertSend failed (pass-through) for " + worker.provider->name());
    }
}

void WinDivertBackend::delay_loop(Worker& worker) {
    // The 50ms cadence is part of how DL Slow / UL Slow behave: keep it.
    while (running_) {
        worker.provider->drain_due_delayed_packets();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

std::string WinDivertBackend::filter_for(const core::PacketProviderBase& provider) const {
    const auto proto = provider.tcp() ? std::string("tcp") : std::string("udp");
    const auto src = proto + ".SrcPort";
    const auto dst = proto + ".DstPort";

    if (provider.port_start() == provider.port_end()) {
        const auto port = std::to_string(provider.port_start());
        return "!impostor and " + proto + " and ((outbound and " + dst + " == " + port +
               ") or (!outbound and " + src + " == " + port + "))";
    }

    const auto start = std::to_string(provider.port_start());
    const auto end = std::to_string(provider.port_end());
    return "!impostor and " + proto + " and ((outbound and " + dst + " >= " + start +
           " and " + dst + " <= " + end + ") or (!outbound and " + src + " >= " + start +
           " and " + src + " <= " + end + "))";
}

bool WinDivertBackend::packet_is_foreign(const core::Packet& packet) const {
    if (foreign_count_.load(std::memory_order_relaxed) == 0) {
        return false;  // the usual case: no lock on the hot path
    }
    FlowKey key;
    key.protocol = packet.protocol == core::Protocol::Tcp ? 6 : 17;
    key.local_port = packet.outbound() ? packet.source.port : packet.destination.port;
    key.remote_port = packet.outbound() ? packet.destination.port : packet.source.port;
    std::scoped_lock lock(flow_mutex_);
    return foreign_flows_.find(key) != foreign_flows_.end();
}

std::shared_ptr<core::Packet> WinDivertBackend::parse_packet(const std::uint8_t* data,
                                                             std::size_t length,
                                                             const std::array<std::uint8_t, 128>& address) const {
    if (!data || length < 20) {
        return {};
    }

    const auto version = data[0] >> 4;
    std::size_t ip_header_length = 0;
    std::size_t transport_offset = 0;
    std::uint8_t protocol_number = 0;
    std::string src_addr;
    std::string dst_addr;

    if (version == 4) {
        ip_header_length = static_cast<std::size_t>(data[0] & 0x0F) * 4;
        if (ip_header_length < 20 || length < ip_header_length + 8) {
            return {};
        }
        protocol_number = data[9];
        transport_offset = ip_header_length;
        src_addr = ipv4_to_string(data + 12);
        dst_addr = ipv4_to_string(data + 16);
    } else if (version == 6) {
        if (length < 48) {
            return {};
        }
        ip_header_length = 40;
        protocol_number = data[6];
        transport_offset = 40;
        src_addr = ipv6_to_string(data + 8);
        dst_addr = ipv6_to_string(data + 24);
    } else {
        return {};
    }

    core::Protocol protocol = core::Protocol::Udp;
    std::size_t transport_header_length = 0;
    std::uint16_t src_port = 0;
    std::uint16_t dst_port = 0;
    core::TcpFlag flags = core::TcpFlag::None;
    std::optional<std::uint32_t> seq_num;
    std::optional<std::uint32_t> ack_num;

    if (protocol_number == 6) {
        if (length < transport_offset + 20) {
            return {};
        }
        protocol = core::Protocol::Tcp;
        src_port = read_be16(data + transport_offset);
        dst_port = read_be16(data + transport_offset + 2);
        seq_num = read_be32(data + transport_offset + 4);
        const auto raw_flags = data[transport_offset + 13];
        flags = tcp_flags_from_bits(raw_flags);
        if (core::has_flag(flags, core::TcpFlag::Ack)) {
            ack_num = read_be32(data + transport_offset + 8);
        }
        transport_header_length = static_cast<std::size_t>(data[transport_offset + 12] >> 4) * 4;
        if (transport_header_length < 20 || length < transport_offset + transport_header_length) {
            return {};
        }
    } else if (protocol_number == 17) {
        if (length < transport_offset + 8) {
            return {};
        }
        protocol = core::Protocol::Udp;
        src_port = read_be16(data + transport_offset);
        dst_port = read_be16(data + transport_offset + 2);
        transport_header_length = 8;
    } else {
        return {};
    }

    const auto payload_offset = transport_offset + transport_header_length;
    std::vector<std::uint8_t> payload;
    if (payload_offset < length) {
        payload.assign(data + payload_offset, data + length);
    }

    auto packet = std::make_shared<core::Packet>(
        protocol,
        address_outbound(address) ? core::Direction::Outbound : core::Direction::Inbound,
        core::Endpoint{src_addr, src_port},
        core::Endpoint{dst_addr, dst_port},
        std::move(payload));

    packet->raw_packet.assign(data, data + length);
    packet->divert_address = address;
    packet->has_divert_address = true;
    packet->ip_header_offset = 0;
    packet->ip_header_length = ip_header_length;
    packet->transport_header_offset = transport_offset;
    packet->transport_header_length = transport_header_length;
    packet->payload_offset = payload_offset;
    packet->seq_num = seq_num;
    packet->ack_num = ack_num;
    packet->flags = flags;
    return packet;
}

void WinDivertBackend::set_error_from_last_error(const std::string& prefix) {
    const auto code = GetLastError();
    std::ostringstream out;
    out << prefix << " (GetLastError=" << code << ")";
    set_error(out.str());
}

void WinDivertBackend::set_error(std::string message) {
    // Threads report errors concurrently (each port's receive loop).
    std::scoped_lock lock(error_mutex_);
    last_error_ = std::move(message);
}

} // namespace vermillion::backend
