#include "runner.hpp"

#include "nvm/schedule.hpp"
#include "nvm/credential_headers.hpp"
#include "nvm/environment.hpp"
#include "nvm/parallel_trace_v5.hpp"
#include "nvm/tier1.hpp"

#include "nvm/trace.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/names.hpp"
#include "platform/error.hpp"
#include "platform/file.hpp"
#include "platform/host_memory.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#ifdef __linux__
#include <sched.h>
#endif
#include <unordered_map>

#ifndef _WIN32
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#else
#include "platform/text.hpp"
#include "platform/windows.hpp"
#endif

namespace neura::runner {
namespace fs = std::filesystem;

namespace {

// The async handler publishes only to process-lifetime, lock-free storage.
// It must never dereference the stack-owned request, even during teardown.
std::atomic_flag signal_owner{};
std::atomic_flag signal_pending{};
#ifndef _WIN32
struct sigaction previous_dump_action{};
extern "C" void request_task_dump(int) {
    signal_pending.test_and_set(std::memory_order_relaxed);
}
#else
BOOL WINAPI request_task_dump(DWORD event) {
    if (event != CTRL_BREAK_EVENT) return FALSE;
    signal_pending.test_and_set(std::memory_order_relaxed);
    return TRUE;
}
#endif

#ifdef _WIN32
// A path as a message shows it (W09).
std::string path_text(const fs::path& path) {
    try {
        return platform::utf8_path(path);
    } catch (const std::system_error&) {
        return "?";
    }
}
#endif

} // namespace

TaskDumps::TaskDumps(std::optional<nvm::TaskDumpFormat> on_trap) {
    request_.format = on_trap.value_or(nvm::TaskDumpFormat::Text);
    request_.on_trap = on_trap.has_value();
    request_.write = [](const std::string& text) {
        if (text.empty()) {
            std::cerr << "task dump: this image has no tasks\n";
        } else {
            std::cerr << text;
        }
        std::cerr.flush();
    };
    if (signal_owner.test_and_set(std::memory_order_acquire))
        throw std::logic_error("two runs requested process task-dump signals");
    signal_pending.clear(std::memory_order_relaxed);
#ifndef _WIN32
    struct sigaction action{};
    action.sa_handler = request_task_dump;
    ::sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    const bool installed = ::sigaction(SIGQUIT, &action, &previous_dump_action) == 0;
#else
    const bool installed = ::SetConsoleCtrlHandler(request_task_dump, TRUE) != 0;
#endif
    if (!installed) {
        signal_owner.clear(std::memory_order_release);
        // Noninteractive deployments may lack a console. Trap dumps
        // continue to work without process-directed diagnostics.
        return;
    }
    request_.process_signal = &signal_pending;
}

struct TraceEvents::Output {
    std::FILE* file = nullptr;
    ~Output() {
        if (file) std::fclose(file);
    }
};

// The events are written as the run produces them, so the file is opened in
// place. A symbolic link at the path is refused instead of followed: through
// NEURA_RUN_OPTIONS the path comes from whoever sets the environment, and a
// planted link must not make the process overwrite another file.
TraceEvents::TraceEvents(const fs::path& path, bool wall_time)
    : output_(std::make_unique<Output>()), wall_time_(wall_time) {
#ifdef _WIN32
    // Any reparse point at the path (a symbolic link, a junction) is refused
    // as a symbolic link is on POSIX.
    std::error_code error;
    auto file = platform::open_no_follow(path, platform::OpenAccess::write,
                                         platform::OpenDisposition::create_or_truncate, error);
    if (!file && error == std::errc::too_many_symbolic_link_levels) {
        throw std::runtime_error("cannot write " + path_text(path) + ": it is a symbolic link");
    }
    if (file) output_->file = platform::open_c_stream(std::move(file), "wb", error);
    if (!output_->file) {
        throw std::runtime_error("cannot write " + path_text(path) + ": " + platform::error_message(error));
    }
#else
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (descriptor < 0 && errno == ELOOP) {
        throw std::runtime_error("cannot write " + path.string() + ": it is a symbolic link");
    }
    if (descriptor >= 0) {
        output_->file = ::fdopen(descriptor, "wb");
        if (!output_->file) ::close(descriptor);
    }
#endif
    if (!output_->file) throw std::runtime_error("cannot write " + path.string());
}

TraceEvents::~TraceEvents() = default;

void TraceEvents::event(const nvm::TaskEvent& event) {
    using Kind = nvm::TaskEvent::Kind;
    const auto quoted = [](const std::string& text) {
        std::string out = "\"";
        for (const char c : text) {
            if (c == '"' || c == '\\') {
                out += '\\';
                out += c;
            } else if (static_cast<unsigned char>(c) < 0x20) {
                constexpr std::string_view hex = "0123456789abcdef";
                out += "\\u00";
                out += hex[(c >> 4) & 15];
                out += hex[c & 15];
            } else {
                out += c;
            }
        }
        return out + '"';
    };
    // The name of the event and of the field that holds `other`.
    std::string_view name;
    std::string_view other;
    switch (event.kind) {
    case Kind::Spawn: name = "spawn"; other = "child"; break;
    case Kind::Start: name = "start"; break;
    case Kind::Park: name = "park"; break;
    case Kind::Wake: name = "wake"; break;
    case Kind::Finish: name = "finish"; break;
    case Kind::Send: name = "send"; other = "channel"; break;
    case Kind::Receive: name = "receive"; other = "channel"; break;
    case Kind::Close: name = "close"; other = "channel"; break;
    case Kind::Cancel: name = "cancel"; other = "scope"; break;
    case Kind::DeadlineExpired: name = "deadline"; other = event.detail == "timer" ? "timer" : "scope"; break;
    case Kind::HostRequest: name = "host-request"; other = "request"; break;
    case Kind::HostCompletion: name = "host-completion"; other = "request"; break;
    }
    std::ostringstream out;
    out << "{\"event\":\"" << name << "\",\"tick\":" << event.tick << ",\"task\":" << event.task;
    if (!other.empty()) out << ",\"" << other << "\":" << event.other;
    if (event.kind == Kind::Park) out << ",\"reason\":" << quoted(event.detail);
    if (event.kind == Kind::Cancel) out << ",\"cause\":" << quoted(event.detail);
    if (event.kind == Kind::HostRequest || event.kind == Kind::HostCompletion) {
        out << ",\"service\":" << quoted(event.detail);
    }
    if (!event.where.empty()) out << ",\"at\":" << quoted(event.where);
    if (wall_time_) {
        out << ",\"wall_ns\":"
            << std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count();
    }
    out << "}\n";
    const auto line = out.str();
    std::fwrite(line.data(), 1, line.size(), output_->file);
}

TaskDumps::~TaskDumps() {
    if (!request_.process_signal) return;
#ifndef _WIN32
    (void)::sigaction(SIGQUIT, &previous_dump_action, nullptr);
#else
    (void)::SetConsoleCtrlHandler(request_task_dump, FALSE);
#endif
    signal_owner.clear(std::memory_order_release);
}

Host::Host(const nvm::Capabilities& capabilities, nvm::ServerExchange* exchange, std::uint64_t response_bytes,
           nvm::SqlExchange* sql_exchange)
    : Host(capabilities, exchange, response_bytes, sql_exchange, nullptr) {}

Host::Host(const nvm::Capabilities& capabilities, nvm::ServerExchange* exchange, std::uint64_t response_bytes,
           nvm::SqlExchange* sql_exchange, const nvr::Image* application_image)
    : services(output, error, input, capabilities, application_image),
      application(exchange, capabilities.http_server, capabilities.app, response_bytes),
      sql(sql_exchange, capabilities.sql),
      secrets(capabilities.entropy), modules(output, error, input, capabilities, services) {
    registry.add(console);
    services.register_all(registry);
    application.register_all(registry);
    sql.register_all(registry);
    secrets.register_all(registry);
    modules.register_all(registry);
}

namespace {

template <typename Bytes>
Bytes read_whole(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("cannot read " + path.string());
    }
    // Ordinary images arrive in one read of the size the file has. Cap
    // speculative storage and always read the open stream to EOF: the path
    // may have changed, and a pipe or virtual file may have no useful size.
    Bytes bytes;
    std::error_code error;
    const auto size = fs::file_size(path, error);
    std::size_t length = 0;
    // Keep the stream buffer's read errors and accept partial final chunks.
    const auto read = [&](std::size_t room) {
        bytes.resize(length + room);
        const auto n = input.rdbuf()->sgetn(reinterpret_cast<char*>(bytes.data() + length), static_cast<std::streamsize>(room));
        length += static_cast<std::size_t>(n);
        return n != 0;
    };
    bool more = true;
    if (!error && size != 0 && size <= 64 * 1024 * 1024) {
        // Room for the read that finds the end of the file.
        bytes.reserve(static_cast<std::size_t>(size) + 4096);
        more = read(static_cast<std::size_t>(size));
    }
    while (more) more = read(4096);
    bytes.resize(length);
    if (input.bad()) {
        throw std::runtime_error("error reading " + path.string());
    }
    return bytes;
}

} // namespace

