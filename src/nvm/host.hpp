#pragma once

#include "nvr/image.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace neura::nvm {

// A copied value crossing the host boundary. Numeric and Boolean values use
// the same bit encoding as frame slots. Text and uint8 sequences use bytes.
// Tuples and other sequences use elements in declaration or index order.
struct HostValue {
    std::uint64_t bits = 0;
    std::string bytes;
    std::vector<HostValue> elements{};

    bool operator==(const HostValue&) const = default;
};

// Host types describe shape without referring to any specific NVR image.
// Object describes a tuple, Array and List each take one element type.
struct HostType {
    nvr::TypeKind kind = nvr::TypeKind::Void;
    std::uint8_t width = 0;
    std::vector<HostType> components;

    HostType() = default;
    HostType(nvr::TypeKind kind, std::uint8_t width = 0, std::uint32_t = 0) : kind(kind), width(width) {}
    HostType(nvr::Type type) : HostType(type.kind, type.width) {}
    HostType(nvr::TypeKind kind, std::vector<HostType> components)
        : kind(kind), components(std::move(components)) {}
};

struct HostSignature {
    std::string name;
    std::uint32_t version = 0;
    std::vector<HostType> parameters;
    HostType success;
    HostType error;
};

// Calls the image's callbacks (NVR CALB) while a host request is in
// progress, for providers whose external code calls back into the program,
// such as a native function that calls an upcall stub.
class CallbackContext {
public:
    virtual ~CallbackContext() = default;
    // Runs the callback registered as `name` and `version` to completion and
    // returns its result, or nothing when the run ended during it (a trap or
    // a process exit), or when the image has no such callback.
    virtual std::optional<HostValue> call(std::string_view name, std::uint32_t version,
                                          const std::vector<HostValue>& arguments) = 0;
};

struct HostRequest {
    // Execution-local sequence number, starting at zero for each run.
    std::uint64_t sequence = 0;
    std::uint32_t import = 0;
    std::vector<HostValue> arguments;
    // Set by the runner for the duration of the request; null when callbacks
    // are unavailable.
    CallbackContext* callbacks = nullptr;
    // The task clock's reading, in nanoseconds, when an overlapping request
    // is started (HostService::begin); zero otherwise. A service computes
    // the deadline of a timeout from it.
    std::int64_t now = 0;
};

struct HostCompletion {
    bool success = true;
    // Payload of the success or error type; ignored when that type is void.
    HostValue value;
    // A successful neura.process.exit completion ends this execution.
    std::optional<std::int32_t> exit_status{};

    static HostCompletion ok(HostValue value = {}) { return {true, std::move(value)}; }
    static HostCompletion failed(HostValue value = {}) { return {false, std::move(value)}; }
    static HostCompletion terminate(std::int32_t status) { return {true, {}, status}; }
};

// A host value where its bytes already are, for the shapes a service of
// HostService::in_views() takes and gives: a number or a Boolean (`bits`),
// text or a byte list (`bytes`), or a list of texts (`texts`). It owns
// nothing and lasts no longer than the call it is made for.
struct HostView {
    std::uint64_t bits = 0;
    std::string_view bytes{};
    std::span<const std::string_view> texts{};
};

// An answer in views. The run owns it and clears it before and after each
// call. What the views refer to must stay as it is until the run has
// converted the answer, which it does before it does anything else.
struct HostViewAnswer {
    static constexpr std::size_t max_parts = 9;

    bool success = true;
    // The answer's type is a tuple, whose fields the parts are. Otherwise
    // there is one part, the error code of a failure among them, or none
    // for void.
    bool tuple = false;
    // Every text of the answer is known to be UTF-8.
    bool utf8 = false;
    std::size_t count = 0;
    std::array<HostView, max_parts> parts{};
    std::vector<std::string_view> texts; // Storage for a list of texts.
    std::string bytes;                   // Storage for bytes that lie nowhere else.

    // A success of `size` parts, all of them empty.
    void succeed(std::size_t size, bool fields = false) {
        clear();
        count = size;
        tuple = fields;
    }
    void fail(std::uint32_t code) {
        clear();
        success = false;
        count = 1;
        parts[0].bits = code;
    }
    void clear() {
        for (std::size_t i = 0; i < count; ++i) parts[i] = {};
        success = true;
        tuple = utf8 = false;
        count = 0;
        texts.clear();
        bytes.assign(bytes.size(), '\0'); // Nothing of it stays in the storage.
        bytes.clear();
    }
};

