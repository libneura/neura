#pragma once

// Running out of host memory (docs/runtime/NVM.md, "Host memory"). Host
// memory depends on the machine, so its exhaustion is not part of a run's
// deterministic outcome the way the heap limit is: it is not a trap. Every
// Neura tool ends with one diagnostic and one exit status instead.

#include <string_view>

namespace neura::platform {

inline constexpr int host_memory_exit_status = 71;
inline constexpr std::string_view host_memory_diagnostic = "neura: fatal: out of host memory\n";

// Writes host_memory_diagnostic to standard error with one system call,
// without allocating or taking a lock, and ends the process with
// host_memory_exit_status at once: no destructor, atexit handler or stream
// flush runs. Safe on any thread, including under native code.
[[noreturn]] void exit_out_of_host_memory() noexcept;

// A size the code should have refused before asking for it
// (std::length_error past a container's max_size, std::bad_array_new_length
// from the size arithmetic) is a bug, not exhaustion: writes
// "neura: fatal: internal error: <what>" and a newline in the same way and
// exits with internal_error_exit_status.
inline constexpr int internal_error_exit_status = 70;
[[noreturn]] void exit_on_internal_error(const char* what) noexcept;

// Makes a failed operator new call exit_out_of_host_memory instead of
// throwing std::bad_alloc (std::set_new_handler). Idempotent.
void end_process_when_host_memory_runs_out() noexcept;

} // namespace neura::platform