std::vector<std::uint8_t> read_file(const fs::path& path) { return read_whole<std::vector<std::uint8_t>>(path); }

platform::PageBytes read_image_file(const fs::path& path) { return read_whole<platform::PageBytes>(path); }

#ifdef _WIN32
// Writes a uniquely named temporary file in the destination directory
// (CREATE_NEW, without following a reparse point), flushes it, and replaces
// the destination with it, so a failed write never leaves a partial output
// and a link at the destination is replaced rather than followed.
void write_file(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
    std::error_code error;
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (!platform::write_file_atomically(path, text, error)) {
        throw std::runtime_error("cannot write " + path_text(path) + ": " + platform::error_message(error));
    }
}
#else
namespace {

// Owns the temporary file until it has been renamed into place.
class TemporaryFile {
public:
    TemporaryFile() = default;
    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;
    ~TemporaryFile() {
        if (descriptor_ >= 0) ::close(descriptor_);
        if (!path_.empty()) ::unlink(path_.c_str());
    }

    // Creates a new file next to the destination under a name nobody else
    // has used. O_EXCL and O_NOFOLLOW make a planted file or symbolic link
    // at a guessed name an error instead of a write target.
    void create(const fs::path& destination) {
        static std::atomic<unsigned long long> sequence{0};
        const auto directory = destination.parent_path();
        const auto stem = destination.filename().string();
        const auto seed = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        for (unsigned attempt = 0; attempt < 128; ++attempt) {
            char suffix[64];
            std::snprintf(suffix, sizeof suffix, ".%d.%llx.tmp", static_cast<int>(::getpid()),
                          seed + sequence.fetch_add(1, std::memory_order_relaxed) * 0x9e3779b97f4a7c15ULL);
            const auto candidate = directory / ("." + stem + suffix);
            const int descriptor = ::open(candidate.c_str(),
                                          O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
            if (descriptor >= 0) {
                descriptor_ = descriptor;
                path_ = candidate;
                return;
            }
            if (errno != EEXIST) break;
        }
        throw std::runtime_error("cannot write " + destination.string() + ": " + std::strerror(errno));
    }

    void write_all(const fs::path& destination, const std::vector<std::uint8_t>& bytes) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const auto written = ::write(descriptor_, bytes.data() + offset, bytes.size() - offset);
            if (written < 0) {
                if (errno == EINTR) continue;
                throw std::runtime_error("error writing " + destination.string() + ": " + std::strerror(errno));
            }
            offset += static_cast<std::size_t>(written);
        }
        while (::fsync(descriptor_) != 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("error writing " + destination.string() + ": " + std::strerror(errno));
        }
        const int closed = ::close(descriptor_);
        descriptor_ = -1;
        if (closed != 0) {
            throw std::runtime_error("error writing " + destination.string() + ": " + std::strerror(errno));
        }
    }

