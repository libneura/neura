#include "nvm/machine.hpp"
#include "nvm/providers.hpp"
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
    evidence.exclusive_scalar_lease = evidence.worker_channel_wake = true;
    evidence.overlapping_scalar_escrows = evidence.verify_escrow_overlap = width > 1;
    if (width > 1) evidence.overlap_worker_count = width;
}

Output run(const nvr::Image& image, unsigned quantum, std::uint64_t cap,
           unsigned workers, unsigned scenario, bool alternate = false) {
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
        limits.scalar_pair_evidence = &output.evidence;
    }
    const std::array<std::string, 2> args{"close / competing select arm", "cancel"};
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
          "channel handoff changed reference step accounting");
    check(x.trap.kind == y.trap.kind && x.trap.reason == y.trap.reason &&
          x.trap.function == y.trap.function && x.trap.block == y.trap.block &&
          x.trap.detail == y.trap.detail && x.trap.callers == y.trap.callers,
          "channel handoff changed reference trap");
    check(a.schedule == b.schedule && a.events == b.events && a.text == b.text,
          "rendezvous changed FIFO, cancellation, select, or observed output");
    const auto& e = b.evidence;
    check(e.leases_issued == e.leases_settled && e.steps_reserved == e.steps_retired + e.steps_returned &&
          e.workers_started == e.workers_stopped && e.escrow_packets_registered == e.escrow_packets_unpinned,
          "worker wake leaked a native lease, step credit, or frame");
    check(e.worker_select_wakes <= e.worker_channel_wakes && e.worker_channel_wakes <= e.steps_retired,
          "worker wake did not retire exactly one legal VM step");
}

void verify(const nvr::Image& image, unsigned width) {
    unsigned woke = 0, selected = 0, stale = 0, cancelled = 0, peak = 0;
    for (unsigned q : {1U, 2U, 3U, 5U, 7U, 16U, 32U, 64U, 1024U}) {
        for (unsigned scenario : {0U, 1U, 2U}) {
            for (auto alternate : {false, true}) {
                for (auto cap : {700U, 1'700U, 100'000U}) {
                    const auto baseline = run(image, q, cap, 0, scenario, alternate);
                    const auto tested = run(image, q, cap, width, scenario, alternate);
                    same(baseline, tested);
                    auto& e = tested.evidence;
                    woke += e.worker_channel_wakes;
                    selected += e.worker_select_wakes;
                    stale += e.worker_channel_stale_permits;
                    cancelled += e.worker_channel_cancelled_leases;
                    peak = std::max(peak, e.peak_overlapping_escrows);
                    if (scenario == 2 && !alternate && cap == 100'000U)
                        check(std::ranges::any_of(tested.events, [](const auto& event) {
                            return std::get<0>(event) == nvm::TaskEvent::Kind::Cancel;
                        }), "explicit scope cancellation did not reach the runtime");
                }
            }
        }
    }
    check(woke && selected, "real leased Send did not wake an ordinary or select receiver");
    if (width > 1) check(peak == width && stale, "parallel handoffs did not reject real stale FIFO permits");

    const auto base = settings(1, 100'000);
    auto tested = base;
    nvm::ScalarPairEvidence evidence;
    enable(evidence, width);
    tested.scalar_pair_evidence = &evidence;
    const auto original = record(image, base, {});
    const auto future = record(image, tested, {});
    const auto at_record = evidence.worker_channel_wakes;
    check(at_record && nvm::write_trace(original) == nvm::write_trace(future) &&
          nvm::replay(image, original, {}, tested).matches && nvm::replay(image, future, {}, base).matches &&
          evidence.worker_channel_wakes > at_record,
          "a real worker-owned wake changed byte recording or cross replay");
    std::cout << "workers=" << width << " wakes=" << woke << " select=" << selected
              << " stale=" << stale << " cancelled=" << cancelled << " peak=" << peak << '\n';
}


void cancel_while_leased(const nvr::Image& image, unsigned width) {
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
        if (cancelled || !evidence.overlap_verified) continue;
        check(evidence.leases_issued > evidence.leases_settled &&
              detached.scoped_host_task_live(13, 1) && reference.scoped_host_task_live(13, 1),
              "no live sender scope was held before cancelling");
        check(!detached.cancel_scoped_host_task(13, 2) && !reference.cancel_scoped_host_task(13, 2),
              "a stale scope identity cancelled a live task");
        check(detached.cancel_scoped_host_task(13, 1) && reference.cancel_scoped_host_task(13, 1),
              "owner did not cancel the exact in-flight sender scope");
        cancelled = true;
    }
    check(cancelled && finished && evidence.worker_channel_cancelled_leases &&
          evidence.leases_issued == evidence.leases_settled &&
          evidence.steps_reserved == evidence.steps_retired + evidence.steps_returned,
          "an actual cancelled worker-held channel permit was not revoked");
    std::cout << "workers=" << width << " revoked_by_owner_cancellation="
              << evidence.worker_channel_cancelled_leases << '\n';
}

} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected compiled scoped channel fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot open worker channel fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        for (auto width : {1U, 2U, 4U, 8U}) verify(image, width);
        for (auto width : {2U, 4U, 8U}) cancel_while_leased(image, width);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
