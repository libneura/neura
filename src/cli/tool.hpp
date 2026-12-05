#pragma once

// The registry of the Neura tools and the rules that tie them together
// (docs/design/Products030.md): which executable serves each `neura`
// command, the component it belongs to, the dispatch token that `neura`
// passes to a tool, and the version and help of a tool run by itself. It
// depends on nothing but the generated version header, so the dispatcher
// links only this.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace neura::tool {

enum class Component { Core, Sdk, Service };

// The documentation name of a component: "Neura core", "Neura-sdk", ...
std::string_view component_name(Component component);

// One `neura <command>`: the executable that serves it, the command word
// passed to that executable, and the component that ships it.
struct Command {
    std::string_view command;
    std::string_view tool;
    std::string_view word;
    Component component;
};

// One executable next to `neura`. Its first word is its default command.
struct Tool {
    std::string_view name;
    Component component;
    std::span<const std::string_view> words;
};

std::span<const Command> commands();
std::span<const Tool> tools();
const Command* find_command(std::string_view command);
const Tool* find_tool(std::string_view name);

// The service component's executable; `neura runtime` needs it.
inline constexpr std::string_view service_executable = "neurad";

// The 0.2 message for a missing or unknown command.
inline constexpr const char* command_list =
    "expected check, prove, docs, emit-ir, build, inspect, run, test, disassemble, assemble, decompile, c-bindings, "
    "doctor, update, uninstall, explain, tags, version, or help";

// The line `neura --version` prints, without the newline.
std::string version_line();

// The usage text of `neura help`.
const char* usage_text();
void usage(std::ostream& out);

// The file name of an executable on this platform (".exe" on Windows).
std::string executable_file(std::string_view name);

// The real path of the running executable: /proc/self/exe on Linux, the
// loader's path on macOS, the module's final path on Windows
// (platform::executable_path), else `launch` resolved against PATH.
std::filesystem::path executable_path(const std::filesystem::path& launch);

// The argument `neura` puts first when it starts a tool.
inline constexpr std::string_view dispatch_prefix = "--neura-dispatch=";
std::string dispatch_token();

// A tool's start: strips the dispatch token, checks that it names this
// build, and answers `--help` and `--version` given alone. On Windows it
// first sets up the process as every tool needs it (W10): no error dialogs,
// binary standard streams, UTF-8 console output, DLL loads from the system
// directories only, exit statuses 130, 131 and 129 for console events that
// no handler of the tool takes, and Windows 10 version 2004 or later (W03).
// The result holds
// an exit status when the tool must stop, else the argument vector of the
// command, whose element 1 is always one of the tool's command words.
struct Start {
    std::optional<int> status;
    std::vector<std::string> arguments;
};
Start start(const Tool& tool, int argc, char** argv);

// A lease: a file descriptor on POSIX, a HANDLE value on Windows (which
// never collides with -1, INVALID_HANDLE_VALUE).
#ifdef _WIN32
using LeaseHandle = std::intptr_t;
#else
using LeaseHandle = int;
#endif
inline constexpr LeaseHandle no_lease = -1;

// The handle of the shared lease this process holds on its installed
// generation (docs/design/Lifecycle030.md, "Generations in use"), or
// no_lease.
LeaseHandle lease_descriptor();

// Takes the shared lease of the generation that holds `executable`, the
// real path of the running executable, when it is
// <root>/versions/<generation>/bin/<tool>: a shared lock on
// <root>/leases/<generation>, not inherited by children; a lock held
// exclusively is waited for. POSIX locks with flock on a close-on-exec
// descriptor; Windows with LockFileEx over the whole file on a
// non-inheritable handle opened with FILE_SHARE_READ | FILE_SHARE_WRITE |
// FILE_SHARE_DELETE. Returns the handle, which the caller owns, or no_lease
// when the process runs without a lease (not an installed generation, a
// root without leases/ that a 0.2 client made, or a file system that cannot
// lock). Sets `removed` when the generation was removed or is being
// removed, which the caller reports.
LeaseHandle take_lease(const std::filesystem::path& executable, bool& removed);
#ifndef _WIN32
// The same for a path in a C string, which the dispatcher uses so that it
// needs no std::filesystem code.
int take_lease(const char* executable, bool& removed);
#endif

// The message for `removed`.
inline constexpr const char* removed_generation_message = "neura: this generation of neura was removed; run the command again\n";

// Pointers into `arguments` for code that takes argc and argv.
std::vector<char*> argv_of(std::vector<std::string>& arguments);

// The stack of the thread that runs a tool's compiler work: 2 GiB on every
// platform. The compiler recurses over the syntax tree and over declarations
// resolved inside one another, and the language's nesting limits
// (docs/lang/CoreLanguage.md, "Limits") are chosen so that the deepest of
// those walks fits in this stack four times over, in a sanitized build too.
// The size is reserved, not committed: a program uses only the pages its
// nesting needs.
inline constexpr std::size_t compiler_stack_bytes = std::size_t{1} << 31;

// Runs `body` on a new thread whose stack is compiler_stack_bytes, waits for
// it, and returns its result; an exception that `body` throws is rethrown
// here. Every tool that parses or lowers source runs its command through
// this (cli/driver_sdk.cpp, CommandThread::compiler), so that acceptance
// never depends on the host's default stack. When the thread cannot be
// started, the tool fails with a message that says what to raise, and
// status 1; it does not fall back to its own stack. Tools that never compile
// do not start the thread, so a refused reservation does not affect them.
int run_on_compiler_stack(const std::function<int()>& body);

} // namespace neura::tool