    void publish(const fs::path& destination) {
        if (::rename(path_.c_str(), destination.c_str()) != 0) {
            throw std::runtime_error("cannot write " + destination.string() + ": " + std::strerror(errno));
        }
        path_.clear();
    }

private:
    int descriptor_ = -1;
    fs::path path_;
};

} // namespace

// Writes through a uniquely named temporary file in the destination
// directory, flushes it, and renames it into place, so a failed write never
// leaves a partial output and an existing symbolic link at the destination is
// replaced rather than followed. A device, FIFO or socket at the destination,
// or a descriptor of this process such as /dev/stdout, is written into.
void write_file(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
    if (platform::is_written_in_place(path)) {
        std::error_code error;
        const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        if (!platform::write_in_place(path, text, error))
            throw std::runtime_error("cannot write " + path.string() + ": " + platform::error_message(error));
        return;
    }
    TemporaryFile temporary;
    temporary.create(path);
    temporary.write_all(path, bytes);
    temporary.publish(path);
}
#endif

// Gives the runner the image's embedded native library when it was linked
// for this target; otherwise neura.ffi.library.embedded fails when used.
void provide_native_library(const nvr::Image& image, nvm::StandardServices& services) {
    if (image.native_library && image.native_library->triple == nvm::native_target_triple()) {
        const auto& object = image.native_library->object;
        services.set_embedded_object(std::string(object.begin(), object.end()));
    }
}

