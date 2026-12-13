#include "driver.hpp"

#include "build_progress.hpp"
#include "diagnostic_render.hpp"
#include "lifecycle.hpp"
#include "platform/console.hpp"
#include "platform/text.hpp"
#include "tool.hpp"
#include "util/diagnostic.hpp"
#include "util/source_map.hpp"

#include <charconv>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string_view>

#ifndef _WIN32
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace neura::cli {

namespace {

// Whether human diagnostics are colored (Tooling.md, Diagnostics).
bool use_color(neura::cli::ColorChoice choice) {
#ifdef _WIN32
    // A console shows the escape sequences as colors only with virtual
    // terminal processing on, which --color=always turns on as well. A
    // console that refuses it (the legacy console) gets no color from auto;
    // NUL, pipes and files are not terminals.
    if (choice == neura::cli::ColorChoice::Always) neura::platform::enable_terminal_colors(2);
#endif
    if (choice != neura::cli::ColorChoice::Auto) return choice == neura::cli::ColorChoice::Always;
    if (const char* no_color = std::getenv("NO_COLOR"); no_color && *no_color) return false;
    if (const char* term = std::getenv("TERM"); term && std::string_view(term) == "dumb") return false;
#ifdef _WIN32
    return neura::platform::is_terminal(2) && neura::platform::enable_terminal_colors(2);
#else
    return ::isatty(2) == 1;
#endif
}

// The terminal width: the terminal's own, then COLUMNS, then 100.
std::size_t terminal_width() {
#ifdef _WIN32
    if (const auto columns = neura::platform::terminal_columns(2)) return static_cast<std::size_t>(*columns);
#else
    winsize size{};
    if (::ioctl(2, TIOCGWINSZ, &size) == 0 && size.ws_col > 0) return size.ws_col;
#endif
    if (const char* columns = std::getenv("COLUMNS"); columns && *columns) {
        std::size_t value = 0;
        const std::string_view text(columns);
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error == std::errc{} && end == text.data() + text.size() && value > 0) return value;
    }
    return 100;
}

int protocol_main(const std::vector<std::string>& arguments, ProtocolCommand command) {
    try {
        const std::vector<std::string> rest(arguments.begin() + 2, arguments.end());
        return command(rest, executable_path(arguments.front()));
    } catch (const neura::Diagnostic& error) {
        neura::cli::DiagnosticConfig config;
        neura::cli::DiagnosticPrinter print(config, {use_color(config.color), terminal_width()}, neura::SourceMap::global());
        print.errors(std::cerr, error);
        print.finish(std::cerr);
        return 1;
    } catch (const std::exception& error) { std::cerr << "neura: " << error.what() << '\n'; return 1; }
}

int options_main(std::vector<std::string> arguments, OptionsCommand command) {
    auto argv = neura::tool::argv_of(arguments);
    const int argc = static_cast<int>(arguments.size());
    // Warnings collect here while a command runs and print before its error
    // or at its end.
    neura::DiagnosticSink sink;
    const neura::DiagnosticSinkScope sink_scope(sink);
    neura::cli::DiagnosticConfig diagnostics;
    const auto printer = [&] {
        return neura::cli::DiagnosticPrinter(diagnostics, {use_color(diagnostics.color), terminal_width()},
                                             neura::SourceMap::global());
    };
    try {
        const auto options = read_options(argc, argv.data());
        diagnostics = options.diagnostics;
        std::optional<BuildProgress> progress;
        if (options.command == Command::Build && diagnostics.format == ErrorFormat::Human &&
            options.progress != BuildProgressMode::Never) {
            const char* term = std::getenv("TERM");
            const bool animate = options.progress == BuildProgressMode::Auto && platform::is_terminal(2) &&
                                 (!term || std::string_view(term) != "dumb");
            if (animate || options.verbose || options.progress == BuildProgressMode::Plain)
                progress.emplace(animate, options.verbose);
        }
        int status = command(options);
        if (progress) progress->stop(status == 0);
        if (!sink.entries().empty()) {
            auto print = printer();
            if (print.warnings(std::cerr, sink.entries()) > 0 && diagnostics.warnings_are_errors) status = 1;
        }
        if (status == 0 && progress) progress->summary(platform::utf8_path(*options.output));
        if (status == 0 && shows_update_notice(options.command)) neura::lifecycle::update_notice(options.executable);
        return status;
    } catch (const neura::Diagnostic& error) {
        auto print = printer();
        print.warnings(std::cerr, sink.entries());
        print.errors(std::cerr, error);
        print.finish(std::cerr);
    } catch (const RuntimeError& error) {
        std::cerr << "neura: runtime: " << error.what() << '\n';
        return error.status();
    } catch (const std::exception& error) {
        std::cerr << "neura: error: " << error.what() << '\n';
    }
    return 1;
}

} // namespace

// A compiling command runs on the compiler's thread
// (tool::run_on_compiler_stack), with its diagnostic sink and its error
// handling; any other runs here.
int sdk_protocol_main(const std::vector<std::string>& arguments, ProtocolCommand command, CommandThread thread) {
    if (thread == CommandThread::caller) return protocol_main(arguments, command);
    return neura::tool::run_on_compiler_stack([&] { return protocol_main(arguments, command); });
}

int sdk_options_main(std::vector<std::string> arguments, OptionsCommand command, CommandThread thread) {
    if (thread == CommandThread::caller) return options_main(std::move(arguments), command);
    return neura::tool::run_on_compiler_stack([&] { return options_main(std::move(arguments), command); });
}

} // namespace neura::cli
