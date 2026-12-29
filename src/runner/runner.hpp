#pragma once

#include "module_services.hpp"
#include "nvm/app_services.hpp"
#include "nvm/host.hpp"
#include "nvm/machine.hpp"
#include "nvm/providers.hpp"
#include "nvm/sql_services.hpp"
#include "nvm/secret_services.hpp"
#include "platform/pages.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>

namespace neura::runner {

struct Host {
    // The standard streams. On Windows a real console is written with
    // WriteConsoleW and read with ReadConsoleW, as UTF-16 (W17); pipes and
    // files carry the bytes unchanged.
    nvm::StreamSink output{stdout};
    nvm::StreamSink error{stderr};
    nvm::DescriptorSource input{0};
    nvm::ConsoleWriteLine console{output};
    nvm::StandardServices services;
    // Bound in every image; only a server-host worker passes an exchange.
    nvm::ApplicationServices application;
    // Bound in every image; answered only with an SQL exchange and the sql group.
    nvm::SqlServices sql;
    // neura.memory.lock.*, in the entropy group.
    nvm::SecretServices secrets;
    ModuleServices modules;
    nvm::HostRegistry registry;

    explicit Host(const nvm::Capabilities& capabilities, nvm::ServerExchange* exchange = nullptr,
                  std::uint64_t response_bytes = nvm::default_response_bytes,
                  nvm::SqlExchange* sql_exchange = nullptr);
    Host(const nvm::Capabilities& capabilities, nvm::ServerExchange* exchange, std::uint64_t response_bytes,
         nvm::SqlExchange* sql_exchange, const nvr::Image* application_image);
};

struct RunOptions {
    // An embedder can supply a run-owned limits.task_dump to opt out of
    // process signal handling. Keep it alive through run(), use a separate
    // request and sink per context, and set its trap dump policy directly.
    nvm::RunLimits limits;
    bool stats = false;
    std::optional<std::filesystem::path> record;
    std::optional<std::filesystem::path> replay;
    // --task-dump: the full task dump of a trap, in this form.
    std::optional<nvm::TaskDumpFormat> task_dump;
    // --trace-events: one JSON object per scheduler event, one per line. A
    // symbolic link at the path is refused (any reparse point on Windows).
    std::optional<std::filesystem::path> trace_events;
    // --trace-wall-time: add wall-clock times, which differ between runs.
    bool trace_wall_time = false;
    // --virtual-time: timers, deadlines, and the clock services follow a
    // clock that moves only when every task is parked.
    bool virtual_time = false;
    // --tier-stats: report blocks lifted and steps per execution tier, and
    // where the wall time went from `started` (read before the image was;
    // when unset, when run() begins) to the report.
    bool tier_stats = false;
    // The run may prove its blocks on helper threads (TierOptions::
    // proof_helpers) where the process has processors to spare: for a
    // process that runs one program and never forks while the run's cache
    // lives, as `neura run` and a built executable do. A server's hosts and
    // workers leave it off.
    bool background_proofs = false;
    // The process leaves with _exit after this run, so the run does not wait
    // for the threads of cancelled HTTP exchanges.
    bool leaves_at_once = false;
    std::optional<std::chrono::steady_clock::time_point> started{};
    // Receives how the run ended, when set: whether it trapped, and the
    // class of the trap (docs/design/Service030.md, "States and records").
    struct Ending {
        // The image was decoded and validated (set by the caller), and when.
        bool loaded = false;
        std::chrono::steady_clock::time_point loaded_at{};
        // The run began: its host bindings were made and it was entered.
        bool started = false;
        std::chrono::steady_clock::time_point started_at{};
        bool trapped = false;
        std::string trap_class;
    };
    Ending* ending = nullptr;
    // Told why --record writes no trace (a trace would hold a credential,
    // ServerHost.md); unset, the reason goes to standard error.
    std::function<void(const std::string&)> record_refused{};
};

// Writes scheduler events as JSON lines (docs/lang/Concurrency.md section
// 14.2). Every line carries the event, its tick, and its task; other fields
// depend on the event. Wall-clock times are added only on request.
class TraceEvents final : public nvm::TaskObserver {
public:
    TraceEvents(const std::filesystem::path& path, bool wall_time);
    ~TraceEvents() override;
    void event(const nvm::TaskEvent& event) override;

private:
    struct Output;
    std::unique_ptr<Output> output_;
    bool wall_time_;
};

// Task dumps for the runs made while it lives (docs/lang/Concurrency.md
// section 14.1). SIGQUIT (Ctrl+Break, the C runtime's SIGBREAK, on Windows)
// asks the running image for a dump on standard error and the run
// continues; `on_trap` adds the full dump when a task traps. Pass request()
// in RunLimits::task_dump. One signal-enabled adapter at a time per process.
class TaskDumps {
public:
    explicit TaskDumps(std::optional<nvm::TaskDumpFormat> on_trap);
    ~TaskDumps();
    TaskDumps(const TaskDumps&) = delete;
    TaskDumps& operator=(const TaskDumps&) = delete;
    nvm::TaskDumpRequest* request() { return &request_; }

private:
    nvm::TaskDumpRequest request_;
};

std::vector<std::uint8_t> read_file(const std::filesystem::path& path);
// The same for a file that is read and then dropped, as an image is.
platform::PageBytes read_image_file(const std::filesystem::path& path);
void write_file(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes);
std::string image_costs(const nvr::Image& image);
void provide_native_library(const nvr::Image& image, nvm::StandardServices& services);
// Whether --tier-stats can time runs with these limits: not with a graph
// device, nor with parallel workers, whose time overlaps the run's.
bool times_runs(const nvm::RunLimits& limits);

// One fresh execution using the caller's prepared bindings and tier cache.
nvm::RunResult run_bound(const nvr::Image& image, Host& host, const nvm::Bindings& bindings,
                         std::span<const std::string> arguments, const nvm::RunLimits& limits, bool virtual_time);
#ifndef NEURA_WASM_RUNTIME
// Runs `image` with empty arguments using a reusable thread-local runner.
nvm::RunResult run_bound_reusable(nvm::ReusableRunner& runner, const nvr::Image& image, Host& host,
                                  const nvm::Bindings& bindings, const nvm::RunLimits& limits, bool virtual_time);
#endif
void end_run(Host& host);

int run(const nvr::Image& image, Host& host, std::span<const std::string> arguments,
        const RunOptions& options, std::string_view name, std::size_t image_bytes);

} // namespace neura::runner