// The size of an image's executable circuits: graph, neuron, and edge counts.
std::string image_costs(const nvr::Image& image) {
    std::uint64_t neurons = 0;
    std::uint64_t edges = 0;
    for (const auto& graph : image.graphs) {
        neurons += graph.nodes.size();
        for (const auto& node : graph.nodes) edges += node.edges.size();
    }
    return "graphs " + std::to_string(image.graphs.size()) + ", neurons " + std::to_string(neurons) + ", edges " +
           std::to_string(edges);
}

namespace {

nvm::RunResult result_of(const nvm::Trace& trace) {
    nvm::RunResult result;
    result.completed = trace.outcome.completed;
    result.status = trace.outcome.status;
    result.trap = trace.trap;
    result.steps = trace.steps;
    result.host_requests = trace.entries.size();
    result.peak_heap_cells = trace.peak_heap_cells;
    result.peak_stack_cells = trace.peak_stack_cells;
    return result;
}

// Keep credential headers out of persisted server traces. The generated
// dispatcher replays its principal from neura.app.session, without a secret.
// Do not write any part of a login, renewal, logout or explicitly private
// request. Such a trace may also contain credentials in its body or SQL.
// Returns why the trace is not written, or nothing.
// A trace is refused rather than edited, so here every cookie of at least
// CredentialHeaders::min_bytes counts as a credential, not only the cookies
// the log treats as credentials.
std::optional<std::string> recording_refusal(nvm::Trace& trace, bool exact = false) {
    nvm::CredentialHeaders credentials({}, nvm::CredentialHeaders::Cookies::Every);
    const char* refusal = nullptr;
    const auto redact = [&](nvm::HostValue& list, bool incoming) {
        for (std::size_t i = 0; i + 1 < list.elements.size(); i += 2) {
            auto key = list.elements[i].bytes;
            for (auto& c : key) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (key == "neura-sensitive") {
                refusal = "the request or its response is marked Neura-Sensitive";
                return false;
            }
            if (nvm::CredentialHeaders::field(key)) {
                // Outgoing credentials are program arguments. Replacing
                // them could neither hide the source nor replay the call.
                if (!incoming) {
                    refusal = "the program sends a credential header";
                    return false;
                }
                if (exact) {
                    refusal = "the request or response contains a credential header";
                    return false;
                }
                credentials.collect(key, list.elements[i + 1].bytes);
                list.elements[i + 1].bytes = "[redacted]";
            }
        }
        return true;
    };
    bool server = false;
    for (auto& entry : trace.entries) {
        if (entry.import == "neura.app.session" &&
            entry.arguments.at(0).bits != static_cast<std::uint32_t>(nvm::SessionOperation::Validate))
            return "the request logs in, renews or logs out a session";
        if (entry.import == "neura.http.server.next" && entry.completion.success) {
            server = true;
            if (entry.abandoned) return "the request was abandoned";
            if (!redact(entry.completion.value.elements.at(4), true)) return refusal;
        }
        if (entry.import == "neura.http.server.respond" && !redact(entry.arguments.at(1), false)) return refusal;
        if ((server || exact) && entry.import == "neura.http.fetch" &&
            (!redact(entry.arguments.at(2), false) ||
             (!entry.abandoned && entry.completion.success &&
              !redact(entry.completion.value.elements.at(1), false)))) return refusal;
    }
    if (credentials.overflowed()) return "the request carries more credentials than a trace can check";
    if (credentials.empty()) return std::nullopt;
    const auto contains = [&](const auto& self, const nvm::HostValue& value) -> bool {
        if (credentials.mentions(value.bytes)) return true;
        for (const auto& element : value.elements) if (self(self, element)) return true;
        return false;
    };
    constexpr const char* copied = "a request credential appears elsewhere in the trace";
    if (credentials.mentions(trace.outcome.message)) return copied;
    for (const auto& entry : trace.entries) {
        if (!entry.callbacks.empty()) return "a request with credentials has host callbacks";
        if (contains(contains, entry.completion.value)) return copied;
        for (const auto& arg : entry.arguments) if (contains(contains, arg)) return copied;
    }
    return std::nullopt;
}

// Rebuild the host request pairs in submit order. The credential check and
// console renderer have exactly the same input as for a legacy trace.
nvm::Trace host_entries(const nvr::Image& image, const nvm::ParallelTraceFile& file) {
    nvm::Trace trace;
    std::unordered_map<std::int64_t, std::size_t> requests;
    for (const auto& event : file.events) {
        if (event.kind == nvm::ParallelEventKind::HostSubmit) {
            const auto& imp = image.imports.at(event.object_id);
            if (!requests.emplace(event.value_i64, trace.entries.size()).second)
                throw std::runtime_error("duplicate Trace v5 request");
            auto& entry = trace.entries.emplace_back();
            entry.import = imp.name;
            entry.version = imp.interface_version;
            entry.abandoned = true;
            if (!nvm::decode_host_arguments(event.payload, entry.arguments))
                throw std::runtime_error("invalid Trace v5 host arguments");
        } else if (event.kind == nvm::ParallelEventKind::HostComplete) {
            auto& entry = trace.entries.at(requests.at(event.value_i64));
            if (!entry.abandoned || !nvm::decode_host_completion(event.payload, entry.completion))
                throw std::runtime_error("invalid Trace v5 host completion");
            entry.abandoned = false;
        }
    }
    return trace;
}

std::optional<std::string> parallel_refusal(const nvr::Image& image, const nvm::ParallelTraceFile& file) {
    if (file.manifest.redacted) return std::nullopt;
    if (!file.manifest.complete || file.manifest.truncated) return "incomplete parallel recording";
    auto trace = host_entries(image, file);
    return recording_refusal(trace, true);
}

nvm::Trace read_trace_file(const fs::path& path) {
    const auto bytes = read_file(path);
    try {
        return nvm::read_trace(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    } catch (const nvm::TraceFormatError& error) {
        throw std::runtime_error(path.string() + ": " + error.what());
    }
}

// The functions that took the most steps, with names from the image's NAME
// section when it has one.
void print_profile(const nvr::Image& image, const nvm::RunResult& result) {
    const auto names = nvr::decode_names(image);
    std::vector<std::pair<std::uint64_t, std::size_t>> ranked;
    for (std::size_t f = 0; f < result.function_steps.size(); ++f) {
        if (result.function_steps[f] != 0) ranked.emplace_back(result.function_steps[f], f);
    }
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first > b.first : a.second < b.second;
    });
    std::cerr << "profile: steps by function\n";
    for (std::size_t i = 0; i < ranked.size() && i < 25; ++i) {
        const auto [steps, f] = ranked[i];
        std::cerr << "  " << steps << "  f" << f;
        if (names && f < names->functions.size()) std::cerr << "  " << names->functions[f];
        std::cerr << '\n';
    }
    // Per spawn site: whether its tasks were computing, waiting for a turn,
    // waiting on a channel or timer, or waiting on host I/O.
    if (!result.task_profile.empty()) {
        std::cerr << "profile: tasks by spawn site (steps executed; ticks runnable, on channels, on host I/O)\n";
        for (std::size_t i = 0; i < result.task_profile.size(); ++i) {
            const auto& site = result.task_profile[i];
            std::cerr << "  " << result.task_profile_sites[i] << "  tasks " << site.tasks << "  steps " << site.steps
                      << "  runnable " << site.runnable_ticks << "  channel " << site.channel_ticks << "  host "
                      << site.host_ticks << '\n';
        }
    }
}

} // namespace

