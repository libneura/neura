#include "nvm/machine.hpp"
#include "nvm/providers.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvm/trace_file.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <array>
#include <charconv>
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

// Record live authoritative observations in order. No events are recovered
// from printed output, displaced frame slots, or the worker's proposal.
namespace pt = nvm::parallel_trace;
constexpr std::size_t join_capacity = 512;

class LiveJoin final : public nvm::TaskObserver, public nvm::JoinCommitObserver, public nvm::HostService {
public:
    explicit LiveJoin(pt::Journal& journal, std::size_t capacity = join_capacity) {
        tickets_.reserve(capacity);
        for (std::size_t i = 0; i < capacity; ++i) {
            auto reservation = journal.reserve();
            check(reservation.has_value(), "could not reserve join capture before execution");
            tickets_.push_back(std::move(*reservation));
        }
    }
    explicit LiveJoin(pt::Gate& gate) : gate_(&gate) {}

    void event(const nvm::TaskEvent& e) override {
        using Event = nvm::TaskEvent::Kind;
        using Site = pt::SchedulerEvent;
        Site site;
        switch (e.kind) {
        case Event::Spawn: site = Site::spawn; break;
        case Event::Start: site = Site::start; break;
        case Event::Park: site = Site::park; break;
        case Event::Wake: site = Site::wake; break;
        case Event::Finish: site = Site::finish; break;
        case Event::Cancel: site = Site::cancel_scope; break;
        case Event::DeadlineExpired: site = Site::deadline; break;
        case Event::HostRequest:
        case Event::HostCompletion: return; // Captured by the sole synthetic binding.
        default: throw pt::InvalidCapture("unsupported operation in typed join fixture");
        }
        emit({e.task, static_cast<unsigned>(site), used_, e.other, e.tick, 0, pt::Kind::scheduler, 0});
    }

    void committed(const nvm::JoinCommit& e) override {
        using Kind = nvm::JoinCommit::Kind;
        if (e.kind == Kind::Unsupported) throw pt::InvalidCapture("typed join requires signed i32");
        const auto phase = e.kind == Kind::Parked ? pt::JoinEvent::parked : pt::JoinEvent::immediate;
        emit({e.parent, e.scope, used_, e.child, e.tick, e.value, pt::Kind::join_commit,
              static_cast<std::uint8_t>(phase)});
        ++joins;
        if (e.kind == Kind::Parked) ++parked;
    }

    const nvm::HostSignature& signature() const override { return signature_; }
    nvm::HostCompletion invoke(const nvm::HostRequest& request) override {
        // Virtual console: validate the actual typed call at its boundary.
        // No delegate, sink, syscalls, output or unbounded data is reachable.
        const auto& text = request.arguments.at(0).bytes;
        std::int32_t value = 0;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
        if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
            value < -7 || value > 26 || text != std::to_string(value) ||
            request.arguments.size() != 1 || calls >= 12) throw pt::InvalidCapture("unsupported virtual join console");
        emit({0, 1, request.sequence, 0, calls++, static_cast<std::uint32_t>(value), pt::Kind::intent, 0});
        return nvm::HostCompletion::ok();
    }

    void release() { tickets_.clear(); }
    unsigned joins = 0, parked = 0, calls = 0;
private:
    void emit(const pt::Operation& op) {
        if (gate_) {
            auto decision = gate_->commit(op);
            if (decision.status != pt::GateStatus::committed)
                throw pt::InvalidCapture("live join diverged at event " + std::to_string(decision.sequence));
        } else if (used_ == tickets_.size() || !tickets_[used_].commit([&]() noexcept { return op; })) {
            throw pt::InvalidCapture("typed join archive incomplete");
        }
        ++used_;
    }
    const nvm::HostSignature signature_{"neura.console.write_line", 1, {{nvr::TypeKind::Text, 0, 0}},
        {nvr::TypeKind::Void, 0, 0}, {nvr::TypeKind::Unsigned, 32, 0}};
    pt::Gate* gate_ = nullptr;
    std::vector<pt::Journal::Ticket> tickets_;
    std::size_t used_ = 0;
};

struct JoinProfile {
    unsigned quantum, scenario;
    bool alternate;
};

pt::Manifest manifest(std::span<const std::uint8_t> bytes, JoinProfile profile) {
    util::Sha256 hash;
    hash.update("internal live NVM signed i32 join profile v1; reference Tier 0; 100000 steps; virtual console");
    hash.update(bytes);
    hash.update(std::array{static_cast<std::uint8_t>(profile.quantum), static_cast<std::uint8_t>(profile.scenario),
                           static_cast<std::uint8_t>(profile.alternate)});
    return hash.finish();
}

