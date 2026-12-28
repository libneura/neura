#pragma once

// The driver of an image with tasks (docs/lang/Concurrency.md section 10.4):
// it starts overlapping host requests without blocking, keeps them while the
// other tasks run, and supplies their completions at scheduling points. The
// live run and recorder share it, so a recorded run and an unrecorded one
// make the same calls. It starts no thread.

#include "machine.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace neura::nvm {

// How each import of `image` is served, by import index: 0 completes before
// the scheduler continues, 1 overlaps, 2 overlaps and can be cancelled. Empty
// for an image without tasks, which serves every request synchronously.
std::vector<std::uint8_t> host_modes_for(const nvr::Image& image, const Bindings& bindings);

// How the driver asks the operating system which descriptors are ready.
// Linux defaults to epoll. NEURA_IO_BACKEND can also select poll or io_uring;
// the first call reads it for the life of the process.
// A live driver can select a supported backend for one execution. Ready
// operations are applied in request sequence regardless of the backend.
enum class IoBackend { Poll, Epoll, IoUring, Kqueue, WaitForMultipleObjects };
IoBackend io_backend();
const char* io_backend_name(IoBackend backend);

// Servicing background work while the program computes (docs/runtime/NVM.md,
// "Background work"). While a provider's background work is live, a live
// driver advances the run in slices of `service_steps` steps and, between
// two slices, runs the background work that is due: at once when its
// wake-up has come, and otherwise at most once per `service_floor` of real
// time. Neither value has been measured; their cost is to be measured on
// Linux. They change no output, step, trap, tick, or trace, only how soon a
// provider processes its events.
inline constexpr std::uint64_t service_steps = 65'536;  // not measured
inline constexpr std::chrono::milliseconds service_floor{1}; // not measured

// Whether the image imports a service whose provider has background work
// (HostService::background): such a run can slice, so a run without tasks
// keeps Tier 3 to full frames (NVM.md, "Background work"). Every other image
// is driven and framed exactly as before.
bool imports_background_work(const Bindings& bindings);

// The overlapping requests a driver has started and not yet delivered.
class PendingRequests {
public:
    explicit PendingRequests(TaskClock& clock, IoBackend backend = io_backend());
    ~PendingRequests();

    // What a completed request reports back.
    struct Done {
        std::uint64_t sequence = 0;
        HostCompletion completion;
        // A cancel request reached the operation before this answer was
        // collected, whatever the answer is.
        bool cancelled = false;
    };

    // Runs `work` on every check from now on (HostService::background). A
    // work added twice runs once.
    void add_background(BackgroundWork* work);
    // Whether any background work added is live (BackgroundWork::live).
    bool background_live() const;
    // Between two slices of the run: runs the live background work that is
    // due, as described at service_steps. It only runs BackgroundWork. It
    // attempts and delivers nothing, never moves the task clock (it reads
    // now() for wake-ups), and calls no DriveHooks member, so nothing it
    // does reaches the run or its trace.
    void service();

    // Keeps request `sequence`, which `service.begin` answered with `started`.
    void add(std::uint64_t sequence, std::variant<HostCompletion, PendingOperation> started, bool cancellable);
    // The task waiting for `sequence` asked to cancel. A cancellable
    // operation that has not finished answers at once, with its completion if
    // it can finish now and with host_error::cancelled otherwise; the answer
    // is delivered at the next check like any other.
    void cancel(std::uint64_t sequence);
    // Checks without blocking and returns answers in ascending sequence order.
    // An embedding loop can keep this queue and poll it when a provider
    // publishes external readiness or a timer passes.
    std::vector<Done> poll();
    // Optional stepped-reactor seam: inspect one exact external wait and
    // consume only its answer. A stale route neither probes native readiness
    // nor touches a replacement source on the same logical request.
    std::optional<Done> poll_external(std::uint64_t sequence, const std::shared_ptr<ExternalSignal>& signal);
    // Blocks until an operation can finish or the clock reads `clock_deadline`
    // (the earliest timer of the scheduler, when it has one), then returns
    // what poll() would. May return nothing; the caller then checks the clock
    // and waits again. Under virtual time it never blocks on the clock.
    // This is for a native run that can block. An event loop uses poll().
    std::vector<Done> wait(std::optional<std::int64_t> clock_deadline);

