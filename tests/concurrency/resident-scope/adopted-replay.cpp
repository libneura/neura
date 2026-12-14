#include "nvm/machine.hpp"
#include "nvm/resident_fifo_transcript.hpp"

#include <fstream>
#include <iostream>
#include <iterator>

namespace {
using namespace neura;
namespace pt = nvm::parallel_trace;
using Tape = nvm::ResidentFifoTranscript;
using Rejected = nvm::ResidentFifoRejected;
constexpr auto policy = Tape::Policy::NumericAdoption;

void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
template<typename F> void rejects(F attempt) {
    try { attempt(); }
    catch (const pt::InvalidCapture&) { return; }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("invalid adopted trace was accepted");
}
auto limits(bool record) {
    nvm::RunLimits settings;
    settings.tier = 0;
    settings.jit = jit::Mode::Off;
    settings.task_quantum = 1;
    settings.max_tasks = 32;
    settings.max_steps = 100'000;
    settings.profile = true;
    settings.scheduler_execution = record ? nvm::SchedulerExecution::ResidentNumericPollAdoption
                                           : nvm::SchedulerExecution::ResidentScope;
    return settings;
}
struct Result {
    nvm::Event terminal;
    std::uint64_t steps, tick, heap, stack, collections;
    std::vector<std::uint64_t> choices, functions;
    nvm::ResidentScopeStats workers;
    std::optional<nvm::ResidentNumericPollStats> adoption;
};
Result drive(Tape& tape) {
    Result out{};
    auto settings = limits(tape.recording());
    settings.schedule = &out.choices;
    nvm::Execution vm(tape.image(), {}, settings, tape);
    if (tape.recording()) out.terminal = vm.advance();
    else {
        for (unsigned i = 0; i < 8192; ++i) {
            const auto before = vm.steps();
            const auto event = vm.advance_slice(1);
            check(vm.steps() - before <= 1, "one-worker replay overshot its exact caller slice");
            if (event) { out.terminal = *event; break; }
        }
    }
    check(tape.complete() && !tape.failed() && out.terminal.kind == nvm::Event::Kind::Completed,
          "adopted tape did not reach the actual normal terminal");
    out.steps = vm.steps(); out.tick = vm.tick(); out.functions = vm.function_steps();
    out.heap = vm.peak_heap_cells(); out.stack = vm.peak_stack_cells(); out.collections = vm.collections();
    out.workers = vm.resident_scope_stats().value();
    out.adoption = vm.resident_numeric_poll_stats();
    return out;
}
std::size_t ordinal(const pt::Capture& tape, const nvm::ResidentFifoSite& site) {
    const auto row = std::ranges::find_if(tape.events, [&](const auto& event) {
        const auto& op = event.operation;
        return op.phase == static_cast<unsigned>(Tape::Phase::Block) && op.task == site.task &&
            op.site == ((std::uint64_t{site.function} << 32) | site.block) &&
            op.occurrence == site.step && op.object == site.tick;
    });
    check(row != tape.events.end(), "actual native receipt missing from canonical v5 blocks");
    return static_cast<std::size_t>(row - tape.events.begin());
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 2, "expected compiler-built ordinary PairControls");
    std::ifstream file(argv[1], std::ios::binary);
    check(file.good(), "cannot open native adopted replay fixture");
    const std::vector<std::uint8_t> media{std::istreambuf_iterator<char>(file), {}};
    Tape capture(media, {}, Tape::max_records, policy);
    const auto w2 = drive(capture);
    const auto bytes = capture.encode();
    auto rows = pt::decode(bytes, capture.manifest(), Tape::max_records);
    const auto proof = capture.confirmed_adoption();
    check(!w2.terminal.status && proof && w2.adoption && w2.adoption->value_overlaps && capture.cancelled_adoption_offers() &&
          w2.workers.workers_started == 2 && w2.workers.workers_joined == 2,
          "capture did not execute actual native adoption and release a real unaccepted reservation");
    const auto a = ordinal(rows, proof->a), b = ordinal(rows, proof->b[0]), c = ordinal(rows, proof->b[1]);
    check(a + 2 == b && b + 1 == c && proof->a.task != proof->b[0].task &&
          proof->a.tick + 1 == proof->b[0].tick && proof->b[0].tick == proof->b[1].tick &&
          proof->a.step + 1 == proof->b[0].step && proof->b[0].step + 1 == proof->b[1].step &&
          rows.events[a + 1].operation.phase == static_cast<unsigned>(Tape::Phase::Selected) &&
          rows.events[a + 1].operation.task == proof->b[0].task &&
          std::ranges::count_if(rows.events, [](const auto& e) {
              return e.operation.phase == static_cast<unsigned>(Tape::Phase::Block);
          }) == static_cast<std::ptrdiff_t>(w2.steps), "adopted tape lost the logical chronology or duplicated a row");
    Tape replay(media, {}, bytes, policy);
    const auto w1 = drive(replay);
    check(!w1.adoption && !replay.confirmed_adoption() && capture.incarnation() != replay.incarnation() &&
          w1.workers.workers_started == 1 && w1.workers.workers_joined == 1 &&
          w1.steps == w2.steps && w1.tick == w2.tick && w1.choices == w2.choices &&
          w1.functions == w2.functions && w1.heap == w2.heap && w1.stack == w2.stack &&
          w1.collections == w2.collections && w1.terminal.status == w2.terminal.status &&
          w1.terminal.result == w2.terminal.result && replay.committed() == capture.committed(),
          "fresh one-worker replay differs from actual W2 adopted recording");

