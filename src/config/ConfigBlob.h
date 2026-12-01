#pragma once

#include "config/Config.h"

#include <string>

namespace vermillion::config {

// One swap profile in a compact encoding, used to store non-live preset
// profiles in the text config as a single value each.
[[nodiscard]] std::string encode_swap_profile_base64(const SwapProfile& profile);
bool apply_swap_profile_base64(const std::string& encoded, SwapProfile& profile);

} // namespace vermillion::config
