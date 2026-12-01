#include "ui/Binds.h"

#include <array>

namespace vermillion::ui::binds {
namespace {

using KS = config::KeybindSettings;
using PS = config::PadBindSettings;
using CF = config::Config;

const std::array<Info, kActionCount> kInfo{{
    {Action::PveInbound, L"3074 DL", L"3074",
     L"Blocks 3074 download: you stop receiving the other players' traffic. Press again to untick.",
     &KS::pve_inbound, &PS::pve_inbound, true, nullptr, nullptr},
    {Action::PveOutbound, L"3074 UL", nullptr,
     L"Blocks 3074 upload: other players stop receiving yours. Press again to untick.", &KS::pve_outbound,
     &PS::pve_outbound, true, nullptr, nullptr},
    {Action::PveSlowInbound, L"3074 DL Slow", nullptr,
     L"Delays your 3074 download by about a second instead of blocking it.", &KS::pve_slow_inbound,
     &PS::pve_slow_inbound, true, nullptr, nullptr},
    {Action::PveSlowOutbound, L"3074 UL Slow", nullptr,
     L"Delays your 3074 upload by about a second instead of blocking it.", &KS::pve_slow_outbound,
     &PS::pve_slow_outbound, true, nullptr, nullptr},
    {Action::Reinject, L"Reinject", nullptr,
     L"One press: sends what the chosen ports are holding (3074 by default; pick 27K, 30K, 7500 too under Modules > "
     L"Reinject) without unticking anything. With a duration it keeps letting traffic through for that long.",
     &KS::reinject,
     &PS::reinject, true, nullptr, nullptr},
    {Action::PvpInbound, L"27k DL", L"27K", L"Blocks 27K download. Press again to untick.", &KS::pvp_inbound,
     &PS::pvp_inbound, true, nullptr, nullptr},
    {Action::PvpOutbound, L"27k UL", nullptr, L"Blocks 27K upload. Press again to untick.", &KS::pvp_outbound,
     &PS::pvp_outbound, true, nullptr, nullptr},
    {Action::ApiBlock, L"7500", L"7500",
     L"Blocks 7500 (Bungie's servers: inventory, loot, equips). Held packets are sent when you untick. Auto "
     L"untick is on the Modules page.",
     &KS::api_block, &PS::api_block, true, nullptr, nullptr},
    {Action::ApiReset, L"7500 Reset", nullptr,
     L"One press: resets the 7500 connection so the game opens a fresh one.", &KS::weasel, &PS::weasel, true,
     nullptr, nullptr},
    {Action::Shot7500, L"7500 Shot", nullptr,
     L"Only works while 7500 is ticked: holds left click (shoots), unticks 7500 shortly after, then lets go of the "
     L"click. Times are under Modules > 7500. Press again to stop early. With 7500 off it does nothing.",
     &KS::shot_7500, &PS::shot_7500, true, nullptr, nullptr},
    {Action::Instance30k, L"30k", L"30K",
     L"Blocks the instance server connection (port 30000). Press again to untick.", &KS::instance_30k,
     &PS::instance_30k, true, nullptr, nullptr},
    {Action::InstanceSlow, L"30k Slow", nullptr,
     L"Delays incoming 30000 traffic by a few seconds instead of blocking it. Keepalives still pass so you stay "
     L"connected.",
     &KS::instance_slow, &PS::instance_slow, true, nullptr, nullptr},
    {Action::InstanceSuper, L"Super 30k", nullptr,
     L"Stalls the 30000 connection in repeated bursts. Stall length is on the Modules page.", &KS::instance_super,
     &PS::instance_super, true, nullptr, nullptr},
    {Action::Reconnect, L"Reconnect", nullptr,
     L"One press: resets the 30000 connection so the game reconnects to the instance.", &KS::reconnect,
     &PS::reconnect, true, nullptr, nullptr},
    {Action::LoadManipulation, L"Load Manipulation", nullptr,
     L"Holds incoming 30000 traffic during a load for the duration set on the Modules page.",
     &KS::load_manipulation, &PS::load_manipulation, true, nullptr, nullptr},
    {Action::WitnessButtons, L"Witness Buttons", L"WITNESS",
     L"One press: ticks 7500, clicks, presses Escape, ticks 3074 UL a set time before 7500 unticks, unticks 7500, "
     L"clicks 3 times, then unticks 3074 UL. Press again to cancel. Waits are under Modules > Witness Buttons.",
     &KS::witness_buttons, &PS::witness_buttons, true, nullptr, nullptr},
    {Action::GamePause, L"Game Pause", L"GAME",
     L"Freezes Destiny completely (suspends the process). Press again to resume it. Only works while the limiter "
     L"is on.",
     &KS::game_pause, &PS::game_pause, true, nullptr, nullptr},
    {Action::FpsCap, L"FPS Cap", nullptr,
     L"Caps Destiny's FPS live while ticked, like RTSS (any GPU, nothing injected). Press again to remove the cap. "
     L"Cap and tuning are under Modules > FPS Cap. Works with the limiter off.",
     &KS::fps_cap, &PS::fps_cap, false, nullptr, nullptr},
    {Action::TimerArm, L"Arm Timer", L"FIRST INPUT TIMER", L"Arms the first input timer: it starts on your next input.",
     &KS::first_input_arm, &PS::first_input_arm, false, &CF::first_input_timer_enabled, L"timer is off in Settings"},
    {Action::TimerPause, L"Pause / Resume", nullptr, L"Pauses or resumes the first input timer.",
     &KS::first_input_pause, &PS::first_input_pause, false, &CF::first_input_timer_enabled,
     L"timer is off in Settings"},
    {Action::TimerReset, L"Reset Timer", nullptr, L"Resets the first input timer to zero.", &KS::first_input_reset,
     &PS::first_input_reset, false, &CF::first_input_timer_enabled, L"timer is off in Settings"},
    {Action::CrosshairToggle, L"Toggle Crosshair", L"CROSSHAIR",
     L"Shows or hides the on-screen crosshair (set it up on the Crosshair page).", &KS::crosshair_toggle,
     &PS::crosshair_toggle, false, nullptr, nullptr},
}};

}  // namespace

const Info& info(Action action) {
    return info(static_cast<int>(action));
}

const Info& info(int index) {
    if (index < 0 || index >= kActionCount) {
        index = 0;
    }
    return kInfo[static_cast<std::size_t>(index)];
}

const wchar_t* short_name(Action action) {
    switch (action) {
        case Action::LoadManipulation:
            return L"Load Manip";
        default:
            return info(action).name;
    }
}

}  // namespace vermillion::ui::binds
