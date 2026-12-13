#pragma once

// The command-line options of every Neura tool (Tooling.md): the commands,
// the option reader, and the usage text. The reader is shared by the
// sibling tools and the neura dispatcher's forms of each command, so a
// command reads its arguments the same way in both (Products030.md). It
// links no compiler code.

#include "c-import/c_import.hpp"
#include "tool.hpp"
#include "neura-ir/comptime.hpp"
#include "diagnostic_render.hpp"
#include "gpu_run.hpp"
#include "lifecycle.hpp"
#include "nvm/machine.hpp"
#include "nvm/providers.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace neura::cli {

namespace fs = std::filesystem;

using neura::tool::usage;

enum class Command {
    Check, Prove, Docs, EmitIr, Build, Inspect, Run, Test, Disassemble, Assemble, Decompile, CBindings,
    Version, Help, Doctor, Update, Uninstall, Explain, Tags
};

inline constexpr const char* commands = neura::tool::command_list;

// How `run` reaches the runtime (docs/design/Service030.md): directly, the
// default, or through the resident service.
enum class RuntimeMode { Off, Auto, Required };

enum class BuildProgressMode { Auto, Plain, Never };

// An error of the service options or of a service launch: printed after
// `neura: runtime: `, with its own exit status (1 for a usage error, 5 when
// the service ran nothing, 6 when the outcome is unknown).
class RuntimeError : public std::runtime_error {
public:
    RuntimeError(const std::string& message, int status) : std::runtime_error(message), status_(status) {}
    int status() const { return status_; }

private:
    int status_;
};

neura::nvm::Capabilities granted_capabilities();

struct Options {
    Command command = Command::Check;
    bool optimize = true;
    std::string application_target;
    bool contracts = false;
    bool contracts_check = false;
    bool openapi = false;
    std::optional<fs::path> contracts_project;
    std::optional<fs::path> contracts_lock;
    // `neura contracts --write`: replace contracts.lock (after the
    // compatibility check). Without it the command writes no lock.
    bool contracts_write = false;
    // `--contracts-lock-update` (a project build with --update-lock): create
    // or replace the lock that --contracts-lock names after checking it.
    bool contracts_lock_update = false;
    // `--project-root=<dir>`, from a project build: the project whose
    // neura.toml a checked SQL island reads.
    std::optional<fs::path> project_root;
    std::vector<std::string> package_roots;
    // emit-ir --equality-sites: print the program's equality sites for the
    // equality migration instead of the listing (neura-ir/equality_sites.hpp).
    bool equality_sites = false;
    // emit-ir --equality-sites-library: the same, with the library's sites.
    bool equality_sites_library = false;
    // emit-ir --equality-sites-0.3.0: the same, typed as check
    // --swap-equality types (neura::type_equality_as_030).
    bool equality_sites_030 = false;
    // check --swap-equality: the one-shot migration of class `==` and `===`
    // to 0.3.1 (docs/lang/Neura0.3.1.md, Equality).
    bool swap_equality = false;
    bool elide_nil_checks = true;
    bool source_map = true;
    // build: emit the optional LIFT section (--no-lift-hints omits it).
    bool lift_hints = true;
    // run and test: report blocks lifted and steps per execution tier.
    bool tier_stats = false;
    bool provenance = true;
    bool doxygen = false;
    bool native_executable = false;
    bool sealed = false;
    bool static_launcher = false;
    std::optional<std::string> native_target;
    std::optional<fs::path> launcher;
    // Report execution costs: steps, peak heap cells, and image size.
    bool stats = false;
    std::optional<neura::nvm::TaskDumpFormat> task_dump;
    // check --task-safety: report every function instead of only checking.
    bool task_safety = false;
    // run and test: --sql-pool <name>=<url> (docs/runtime/Sql.md).
    std::vector<std::string> sql_pools;
    // run and test: --sql-memory-bytes <n>, the bound on SQLite's memory.
    std::optional<std::string> sql_memory_bytes;
    // check --show-derived[=Name]: print the derived codec modules (empty: all of them).
    std::optional<std::string> show_derived;
    // check --fix: apply machine-applicable suggestions in place.
    bool fix = false;
    // check --fix --dry-run: report the edits instead of writing them.
    bool fix_dry_run = false;
    // check --fix-only=CODE,...: apply only the suggestions of these codes.
    std::vector<std::string> fix_only;
    // check --fix-library: allow edits to the working tree's own stdlib/.
    bool fix_library = false;
    // check --fix --syntax-only --stdin-filepath NAME: fix a fragment read
    // from standard input with the lexer's and the parser's fixes only.
    bool syntax_only = false;
    std::optional<std::string> stdin_filepath;
    // --max-errors was given.
    bool max_errors_set = false;
    // prove: deterministic normalization steps allowed per law.
    BuildInputs build_inputs{};
    std::optional<std::size_t> proof_fuel;
    bool verdict = false;
    // Editor test discovery and execution. Human terminal output is the default.
    bool list_tests = false;
    bool test_format_json = false;
    bool test_format_set = false;
    bool test_reporter_json = false;
    std::vector<std::string> test_filters;
    std::optional<fs::path> test_workspace;
    std::optional<fs::path> test_coverage;
    neura::cli::DiagnosticConfig diagnostics;
    BuildProgressMode progress = BuildProgressMode::Auto;
    bool verbose = false;
    std::optional<fs::path> trace_events;
    bool trace_wall_time = false;
    // Testing concurrent code (Concurrency.md section 14.4).
    bool virtual_time = false;
    std::uint64_t schedules = 1;
    std::uint64_t schedule_seed = 0;
    bool exploration_options = false;
    std::optional<fs::path> save_schedule;
    std::optional<fs::path> schedule;
    std::vector<fs::path> files;
    std::vector<fs::path> roots;
    fs::path library;
    fs::path executable;
    std::optional<fs::path> output;
    std::vector<std::string> arguments;
    neura::nvm::RunLimits limits;
    // The command-line tools start with every group granted; the C++
    // default of nvm::Capabilities denies every group.
    neura::nvm::Capabilities capabilities = granted_capabilities();
    std::set<std::string> trusted_modules;
    // An explicit --allow-native that is still in effect; the static
    // launcher cannot honor it.
    bool allow_native_requested = false;
    std::optional<fs::path> record;
    std::optional<fs::path> replay;
    std::optional<fs::path> each;
    // run --runtime=MODE; unset is the default, a direct run.
    std::optional<RuntimeMode> runtime;
    // run --detach --stdout=FILE --stderr=FILE [--stdin=FILE].
    bool detach = false;
    std::optional<fs::path> detach_stdout;
    std::optional<fs::path> detach_stderr;
    std::optional<fs::path> detach_stdin;
    // run --runtime-report=FILE: one JSON object about the launch.
    std::optional<fs::path> runtime_report;
    neura::cli::GpuOptions gpu;
    // C imports: header search and definitions, the libclang library, and
    // the C compiler and extra arguments that link the native library.
    neura::CImportOptions c_import;
    std::string cc;
    std::vector<std::string> link_arguments;
    // c-bindings: generate as if the import named libraries.
    bool linked = false;
    // explain: a code, or --list.
    std::string explain_code;
    bool explain_list = false;
    // update and uninstall.
    neura::lifecycle::UpdateOptions update;
    neura::lifecycle::UninstallOptions uninstall;
};

using neura::tool::executable_path;

// The standard library next to an executable in <prefix>/bin.
fs::path standard_library(const fs::path& executable);

// Reads `argv[1]` as the command and the rest as its options.
Options read_options(int argc, char** argv);

} // namespace neura::cli
