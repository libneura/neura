#include "nvm/machine.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>

namespace {
using namespace neura;
namespace pt = nvm::parallel_trace;
using Local = nvm::ChannelCommit::Kind;
constexpr std::size_t capacity = 64;
constexpr std::uint64_t primary = 1;

void must(bool ok, std::string_view why) {
    if (!ok) throw pt::InvalidCapture(std::string(why));
}

struct Evidence {
    unsigned claims = 0, handoffs = 0, cancels = 0, scope_cancels = 0;
    bool operator==(const Evidence&) const = default;
};

class Audit final : public nvm::TaskObserver, public nvm::ChannelCommitObserver {
public:
    explicit Audit(pt::Journal& journal, std::size_t room = capacity) {
        tickets_.reserve(room);
        for (std::size_t i = 0; i < room; ++i) {
            auto ticket = journal.reserve();
            must(ticket.has_value(), "could not reserve before channel execution");
            tickets_.push_back(std::move(*ticket));
        }
    }
    explicit Audit(pt::Gate& gate) : gate_(&gate) {}

    bool checks_plain_handoff(std::uint64_t object) const override { return object == primary; }
    void before_plain_handoff(const nvm::PlainHandoffClaim& e) override {
        must(e.channel == primary && e.tick <= UINT32_MAX && e.receiver < UINT32_MAX &&
             e.sender < UINT32_MAX && !pending_ && counts.scope_cancels == 0,
             "illegal candidate after the waiting cohort was cancelled");
        pending_ = e;
        try {
            emit({e.sender, e.arrival, cursor_, e.channel, (e.tick << 32) | e.receiver,
                  e.value, pt::Kind::channel_claim, 0});
        } catch (...) {
            rejected_before_effect = true;
            throw;
        }
        ++counts.claims;
    }

    void event(const nvm::TaskEvent& e) override {
        using Event = nvm::TaskEvent::Kind;
        if (e.kind == Event::Cancel) {
            must(!pending_, "scope cancellation interleaved inside one authoritative handoff");
            ++counts.scope_cancels;
            emit({e.task, static_cast<unsigned>(pt::SchedulerEvent::cancel_scope),
                  cursor_, e.other, e.tick, 0, pt::Kind::scheduler, 0});
        } else if ((e.kind == Event::Send || e.kind == Event::Receive) && e.other == primary) {
            ++transfer_notifications;
            must(pending_ && e.tick == pending_->tick, "transfer was published without eligibility");
            if (e.kind == Event::Send) {
                must(phase_ == 0 && e.task == pending_->sender, "wrong authoritative send");
            } else {
                must(phase_ == 1 && e.task == pending_->receiver, "wrong authoritative receive");
            }
            ++phase_;
        } else if (e.kind == Event::Wake && pending_ && e.task == pending_->receiver) {
            must(phase_ == 2 && e.tick == pending_->tick, "receiver woke before payload publication");
            ++phase_;
        }
    }

    void committed(const nvm::ChannelCommit& e) override {
        if (e.channel != primary) return;
        must(e.tick <= UINT32_MAX, "unsupported primary channel tick");
        auto peer = std::uint64_t{UINT32_MAX};
        pt::ChannelEvent kind;
        switch (e.kind) {
        case Local::HandOffSend:
            must(pending_ && phase_ == 3 && pending_->sender == e.task && pending_->receiver == e.peer &&
                 pending_->tick == e.tick && pending_->value == e.value,
                 "postcommit channel effect did not equal the eligible FIFO head");
            kind = pt::ChannelEvent::handoff_send;
            peer = e.peer;
            pending_.reset();
            phase_ = 0;
            ++counts.handoffs;
            break;
        case Local::CancelledReceive:
            must(!pending_ && counts.scope_cancels == 1 && e.value == 0,
                 "unexpected cancellation while effect is pending");
            kind = pt::ChannelEvent::cancelled_receive;
            ++counts.cancels;
            break;
        default: throw pt::InvalidCapture("unsupported primary channel outcome");
        }
        emit({e.task, static_cast<unsigned>(kind), cursor_, e.channel, (e.tick << 32) | peer,
              e.value, pt::Kind::channel_commit, 0});
    }

    std::uint64_t rejected_receiver() const {
        must(rejected_before_effect && pending_ && phase_ == 0 && transfer_notifications == 2 * counts.handoffs &&
             counts.claims == counts.handoffs, "divergence was not before any transfer effect");
        return pending_->receiver;
    }