// Readiness of a descriptor. On Windows the descriptor is a Winsock SOCKET
// (pointer-width, waited for with WSAPoll), never a C runtime descriptor or a
// HANDLE, which use WindowsWait; INVALID_SOCKET reads as -1.
struct PosixWait {
    enum class Events { Read, Write, ReadWrite };
    struct Interest {
        std::intptr_t descriptor = -1; // A negative descriptor uses the default poll-at-check behavior.
        Events events = Events::Read;
    };

    Interest interest;
    // A provider that switches descriptors or events reports them together.
    std::function<Interest()> current_interest{};
    // Optional proof of a stable binding for a persistent readiness watch.
    // While current() returns this descriptor with this live owner it must
    // designate the same open file. Never reuse the owner on replacement.
    // An empty lease requires the driver to revalidate on every check.
    std::weak_ptr<const void> descriptor_lease{};
    // Every descriptor of current() belongs to this one operation: nothing
    // else waits for it, in this run or another. An event loop that serves
    // many runs may then watch it for this one.
    bool exclusive = false;
    // The operation opens its descriptors itself, so an event loop has not
    // seen one before the operation first waits for it. Only a hint.
    bool opens_descriptors = false;
    Interest current() const { return current_interest ? current_interest() : interest; }
};

struct WindowsWait {
    // A borrowed Win32 HANDLE. It must stay valid while the operation is
    // pending and signal without being consumed by a wait (e.g. a manual-reset event).
    void* handle = nullptr;
};

class ExternalSignal {
public:
    // The producer publishes readiness for one operation. Repeated signals
    // coalesce. The embedding loop arranges the next driver poll.
    void signal() noexcept { ready_.store(true, std::memory_order_release); }

private:
    friend class PendingRequests;
    // Consume readiness before attempting. A signal after this exchange is
    // retained for the next check if the operation remains pending.
    bool take() noexcept { return ready_.exchange(false, std::memory_order_acquire); }
    std::atomic<bool> ready_{false};
};

struct ExternalWait {
    std::shared_ptr<ExternalSignal> signal; // One token per pending operation.
};

using WaitSource = std::variant<std::monostate, PosixWait, WindowsWait, ExternalWait>;

// An overlapping request that has not finished (docs/lang/Concurrency.md
// section 10.4). The driver keeps it until it can supply the completion; it
// never blocks on it and starts no thread for it. Everything the operation
// holds, such as a descriptor it owns, is released when the object is
// destroyed, whether or not it finished.
struct PendingOperation {
    static constexpr std::int64_t no_deadline = std::numeric_limits<std::int64_t>::max();

    // The default source asks for an attempt on each scheduling check.
    WaitSource wait_source;
    // The operation can also proceed when the task clock reads this many
    // nanoseconds.
    std::int64_t deadline = no_deadline;
    // Tries to finish without blocking: the completion, or nothing when it
    // must wait longer. The driver calls it when the wait source is ready,
    // at the deadline, and after a cancel request with cancelled set.
    // A cancellable operation answers a call
    // with cancelled set with its completion if it finished first and with
    // host_error::cancelled otherwise; it is never asked again.
    std::function<std::optional<HostCompletion>(bool cancelled)> attempt;
    // The completion when the deadline passes before the operation finishes.
    // Required when there is a deadline.
    std::function<HostCompletion()> expire{};
    // Off by default: at a check where the deadline is due, the driver first
    // attempts the operation and expires it only when that attempt does not
    // finish, so a read that is ready at its deadline still returns its data.
    // On, the driver expires it at once, without that attempt: for an
    // operation whose every attempt makes progress that the deadline bounds,
    // such as the next part of a whole write (neura.net.write version 4).
    bool expire_without_attempt = false;
    // Optional, unset by default. Given the task clock's reading, the reading
    // at which attempt(false) must run again although the wait source is not
    // ready, or no_deadline for none. The provider recomputes it on every
    // call from its own timers (a QUIC connection's loss, acknowledgment and
    // idle timers). Reaching it never expires the operation: only `deadline`
    // does. A live driver bounds its wait by it. Under virtual time it is a
    // real-time bound on the native wait and never moves the virtual clock.
    // Neither steps nor the trace depend on it.
    std::function<std::int64_t(std::int64_t now)> wake_at{};

