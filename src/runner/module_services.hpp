#pragma once

#include "nvm/providers.hpp"

#include <memory>

namespace neura::runner {

// One handle space per host execution. Neither handles nor provider
// references are shared between executions.
class ModuleServices {
public:
    ModuleServices(nvm::ConsoleSink& output, nvm::ConsoleSink& error, nvm::ConsoleSource& input,
                   const nvm::Capabilities& capabilities);
    ~ModuleServices();
    void register_all(nvm::HostRegistry& registry);
    void end_run();

private:
    struct State;
    std::unique_ptr<State> state_;
    std::vector<std::unique_ptr<nvm::FunctionService>> services_;
};

} // namespace neura::runner
