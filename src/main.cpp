#include "config/Config.h"
#include "core/Tuning.h"
#include "bungie/ClearTracker.h"
#include "bungie/Presence.h"
#include "interception/InterceptionManager.h"
#include "log/PacketLog.h"
#include "system/FrameLimiter.h"
#include "ui/OverlayUi.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

// The folder BobLimt.exe is in. Settings, tuning.ini and the logs live there
// whatever folder it was started from (a shortcut's "Start in", a launcher,
// an elevated prompt in System32...).
std::filesystem::path executable_directory() {
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) {
            return std::filesystem::current_path();
        }
        if (length < buffer.size()) {
            buffer.resize(length);
            return std::filesystem::path(buffer).parent_path();
        }
        buffer.resize(buffer.size() * 2);  // long path: try a bigger buffer
    }
}

void print_status(vermillion::interception::InterceptionManager& manager) {
    std::cout << "Providers:\n";
    for (const auto& provider : manager.providers()) {
        std::cout << "  " << provider->name()
                  << " queue=" << provider->queue_size()
                  << " delayed=" << provider->delay_size()
                  << " enabled=" << (provider->enabled() ? "yes" : "no") << "\n";
    }

    std::cout << "Modules:\n";
    for (const auto& module : manager.modules()) {
        std::cout << "  " << module->name()
                  << " display=" << module->display_name()
                  << " enabled=" << (module->enabled() ? "yes" : "no")
                  << " active=" << (module->activated() ? "yes" : "no") << "\n";
    }
}

// Stops the tuning.ini watcher after everything that reads it is gone.
struct TuningGuard {
    ~TuningGuard() {
        vermillion::tuning::stop();
    }
};

// Stops the packet log writer last, after every window and module is gone.
struct PacketLogGuard {
    ~PacketLogGuard() {
        vermillion::packet_log::stop();
    }
};

} // namespace