    // Internal phased operations may supply this instead of attempt. The
    // driver owns wait_source throughout a readiness check. The callback
    // runs only on that driver, after readiness for all sources is known.
    // On returning no answer, it may replace the source for the next check,
    // under the same request sequence, cancellation and deadline. Do not
    // retain a reference to the slot. The operation must own any borrowed
    // descriptors/handles and serialize their close with the driver; an
    // external producer may signal but never touch the slot.
    // no_new_phase marks a deadline check or the final readiness check
    // before cancellation. An already-started phase may harvest its ready
    // answer, but a request must not start a new phase in that check.
    std::function<std::optional<HostCompletion>(WaitSource&, bool cancelled, bool no_new_phase)> attempt_phase{};
};

// Event processing a provider must run while it holds live resources,
// whether or not a request is pending on them: a QUIC connection sends its
// acknowledgments and buffered data, retransmits, and runs its idle timer.
// The driver of an image with tasks runs it on every check while it is
// live, waits on its descriptors and wake-up as well, and never delivers
// anything for it. While it is live, every live driver, with tasks or
// without, also runs it between slices of the program's steps
// (docs/runtime/NVM.md, "Background work"). A replay never calls a
// provider, so it never runs.
//
// The rule for providers: run() never consumes data or readiness that a
// pending operation's attempt needs, unless that attempt finds it afterwards
// (QUIC: SSL_handle_events moves datagrams into OpenSSL's buffers, and
// SSL_read reads those buffers).
class BackgroundWork {
public:
    virtual ~BackgroundWork() = default;
    // Whether the provider holds a resource that needs run(). Every provider
    // answers: a run whose works are none of them live is driven exactly as
    // one without background work. It must be cheap; the driver asks before
    // each advance.
    virtual bool live() const = 0;
    // The descriptors to watch until the next check; empty when nothing is live.
    virtual std::vector<PosixWait::Interest> interests() = 0;
    // As PendingOperation::wake_at: the task clock's reading at which run()
    // is due again, or PendingOperation::no_deadline.
    virtual std::int64_t wake_at(std::int64_t now) = 0;
    // Processes whatever is due. Never blocks.
    virtual void run() = 0;
};

class HostService {
public:
    virtual ~HostService() = default;
    virtual const HostSignature& signature() const = 0;
    virtual HostCompletion invoke(const HostRequest& request) = 0;
    // As `completion = invoke(request)`, where `completion` still holds an
    // earlier answer. A service that every request of a server calls fills it
    // in place, so that its strings and lists keep their storage. Nothing of
    // the earlier answer may remain in the value.
    virtual void answer(const HostRequest& request, HostCompletion& completion) { completion = invoke(request); }

    // Whether the service overlaps: in an image with tasks, a request does
    // not hold up the other tasks. Then begin() is used instead of invoke().
    virtual bool overlapping() const { return false; }
    // Whether an overlapping request can be cancelled: begin()'s operation
    // honors attempt(true). Only meaningful when overlapping.
    virtual bool cancellable() const { return false; }
    // Starts an overlapping request without blocking. Returns its completion
    // when it finished at once (a capability error, an argument error, data
    // already there), or how to wait for it. The default completes by
    // invoking the service.
    virtual std::variant<HostCompletion, PendingOperation> begin(const HostRequest& request) {
        return invoke(request);
    }
    // The provider's background work, if it has any; several services may
    // share one object, which the driver runs once per check.
    virtual BackgroundWork* background() const { return nullptr; }
    // Whether native code may have a request answered by invoke() from inside
    // itself (tier 3, docs/runtime/NVM.md "Host requests in native code"), in
    // a run where nothing else watches the request. The service then promises
    // that invoke() makes no callback and never asks the execution anything.
    // It may wait, as the body services of an HTTP request do for the client:
    // the run waits as long outside native code, and nothing else waits for
    // the run. What the thread owes others before a wait, the wait does
    // itself, as everywhere (platform/blocking_hook.hpp). A run asks once,
    // when it starts, so the answer must not change while a run is under way.
    // A wrapper that records or replays keeps the default.
    virtual bool in_place() const { return false; }
    // Whether an in_place() service also answers in views (answer_views),
    // which spares a request and its answer the copies in HostValue. Asked
    // when in_place() is. Its signature uses the shapes of HostView only, and at
    // most one of its parameters is a list of texts.
    virtual bool in_views() const { return false; }
    // Answers as invoke() would, with the same effects. False when it cannot
    // answer this request so: then nothing has happened, and the run asks
    // answer() instead. `answer` is clear when the call begins.
    virtual bool answer_views(std::span<const HostView> arguments, HostViewAnswer& answer) {
        static_cast<void>(arguments);
        static_cast<void>(answer);
        return false;
    }
};

