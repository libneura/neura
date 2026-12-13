#include "nvm/machine.hpp"
#include "nvm/providers.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/format.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <tuple>

namespace {
using namespace neura;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

using EventKey = std::tuple<nvm::TaskEvent::Kind, std::uint64_t, std::uint64_t,
                            std::uint64_t, std::string, std::string>;

struct Observer : nvm::TaskObserver {
    std::vector<EventKey> events;
    void event(const nvm::TaskEvent& event) override {
        events.emplace_back(event.kind, event.tick, event.task, event.other, event.detail, event.where);
    }
};

struct Alternate : nvm::ScheduleChooser {
    std::size_t choose(std::uint64_t tick, std::size_t count) override {
        return tick % 3 == 0 ? count - 1 : 0;
    }
};

struct Output {
    nvm::RunResult result;
    nvm::ScalarPairEvidence evidence;
    std::vector<std::uint64_t> schedule;
    std::vector<EventKey> events;
    std::string text;
};

nvm::RunLimits settings(unsigned quantum, std::uint64_t cap) {
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.jit = jit::Mode::Off;
    limits.task_quantum = quantum;
    limits.max_steps = cap;
    limits.profile = true;
    return limits;
}

void enable(nvm::ScalarPairEvidence& evidence, unsigned width) {
    evidence.exclusive_scalar_lease = evidence.worker_join_completion = true;
    evidence.overlapping_scalar_escrows = evidence.verify_escrow_overlap = width > 1;
    if (width > 1) evidence.overlap_worker_count = width;
}

Output run(const nvr::Image& image, unsigned quantum, std::uint64_t cap,
           unsigned workers, unsigned scenario, bool alternate = false, bool stale = false) {
    Output output;
    Observer observer;
    Alternate chooser;
    nvm::StringSink sink, error;
    nvm::StringSource input("");
    nvm::ConsoleWriteLine console(sink);
    nvm::StandardServices services(sink, error, input, {});
    nvm::HostRegistry providers;
    services.register_all(providers);
    providers.add(console);
    auto limits = settings(quantum, cap);
    limits.observer = &observer;
    limits.schedule = &output.schedule;
    if (alternate) limits.chooser = &chooser;
    if (workers) {
        enable(output.evidence, workers);
        output.evidence.verify_reject_first_worker_join = stale;
        limits.scalar_pair_evidence = &output.evidence;
    }
    const std::array<std::string, 2> args{"cancel", "overflow"};
    output.result = nvm::run(image, nvm::bind(image, providers), std::span(args).first(scenario), limits);
    output.events = std::move(observer.events);
    output.text = sink.contents();
    return output;
}

nvm::Trace record(const nvr::Image& image, nvm::RunLimits limits, std::span<const std::string> args) {
    nvm::StringSink sink, error;
    nvm::StringSource input("");
    nvm::ConsoleWriteLine console(sink);
    nvm::StandardServices services(sink, error, input, {});
    nvm::HostRegistry providers;
    services.register_all(providers);
    providers.add(console);
    return nvm::record(image, nvm::bind(image, providers), args, limits);
}

void same(const Output& a, const Output& b) {
    const auto& x = a.result;
    const auto& y = b.result;
    check(x.completed == y.completed && x.status == y.status && x.steps == y.steps &&
          x.host_requests == y.host_requests && x.function_steps == y.function_steps &&
          x.peak_heap_cells == y.peak_heap_cells && x.peak_stack_cells == y.peak_stack_cells &&
          x.peak_tasks == y.peak_tasks && x.peak_queued_messages == y.peak_queued_messages,
          "plain join handoff changed reference step accounting");
    check(x.trap.kind == y.trap.kind && x.trap.reason == y.trap.reason &&
          x.trap.function == y.trap.function && x.trap.block == y.trap.block &&
          x.trap.detail == y.trap.detail && x.trap.callers == y.trap.callers,
          "plain join handoff changed reference trap");
    check(a.schedule == b.schedule && a.events == b.events && a.text == b.text,
          "worker join changed cancellation, lifecycle order or result output");
    const auto& e = b.evidence;
    check(e.leases_issued == e.leases_settled && e.steps_reserved == e.steps_retired + e.steps_returned &&
          e.workers_started == e.workers_stopped && e.escrow_packets_registered == e.escrow_packets_unpinned,
          "worker join leaked a native lease, step credit, or frame");
    check(e.worker_join_wakes <= e.worker_join_returns && e.worker_join_returns <= e.steps_retired,
          "worker join wake outlived its exact return");
}

// The typed journal covers actual authoritative task lifecycle events,
// not discarded native work or an arbitrary provider transcript.
namespace pt = nvm::parallel_trace;
std::vector<pt::Operation> typed_operations(const Output& out) {
    std::vector<pt::Operation> operations;
    for (const auto& [kind, tick, id, other, detail, where] : out.events) {
        (void)detail;
        (void)where;
        using Event = nvm::TaskEvent::Kind;
        using Site = pt::SchedulerEvent;
        std::optional<Site> site;
        switch (kind) {
        case Event::Spawn: site = Site::spawn; break;
        case Event::Start: site = Site::start; break;
        case Event::Park: site = Site::park; break;
        case Event::Wake: site = Site::wake; break;
        case Event::Finish: site = Site::finish; break;
        case Event::Cancel: site = Site::cancel_scope; break;
        case Event::DeadlineExpired: site = Site::deadline; break;
        default: break;
        }
        if (site) operations.push_back({id, static_cast<std::uint64_t>(*site), operations.size(),
                                       other, tick, 0, pt::Kind::scheduler, 0});
    }
    return operations;
}

void typed_parity(const Output& serial, const Output& workers) {
    const auto before = typed_operations(serial);
    const auto after = typed_operations(workers);
    check(before == after && !before.empty(), "typed scheduler operations differ");
    const pt::Manifest test_manifest{0x4a, 0x4f, 0x49, 0x4e};
    const auto archive = [&](const auto& ops) {
        pt::Journal journal(test_manifest, ops.size());
        for (const auto& op : ops) {
            auto reservation = journal.reserve();
            check(reservation && reservation->commit([&]() noexcept { return op; }),
                  "typed lifecycle capture failed");
        }
        check(journal.finish(0), "typed lifecycle could not seal");
        return journal.encode();
    };
    const auto bytes = archive(before);
    check(bytes == archive(after), "typed scheduler archive bytes differ");
    pt::Gate replay(bytes, test_manifest, before.size());
    for (const auto& op : after)
        check(replay.commit(op).status == pt::GateStatus::committed, "typed scheduler replay diverged");
    check(replay.finish(0).status == pt::GateStatus::complete, "typed scheduler replay did not finish");
}

void verify(const nvr::Image& image, unsigned width) {
    unsigned returns = 0, woke = 0, stale = 0, peak = 0;
    for (unsigned q : {1U, 2U, 3U, 5U, 7U, 16U, 32U, 64U, 1024U}) {
        for (unsigned scenario : {0U, 1U}) {
            for (auto alternate : {false, true}) {
                for (auto cap : {700U, 1'700U, 100'000U}) {
                    const auto baseline = run(image, q, cap, 0, scenario, alternate);
                    const auto tested = run(image, q, cap, width, scenario, alternate);
                    same(baseline, tested);
                    auto& e = tested.evidence;
                    returns += e.worker_join_returns;
                    woke += e.worker_join_wakes;
                    peak = std::max(peak, e.peak_overlapping_escrows);
                    if (q == 1 && !scenario && !alternate && cap == 100'000U) {
                        const auto rejected = run(image, q, cap, width, scenario, alternate, true);
                        same(baseline, rejected);
                        stale += rejected.evidence.worker_join_stale_permits;
                        typed_parity(baseline, tested);
                        typed_parity(baseline, rejected);
                    }
                }
            }
        }
    }
    std::cout << "workers=" << width << " worker_returns=" << returns << " join_wakes=" << woke
              << " stale_denied=" << stale << " peak=" << peak << '\n';
    check(returns && woke && stale, "native return did not exercise exact plain join or stale generation rejection");
    if (width > 1) check(peak == width, "compiled scopes did not fill the native lease width");

    const auto trapped = run(image, 1, 100'000, 0, 2);
    const auto detached_trap = run(image, 1, 100'000, width, 2);
    same(trapped, detached_trap);
    check(!trapped.result.completed && trapped.result.trap.kind != nvm::TrapKind::StepLimit,
          "checked child overflow did not reach the canonical trap");

    const auto base = settings(1, 100'000);
    auto tested = base;
    nvm::ScalarPairEvidence evidence;
    enable(evidence, width);
    tested.scalar_pair_evidence = &evidence;
    const auto original = record(image, base, {});
    const auto future = record(image, tested, {});
    const auto at_record = evidence.worker_join_wakes;
    check(at_record && nvm::write_trace(original) == nvm::write_trace(future) &&
          nvm::replay(image, original, {}, tested).matches && nvm::replay(image, future, {}, base).matches &&
          evidence.worker_join_wakes > at_record,
          "a real worker-owned plain join changed byte recording or cross replay");
}

void cancel_at_join_boundary(const nvr::Image& image, unsigned width, bool after_return) {
    auto a = settings(1, 100'000), b = a;
    a.host_scope_tracking = b.host_scope_tracking = true;
    Observer old_events, new_events;
    a.observer = &old_events;
    b.observer = &new_events;
    nvm::ScalarPairEvidence evidence;
    enable(evidence, width);
    b.scalar_pair_evidence = &evidence;
    const std::span<const std::string> args{};
    nvm::Execution reference(image, args, a), detached(image, args, b);
    nvm::StringSink old_sink, new_sink;
    nvm::ConsoleWriteLine old_console(old_sink), new_console(new_sink);
    const auto single = [&](nvm::Execution& exec, nvm::ConsoleWriteLine& console) -> std::optional<nvm::Event> {
        auto event = exec.advance_slice(1);
        if (!event || event->kind != nvm::Event::Kind::HostRequest) return event;
        check(!event->overlapping && image.imports.at(event->request.import).name == "neura.console.write_line",
              "unexpected fixture provider during owner cancellation");
        exec.complete(console.invoke(event->request));
        return std::nullopt;
    };
    bool cancelled = false, finished = false;
    unsigned wakes_at_cancel = 0;
    for (unsigned i = 0; i < 10'000; ++i) {
        const auto old = single(reference, old_console);
        const auto result = single(detached, new_console);
        check(reference.steps() == detached.steps() && reference.tick() == detached.tick() &&
              old_events.events == new_events.events && old_sink.contents() == new_sink.contents(),
              "external scope cancellation changed authoritative output or event order");
        check(old.has_value() == result.has_value(), "detached cancellation changed host/terminal event order");
        if (old) {
            check(old->kind == nvm::Event::Kind::Completed && result->kind == old->kind &&
                  old->status == result->status, "the cancelled scope did not complete legally");
            finished = true;
            break;
        }
        if (cancelled) continue;
        const bool at_boundary = after_return ? evidence.worker_join_returns > evidence.worker_join_wakes
                                              : evidence.overlap_verified != 0;
        if (!at_boundary) continue;
        if (!after_return)
            check(evidence.leases_issued > evidence.leases_settled, "no live return leases to cancel");
        std::uint64_t target = 0;
        for (std::uint64_t id = 1; id <= 12; ++id) {
            if (detached.scoped_host_task_live(id, 1) && reference.scoped_host_task_live(id, 1)) {
                target = id;
                break;
            }
        }
        check(target != 0, "no live parent scope was held before cancelling its child joins");
        check(!detached.cancel_scoped_host_task(target, 2) && !reference.cancel_scoped_host_task(target, 2),
              "a stale scope identity cancelled a live task");
        check(detached.cancel_scoped_host_task(target, 1) && reference.cancel_scoped_host_task(target, 1),
              "owner did not cancel the exact in-flight parent scope");
        wakes_at_cancel = evidence.worker_join_wakes;
        cancelled = true;
    }
    check(cancelled && finished && std::ranges::count(new_sink.contents(), '\n') == 12 &&
          evidence.leases_issued == evidence.leases_settled &&
          evidence.steps_reserved == evidence.steps_retired + evidence.steps_returned,
          "owner cancellation lost an uncancellable plain join or its credits");
    if (after_return) {
        check(evidence.worker_join_wakes > wakes_at_cancel,
              "cancellation recalled a child result already returned to the canonical trampoline");
        std::cout << "workers=" << width << " returned_receipt_completed_after_cancellation=1\n";
    } else {
        check(evidence.worker_join_cancelled_leases, "no worker-held return was revoked before authority installation");
        std::cout << "workers=" << width << " revoked_by_owner_cancellation="
                  << evidence.worker_join_cancelled_leases << '\n';
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected compiled plain-join scope fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot open worker join fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        for (auto width : {1U, 2U, 4U, 8U}) verify(image, width);
        for (auto width : {2U, 4U, 8U}) cancel_at_join_boundary(image, width, false);
        for (auto width : {1U, 2U, 4U, 8U}) cancel_at_join_boundary(image, width, true);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
