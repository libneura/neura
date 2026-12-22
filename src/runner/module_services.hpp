#pragma once

#include "nvm/providers.hpp"

#include <memory>
#include <set>
#include <string>

namespace neura::runner {

// One handle space per host execution. Neither handles nor provider
// references are shared between executions.
class ModuleServices {
public:
    // `run` is the service state of the host's run; it outlives this.
    ModuleServices(nvm::ConsoleSink& output, nvm::ConsoleSink& error, nvm::ConsoleSource& input,
                   const nvm::Capabilities& capabilities, nvm::StandardServices& run);
    ~ModuleServices();
    // Operator policy, configured before execution. Empty by default. No
    // guest service can grant trust or supply an expected digest.
    void set_trusted_archives(std::set<std::string> sha256);
    void register_all(nvm::HostRegistry& registry);
    void end_run();

private:
    struct State;
    std::unique_ptr<State> state_;
    std::vector<std::unique_ptr<nvm::FunctionService>> services_;
};

} // namespace neura::runner