// The services a runner offers, keyed by name and interface version.
class HostRegistry {
public:
    void add(HostService& service);
    HostService* find(std::string_view name, std::uint32_t version) const;
    // Every registered service, by name and then version.
    std::vector<const HostService*> all() const;

private:
    std::map<std::pair<std::string, std::uint32_t>, HostService*, std::less<>> services_;
};

class BindError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// One bound service per import, in import table order.
struct Bindings {
    std::vector<HostService*> services;
    // Whether a bound service has background work (HostService::background),
    // as bind() found it; unset for bindings made by hand, whose services are
    // asked each time (imports_background_work). Code that changes the
    // services of bound bindings, or a service's background work after it
    // is bound, must reset it.
    std::optional<bool> background_work;
};

// Binds every import of a loaded image to a registered service with the same
// name, version, and signature. Throws BindError naming the first import that
// is missing or whose signature differs.
Bindings bind(const nvr::Image& image, const HostRegistry& registry);

// The result of a write that may store only a prefix of its bytes.
struct SinkWrite {
    // Bytes stored, from the start of the request.
    std::size_t written = 0;
    // True when the sink failed before storing every byte.
    bool failed = false;
};

// Destination for console output. The console service hands each line,
// including its LF, to one write call.
class ConsoleSink {
public:
    virtual ~ConsoleSink() = default;
    // Writes `bytes` and returns true when all of them were written. A sink
    // may write a prefix before returning false.
    virtual bool write(std::string_view bytes) = 0;
    // Writes `bytes` and reports how many were stored. The default treats a
    // failed write() as storing nothing.
    virtual SinkWrite write_some(std::string_view bytes);
};

// Writes to a C stream and flushes after each line.
//
// On Windows, when the stream is a real console, the bytes are written as
// UTF-16 with WriteConsoleW instead (W07, W17), so that UTF-8 text shows
// correctly whatever the console's code page: complete UTF-8 sequences are
// converted, a sequence split between two writes is held until its end
// arrives (the held bytes count as written), and an invalid byte shows as
// U+FFFD. Pipes and files get the bytes unchanged.
class StreamSink final : public ConsoleSink {
public:
#ifdef _WIN32
    explicit StreamSink(std::FILE* stream);
    // Shows a sequence that never completed as U+FFFD.
    ~StreamSink() override;
#else
    explicit StreamSink(std::FILE* stream) : stream_(stream) {}
#endif
    bool write(std::string_view bytes) override;
    SinkWrite write_some(std::string_view bytes) override;

private:
    std::FILE* stream_;
#ifdef _WIN32
    SinkWrite write_console(std::string_view bytes);

    // The console's HANDLE, or nullptr when the stream is not a console.
    void* console_ = nullptr;
    // The start of a UTF-8 sequence that the next write completes.
    std::string partial_;
#endif
};

// Collects output in memory. With a capacity, writes fail once the total
// would exceed it, after storing the bytes that still fit.
class StringSink final : public ConsoleSink {
public:
    StringSink() = default;
    explicit StringSink(std::size_t capacity) : capacity_(capacity) {}
    bool write(std::string_view bytes) override;
    SinkWrite write_some(std::string_view bytes) override;
    const std::string& contents() const { return contents_; }

private:
    std::string contents_;
    std::optional<std::size_t> capacity_;
};

// neura.console.write_line version 1: takes UTF-8 text, emits its bytes and
// one LF, and returns success with no payload or the uint32 error code 1
// when the write fails. A failed write is not retried.
class ConsoleWriteLine final : public HostService {
public:
    explicit ConsoleWriteLine(ConsoleSink& sink);
    const HostSignature& signature() const override { return signature_; }
    HostCompletion invoke(const HostRequest& request) override;

private:
    ConsoleSink& sink_;
    HostSignature signature_;
};

inline constexpr std::uint32_t console_write_failed = 1;

} // namespace neura::nvm