    // A successful event-loop host call records its selection in the response.
    // Applying it here only selects the implementation for a live driver.
    void apply_service_selection(const HostRequest& request, const HostSignature& signature,
                                 const HostCompletion& completion);
    IoBackend backend() const { return backend_; }

    bool empty() const { return entries_.empty(); }
    std::size_t size() const { return entries_.size(); }

private:
    friend class SteppedHostReactor;
    static bool take_external(ExternalSignal& signal) noexcept { return signal.take(); }
    struct Entry {
        PendingOperation operation;
        std::optional<HostCompletion> answer;
        bool cancellable = false;
        bool cancelled = false;
        int loop_descriptor = -1; // The last one that wait_on_event_loop() waited for.
        std::uint64_t reactor_generation = 0; // 0 when no stepped watch is attached.
        // The no-spin guard of wake_at: attempts in a row that a wake-up alone
        // caused and that did not finish, and the real (steady) time before
        // which a wake-up is ignored. Real time, because under virtual time a
        // wake-up bounds the real wait and must not stall the virtual clock.
        int fruitless_wakes = 0;
        std::chrono::steady_clock::time_point wake_floor{};
    };

    // Tries every entry that may have progressed, or only `only`. The native
    // wait timeout is in milliseconds. Zero never blocks and -1 waits
    // without a clock limit.
    void check(int timeout_ms, std::optional<std::uint64_t> only = std::nullopt);
    void check_sources(int timeout_ms, std::optional<std::uint64_t> only, IoBackend backend);
    // Waits as wait() does, but on the event loop that serves the run, whose
    // thread is free meanwhile. False when it did not: there is no such loop,
    // something may be ready, or only a wait on this thread sees all of it.
    bool wait_on_event_loop(std::optional<std::int64_t> clock_deadline);
    void advance_ready(Entry& entry, bool ready, std::optional<std::int64_t>& now, bool cancellation_probe);
    std::vector<Done> collect();

    TaskClock& clock_;
    IoBackend backend_;
    std::map<std::uint64_t, Entry> entries_;
    std::vector<BackgroundWork*> background_;
    struct SourceCheck;
    std::unique_ptr<SourceCheck> source_check_;
    // The real time before which service() runs only work whose wake-up has come.
    std::chrono::steady_clock::time_point service_floor_{};
#ifdef __linux__
    struct PersistentLinuxWait;
    std::unique_ptr<PersistentLinuxWait> persistent_;
    // After a fallback, try again only when queue membership/backend changes.
    bool persistent_retry_ = true;
    bool persistent_allowed_ = true;
    void use_stepped_wait_owner() noexcept;
    bool check_persistent_linux(int timeout_ms);
    void update_persistent_linux(std::uint64_t sequence, Entry& entry);
    void erase_persistent_linux(std::uint64_t sequence) noexcept;
#endif
};

// What the driver asks of its caller. Every function may be empty except
// `serve`.
struct DriveHooks {
    // Answers a request that does not overlap, before the run continues.
    std::function<HostCompletion(const Event&)> serve;
    // A request that overlaps was issued; called before begin().
    std::function<void(const Event&, bool cancellable)> issued;
    // An answer is about to be delivered at the scheduling point `tick`.
    std::function<void(std::uint64_t tick, std::uint64_t sequence, bool cancelled, const HostCompletion&)> delivered;
    // The clock reading `now` expired at least one timer or deadline at
    // scheduling point `tick`.
    std::function<void(std::uint64_t tick, std::int64_t now)> clock_read;
    // The steps of a slice while background work is live (service_steps).
    std::uint64_t slice_steps = service_steps;
};

// Advances `execution` to its end and returns the final event.
Event drive(Execution& execution, const Bindings& bindings, TaskClock& clock, DriveHooks& hooks);

} // namespace neura::nvm
