// Windows qualification of the crypto host services: secret memory
// (src/nvm/secret_services.cpp, W20) and the VM generation counter (src/nvm/providers.cpp).
//
// - neura.memory.lock.*: a buffer is created, written, read, compared and released; while it lives the
//   process's minimum working set is raised by its size, as VirtualLock needs, and lowered again after;
//   the 1 MiB budget, a recorded run and the error answers behave as on Linux.
// - neura.process.generation: a CI runner's counter cannot move, so the check is only that two calls agree.
// - Last, a real working-set quota: the process joins a job object whose working-set limits are the process's
//   own at the start, so the minimum cannot be raised for the buffers. Locking up to the 1 MiB budget must then
//   fail before the sixteenth buffer, answered too_large (over a quota, as RLIMIT_MEMLOCK is on Linux), never
//   unsupported, with nothing left locked. The process stays in the job, so this runs last.
//
// Windows only; elsewhere it exits 77 (skipped).

#include "nvm/providers.hpp"
#include "nvm/secret_services.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include "platform/windows.hpp"
#endif

namespace {

#ifdef _WIN32
[[noreturn]] void fail(std::string_view message) {
    std::fprintf(stderr, "windows-secret-memory: %.*s\n", static_cast<int>(message.size()), message.data());
    std::exit(1);
}

void check(bool condition, std::string_view message) {
    if (!condition) fail(message);
}

using neura::nvm::HostRequest;
using neura::nvm::HostValue;

// As tests/backend/host_tests.cpp encodes them: an int32 in the low bits, bytes as text.
HostValue i32(std::int32_t value) { return HostValue{static_cast<std::uint32_t>(value), {}, {}}; }
HostValue bytes(std::string_view text) { return HostValue{0, std::string(text), {}}; }

SIZE_T minimum_working_set() {
    SIZE_T minimum = 0;
    SIZE_T maximum = 0;
    DWORD flags = 0;
    check(::GetProcessWorkingSetSizeEx(::GetCurrentProcess(), &minimum, &maximum, &flags) != 0,
          "GetProcessWorkingSetSizeEx failed");
    return minimum;
}
#endif

} // namespace

