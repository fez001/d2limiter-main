#include "config/ConfigBlob.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cmath>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace vermillion::config {
namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint32_t kVarint = 0;
constexpr std::uint32_t kLengthDelimited = 2;

void write_varint_value(Bytes& out, std::uint64_t value) {
    while (value >= 0x80) {
        out.push_back(static_cast<std::uint8_t>(value | 0x80));
        value >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(value));
}

void write_key(Bytes& out, std::uint32_t field, std::uint32_t wire) {
    write_varint_value(out, (static_cast<std::uint64_t>(field) << 3) | wire);
}

std::uint64_t zigzag_encode(std::int64_t value) {
    return (static_cast<std::uint64_t>(value) << 1) ^ static_cast<std::uint64_t>(value >> 63);
}

std::int64_t zigzag_decode(std::uint64_t value) {
    return static_cast<std::int64_t>(value >> 1) ^ -static_cast<std::int64_t>(value & 1);
}

void field_u64(Bytes& out, std::uint32_t field, std::uint64_t value) {
    write_key(out, field, kVarint);
    write_varint_value(out, value);
}

void field_s64(Bytes& out, std::uint32_t field, std::int64_t value) {
    field_u64(out, field, zigzag_encode(value));
}

void field_bool(Bytes& out, std::uint32_t field, bool value) {
    field_u64(out, field, value ? 1 : 0);
}

void field_string(Bytes& out, std::uint32_t field, const std::string& value) {
    write_key(out, field, kLengthDelimited);
    write_varint_value(out, value.size());
    out.insert(out.end(), value.begin(), value.end());
}


void write_keybind(Bytes& out, std::uint32_t field, const std::vector<core::KeyCode>& keys) {
    for (const auto key : keys) {
        field_u64(out, field, static_cast<std::uint64_t>(static_cast<int>(key)));
    }
}

bool read_varint(const Bytes& bytes, std::size_t& pos, std::uint64_t& value) {
    value = 0;
    int shift = 0;
    while (pos < bytes.size() && shift <= 63) {
        const std::uint8_t byte = bytes[pos++];
        value |= (static_cast<std::uint64_t>(byte & 0x7F) << shift);
        if ((byte & 0x80) == 0) {
            return true;
        }
        shift += 7;
    }
    return false;
}

struct Field {
    std::uint32_t number = 0;
    std::uint32_t wire = 0;
    std::uint64_t value = 0;
    std::size_t begin = 0;
    std::size_t length = 0;
};

bool next_field(const Bytes& bytes, std::size_t& pos, Field& field) {
    if (pos >= bytes.size()) {
        return false;
    }
    std::uint64_t tag = 0;
    if (!read_varint(bytes, pos, tag)) {
        return false;
    }
    field = {};
    field.number = static_cast<std::uint32_t>(tag >> 3);
    field.wire = static_cast<std::uint32_t>(tag & 0x7);
    if (field.number == 0) {
        return false;
    }
    if (field.wire == kVarint) {
        return read_varint(bytes, pos, field.value);
    }
    if (field.wire == kLengthDelimited) {
        std::uint64_t length = 0;
        if (!read_varint(bytes, pos, length) || length > bytes.size() - pos) {
            return false;
        }
        field.begin = pos;
        field.length = static_cast<std::size_t>(length);
        pos += field.length;
        return true;
    }
    return false;
}


std::string field_text(const Bytes& bytes, const Field& field) {
    if (field.wire != kLengthDelimited || field.begin + field.length > bytes.size()) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(bytes.data() + field.begin), field.length);
}

core::KeyCode key_from_value(std::uint64_t value) {
    return static_cast<core::KeyCode>(static_cast<int>(value));
}

void append_key(std::vector<core::KeyCode>& keys, std::uint64_t value) {
    const auto key = key_from_value(value);
    if (static_cast<int>(key) != 0 &&
        std::find(keys.begin(), keys.end(), key) == keys.end() &&
        keys.size() < 4) {
        keys.push_back(key);
    }
}

std::string base64_encode(const Bytes& bytes) {
    static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::uint32_t a = bytes[i];
        const std::uint32_t b = i + 1 < bytes.size() ? bytes[i + 1] : 0;
        const std::uint32_t c = i + 2 < bytes.size() ? bytes[i + 2] : 0;
        const std::uint32_t triple = (a << 16) | (b << 8) | c;
        out.push_back(alphabet[(triple >> 18) & 0x3F]);
        out.push_back(alphabet[(triple >> 12) & 0x3F]);
        out.push_back(i + 1 < bytes.size() ? alphabet[(triple >> 6) & 0x3F] : '=');
        out.push_back(i + 2 < bytes.size() ? alphabet[triple & 0x3F] : '=');
    }
    return out;
}

int base64_value(char ch) {
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '+') return 62;
    if (ch == '/') return 63;
    return -1;
}