    void release() { tickets_.clear(); }
    Evidence counts;
    bool rejected_before_effect = false, receiver_still_parked = false;
    unsigned transfer_notifications = 0;

private:
    void emit(const pt::Operation& op) {
        if (gate_) {
            const auto decision = gate_->commit(op);
            if (decision.status != pt::GateStatus::committed)
                throw pt::InvalidCapture("authoritative channel divergence at event " + std::to_string(decision.sequence));
        } else {
            must(cursor_ < tickets_.size() && tickets_[cursor_].commit([&]() noexcept { return op; }),
                 "incomplete channel claim archive");
        }
        ++cursor_;
    }
    pt::Gate* gate_ = nullptr;
    std::vector<pt::Journal::Ticket> tickets_;
    std::size_t cursor_ = 0;
    std::optional<nvm::PlainHandoffClaim> pending_;
    unsigned phase_ = 0;
};

pt::Manifest manifest(std::span<const std::uint8_t> bytes, unsigned mode) {
    util::Sha256 hash;
    hash.update("experimental tick-bound plain channel claim; actual FIFO; signed i32; tier0; quantum1; no host effects");
    hash.update(std::array{static_cast<std::uint8_t>(mode)});
    hash.update(bytes);
    return hash.finish();
}

void enable(nvm::ScalarPairEvidence& e, unsigned workers) {
    e.exclusive_scalar_lease = e.worker_channel_wake = true;
    e.overlapping_scalar_escrows = e.verify_escrow_overlap = workers > 1;
    if (workers > 1) e.overlap_worker_count = workers;
}

std::uint64_t execute(const nvr::Image& image, Audit& audit, unsigned mode, nvm::ScalarPairEvidence* workers = nullptr) {
    must(image.transferable_layouts && image.imports.empty() && image.callbacks.empty() && !image.native_library,
         "channel claim fixture has effects outside the replay boundary");
    using Op = nvr::SchedulerOp;
    for (const auto& fn : image.functions) for (const auto& b : fn.blocks) for (const auto& e : b.exits)
        if (e.kind == nvr::ExitKind::Scheduler && (e.scheduler == Op::Select || e.scheduler == Op::ParallelStart ||
            e.scheduler == Op::ParallelFinish || e.scheduler == Op::TimerOpen || e.scheduler == Op::TimerWait ||
            e.scheduler == Op::ScopeSetDeadline || nvr::is_request_operation(e.scheduler)))
            throw pt::InvalidCapture("unsupported channel claim operation");
    nvm::RunLimits l;
    l.tier = 0;
    l.jit = jit::Mode::Off;
    l.tier_check_off = "narrow typed channel-claim replay";
    l.max_steps = 100'000;
    l.max_tasks = 32;
    l.max_queued_messages = 24;
    l.task_quantum = 1;
    l.observer = &audit;
    l.channel_commit_observer = &audit;
    l.scalar_pair_evidence = workers;
    const std::array<std::string, 2> args{"cancel", "after"};
    nvm::Execution exec(image, std::span(args).first(mode), l);
    try {
        for (unsigned slice = 0; slice < 100'000; ++slice) {
            const auto event = exec.advance_slice(64);
            if (!event) continue;
            if (event->kind == nvm::Event::Kind::Completed) {
                must(event->status == 0, "channel claim fixture did not complete legally");
                return 0;
            }
            if (event->kind == nvm::Event::Kind::Trapped)
                throw pt::InvalidCapture(nvm::describe(event->trap, image));
            must(event->kind == nvm::Event::Kind::Poll && !event->timer, "unexpected wait or external effect");
        }
    } catch (const pt::InvalidCapture&) {
        if (audit.rejected_before_effect) {
            const auto receiver = audit.rejected_receiver();
            const auto snapshot = exec.debug_snapshot();
            const auto found = std::ranges::find(snapshot.threads, receiver, &nvm::DebugThread::id);
            must(found != snapshot.threads.end() && found->state.starts_with("parked: receive on channel 1 (0 of 0 queued"),
                 "bad handoff changed the actual VM receiver");
            audit.receiver_still_parked = true;
        }
        throw;
    }
    throw pt::InvalidCapture("channel claim progress bound");
}

std::vector<std::uint8_t> seal(const pt::Capture& trace) {
    pt::Journal journal(trace.manifest, capacity);
    for (const auto& event : trace.events) {
        auto ticket = journal.reserve();
        must(ticket && ticket->commit([&]() noexcept { return event.operation; }), "invalid archive construction");
    }
    must(journal.finish(trace.outcome), "fixture archive could not finish");
    return journal.encode();
}

unsigned test(const nvr::Image& image, std::span<const std::uint8_t> raw) {
    unsigned cases = 0, events = 0, wakes = 0, refusals = 0;
    constexpr std::array expected{Evidence{12, 12, 0, 0}, Evidence{0, 0, 12, 1}, Evidence{1, 1, 11, 1}};
    for (unsigned mode = 0; mode < expected.size(); ++mode) {
        const auto mf = manifest(raw, mode);
        const auto replay = [&](std::span<const std::uint8_t> bytes, nvm::ScalarPairEvidence* workers = nullptr) {
            pt::Gate gate(bytes, mf, capacity);
            Audit audit(gate);
            must(gate.finish(execute(image, audit, mode, workers)).status == pt::GateStatus::complete &&
                 audit.counts == expected[mode], "did not replay exactly the legal channel outcomes");
        };
        std::vector<std::uint8_t> oracle;
        for (unsigned width : {0U, 1U, 2U, 4U, 8U}) {
            pt::Journal journal(mf, capacity);
            Audit audit(journal);
            nvm::ScalarPairEvidence worker;
            if (width) enable(worker, width);
            const auto result = execute(image, audit, mode, width ? &worker : nullptr);
            must(audit.counts == expected[mode], "fixture did not prove cancellation and channel delivery counts");
            if (width && !mode) {
                must(worker.worker_channel_wakes > 0, "typed capture did not witness a native worker handoff");
                wakes += worker.worker_channel_wakes;
            }
            audit.release();
            must(journal.finish(result), "channel journal incomplete");
            const auto bytes = journal.encode();
            if (!width) oracle = bytes;
            must(bytes == oracle, "worker channel records differ from the serial authority");
            replay(bytes);
            if (width) {
                nvm::ScalarPairEvidence same;
                enable(same, width);
                replay(bytes, &same);
                must(same.worker_channel_wakes == worker.worker_channel_wakes,
                     "same-width replay did not publish the same native handoff count");
            }
            events += pt::decode(bytes, mf, capacity).events.size();
            ++cases;
        }
        const auto decoded = pt::decode(oracle, mf, capacity);
        const auto it = std::ranges::find_if(decoded.events, [](const auto& event) {
            return event.operation.kind == pt::Kind::channel_claim;
        });
        if (it == decoded.events.end()) { must(mode == 1, "missing actual claim"); continue; }
        const auto index = static_cast<std::size_t>(it - decoded.events.begin());
        for (unsigned edit = 0; edit < 8; ++edit) {
            auto altered = decoded;
            auto& op = altered.events.at(index).operation;
            switch (edit) {
            case 0: op.result ^= 1; break;
            case 1: op.input ^= 1; break;
            case 2: ++op.object; break;
            case 3: ++op.task; break;
            case 4: ++op.occurrence; break;
            case 5: op.site = op.site ? 0 : 1; break;
            case 6: altered.events.erase(altered.events.begin() + index); break;
            case 7: std::swap(altered.events.at(index), altered.events.at(index + 1)); break;
            }
            const auto bytes = seal(altered);
            pt::Gate gate(bytes, mf, capacity);
            Audit reject(gate);
            try {
                (void)execute(image, reject, mode);
            } catch (const pt::InvalidCapture&) {
                must(reject.rejected_before_effect && reject.receiver_still_parked,
                     "bad record was not checked before the receiver was mutated");
                ++refusals;
                continue;
            }
            throw pt::InvalidCapture("altered channel claim reached the receiver");
        }
        if (mode == 0) {
            pt::Journal small(mf, 0);
            Audit tiny(small, 0);
            bool stopped = false;
            try {
                (void)execute(image, tiny, mode);
            } catch (const pt::InvalidCapture&) {
                stopped = tiny.rejected_before_effect && tiny.receiver_still_parked;
            }
            must(stopped, "exhausted recording let a channel effect through");
            small.mark_incomplete();
            bool refused = false;
            try { (void)small.encode(); }
            catch (const pt::InvalidCapture&) { refused = true; }
            must(refused, "incomplete channel journal was encoded");
        }
    }
    std::cout << "typed pre-commit channel captures=" << cases << " events=" << events << " native wakes=" << wakes
              << " illegal claims refused before effect=" << refusals << '\n';
    return cases;
}
} // namespace

int main(int argc, char** argv) try {
    must(argc == 2, "expected SDK channel claim fixture");
    std::ifstream file(argv[1], std::ios::binary);
    must(file.good(), "missing SDK channel claim image");
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
    must(test(nvr::load(bytes), bytes) == 15, "missing channel qualification cases");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
