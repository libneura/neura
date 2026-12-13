#include "host_memory.hpp"

#include <cstddef>
#include <cstdlib>
#include <new>

#ifdef _WIN32
#include <io.h>
#else
#include <cerrno>
#include <unistd.h>
#endif

namespace neura::platform {

namespace {

// All of `text` to standard error, without allocating.
void write_all(const char* next, std::size_t left) noexcept {
    while (left != 0) {
#ifdef _WIN32
        const auto written = ::_write(2, next, static_cast<unsigned>(left));
        if (written <= 0) break;
#else
        const auto written = ::write(2, next, left);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) break;
#endif
        next += written;
        left -= static_cast<std::size_t>(written);
    }
}

} // namespace

void exit_out_of_host_memory() noexcept {
    write_all(host_memory_diagnostic.data(), host_memory_diagnostic.size());
    std::_Exit(host_memory_exit_status);
}

void exit_on_internal_error(const char* what) noexcept {
    // One buffer, so that the line is one write; a long text is cut short.
    char line[512];
    constexpr std::string_view prefix = "neura: fatal: internal error: ";
    std::size_t size = 0;
    for (const char c : prefix) line[size++] = c;
    for (const char* c = what ? what : ""; *c != '\0' && size < sizeof line - 1; ++c) line[size++] = *c;
    line[size++] = '\n';
    write_all(line, size);
    std::_Exit(internal_error_exit_status);
}

namespace {

void on_failed_new() { exit_out_of_host_memory(); }

} // namespace

void end_process_when_host_memory_runs_out() noexcept { std::set_new_handler(&on_failed_new); }

} // namespace neura::platform
