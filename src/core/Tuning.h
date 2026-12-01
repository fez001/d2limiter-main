#pragma once

// Live tuning values for the resync / hold timings, read from tuning.ini next
// to the app and re-read every second while it runs, so values can be tested
// in game without rebuilding. Every default reproduces the original
// behaviour exactly; a missing or empty file changes nothing.
//
// Reads are lock-free (one relaxed atomic load), so the packet threads can
// call these per packet.

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

namespace vermillion::tuning {

// Starts the watcher thread. Writes tuning.ini with the defaults and a short
// explanation when it doesn't exist yet.
void start(const std::filesystem::path& folder);
void stop();
// BobLimt's folder (as passed to start()); empty before start().
std::filesystem::path app_folder();

// ---- 3074 -------------------------------------------------------------------

// On a buffered 3074 untick, resend only block-held packets captured in the
// last N ms and drop older ones. 0 = resend the whole buffer (original).
// Slow-mode packets are never dropped by this.
[[nodiscard]] int pve_untick_resend_ms();
// How long an inbound resync may stall on small packets before one held
// outbound packet is released to nudge it. Original: 1500.
[[nodiscard]] int pve_resync_stall_ms();
// How long after a resync starts inbound traffic is narrowed to the handshake
// packet sizes. Original: 1000.
[[nodiscard]] int pve_resync_filter_ms();
// Experimental: on a 3074 untick, resend the newest reconnect request seen
// for each live server. Original: off.
[[nodiscard]] bool pve_untick_kick_handshake();

// ---- 30k --------------------------------------------------------------------

// How long 30k Slow holds each inbound packet. Original: 6000.
[[nodiscard]] int instance_slow_delay_ms();
// On a 30k Slow untick, send everything it still holds at once instead of
// letting each packet wait out its delay. Original: off.
[[nodiscard]] bool instance_slow_flush_on_untick();

// ---- timing log -------------------------------------------------------------

// True when tuning.ini sets timing_log=1.
[[nodiscard]] bool timing_enabled();
// Appends a timestamped line to BobLimt.timing.log (only when enabled).
void log_timing(const std::string& line);

// Milliseconds on a steady clock, for measuring between events.
[[nodiscard]] long long now_ms();
// Event marks shared between the module that acts and the provider that sees
// the result (0 = none yet).
void mark_reconnect();
[[nodiscard]] long long last_reconnect_ms();
void mark_pve_untick();
[[nodiscard]] long long last_pve_untick_ms();

}  // namespace vermillion::tuning