int main() {
#ifndef _WIN32
    std::puts("skipped: Windows only");
    return 77;
#else
    using namespace neura::nvm;
    SecretServices secrets(true);
    HostRegistry registry;
    secrets.register_all(registry);
    const auto call = [&](std::string_view name, std::vector<HostValue> arguments) {
        auto* service = registry.find(name, 1);
        check(service != nullptr, std::string("no service ") + std::string(name));
        return service->invoke(HostRequest{0, 0, std::move(arguments)});
    };
    const auto error_of = [](const HostCompletion& done) { return static_cast<std::uint32_t>(done.value.bits); };

    const auto before = minimum_working_set();
    const auto created = call("neura.memory.lock.create", {i32(32)});
    check(created.success, "create failed: VirtualAlloc, WerRegisterExcludedMemoryBlock or VirtualLock");
    const auto handle = created.value;
    check(minimum_working_set() > before, "the working set minimum did not grow for the locked buffer");
    check(call("neura.memory.lock.write", {handle, i32(0), bytes("correct horse battery staple")}).success, "write");
    const auto read = call("neura.memory.lock.read", {handle, i32(8), i32(5)});
    check(read.success && read.value.bytes == "horse", "read back");
    std::string whole = "correct horse battery staple";
    whole.append(4, '\0');
    check(call("neura.memory.lock.equal", {handle, bytes(whole)}).value.bits == 1, "equal");
    whole[0] = 'C';
    check(call("neura.memory.lock.equal", {handle, bytes(whole)}).value.bits == 0, "one byte differs");
    check(error_of(call("neura.memory.lock.write", {handle, i32(30), bytes("xyz")})) == host_error::invalid_input,
          "write past the end");
    check(error_of(call("neura.memory.lock.create", {i32(0)})) == host_error::invalid_input, "size 0");
    check(error_of(call("neura.memory.lock.create", {i32(65537)})) == host_error::invalid_input, "size past 64 KiB");
    check(call("neura.memory.lock.release", {handle}).success, "release");
    check(minimum_working_set() == before, "the working set minimum was not lowered again after release");
    check(error_of(call("neura.memory.lock.read", {handle, i32(0), i32(1)})) == host_error::invalid_input,
          "stale handle");

    // The 1 MiB budget, then release_all at the end of the run.
    std::size_t made = 0;
    for (; made < 40; ++made) {
        if (!call("neura.memory.lock.create", {i32(65536)}).success) break;
    }
    check(made == 16, "sixteen 64 KiB buffers fit the 1 MiB budget: " + std::to_string(made));
    check(error_of(call("neura.memory.lock.create", {i32(1)})) == host_error::too_large, "past the budget");
    secrets.release_all();
    check(secrets.live_buffers() == 0 && minimum_working_set() == before, "release_all freed and unlocked everything");
    secrets.set_recording(true);
    check(error_of(call("neura.memory.lock.create", {i32(16)})) == host_error::unsupported,
          "no buffer in a recorded run");

    // The generation counter: two calls agree (no VM restore happens on a runner).
    StringSink output, errors;
    StringSource input("");
    Capabilities capabilities;
    capabilities.entropy = true;
    StandardServices services(output, errors, input, capabilities);
    HostRegistry standard;
    services.register_all(standard);
    auto* generation = standard.find("neura.process.generation", 1);
    check(generation != nullptr, "no neura.process.generation");
    const auto first = generation->invoke(HostRequest{});
    const auto second = generation->invoke(HostRequest{});
    check(first.success && second.success && first.value.bits == second.value.bits,
          "the generation changed without a VM restore");

    // The quota. The job's limits are the minimum and maximum working set the process has now, as at the start
    // (release_all lowered them again), which leave no room for 1 MiB of locked pages.
    SIZE_T start_minimum = 0;
    SIZE_T start_maximum = 0;
    DWORD start_flags = 0;
    check(::GetProcessWorkingSetSizeEx(::GetCurrentProcess(), &start_minimum, &start_maximum, &start_flags) != 0,
          "GetProcessWorkingSetSizeEx failed");
    const HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    check(job != nullptr, "CreateJobObjectW failed: " + std::to_string(::GetLastError()));
    JOBOBJECT_BASIC_LIMIT_INFORMATION limits{};
    limits.LimitFlags = JOB_OBJECT_LIMIT_WORKINGSET;
    limits.MinimumWorkingSetSize = start_minimum;
    limits.MaximumWorkingSetSize = start_maximum;
    check(::SetInformationJobObject(job, JobObjectBasicLimitInformation, &limits,
                                    static_cast<DWORD>(sizeof limits)) != 0,
          "SetInformationJobObject (working-set limit) failed: " + std::to_string(::GetLastError()));
    check(::AssignProcessToJobObject(job, ::GetCurrentProcess()) != 0,
          "AssignProcessToJobObject failed: " + std::to_string(::GetLastError()));
    secrets.set_recording(false);
    std::size_t locked_in_job = 0;
    std::uint32_t refusal = 0;
    for (; locked_in_job < 16; ++locked_in_job) {
        const auto attempt = call("neura.memory.lock.create", {i32(65536)});
        if (!attempt.success) {
            refusal = error_of(attempt);
            break;
        }
    }
    check(locked_in_job < 16, "the job's working-set limit did not stop 1 MiB of locked buffers");
    check(refusal == host_error::too_large,
          "a lock over the job's working-set quota answered " + std::to_string(refusal) + ", not too_large (" +
          std::to_string(host_error::too_large) + ") after " + std::to_string(locked_in_job) + " buffers");
    check(secrets.live_buffers() == locked_in_job, "a refused buffer was kept");
    secrets.release_all();
    check(secrets.live_buffers() == 0, "release_all under the quota");
    std::printf("windows-secret-memory: the working-set quota refused buffer %zu as too_large\n", locked_in_job + 1);
    std::puts("windows-secret-memory: ok");
    return 0;
#endif
}