bool times_runs(const nvm::RunLimits& limits) {
    return !limits.graph_device && limits.parallel_workers <= 1;
}

namespace {

// How many threads prove the blocks that become due beside the run
// (nvm::TierOptions::proof_helpers), for a caller that allows them
// (RunOptions::background_proofs): one for each other processor the process
// may use, four at most, and none unless there are two. None where the
// tiers' statistics or times are reported or a run is recorded, replayed or
// traced, so that those are repeatable; none under the modes that compare
// tiers or lift a block where it first runs. NEURA_TIER_PROOFS=inline asks
// for none, and =background for them wherever the run has two processors
// to spare.
std::uint32_t proof_helpers(const RunOptions& options) {
    nvm::require_bound_environment("NEURA_TIER_PROOFS");
    const char* mode = std::getenv("NEURA_TIER_PROOFS");
    const bool forced = mode && std::string_view(mode) == "background";
    if (!options.background_proofs || (mode && std::string_view(mode) == "inline")) return 0;
    if (nvm::tier_eager() || nvm::tier_check_enabled() || nvm::tier_shadow_enabled()) return 0;
    if (!forced && (options.tier_stats || options.record || options.replay || options.trace_events ||
                    options.virtual_time || options.limits.profile || options.limits.tier_shadow)) {
        return 0;
    }
    // With one helper the proofs still run one after another, and with none
    // to spare they take the run's own processor.
    std::uint32_t processors = std::thread::hardware_concurrency();
#ifdef __linux__
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0) processors = static_cast<std::uint32_t>(CPU_COUNT(&allowed));
#endif
    return processors > 2 ? std::min<std::uint32_t>(processors - 1, 4) : 0;
}

} // namespace