std::uint64_t typed_run(const nvr::Image& image, JoinProfile p, LiveJoin& audit,
                        nvm::ScalarPairEvidence* evidence = nullptr) {
    nvm::HostRegistry providers;
    providers.add(audit);
    if (image.imports.size() != 1) throw pt::InvalidCapture("join fixture requires exactly one typed virtual import");
    using Op = nvr::SchedulerOp;
    for (const auto& fn : image.functions) for (const auto& b : fn.blocks) for (const auto& e : b.exits)
        if (e.kind == nvr::ExitKind::Scheduler && (e.scheduler == Op::Select || e.scheduler == Op::ParallelStart ||
            e.scheduler == Op::ParallelFinish || e.scheduler == Op::TimerOpen || e.scheduler == Op::TimerWait ||
            e.scheduler == Op::ScopeSetDeadline || nvr::is_request_operation(e.scheduler)))
            throw pt::InvalidCapture("unrepresented select, clock or asynchronous join fixture operation");
    if (image.native_library || !image.callbacks.empty()) throw pt::InvalidCapture("native join fixture is unsupported");
    auto limits = settings(p.quantum, 100'000);
    Alternate alternate;
    limits.chooser = p.alternate ? &alternate : nullptr;
    limits.observer = &audit;
    limits.join_commit_observer = &audit;
    limits.tier_check_off = "internal live typed join oracle";
    limits.scalar_pair_evidence = evidence;
    const std::array<std::string, 3> args{"cancel", "overflow", "again"};
    class NoClock final : public nvm::TaskClock {
        std::int64_t now() override { return 0; }
        void wait_until(std::int64_t) override { throw pt::InvalidCapture("unexpected join fixture wait"); }
        bool virtual_time() const override { return true; }
    } clock;
    const auto result = nvm::run(image, nvm::bind(image, providers), std::span(args).first(p.scenario), limits, &clock);
    if (!result.completed) {
        const auto status = nvm::exit_status(result.trap);
        if (p.scenario == 2 && status == 136) return 136;
        throw pt::InvalidCapture("unrepresented join fixture trap");
    }
    const bool counts = p.scenario == 3 ? audit.calls == 0 && audit.joins == 2
                                        : audit.calls == 12 && audit.joins == 12;
    if (result.status || !counts || p.scenario == 2)
        throw pt::InvalidCapture("join fixture did not complete all outcomes");
    return 0;
}

template<class F> void rejects(F action) {
    try { action(); } catch (const pt::InvalidCapture&) { return; }
    throw std::logic_error("altered typed join archive was accepted");
}

std::vector<std::uint8_t> encode_join(pt::Capture trace) {
    pt::Journal journal(trace.manifest, trace.events.size());
    for (const auto& event : trace.events) {
        auto credit = journal.reserve();
        check(credit && credit->commit([&]() noexcept { return event.operation; }), "could not seal negative join trace");
    }
    check(journal.finish(trace.outcome), "could not finish negative join trace");
    return journal.encode();
}

void verify_typed(const nvr::Image& image, std::span<const std::uint8_t> raw) {
    unsigned archived = 0, accepted_wakes = 0, cancelled = 0, traps = 0, ready_reads = 0;
    for (const JoinProfile profile : {JoinProfile{1, 0, false}, {1, 1, false}, {5, 0, true}, {1, 2, false}, {1, 3, false}}) {
        const auto mf = manifest(raw, profile);
        const auto replay = [&](std::span<const std::uint8_t> bytes, nvm::ScalarPairEvidence* evidence = nullptr) {
            pt::Gate gate(bytes, mf, join_capacity);
            LiveJoin audit(gate);
            check(gate.finish(typed_run(image, profile, audit, evidence)).status == pt::GateStatus::complete,
                  "typed join replay left unexpected observations");
            return audit.parked;
        };
        std::vector<std::uint8_t> oracle;
        for (unsigned width : {0U, 1U, 2U, 4U, 8U}) {
            pt::Journal journal(mf, join_capacity);
            LiveJoin audit(journal);
            nvm::ScalarPairEvidence workers;
            if (width) enable(workers, width);
            const auto outcome = typed_run(image, profile, audit, width ? &workers : nullptr);
            audit.release();
            check(journal.finish(outcome), "typed join capture failed");
            const auto bytes = journal.encode();
            if (!width) oracle = bytes;
            check(bytes == oracle, "worker-compiled join changed signed or ordered archive values");
            if (width) {
                if (profile.scenario == 0 && profile.quantum == 1)
                    check(workers.worker_join_wakes > 0 && audit.parked > 0, "typed archive admitted a vacuous worker join");
                const auto parked = replay(bytes);
                nvm::ScalarPairEvidence same_width;
                enable(same_width, width);
                check(replay(bytes, &same_width) == parked &&
                      same_width.worker_join_wakes == workers.worker_join_wakes,
                      "same-topology replay bypassed the authoritative worker join");
                accepted_wakes += workers.worker_join_wakes;
                cancelled += profile.scenario == 1;
                traps += profile.scenario == 2;
            }
            const auto decoded = pt::decode(bytes, mf, join_capacity);
            archived += decoded.events.size();
            ready_reads += std::ranges::count_if(decoded.events, [](const auto& event) {
                return event.operation.kind == pt::Kind::join_commit &&
                       event.operation.phase == static_cast<unsigned>(pt::JoinEvent::immediate);
            });
        }
        if (profile.quantum != 1 || profile.scenario != 0) continue;
        const auto decoded = pt::decode(oracle, mf, join_capacity);
        const auto where = std::ranges::find_if(decoded.events, [](const auto& e) {
            return e.operation.kind == pt::Kind::join_commit &&
                   e.operation.phase == static_cast<unsigned>(pt::JoinEvent::parked);
        });
        check(where != decoded.events.end() && where != decoded.events.begin() && where + 1 != decoded.events.end(),
              "typed negative fixture needs a parked canonical join");
        const auto i = static_cast<std::size_t>(where - decoded.events.begin());
        const auto& finish = (where - 1)->operation;
        const auto& wake = (where + 1)->operation;
        check(finish.kind == pt::Kind::scheduler && finish.site == static_cast<unsigned>(pt::SchedulerEvent::finish) &&
              finish.task == where->operation.object && wake.kind == pt::Kind::scheduler &&
              wake.site == static_cast<unsigned>(pt::SchedulerEvent::wake) && wake.task == where->operation.task &&
              wake.input == where->operation.input && finish.input == where->operation.input,
              "result publication is not between exact child finish and parent wake");
        for (unsigned alteration = 0; alteration < 9; ++alteration) {
            auto corrupted = decoded;
            auto& op = corrupted.events.at(i).operation;
            switch (alteration) {
            case 0: ++op.site; break;
            case 1: ++op.object; break;
            case 2: ++op.task; break;
            case 3: ++op.occurrence; break;
            case 4: ++op.input; break;
            case 5: op.result ^= 1; break;
            case 6: op.phase = static_cast<unsigned>(pt::JoinEvent::immediate); break;
            case 7: std::swap(corrupted.events.at(i), corrupted.events.at(i + 1)); break;
            case 8: corrupted.events.erase(corrupted.events.begin() + i); break;
            }
            const auto bytes = encode_join(std::move(corrupted));
            rejects([&] { (void)replay(bytes); });
        }

        auto invalid_shape = decoded;
        invalid_shape.events[i].operation.result = std::uint64_t{1} << 32;
        rejects([&] { (void)encode_join(invalid_shape); });
        auto incompatible = mf;
        incompatible[0] ^= 1;
        rejects([&] { (void)pt::Gate(oracle, incompatible, join_capacity); });

        nvm::ScalarPairEvidence stale;
        enable(stale, 2);
        stale.verify_reject_first_worker_join = true;
        check(replay(oracle, &stale) && stale.worker_join_stale_permits > 0,
              "a stale worker permit did not fall back to the same committed join");

        pt::Journal tiny(mf, 1);
        LiveJoin short_capture(tiny, 1);
        rejects([&] { (void)typed_run(image, profile, short_capture); });
        tiny.mark_incomplete();
        rejects([&] { (void)tiny.encode(); });
    }
    check(ready_reads >= 5, "an immediate join result was not observed at every topology");
    std::cout << "live typed join archives=25 events=" << archived << " committed worker wakes=" << accepted_wakes
              << " ready join reads=" << ready_reads << " cancellation cases=" << cancelled << " overflow cases=" << traps << '\n';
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
        verify_typed(image, bytes);
        for (auto width : {1U, 2U, 4U, 8U}) verify(image, width);
        for (auto width : {2U, 4U, 8U}) cancel_at_join_boundary(image, width, false);
        for (auto width : {1U, 2U, 4U, 8U}) cancel_at_join_boundary(image, width, true);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
