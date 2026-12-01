#pragma once

#include <string>

// Version shown in the app. build.ps1 bakes the real one in with
// /DBOBLIMT_APP_VERSION="x.y.z"; this is the fallback for other builds.
#ifndef BOBLIMT_APP_VERSION
#define BOBLIMT_APP_VERSION "5.0.110"
#endif

namespace vermillion::app {

[[nodiscard]] inline std::string version() {
    return BOBLIMT_APP_VERSION;
}

}  // namespace vermillion::app
