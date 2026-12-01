#pragma once

// Local packet log. Replaces the old server-side packet audit: every packet a
// ticked module blocks can be written to a CSV file next to the app, one file
// per day, in the PacketLogs folder. Nothing is uploaded anywhere.
//
// record() is called from the capture threads, so it only copies a few fields
// into a bounded queue; a background thread does all the file work.

#include <cstdint>
#include <filesystem>
#include <string>

namespace vermillion::core {
class Packet;
}

namespace vermillion::packet_log {

// Starts the writer thread. Files land in `app_directory`/PacketLogs.
void start(const std::filesystem::path& app_directory);
// Flushes what is queued and stops the writer thread.
void stop();

// Logging is off until switched on (Settings > Packet log).
void set_enabled(bool enabled);
[[nodiscard]] bool enabled();

[[nodiscard]] std::filesystem::path folder();
// Events written to disk since the app started.
[[nodiscard]] std::uint64_t written_count();

void record(const std::string& provider_name, const core::Packet& packet, bool allowed);

}  // namespace vermillion::packet_log
