#include "nvm/machine.hpp"
#include "nvm/resident_vm_spawn_replay.hpp"
#include "nvm/trace_file.hpp"

#include <fstream>
#include <iostream>
#include <tuple>

namespace {
using namespace neura;
namespace pt = nvm::parallel_trace;
using Run = nvm::ResidentVmSpawnReplay;
const std::array<std::string, 1> arguments{"offset"};
void check(bool v, const char* msg) { if (!v) throw std::runtime_error(msg); }
template<class F> void refused(F f) {
    try { f(); } catch (const pt::InvalidCapture&) { return; } catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("resident VM accepted a forbidden replay");
}
nvm::RunLimits limits() {
    nvm::RunLimits out;
    out.scheduler_execution = nvm::SchedulerExecution::ResidentScope;
    out.tier = 0;
    out.jit = jit::Mode::Off;
    out.task_quantum = 1;
    out.max_steps = 100'000;
    out.max_tasks = 2;
    return out;
}
std::span<const std::string> args(bool input) { return std::span(arguments).first(input ? 1 : 0); }

enum class End { Success, IssueRefused, TerminalRefused, Abandon };
void drive(Run& run, bool input, End end = End::Success, unsigned slice = 7) {
    nvm::Execution vm(run.image(), args(input), limits(), run);
    const auto rejection = [&] {
        const auto before = run.last_cut();
        check(before && vm.resident_spawn_cut() == *before && run.failed(),
              "replay refusal crossed the VM's actual prepublication snapshot");
        if (end == End::IssueRefused)
            check(before->next == 1 && before->submitted == 1 && before->tasks[1] == UINT64_MAX &&
                  before->queued[0] == UINT64_MAX && before->child_scope == 0, "changed Spawn published child or queue");
        else
            check(end == End::TerminalRefused && before->parent_wait == 1 && before->strict_parent_wait &&
                  before->owning_claim == 1 && before->frame_count == 1 && !before->retired && !before->wakes,
                  "bad terminal retired a child, cleaned its frame, or woke parent");
        refused([&] { (void)vm.advance(); });
        refused([&] { (void)run.encode(); });
    };
    try {
        for (unsigned i = 0; i < 10'000; ++i) {
            if (const auto event = vm.advance_slice(slice)) {
                const auto s = vm.resident_scope_stats();
                check(end == End::Success && event->kind == nvm::Event::Kind::Completed && !event->status && s &&
                      s->submitted == 2 && s->completed == 2 && s->workers_started == 1 && s->workers_joined == 1 &&
                      s->worker_child_graphs && s->join_parks == 1 && s->woken == 1 && !s->stopped_claims &&
                      s->rooted_worker_blocks == s->returned_frame_packets, "real resident child and parked Join not completed");
                return;
            }
            if (end == End::Abandon && run.last_cut()) {
                check(vm.resident_spawn_cut().submitted == 2, "abandonment did not leave an actually issued child");
                refused([&] { (void)run.encode(); });
                return;
            }
        }
    } catch (const pt::InvalidCapture&) { rejection(); return; }
    catch (const std::invalid_argument&) { rejection(); return; }
    throw std::runtime_error("resident VM exceeded its fixture budget");
}

std::vector<std::uint8_t> seal(const pt::Capture& c) {
    pt::Journal out(c.manifest, 4);
    for (const auto& e : c.events) {
        auto credit = out.reserve();
        check(credit && credit->commit([&]() noexcept { return e.operation; }), "cannot reseal changed fixture");
    }
    check(out.finish(c.outcome), "cannot finish changed fixture");
    return out.encode();
}

void verify(std::span<const std::uint8_t> raw) {
    for (const bool input : {false, true}) {
        Run capture(raw, input, std::size_t{4});
        drive(capture, input);
        const auto archive = capture.encode();
        const auto c = pt::decode(archive, capture.manifest(), 4);
        std::optional<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> site;
        const auto& image = capture.image();
        for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
            const auto& fn = image.functions[f];
            for (std::uint32_t b = 0; b < fn.blocks.size(); ++b) for (const auto& exit : fn.blocks[b].exits)
                if (exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::Spawn)
                    site.emplace(f, b, exit.target);
        }
        check(site && c.events.size() == 2 && c.events[0].operation.kind == pt::Kind::spawn &&
              c.events[0].operation.site == ((std::uint64_t(std::get<0>(*site)) << 32) | std::get<1>(*site)) &&
              c.events[0].operation.input >> 32 == std::get<2>(*site) && c.events[0].operation.occurrence == 1 &&
              c.events[1].operation.kind == pt::Kind::terminal && c.events[1].operation.task == 1 &&
              c.events[1].operation.result == (input ? 47563 : 34441),
              "archive does not match actual SDK site or independent i32 return");
        Run replay(raw, input, archive);
        drive(replay, input, End::Success, 1);
        check(replay.incarnation() && replay.incarnation() != capture.incarnation(), "replay reused old coordinator");
        refused([&] { Run wrong_input(raw, !input, archive); });
        const auto old_native = nvm::record(image, {}, args(input), limits());
        auto reference = limits();
        reference.scheduler_execution = nvm::SchedulerExecution::Reference;
        const auto old_reference = nvm::record(image, {}, args(input), reference);
        check(old_reference.outcome.completed && !old_reference.outcome.status &&
              nvm::write_trace(old_reference) == nvm::write_trace(old_native) &&
              nvm::replay(image, old_native, args(input), reference).matches, "ordinary legacy changed");

        for (unsigned mutation = 0; mutation < 8; ++mutation) {
            auto bad = c;
            auto& issue = bad.events[0].operation;
            auto& result = bad.events[1].operation;
            if (mutation == 0) { ++issue.object; ++result.object; }
            else if (mutation == 1) ++issue.site;
            else if (mutation == 2) issue.input ^= (std::uint64_t{1} << 32);
            else if (mutation == 3) issue.input ^= 1;
            else if (mutation == 4) result.result ^= 1;
            else if (mutation == 5) ++result.site;
            const bool erased = mutation >= 6;
            if (erased) bad.events.erase(bad.events.begin() + (mutation == 6 ? 0 : 1));
            auto bytes = seal(bad);
            if (erased) refused([&] { Run rejected(raw, input, bytes); });
            else { Run rejected(raw, input, bytes); drive(rejected, input, mutation < 4 ? End::IssueRefused : End::TerminalRefused); }
        }
        for (const std::size_t cap : {0u, 1u}) {
            Run short_record(raw, input, cap);
            drive(short_record, input, End::IssueRefused);
        }
        Run native_lost(raw, input, 4, Run::Stop::AfterSpawnGrant);
        drive(native_lost, input, End::IssueRefused);
        Run terminal_lost(raw, input, 4, Run::Stop::AfterReturnPreparation);
        drive(terminal_lost, input, End::TerminalRefused);
        Run abandoned(raw, input, std::size_t{4});
        drive(abandoned, input, End::Abandon, 1);
        refused([&] { (void)abandoned.encode(); });
    }
    std::cout << "real_sdk_spawns=2 real_child_terminals=2 fresh_single_worker_replays=2 wrong_event_precommit=12"
                 " missing_event_preattach=4 cap_refusals=4 native_denied_before_spawn=2"
                 " abandoned_after_real_spawn=2 abandoned_at_prepared_terminal=2 legacy_exact=2 m6=not-qualified\n";
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 2, "expected compiled resident spawn fixture");
    std::ifstream file(argv[1], std::ios::binary);
    check(file.good(), "cannot read resident spawn fixture");
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(file)), {});
    verify(raw);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
