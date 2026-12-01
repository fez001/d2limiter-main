#pragma once

#include "config/Config.h"
#include "core/PacketProvider.h"
#include "modules/Modules.h"
#include "backend/WinDivertBackend.h"

#include <memory>
#include <string>
#include <vector>

namespace vermillion::interception {

class InterceptionManager {
public:
    explicit InterceptionManager(config::Config& config);
    ~InterceptionManager();

    InterceptionManager(const InterceptionManager&) = delete;
    InterceptionManager& operator=(const InterceptionManager&) = delete;

    void initialize();
    void start_all_modules();
    void stop_all_modules();
    // Force every port module off (PVE/PVP sub-states + togglable modules). Used
    // by the main-window "WinDivert Inactive" master switch.
    void disable_all_ports();
    bool start_live_backend();
    void stop_live_backend();
    [[nodiscard]] bool live_backend_running() const;
    [[nodiscard]] std::string live_backend_error() const;

    [[nodiscard]] core::PacketProviderBase* provider(const std::string& name);
    [[nodiscard]] core::Tcp30000Provider* tcp_30000();
    [[nodiscard]] modules::PacketModuleBase* module(const std::string& name);
    [[nodiscard]] modules::PveModule* pve();
    [[nodiscard]] modules::PvpModule* pvp();
    [[nodiscard]] const config::Config& config() const;

    [[nodiscard]] const std::vector<std::unique_ptr<core::PacketProviderBase>>& providers() const;
    [[nodiscard]] const std::vector<std::unique_ptr<modules::PacketModuleBase>>& modules() const;

private:
    template <typename T>
    T* add_provider(std::unique_ptr<T> provider) {
        auto* raw = provider.get();
        providers_.push_back(std::move(provider));
        return raw;
    }

    template <typename T>
    T* add_module(std::unique_ptr<T> module) {
        auto* raw = module.get();
        modules_.push_back(std::move(module));
        return raw;
    }

    config::Config& config_;
    bool initialized_ = false;
    std::vector<std::unique_ptr<core::PacketProviderBase>> providers_;
    std::vector<std::unique_ptr<modules::PacketModuleBase>> modules_;
    std::unique_ptr<backend::WinDivertBackend> backend_;

    core::XboxProvider* xbox_ = nullptr;
    core::PlayersProvider* players_ = nullptr;
    core::Tcp7500Provider* tcp_7500_ = nullptr;
    core::Tcp30000Provider* tcp_30000_ = nullptr;
    modules::PveModule* pve_ = nullptr;
    modules::PvpModule* pvp_ = nullptr;
};

} // namespace vermillion::interception