bool base64_decode(const std::string& text, Bytes& out) {
    out.clear();
    int value = 0;
    int bits = -8;
    for (const char ch : text) {
        if (ch == '=') {
            break;
        }
        const int decoded = base64_value(ch);
        if (decoded < 0) {
            continue;
        }
        value = (value << 6) | decoded;
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<std::uint8_t>((value >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return !out.empty();
}

std::uint64_t bool_mask(const std::array<bool, 20>& values) {
    std::uint64_t mask = 0;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (values[i]) {
            mask |= (1ULL << i);
        }
    }
    return mask;
}

void apply_bool_mask(std::array<bool, 20>& values, std::uint64_t mask) {
    for (std::size_t i = 0; i < values.size(); ++i) {
        values[i] = (mask & (1ULL << i)) != 0;
    }
}

Bytes encode_swap_profile(const SwapProfile& profile) {
    Bytes out;
    field_string(out, 1, profile.name);
    write_keybind(out, 2, profile.keybind);
    field_s64(out, 3, profile.swap_count);
    field_s64(out, 4, profile.swap_delay_ms);
    field_s64(out, 5, profile.pause_delay_ms);
    field_s64(out, 6, profile.untick_delay_ms);
    field_s64(out, 7, profile.ending_loadout);
    // Fields 8/12/20 are the legacy exclusive port selection, still written
    // (derived) so older clients importing this blob get a sensible setup.
    field_bool(out, 8, profile.ul_3074 || !profile.ul_27k);
    field_u64(out, 9, bool_mask(profile.loadout_enabled));
    for (const int x : profile.loadout_x) field_s64(out, 10, x);
    for (const int y : profile.loadout_y) field_s64(out, 11, y);
    field_bool(out, 12, profile.dl_3074 || profile.dl_27k);
    field_bool(out, 13, profile.auto_disable_buffering);
    field_bool(out, 14, profile.close_inventory);
    field_bool(out, 15, profile.vanilla_mode);
    field_bool(out, 16, profile.advanced_delay);
    field_bool(out, 17, profile.swap_counter_enabled);
    field_s64(out, 18, profile.watch_x);
    field_s64(out, 19, profile.watch_y);
    field_bool(out, 20, !profile.any_ports());
    field_bool(out, 21, profile.ul_3074);
    field_bool(out, 22, profile.ul_27k);
    field_bool(out, 23, profile.dl_3074);
    field_bool(out, 24, profile.dl_27k);
    field_s64(out, 25, profile.dl_untick_delay_ms);
    field_bool(out, 26, profile.custom_order);
    field_string(out, 27, profile.order);
    field_bool(out, 28, profile.weird_ending);
    field_s64(out, 31, profile.loadout_delay_ms);
    field_bool(out, 32, profile.hover_check);
    field_bool(out, 33, profile.blink_check);
    field_bool(out, 34, profile.per_click_delays);
    field_string(out, 35, format_click_delays(profile));
    field_bool(out, 36, profile.custom_ending);
    field_string(out, 37, format_ending_waits(profile));
    field_bool(out, 38, profile.fps_tune);
    field_s64(out, 39, profile.fps_tune_frames);
    return out;
}

void apply_swap_profile(const Bytes& bytes, SwapProfile& profile) {
    profile.keybind.clear();
    profile.loadout_enabled.fill(false);
    profile.loadout_x.fill(0);
    profile.loadout_y.fill(0);
    profile.per_click_delays = false;
    profile.click_delays.fill(0);
    profile.custom_ending = false;
    profile.fps_tune = false;
    profile.fps_tune_frames = 2;
    profile.ending_click_count = SwapProfile{}.ending_click_count;
    profile.ending_waits = SwapProfile{}.ending_waits;
    std::size_t x_index = 0;
    std::size_t y_index = 0;
    // Legacy port selection, only applied when the blob predates fields 21-24.
    bool legacy_3074 = true;
    bool legacy_dl = false;
    bool legacy_none = false;
    bool has_port_flags = false;
    for (std::size_t pos = 0; pos < bytes.size();) {
        Field f;
        // A malformed field means the rest can't be trusted to line up:
        // stop there (it used to resync on whatever byte came next).
        if (!next_field(bytes, pos, f)) break;
        if (f.wire == kLengthDelimited && f.number == 1) profile.name = field_text(bytes, f);
        if (f.wire == kVarint && f.number == 2) append_key(profile.keybind, f.value);
        if (f.wire == kVarint && f.number == 3) {
            // Fields decode in a single forward pass in field-number order, so
            // field 15 (vanilla_mode) isn't known yet here to pick the exact
            // K3 (999) vs Vanilla (60000) bound the text-config loader uses.
            // Clamp to the wider union range as a sanity check only; the UI's
            // commit_number_edit() enforces the precise per-mode bound.
            profile.swap_count = std::clamp(static_cast<int>(zigzag_decode(f.value)), 1, 60000);
        }
        if (f.wire == kVarint && f.number == 4) profile.swap_delay_ms = static_cast<int>(zigzag_decode(f.value));
        if (f.wire == kVarint && f.number == 5) profile.pause_delay_ms = static_cast<int>(zigzag_decode(f.value));
        if (f.wire == kVarint && f.number == 6) profile.untick_delay_ms = static_cast<int>(zigzag_decode(f.value));
        if (f.wire == kVarint && f.number == 7) profile.ending_loadout = static_cast<int>(zigzag_decode(f.value));
        if (f.wire == kVarint && f.number == 8) legacy_3074 = f.value != 0;
        if (f.wire == kVarint && f.number == 9) apply_bool_mask(profile.loadout_enabled, f.value);
        if (f.wire == kVarint && f.number == 10 && x_index < profile.loadout_x.size()) {
            profile.loadout_x[x_index++] = static_cast<int>(zigzag_decode(f.value));
        }
        if (f.wire == kVarint && f.number == 11 && y_index < profile.loadout_y.size()) {
            profile.loadout_y[y_index++] = static_cast<int>(zigzag_decode(f.value));
        }
        if (f.wire == kVarint && f.number == 12) legacy_dl = f.value != 0;
        if (f.wire == kVarint && f.number == 13) profile.auto_disable_buffering = f.value != 0;
        if (f.wire == kVarint && f.number == 14) profile.close_inventory = f.value != 0;
        if (f.wire == kVarint && f.number == 15) profile.vanilla_mode = f.value != 0;
        if (f.wire == kVarint && f.number == 16) profile.advanced_delay = f.value != 0;
        if (f.wire == kVarint && f.number == 17) profile.swap_counter_enabled = f.value != 0;
        if (f.wire == kVarint && f.number == 18) profile.watch_x = static_cast<int>(zigzag_decode(f.value));
        if (f.wire == kVarint && f.number == 19) profile.watch_y = static_cast<int>(zigzag_decode(f.value));
        if (f.wire == kVarint && f.number == 20) legacy_none = f.value != 0;
        if (f.wire == kVarint && f.number == 21) { profile.ul_3074 = f.value != 0; has_port_flags = true; }
        if (f.wire == kVarint && f.number == 22) { profile.ul_27k = f.value != 0; has_port_flags = true; }
        if (f.wire == kVarint && f.number == 23) { profile.dl_3074 = f.value != 0; has_port_flags = true; }
        if (f.wire == kVarint && f.number == 24) { profile.dl_27k = f.value != 0; has_port_flags = true; }
        if (f.wire == kVarint && f.number == 25) profile.dl_untick_delay_ms = static_cast<int>(zigzag_decode(f.value));
        if (f.wire == kVarint && f.number == 26) profile.custom_order = f.value != 0;
        if (f.wire == kLengthDelimited && f.number == 27) profile.order = field_text(bytes, f);
        if (f.wire == kVarint && f.number == 28) profile.weird_ending = f.value != 0;
        if (f.wire == kVarint && f.number == 31) profile.loadout_delay_ms = static_cast<int>(zigzag_decode(f.value));
        if (f.wire == kVarint && f.number == 32) profile.hover_check = f.value != 0;
        if (f.wire == kVarint && f.number == 33) profile.blink_check = f.value != 0;
        if (f.wire == kVarint && f.number == 34) profile.per_click_delays = f.value != 0;
        if (f.wire == kLengthDelimited && f.number == 35) parse_click_delays(field_text(bytes, f), profile);
        if (f.wire == kVarint && f.number == 36) profile.custom_ending = f.value != 0;
        if (f.wire == kLengthDelimited && f.number == 37) parse_ending_waits(field_text(bytes, f), profile);
        if (f.wire == kVarint && f.number == 38) profile.fps_tune = f.value != 0;
        if (f.wire == kVarint && f.number == 39) profile.fps_tune_frames = std::clamp(static_cast<int>(zigzag_decode(f.value)), 1, 5);
    }

    if (!has_port_flags) {
        apply_legacy_swap_ports(profile, legacy_3074, legacy_dl, legacy_none);
    }
    // Shared blobs are untrusted: clamp after decoding, now that vanilla_mode
    // (which picks the swap_count range) is known.
    sanitize_swap_profile(profile);
}

} // namespace

std::string encode_swap_profile_base64(const SwapProfile& profile) {
    return base64_encode(encode_swap_profile(profile));
}

bool apply_swap_profile_base64(const std::string& encoded, SwapProfile& profile) {
    Bytes bytes;
    if (!base64_decode(encoded, bytes)) {
        return false;
    }
    apply_swap_profile(bytes, profile);
    return true;
}

} // namespace vermillion::config