int main(int argc, char** argv) {
    // FPS Cap's crash guard: a second, windowless BobLimt that only waits for
    // this one to exit and resumes Destiny if it left it paused. Checked
    // before anything else (no config, no WinDivert, no single-instance mutex).
    if (argc == 4 && std::string(argv[1]) == "--fps-watchdog") {
        return vermillion::system::FrameLimiter::run_watchdog(argv[2], argv[3]);
    }

    // Single-instance guard. A second process would paint its own overlay on
    // top of the first one. If we're already running, surface the existing
    // window and bail.
    HANDLE instance_mutex = CreateMutexW(nullptr, FALSE, L"Global\\BobLimtSingleInstance");
    if (instance_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(L"BobLimtMain", nullptr)) {
            ShowWindow(existing, SW_SHOW);
            SetForegroundWindow(existing);
        }
        return 0;
    }

    const auto app_directory = executable_directory();
    // Relative paths elsewhere (fonts, assets) resolve next to the exe too.
    std::error_code cwd_error;
    std::filesystem::current_path(app_directory, cwd_error);
    const auto config_path = app_directory / "BobLimt.cfg";
    const auto launch_log_path = app_directory / "BobLimt.launch.log";
    auto log_launch = [&](const std::string& message) {
        std::ofstream log(launch_log_path, std::ios::app);
        log << message << "\n";
    };
    {
        std::ofstream log(launch_log_path, std::ios::trunc);
        log << "launch\n";
    }
    auto config = vermillion::config::Config::load_or_default(config_path);

    bool console = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        console = console || arg == "--console";
    }

    TuningGuard tuning_guard;
    vermillion::tuning::start(app_directory);
    PacketLogGuard packet_log_guard;
    vermillion::packet_log::start(app_directory);
    vermillion::packet_log::set_enabled(config.packet_log_enabled);

    vermillion::interception::InterceptionManager manager(config);
    manager.initialize();
    manager.start_all_modules();

    std::cout << "BobLimt C++ core\n";

    if (manager.start_live_backend()) {
        std::cout << "WinDivert backend is running.\n";
    } else {
        const auto error = manager.live_backend_error().empty()
                               ? std::string("WinDivert backend failed to start.")
                               : manager.live_backend_error();
        log_launch("Backend failed: " + error);
        MessageBoxA(nullptr, error.c_str(), "BobLimt backend failed", MB_ICONERROR | MB_OK);
        return 1;
    }

    if (!console) {
        auto overlay_settings = vermillion::ui::from_config(config.overlay_ui);
        overlay_settings.show_raid_clears = config.show_raid_clears;
        overlay_settings.show_dungeon_clears = config.show_dungeon_clears;
        overlay_settings.raid_clears_position = {config.raid_clears_x, config.raid_clears_y};
        // The Bungie ID is only used for these public Bungie API lookups:
        // clears, current activity / fireteam and the run timer.
        vermillion::bungie::ClearTracker clear_tracker(config);
        vermillion::bungie::PresenceTracker presence_tracker(config);
        // Records land next to the config, not inside it: the config reader is a
        // flat key scanner with no way to express a variable-length list.
        vermillion::run::RunTimer run_timer(manager, presence_tracker, clear_tracker);
        run_timer.set_storage_path(config_path);
        run_timer.set_enabled(config.run_timer_enabled);
        // First-input stopwatch. MainWindow drives it and owns its on/off
        // switch; the overlay only reads it.
        vermillion::run::FirstInputTimer first_input;
        first_input.set_enabled(config.first_input_timer_enabled);
        vermillion::ui::OverlayWindow overlay(manager, clear_tracker, run_timer, first_input, config.keybinds);
        overlay.set_settings(overlay_settings);

        const auto instance = GetModuleHandleW(nullptr);
        if (!overlay.create(instance)) {
            log_launch("Failed to create overlay window. GetLastError=" + std::to_string(GetLastError()));
            std::cerr << "Failed to create overlay window.\n";
            return 1;
        }
        log_launch("Overlay created.");

        clear_tracker.start(overlay.hwnd());

        vermillion::ui::MainWindow main_window(manager, overlay, clear_tracker, presence_tracker, run_timer,
                                               first_input, config, config_path);
        if (!main_window.create(instance)) {
            log_launch("Failed to create main window. GetLastError=" + std::to_string(GetLastError()));
            std::cerr << "Failed to create main window.\n";
            return 1;
        }
        log_launch("Main window created.");
        presence_tracker.start(main_window.hwnd());

        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        return 0;
    }

    std::cout << "Commands: status, toggle pve-in, toggle pve-out, toggle pvp-in, toggle pvp-out, quit\n";
    std::string line;
    while (std::cout << "> " && std::getline(std::cin, line)) {
        if (line == "quit" || line == "exit") {
            break;
        }
        if (line == "status") {
            print_status(manager);
            continue;
        }
        if (line == "toggle pve-in") {
            manager.pve()->toggle_inbound(!manager.pve()->inbound());
            std::cout << "PVE inbound=" << (manager.pve()->inbound() ? "on" : "off") << "\n";
            continue;
        }
        if (line == "toggle pve-out") {
            manager.pve()->toggle_outbound(!manager.pve()->outbound());
            std::cout << "PVE outbound=" << (manager.pve()->outbound() ? "on" : "off") << "\n";
            continue;
        }
        if (line == "toggle pvp-in") {
            manager.pvp()->toggle_inbound(!manager.pvp()->inbound());
            std::cout << "PVP inbound=" << (manager.pvp()->inbound() ? "on" : "off") << "\n";
            continue;
        }
        if (line == "toggle pvp-out") {
            manager.pvp()->toggle_outbound(!manager.pvp()->outbound());
            std::cout << "PVP outbound=" << (manager.pvp()->outbound() ? "on" : "off") << "\n";
            continue;
        }

        std::cout << "unknown command\n";
    }

    return 0;
}