nvm::RunResult run_bound(const nvr::Image& image, Host& host, const nvm::Bindings& bindings,
                         std::span<const std::string> arguments, const nvm::RunLimits& limits, bool virtual_time) {
    nvm::VirtualTaskClock virtual_clock;
    auto* clock = virtual_time ? &virtual_clock : nullptr;
    host.services.set_clock(clock);
    struct ResetClock {
        nvm::StandardServices& services;
        ~ResetClock() { services.set_clock(nullptr); }
    } reset{host.services};
    return nvm::run(image, bindings, arguments, limits, clock);
}

#ifndef NEURA_WASM_RUNTIME
nvm::RunResult run_bound_reusable(nvm::ReusableRunner& runner, const nvr::Image& image, Host& host,
                                  const nvm::Bindings& bindings, const nvm::RunLimits& limits, bool virtual_time) {
    nvm::VirtualTaskClock virtual_clock;
    auto* clock = virtual_time ? &virtual_clock : nullptr;
    host.services.set_clock(clock);
    struct ResetClock {
        nvm::StandardServices& services;
        ~ResetClock() { services.set_clock(nullptr); }
    } reset{host.services};
    return runner.run(image, bindings, limits, clock);
}
#endif

void end_run(Host& host) {
    host.services.end_run();
    host.secrets.release_all();
    host.modules.end_run();
}

