#include "container.hpp"

#include "neura/version.hpp"
#include "nvr/format.hpp"
#include "platform/console.hpp"
#include "platform/host_memory.hpp"
#include "platform/self.hpp"
#include "platform/text.hpp"
#include "runner/runner.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef __linux__
#include <sys/auxv.h>
#endif

namespace {

constexpr std::string_view triple = NEURA_LAUNCHER_TRIPLE;
constexpr std::string_view toolchain_version = neura::version::full;

consteval auto descriptor_bytes() {
    constexpr std::string_view magic = "NEURA-LAUNCHER-1";
    std::array<std::uint8_t, magic.size() + 4 + triple.size() + 1 + 2 + 2 + 4 + 4 + toolchain_version.size()> bytes{};
    std::size_t next = 0;
    const auto raw = [&](std::string_view text) {
        for (const auto value : text) bytes[next++] = static_cast<std::uint8_t>(value);
    };
    const auto number = [&](std::uint32_t value, unsigned width) {
        for (unsigned byte = 0; byte < width; ++byte) bytes[next++] = static_cast<std::uint8_t>(value >> (8 * byte));
    };
    raw(magic);
    number(triple.size(), 4);
    raw(triple);
    number(NEURA_LAUNCHER_FLAVOR, 1);
    number(neura::nvr::major_version, 2);
    number(neura::nvr::minor_version, 2);
    number(neura::launcher::container_version, 4);
    number(toolchain_version.size(), 4);
    raw(toolchain_version);
    return bytes;
}

#ifndef _WIN32
[[gnu::used]] constinit const auto descriptor = descriptor_bytes();
#endif

// Reads NEURA_RUN_OPTIONS. The variable can only restrict or observe: a
// --deny option removes a group from `capabilities`, which starts as the
// policy's grant, and no option adds one; a limit is the smaller of the
// policy's and the variable's. The task quantum is the policy's alone,
// because it decides how tasks interleave.
neura::runner::RunOptions run_options(const neura::launcher::Policy& policy, neura::nvm::Capabilities& capabilities) {
    neura::runner::RunOptions options;
    options.limits = policy.limits;
    if (policy.sealed) return options;
    const auto* text = std::getenv("NEURA_RUN_OPTIONS");
    if (!text) return options;
    std::string_view input(text);
    const auto next = [&]() {
        const auto first = input.find_first_not_of(" \t");
        if (first == std::string_view::npos) return std::string_view{};
        input.remove_prefix(first);
        const auto end = input.find_first_of(" \t");
        const auto token = input.substr(0, end);
        input.remove_prefix(token.size());
        return token;
    };
    const auto limit = [&](std::string_view flag) {
        const auto token = next();
        std::uint64_t value = 0;
        if (!token.empty()) {
            const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), value);
            if (error == std::errc{} && end == token.data() + token.size() && value != 0) return value;
        }
        throw std::runtime_error("NEURA_RUN_OPTIONS: expected a positive integer after " + std::string(flag));
    };
    for (auto flag = next(); !flag.empty(); flag = next()) {
        if (flag == "--max-steps") {
            options.limits.max_steps = std::min(options.limits.max_steps, limit(flag));
        } else if (flag == "--max-frames") {
            options.limits.max_frames = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(options.limits.max_frames, limit(flag)));
        } else if (flag == "--max-heap-cells") {
            options.limits.max_heap_cells = std::min(options.limits.max_heap_cells, limit(flag));
        } else if (flag == "--max-stack-cells") {
            options.limits.max_stack_cells = std::min(options.limits.max_stack_cells, limit(flag));
        } else if (flag == "--max-tasks") {
            options.limits.max_tasks = std::min(options.limits.max_tasks, limit(flag));
        } else if (flag == "--max-queued-messages") {
            options.limits.max_queued_messages = std::min(options.limits.max_queued_messages, limit(flag));
        } else if (flag == "--max-pending-requests") {
            options.limits.max_pending_requests = std::min(options.limits.max_pending_requests, limit(flag));
        } else if (flag == "--parallel-workers") {
            // Fewer workers change wall time only: a parallel map means the
            // same under any number of them.
            options.limits.parallel_workers = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(options.limits.parallel_workers, limit(flag)));
        } else if (flag == "--task-dump" || flag == "--task-dump=text") {
            options.task_dump = neura::nvm::TaskDumpFormat::Text;
        } else if (flag == "--task-dump=json") {
            options.task_dump = neura::nvm::TaskDumpFormat::Json;
        } else if (flag == "--trace-events") {
            const auto path = next();
            if (path.empty()) throw std::runtime_error("NEURA_RUN_OPTIONS: expected a value after --trace-events");
            options.trace_events = neura::platform::path_from_utf8(path);
        } else if (flag == "--trace-wall-time") {
            options.trace_wall_time = true;
        } else if (flag == "--deny-fs") {
            capabilities.fs = false;
            capabilities.fs_prefixes.clear();
        } else if (flag == "--deny-net") {
            capabilities.net = false;
        } else if (flag == "--deny-raw") {
            capabilities.raw = false;
        } else if (flag == "--deny-ebpf") {
            capabilities.ebpf = false;
        } else if (flag == "--deny-http-client") {
            capabilities.http_client = false;
            capabilities.http_client_origins.reset();
        } else if (flag == "--deny-env") {
            capabilities.env = false;
        } else if (flag == "--deny-clock") {
            capabilities.clock = false;
        } else if (flag == "--deny-entropy") {
            capabilities.entropy = false;
        } else if (flag == "--deny-native") {
            capabilities.native = false;
        } else if (flag == "--deny-all") {
            capabilities = {};
        } else if (flag == "--no-gpu" || flag == "--gpu=off") {
            // Both options request the CPU mode this launcher already uses.
        } else if (flag == "--tier=0" || flag == "--tier=1" || flag == "--tier=2") {
            // The tier changes only speed, and the variable can only lower it.
            options.limits.tier = std::min<std::uint8_t>(options.limits.tier, static_cast<std::uint8_t>(flag.back() - '0'));
        } else if (flag.starts_with("--jit=")) {
            // Native code for tier 2 changes only speed, like the tier.
            if (!neura::jit::parse_mode(std::string(flag.substr(6)), options.limits.jit)) {
                throw std::runtime_error("NEURA_RUN_OPTIONS: --jit expects off, on, or auto");
            }
        } else if (flag == "--tier-stats") {
            options.tier_stats = true;
        } else if (flag == "--stats") {
            options.stats = true;
        } else if (flag == "--profile") {
            options.limits.profile = true;
        } else if (flag == "--record" || flag == "--replay") {
            const auto path = next();
            if (path.empty()) {
                throw std::runtime_error("NEURA_RUN_OPTIONS: expected a value after " + std::string(flag));
            }
            (flag == "--record" ? options.record : options.replay) = neura::platform::path_from_utf8(path);
        } else {
            throw std::runtime_error("NEURA_RUN_OPTIONS: " + std::string(flag) +
                                     " is not accepted by a native executable");
        }
    }
    if (options.record && options.replay) {
        throw std::runtime_error("NEURA_RUN_OPTIONS: --record and --replay cannot be combined");
    }
    return options;
}

