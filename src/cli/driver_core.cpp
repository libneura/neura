#include "driver.hpp"

#include "lifecycle.hpp"
#include "platform/host_memory.hpp"

#include <exception>
#include <iostream>
#include <new>
#include <stdexcept>

namespace neura::cli {

// Commands after which an update notice may appear: the ones that do their
// work and exit. run and test execute user programs, and the lifecycle
// commands manage the install themselves.
bool shows_update_notice(Command command) {
    switch (command) {
    case Command::Check: case Command::Docs: case Command::EmitIr: case Command::Build: case Command::Inspect:
    case Command::Disassemble: case Command::Assemble: case Command::Decompile: case Command::CBindings:
        return true;
    default:
        return false;
    }
}

int core_options_main(std::vector<std::string> arguments, OptionsCommand command) {
    auto argv = neura::tool::argv_of(arguments);
    try {
        const auto options = read_options(static_cast<int>(arguments.size()), argv.data());
        const int status = command(options);
        if (status == 0 && shows_update_notice(options.command)) neura::lifecycle::update_notice(options.executable);
        return status;
    } catch (const RuntimeError& error) {
        std::cerr << "neura: runtime: " << error.what() << '\n';
        return error.status();
    } catch (const std::bad_array_new_length& error) {
        // A size the code should have refused first: a bug, status 70
        // (docs/runtime/NVM.md, "Host memory").
        platform::exit_on_internal_error(error.what());
    } catch (const std::bad_alloc&) {
        platform::exit_out_of_host_memory();
    } catch (const std::length_error& error) {
        platform::exit_on_internal_error(error.what());
    } catch (const std::exception& error) {
        std::cerr << "neura: error: " << error.what() << '\n';
    }
    return 1;
}

int core_protocol_main(const std::vector<std::string>& arguments, ProtocolCommand command) {
    try {
        const std::vector<std::string> rest(arguments.begin() + 2, arguments.end());
        return command(rest, executable_path(arguments.front()));
    } catch (const std::bad_array_new_length& error) {
        platform::exit_on_internal_error(error.what());
    } catch (const std::bad_alloc&) {
        platform::exit_out_of_host_memory();
    } catch (const std::length_error& error) {
        platform::exit_on_internal_error(error.what());
    } catch (const std::exception& error) {
        std::cerr << "neura: " << error.what() << '\n';
        return 1;
    }
}

} // namespace neura::cli
