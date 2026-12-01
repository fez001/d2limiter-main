#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <winhttp.h>

#include <cstddef>

namespace vermillion::bungie {

// The one place the Bungie API key lives (both trackers use it). It is a
// public-client key for read-only Platform calls, so it ships in the exe
// anyway; keeping it in one spot means one line to change when it's rotated.
inline constexpr char kBungieApiKey[] = "ec1d4f5d07b242bdb3ed903fe1784dc2";

// Largest response read. Real Platform responses are well under this; it only
// stops a broken or hostile server from growing memory without bound.
inline constexpr std::size_t kMaxResponseBytes = 16u * 1024u * 1024u;

// Session settings shared by every Bungie request: follow redirects, but
// never from HTTPS down to plain HTTP (that would send X-API-Key in the
// clear), and don't hang for minutes on a dead connection.
inline void configure_bungie_session(HINTERNET session) {
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));
    // resolve, connect, send, receive (ms)
    WinHttpSetTimeouts(session, 10000, 10000, 15000, 15000);
}

}  // namespace vermillion::bungie