// On Linux, /proc/self/exe is exact but needs
// procfs; a root file system without it falls back to the path the kernel
// recorded when it started the executable. The program name is not used:
// whoever starts the process chooses it, and it could name another
// executable with a different policy.
std::filesystem::path own_file() {
#ifdef _WIN32
    return neura::platform::executable_path();
#else
    std::vector<std::string> candidates{"/proc/self/exe"};
#ifdef __linux__
    if (const auto* execfn = reinterpret_cast<const char*>(getauxval(AT_EXECFN)); execfn && *execfn) {
        candidates.emplace_back(execfn);
    }
#endif
    std::string tried;
    for (const auto& candidate : candidates) {
        if (!tried.empty()) tried += ", ";
        tried += candidate;
        if (std::ifstream(candidate, std::ios::binary)) return candidate;
    }
    throw std::runtime_error("could not open the executable file (tried " + tried + ")");
#endif
}

} // namespace

#ifdef _WIN32
// The PE linker's /INCLUDE option retains this descriptor in the executable.
extern "C" {
extern constinit const auto neura_launcher_descriptor = descriptor_bytes();
}
#endif

int main(int argc, char** argv) {
    // Before the container is read (docs/runtime/NVM.md, "Host memory").
    neura::platform::end_process_when_host_memory_runs_out();
    const std::string_view name = argc > 0 && *argv[0] ? argv[0] : "neura-launcher";
    try {
        neura::platform::set_unattended_error_mode();
        neura::platform::set_binary_stdio();
        neura::platform::install_console_streams();
        const auto executable = neura::launcher::read_container(own_file());
        auto capabilities = executable.policy.capabilities;
        const auto options = run_options(executable.policy, capabilities);
        const auto image = neura::nvr::load(executable.image);
        std::vector<std::string> arguments;
        for (int i = 1; i < argc; ++i) arguments.emplace_back(argv[i]);
        neura::runner::Host host(capabilities);
        neura::runner::provide_native_library(image, host.services);
        return neura::runner::run(image, host, arguments, options, name, executable.image.size());
    } catch (const std::bad_array_new_length& error) {
        // A size the runtime should have refused first: a bug, status 70
        // (docs/runtime/NVM.md, "Host memory").
        neura::platform::exit_on_internal_error(error.what());
    } catch (const std::bad_alloc&) {
        neura::platform::exit_out_of_host_memory();
    } catch (const std::length_error& error) {
        neura::platform::exit_on_internal_error(error.what());
    } catch (const std::exception& error) {
        std::cerr << name << ": error: " << error.what() << '\n';
        return 1;
    }
}
