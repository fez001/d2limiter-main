#include "interception/InterceptionManager.h"

#include <algorithm>

namespace vermillion::interception {

InterceptionManager::InterceptionManager(config::Config& config)
    : config_(config) {}

InterceptionManager::~InterceptionManager() {
    // Modules first, while the backend still runs: unticking releases what
    // they hold, which needs a live WinDivert handle to actually be sent.
    // Then wait for their worker threads (paced replays, timed sequences)
    // before anything they use goes away.
    stop_all_modules();
    for (const auto& item : modules_) {
        item->join_background();
    }
    stop_live_backend();
    // Every WinDivert handle is closed now: unload the driver too, so it
    // doesn't stay loaded after BobLimt exits.
    if (backend_) {
        backend::WinDivertBackend::stop_driver();
    }
}

void InterceptionManager::initialize() {
    if (initialized_) {
        return;
    }

    initialized_ = true;

    players_ = add_provider(std::make_unique<core::PlayersProvider>());
    xbox_ = add_provider(std::make_unique<core::XboxProvider>());
    tcp_30000_ = add_provider(std::make_unique<core::Tcp30000Provider>());
    tcp_7500_ = add_provider(std::make_unique<core::Tcp7500Provider>());

    pve_ = add_module(std::make_unique<modules::PveModule>(*xbox_, config_.pve));
    pvp_ = add_module(std::make_unique<modules::PvpModule>(*players_, config_.pvp));
    auto* api = add_module(std::make_unique<modules::ApiModule>(*tcp_7500_));
    auto* block_30k = add_module(std::make_unique<modules::InstanceModule>(*tcp_30000_, config_.instance));
    auto* load_manip = add_module(std::make_unique<modules::InstanceLongModule>(*tcp_30000_, config_.instance_long_auto_resync));
    add_module(std::make_unique<modules::Instance30kSlowModule>(*tcp_30000_, config_.instance_slow_auto_resync));
    add_module(std::make_unique<modules::InstanceSuperModule>(*tcp_30000_, config_.instance_super_stall_ms));
    add_module(std::make_unique<modules::ReconnectModule>(*tcp_30000_));
    add_module(std::make_unique<modules::ReinjectModule>(*xbox_, *players_, config_));
    add_module(std::make_unique<modules::PauserModule>());
    add_module(std::make_unique<modules::SwapModule>(*pve_, *pvp_, *xbox_, *tcp_30000_, *load_manip, config_, config_.swap_profiles));
    // Added after the main modules so name lookups ("Reconnect", ...) keep
    // resolving to the 30k original.
    add_module(std::make_unique<modules::ReconnectModule>(*tcp_7500_, "Weasel", "7500 Reset"));
    add_module(std::make_unique<modules::WitnessButtonsModule>(*api, *pve_, config_));
    add_module(std::make_unique<modules::Shot7500Module>(*api, config_));
    add_module(std::make_unique<modules::FpsCapModule>(config_));

    xbox_->set_pve_module(pve_);
    tcp_30000_->set_freeze_active([block_30k] { return block_30k->activated(); });
}

void InterceptionManager::start_all_modules() {
    initialize();
    for (const auto& item : modules_) {
        item->start_listening();
    }
}

void InterceptionManager::stop_all_modules() {
    for (const auto& item : modules_) {
        item->stop_listening();
    }
}

void InterceptionManager::disable_all_ports() {
    initialize();
    // Clear every PVE/PVP sub-state directly (force_disable on PVE only toggles
    // inbound), then force-disable the remaining togglable modules. Used by the
    // main-window master switch so flipping "WinDivert Inactive" leaves nothing
    // blocking traffic.
    // Witness Buttons first: a run still going could tick 3074 UL / 7500
    // again after they are cleared below.
    if (auto* witness = module("WitnessButtons")) {
        witness->force_disable();
    }
    if (pve_) {
        pve_->toggle_inbound(false);
        pve_->toggle_outbound(false);
        pve_->toggle_slow_inbound(false);
        pve_->toggle_slow_outbound(false);
    }
    if (pvp_) {
        pvp_->toggle_inbound(false);
        pvp_->toggle_outbound(false);
    }
    for (const auto& item : modules_) {
        // FPS Cap isn't a network block: it stays as it is.
        if (item->togglable() && item->activated() && item->name() != "FpsCap") {
            item->force_disable();
        }
    }
}

bool InterceptionManager::start_live_backend() {
    initialize();
    if (!backend_) {
        backend_ = std::make_unique<backend::WinDivertBackend>();
    }
    return backend_->start(providers_);
}

void InterceptionManager::stop_live_backend() {
    if (backend_) {
        backend_->stop();
    }
}

bool InterceptionManager::live_backend_running() const {
    return backend_ && backend_->running();
}

std::string InterceptionManager::live_backend_error() const {
    return backend_ ? backend_->last_error() : std::string{};
}

core::PacketProviderBase* InterceptionManager::provider(const std::string& name) {
    initialize();
    const auto found = std::find_if(providers_.begin(), providers_.end(), [&](const auto& item) {
        return item->name().rfind(name, 0) == 0;
    });
    return found == providers_.end() ? nullptr : found->get();
}

core::Tcp30000Provider* InterceptionManager::tcp_30000() {
    initialize();
    return tcp_30000_;
}

modules::PacketModuleBase* InterceptionManager::module(const std::string& name) {
    initialize();
    const auto found = std::find_if(modules_.begin(), modules_.end(), [&](const auto& item) {
        return item->name() == name || item->name().rfind(name, 0) == 0 || item->display_name() == name;
    });
    return found == modules_.end() ? nullptr : found->get();
}

modules::PveModule* InterceptionManager::pve() {
    initialize();
    return pve_;
}

modules::PvpModule* InterceptionManager::pvp() {
    initialize();
    return pvp_;
}

const config::Config& InterceptionManager::config() const {
    return config_;
}

const std::vector<std::unique_ptr<core::PacketProviderBase>>& InterceptionManager::providers() const {
    return providers_;
}

const std::vector<std::unique_ptr<modules::PacketModuleBase>>& InterceptionManager::modules() const {
    return modules_;
}

} // namespace vermillion::interception