    const auto first = capture.first_adoption_offer().value();
    const auto capacity = ordinal(rows, first);
    Tape full(media, {}, capacity, policy);
    {
        nvm::Execution vm(full.image(), {}, limits(true), full);
        bool before_loan = false;
        try { (void)vm.advance(); }
        catch (const Rejected& e) {
            before_loan = e.reason() == Rejected::Reason::Incomplete && full.last_cut() == first &&
                vm.steps() == first.step - 1 && !vm.resident_numeric_poll_stats()->waves;
        }
        check(before_loan, "record capacity refused after beginning A or offering a frame");
        rejects([&] { (void)full.encode(); });
    }
    rows.events[c].operation.result ^= 1;
    pt::Journal tampered(rows.manifest, rows.events.size());
    for (const auto& row : rows.events) {
        auto slot = tampered.reserve();
        check(slot && slot->commit([&]() noexcept { return row.operation; }), "cannot build negative archive");
    }
    check(tampered.finish(rows.outcome), "cannot seal shape-valid negative archive");
    Tape mismatch(media, {}, tampered.encode(), policy);
    {
        nvm::Execution vm(mismatch.image(), {}, limits(false), mismatch);
        bool before_write = false;
        try { (void)vm.advance(); }
        catch (const Rejected& e) {
            before_write = e.reason() == Rejected::Reason::Mismatch && mismatch.last_cut() == proof->b[1] &&
                mismatch.committed() == c && vm.steps() == proof->b[1].step;
        }
        check(before_write, "tampered B result was not rejected at its exact pre-write cut");
    }
    rejects([&] { Tape old_profile(media, {}, bytes); });
    rejects([&] { Tape cancelled_input(media, {"cancel"}, bytes, policy); });
    rejects([&] { Tape overflow_input(media, {"overflow", "poll"}, bytes, policy); });
    rejects([&] { Tape truncated(media, {}, std::span(bytes).first(bytes.size() - 1), policy); });
    Tape incompatible(media, {}, bytes, policy);
    auto wrong = limits(false);
    wrong.max_steps = 100;
    rejects([&] { nvm::Execution rejected(incompatible.image(), {}, wrong, incompatible); });
    check(!incompatible.incarnation() && !incompatible.failed(), "wrong budget began an incompatible replay");
    std::cout << "typed_adopted_fifo rows=" << rows.events.size() << " steps=" << w2.steps
              << " changed_both=" << w2.adoption->value_overlaps << " real_A_B1_B2=" << a << '/' << b << '/' << c
              << " cancelled_offers=" << capture.cancelled_adoption_offers() << " budget_preloan=" << capacity
              << " altered_B_prewrite=" << c << " physical_workers=2_to_fresh_1 normal_completion_only=1\n";
    return 0;
} catch (const std::exception& err) {
    std::cerr << err.what() << '\n';
    return 1;
}
