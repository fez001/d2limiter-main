#pragma once

// Every action a bind can trigger, in one table. The Binds page, the keyboard
// and controller bind handling and the dashboard tiles all read it, so a
// module has the same name, hint and lock rules everywhere.

#include "config/Config.h"

#include <cstdint>
#include <vector>

namespace vermillion::ui::binds {

enum class Action : int {
    PveInbound,
    PveOutbound,
    PveSlowInbound,
    PveSlowOutbound,
    Reinject,
    PvpInbound,
    PvpOutbound,
    ApiBlock,
    ApiReset,
    Shot7500,
    Instance30k,
    InstanceSlow,
    InstanceSuper,
    Reconnect,
    LoadManipulation,
    WitnessButtons,
    GamePause,
    FpsCap,
    TimerArm,
    TimerPause,
    TimerReset,
    CrosshairToggle,
    Count
};

inline constexpr int kActionCount = static_cast<int>(Action::Count);

struct Info {
    Action action;
    const wchar_t* name;     // "3074 DL"
    const wchar_t* group;    // heading of the group this row starts, or nullptr
    const wchar_t* hint;     // hover text
    std::vector<core::KeyCode> config::KeybindSettings::*key;
    std::uint32_t config::PadBindSettings::*pad;
    // Port actions (and Game Pause) do nothing while the limiter is switched off.
    bool port;
    // Optional Config switch the action depends on (shown on the Binds page).
    bool config::Config::*gate;
    const wchar_t* gate_note;
};

// All actions, in Binds-page order (index == static_cast<int>(action)).
[[nodiscard]] const Info& info(Action action);
[[nodiscard]] const Info& info(int index);

// Short label for tight spots like the dashboard's ticked-module pills
// ("Load Manip").
[[nodiscard]] const wchar_t* short_name(Action action);

}  // namespace vermillion::ui::binds
