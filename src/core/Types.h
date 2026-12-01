#pragma once

#include <chrono>
#include <cstdint>
#include <string>

namespace vermillion::core {

// Monotonic: packet holds, delays and resync windows must not jump when
// Windows adjusts the wall clock (time sync, DST, manual change).
using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

enum class Protocol {
    Udp,
    Tcp
};

enum class Direction {
    Inbound,
    Outbound
};

enum class TcpFlag : std::uint32_t {
    None = 0,
    Fin = 1 << 0,
    Syn = 1 << 1,
    Rst = 1 << 2,
    Psh = 1 << 3,
    Ack = 1 << 4,
    Urg = 1 << 5
};

inline TcpFlag operator|(TcpFlag lhs, TcpFlag rhs) {
    return static_cast<TcpFlag>(static_cast<std::uint32_t>(lhs) | static_cast<std::uint32_t>(rhs));
}

inline TcpFlag operator&(TcpFlag lhs, TcpFlag rhs) {
    return static_cast<TcpFlag>(static_cast<std::uint32_t>(lhs) & static_cast<std::uint32_t>(rhs));
}

inline TcpFlag& operator|=(TcpFlag& lhs, TcpFlag rhs) {
    lhs = lhs | rhs;
    return lhs;
}

inline bool has_flag(TcpFlag value, TcpFlag flag) {
    return (static_cast<std::uint32_t>(value & flag) != 0);
}

enum class KeyCode : int {
    Lmb = 0x01,
    Rmb = 0x02,
    Mmb = 0x04,
    M4 = 0x05,
    M5 = 0x06,
    Back = 0x08,
    Tab = 0x09,
    Enter = 0x0D,
    Pause = 0x13,
    Caps = 0x14,
    Escape = 0x1B,
    Space = 0x20,
    PageUp = 0x21,
    PageDown = 0x22,
    End = 0x23,
    Home = 0x24,
    Left = 0x25,
    Up = 0x26,
    Right = 0x27,
    Down = 0x28,
    Insert = 0x2D,
    Delete = 0x2E,
    D0 = 0x30,
    D1 = 0x31,
    D2 = 0x32,
    D3 = 0x33,
    D4 = 0x34,
    D5 = 0x35,
    D6 = 0x36,
    D7 = 0x37,
    D8 = 0x38,
    D9 = 0x39,
    A = 0x41,
    B = 0x42,
    C = 0x43,
    D = 0x44,
    E = 0x45,
    F = 0x46,
    G = 0x47,
    H = 0x48,
    I = 0x49,
    J = 0x4A,
    K = 0x4B,
    L = 0x4C,
    M = 0x4D,
    N = 0x4E,
    O = 0x4F,
    P = 0x50,
    Q = 0x51,
    R = 0x52,
    S = 0x53,
    T = 0x54,
    U = 0x55,
    V = 0x56,
    W = 0x57,
    X = 0x58,
    Y = 0x59,
    Z = 0x5A,
    Num0 = 0x60,
    Num1 = 0x61,
    Num2 = 0x62,
    Num3 = 0x63,
    Num4 = 0x64,
    Num5 = 0x65,
    Num6 = 0x66,
    Num7 = 0x67,
    Num8 = 0x68,
    Num9 = 0x69,
    F1 = 0x70,
    F2 = 0x71,
    F3 = 0x72,
    F4 = 0x73,
    F5 = 0x74,
    F6 = 0x75,
    F7 = 0x76,
    F8 = 0x77,
    F9 = 0x78,
    F10 = 0x79,
    F11 = 0x7A,
    F12 = 0x7B,
    LeftShift = 0xA0,
    RightShift = 0xA1,
    LeftCtrl = 0xA2,
    RightCtrl = 0xA3,
    LeftAlt = 0xA4,
    RightAlt = 0xA5
};

struct Endpoint {
    std::string address;
    std::uint16_t port = 0;
};

} // namespace vermillion::core