int run(const nvr::Image& image, Host& host, std::span<const std::string> arguments,
        const RunOptions& options, std::string_view name, std::size_t image_bytes) {
    // A host that started without neura::tool::start, such as a native
    // executable's launcher, ends the same way when host memory runs out
    // (docs/runtime/NVM.md, "Host memory").
    platform::end_process_when_host_memory_runs_out();
    // --tier-stats: the timeline starts when the caller started reading
    // the image, or here.
    std::optional<nvm::TierTimes> times;
    if (options.tier_stats && times_runs(options.limits)) {
        times.emplace(options.started.value_or(std::chrono::steady_clock::now()));
    }
    const auto finish = [&] {
        if (options.leaves_at_once) host.services.leave_exchanges();
        end_run(host);
    };
    auto limits = options.limits;
    std::optional<TaskDumps> dumps;
    if (!limits.task_dump) {
        dumps.emplace(options.task_dump);
        limits.task_dump = dumps->request();
    } else if (options.task_dump) {
        throw std::invalid_argument("a local task-dump request already configures trap dumps");
    }
    if (times) limits.tier_times = &*times;
    // One cache of lifted blocks for the run, so that its statistics can be
    // reported; the run would otherwise keep its own.
    std::optional<nvm::TierCache> tiers;
    if (!limits.graph_device && !limits.tier_cache && std::min(limits.tier, nvm::tier_ceiling()) >= 1) {
        nvm::TierOptions tier_options;
        tier_options.proof_helpers = proof_helpers(options);
        // Only --tier-stats reads the cache's statistics; without it, native
        // code leaves its statistics counters out and nothing is tallied.
        tier_options.record_statistics = options.tier_stats;
        tiers.emplace(image, tier_options);
        limits.tier_cache = &*tiers;
    }
    std::optional<TraceEvents> events;
    if (options.trace_events) {
        events.emplace(*options.trace_events, options.trace_wall_time);
        limits.observer = &*events;
    }
    if (!options.replay && limits.scheduler_mode == nvm::SchedulerMode::Auto)
        nvm::resolve_auto_scheduler(image, limits);
    // A replay takes its clock readings from the trace.
    nvm::VirtualTaskClock virtual_clock;
    nvm::TaskClock* clock = options.virtual_time && !options.replay ? &virtual_clock : nullptr;
    host.services.set_clock(clock);
    nvm::RunResult result;
    const auto begin = [&] {
        if (!options.ending) return;
        options.ending->started = true;
        options.ending->started_at = std::chrono::steady_clock::now();
    };
    // NEURA_TIER_CHECK=2 does not check a replayed run. A recorded run is
    // checked: every input the recorder gives it reaches the shadow too.
    if (options.replay) limits.tier_check_off = "the run replays a trace";
    if (options.replay) {
        const auto raw_bytes = read_file(*options.replay);
        if (nvm::is_trace_v5(raw_bytes)) {
            auto decoded = nvm::ParallelTraceRecorder::decode(raw_bytes);
            if (!decoded.ok) {
                throw std::runtime_error("invalid Trace v5 file " + options.replay->string() + ": " + decoded.error);
            }
            nvm::ParallelTraceReplayer replayer(std::move(decoded.trace), image, arguments);
            if (!replayer.valid()) {
                throw std::runtime_error("replay of " + options.replay->string() + " rejected: " +
                                         replayer.validation_error().message);
            }
            limits.scheduler_mode = nvm::SchedulerMode::Parallel;
            limits.parallel_trace_replayer = &replayer;
            const auto bindings = nvm::bind(image, host.registry);
            begin();
            result = nvm::run(image, bindings, arguments, limits, clock);
            for (const auto& entry : host_entries(image, replayer.trace()).entries) {
                if (!entry.abandoned)
                    nvm::replay_console_output(entry.import, entry.version, entry.arguments, entry.completion,
                                               host.output, host.error);
            }
        } else {
            limits.scheduler_mode = nvm::SchedulerMode::Reference;
            // Legacy Trace v1-v4 path preserved unchanged.
            const auto expected = read_trace_file(*options.replay);
            begin();
            const auto replayed = nvm::replay(
                image, expected, arguments, limits, [&](const nvm::TraceEntry& entry) {
                    nvm::replay_console_output(entry.import, entry.version, entry.arguments, entry.completion,
                                               host.output, host.error);
                });
            if (!replayed.matches) {
                throw std::runtime_error("replay of " + options.replay->string() + " diverged: " + replayed.difference);
            }
            result = result_of(replayed.trace);
        }
    } else if (options.record) {
        if (limits.scheduler_mode == nvm::SchedulerMode::Parallel) {
            nvm::ParallelTraceManifest manifest;
            manifest.image_digest = nvm::compute_image_digest(image);
            manifest.worker_count = static_cast<std::uint32_t>(nvm::resolve_worker_count(limits.parallel_config));
            manifest.seed = limits.parallel_config.trace_seed;
            manifest.max_tasks = static_cast<std::uint32_t>(limits.max_tasks);
            manifest.max_steps = limits.max_steps;
            manifest.max_heap_cells = limits.max_heap_cells;
            manifest.recording_policy = limits.parallel_config.trace_policy;
            manifest.overflow_policy = limits.parallel_config.trace_overflow;
            manifest.chunk_interval = static_cast<std::uint32_t>(limits.parallel_config.trace_chunk_events);
            manifest.arguments.assign(arguments.begin(), arguments.end());
            if (manifest.recording_policy != nvm::TraceRecordingPolicy::Full) {
                manifest.redacted = true;
            }
            host.secrets.set_recording(true);
            nvm::ParallelTraceRecorder recorder(
                std::move(manifest), limits.parallel_config.trace_max_bytes, limits.scheduler_metrics,
                nvm::ParallelTraceRecorder::Access::SchedulerExclusive);
            limits.parallel_trace_recorder = &recorder;
            const auto bindings = nvm::bind(image, host.registry);
            begin();
            result = nvm::run(image, bindings, arguments, limits, clock);
            finish();
            const auto file = recorder.host_snapshot();
            const auto refusal = !result.completed && limits.request_deadline != nvm::PendingOperation::no_deadline
                ? std::optional<std::string>("failed or timed out in-process request") : parallel_refusal(image, file);
            if (refusal) {
                if (options.record_refused) options.record_refused(*refusal);
                else std::cerr << "neura: --record wrote no trace to " << options.record->string() << ": " << *refusal << '\n';
            } else {
                write_file(*options.record, recorder.encode());
            }
        } else {
            // A trace would hold every secret byte: no secret buffer is created.
            host.secrets.set_recording(true);
            const auto bindings = nvm::bind(image, host.registry);
            begin();
            auto trace = nvm::record(image, bindings, arguments, limits, clock);
            finish();
            if (const auto refusal = recording_refusal(trace)) {
                if (options.record_refused) options.record_refused(*refusal);
                else std::cerr << "neura: --record wrote no trace to " << options.record->string() << ": " << *refusal << '\n';
            } else {
                const auto text = nvm::write_trace(trace);
                write_file(*options.record, std::vector<std::uint8_t>(text.begin(), text.end()));
            }
            result = result_of(trace);
        }
    } else {
        const auto bindings = nvm::bind(image, host.registry);
        begin();
        result = nvm::run(image, bindings, arguments, limits, clock);
        finish();
    }
    if (options.stats) {
        std::cerr << "stats: steps " << result.steps << ", peak heap cells " << result.peak_heap_cells
                  // Only an image that uses regions reports their cells (NVR 1.7).
                  << (nvr::uses_regions(image) ? ", peak stack cells " + std::to_string(result.peak_stack_cells)
                                               : std::string())
                  << ", host requests " << result.host_requests << ", " << image_costs(image)
                  << ", image bytes " << image_bytes;
        // Only an image with tasks reports them, so other output is unchanged.
        if (result.peak_tasks != 0) {
            std::cerr << ", peak tasks " << result.peak_tasks << ", peak queued messages "
                      << result.peak_queued_messages << ", peak pending requests " << result.peak_pending_requests;
            if (options.limits.scheduler_mode == nvm::SchedulerMode::Auto &&
                limits.scheduler_mode == nvm::SchedulerMode::Parallel)
                std::cerr << ", scheduler: auto, parallel";
        }
        std::cerr << '\n';
    }
    if (options.tier_stats) {
        std::cerr << (tiers ? nvm::describe(tiers->statistics()) : std::string("tier: tier 0\n"));
        // The timeline ends here, after the other statistics.
        if (times) std::cerr << times->describe(std::chrono::steady_clock::now());
    }
    if (options.limits.profile) {
        print_profile(image, result);
    }
    if (!result.completed) {
        if (options.ending) {
            options.ending->trapped = true;
            options.ending->trap_class = std::string(nvm::describe(result.trap.kind));
        }
        std::cerr << name << ": trap: " << nvm::describe(result.trap, image) << '\n';
        return nvm::exit_status(result.trap);
    }
    return result.status;
}

} // namespace neura::runner
