#include "nvm/machine.hpp"
#include "nvr/format.hpp"

#include <fstream>
#include <iostream>

namespace {
using namespace neura;
using Kind = nvm::Event::Kind;
void require(bool match, const char* detail) {
    if (!match) throw std::runtime_error(detail);
}

struct Run {
    nvm::Event end;
    std::uint64_t steps, ticks, collections, live;
    std::vector<std::uint64_t> schedule, functions;
    std::optional<nvm::ResidentScopeStats> stats;
};

Run drive(const nvr::Image& image, std::size_t mode, bool pair, unsigned q, unsigned slice,
          std::uint64_t cap = 100'000, std::uint64_t handles = 1ULL << 32) {
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.jit = jit::Mode::Off;
    limits.max_tasks = 16;
    limits.task_quantum = q;
    limits.max_heap_cells = 460;
    limits.max_steps = cap;
    limits.max_handles = handles;
    limits.profile = true;
    limits.scheduler_execution = pair ? nvm::SchedulerExecution::ResidentScopePair : nvm::SchedulerExecution::Reference;
    std::vector<std::uint64_t> schedule;
    limits.schedule = &schedule;
    const std::vector<std::string> args(mode, "case");
    nvm::Execution vm(image, args, limits);
    for (unsigned i = 0; i < 10'000; ++i) {
        const auto before = vm.steps();
        const auto event = slice ? vm.advance_slice(slice) : std::optional(vm.advance());
        require(!slice || vm.steps() - before <= slice, "actual caller allowance was overspent");
        if (!event) continue;
        require(event->kind == Kind::Completed || event->kind == Kind::Trapped, "unexpected host event");
        return {*event, vm.steps(), vm.tick(), vm.collections(), vm.peak_heap_cells(), std::move(schedule),
                vm.function_steps(), vm.resident_scope_stats()};
    }
    throw std::runtime_error("compiled field workload did not terminate");
}

void same(const Run& a, const Run& b) {
    require(a.end.kind == b.end.kind && a.end.status == b.end.status && a.end.result == b.end.result &&
            a.end.trap.kind == b.end.trap.kind && a.end.trap.function == b.end.trap.function &&
            a.end.trap.block == b.end.trap.block && a.end.trap.detail == b.end.trap.detail &&
            a.end.trap.callers == b.end.trap.callers && a.steps == b.steps && a.ticks == b.ticks &&
            a.collections == b.collections && a.live == b.live && a.schedule == b.schedule &&
            a.functions == b.functions && b.stats && b.stats->workers_started == 2 && b.stats->workers_joined == 2,
            "resident custody changed exact canonical result, charge, collection or schedule");
}
}

int main(int argc, char** argv) try {
    require(argc == 2 || argc == 3, "expected ordinary SDK output");
    std::ifstream in(argv[1], std::ios::binary);
    const auto image = neura::nvr::load(std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)), {}));
    const bool window = argc == 3 && std::string_view(argv[2]) == "--window";
    if (argc == 3 && !window) {
        require(std::string_view(argv[2]) == "--retained", "unknown field fixture");
        for (std::size_t mode = 0; mode < 2; ++mode) for (const unsigned slice : {0U, 1U, 7U}) {
            const auto b = drive(image, mode, true, 1, slice);
            same(drive(image, mode, false, 1, slice), b);
            require(b.end.kind == Kind::Completed && b.end.status == 0, "ordinary pointer scope failed");
            const auto& stats = *b.stats;
            // The pointer wrapper has two borrowed numeric count reads,
            // not the sixteen reads through the actual retained Meter.
            require(stats.resident_field_pair_waves == (mode ? 18 : 2) &&
                    stats.resident_field_peer_commits == (mode ? 16 : 0) &&
                    stats.resident_field_peer_revoked == 2 && b.collections,
                    "retained backing was loaned or its unrelated live siblings did not progress");
            std::cout << "ordinary retained backing mode=" << mode << " slice=" << slice
                      << " pairs=" << stats.resident_field_pair_waves << " peer=" << stats.resident_field_peer_commits
                      << " solo_and_pair_reads=" << stats.resident_field_reads
                      << " steps=" << b.steps << " ticks=" << b.ticks << " gc=" << b.collections << '\n';
        }
        // Find the canonical checked handle-limit cut at the real pointer
        // construction exit, not a synthetic throw after publication.
        bool hit_retain = false;
        for (std::uint64_t cap = 1; cap <= 64 && !hit_retain; ++cap) {
            const auto a = drive(image, 0, false, 1, 7, 100'000, cap);
            if (a.end.kind != Kind::Trapped || a.end.trap.kind != nvm::TrapKind::HandleLimit) continue;
            if (a.end.trap.function >= image.functions.size()) continue; // During startup, before any frame.
            const auto& block = image.functions.at(a.end.trap.function).blocks.at(a.end.trap.block);
            if (block.exits.size() != 1 || block.exits.front().kind != nvr::ExitKind::State ||
                block.exits.front().operation != nvr::StateOp::RetainObjectStorage) continue;
            const auto b = drive(image, 0, true, 1, 7, 100'000, cap);
            same(a, b);
            std::cout << "actual retain handle denial cap=" << cap << " steps=" << b.steps << '\n';
            hit_retain = true;
        }
        require(hit_retain, "no ordinary retained-storage publication denial");
        return 0;
    }
    std::uint64_t first = 0;
    for (std::size_t mode = 0; mode < 3; ++mode) for (const unsigned slice : {0U, 1U, 7U}) {
        const auto a = drive(image, mode, false, 1, slice);
        const auto b = drive(image, mode, true, 1, slice);
        same(a, b);
        require(b.end.kind == Kind::Completed && b.end.status == 0 && b.collections,
                "both actual independently owned objects did not survive ordinary execution");
        const auto& stats = *b.stats;
        if (mode == 0) {
            const auto waves = stats.resident_field_pair_waves;
            require(waves && (window ?
                    stats.resident_field_peer_commits == 4 * waves && stats.resident_field_local_receipts == 3 * waves :
                    stats.resident_field_peer_commits == waves && !stats.resident_field_local_receipts) &&
                    !stats.resident_field_peer_revoked && stats.resident_field_collections_after_pair,
                    "no genuine paired read committed via a fresh strict peer or no later canonical collection");
            if (!first) first = stats.resident_field_first_pair_step;
            require(first && first == stats.resident_field_first_pair_step, "physical pair depended on caller slicing");
        } else if (mode == 1) {
            require(stats.resident_field_pair_waves && stats.resident_field_peer_revoked == stats.resident_field_pair_waves &&
                    !stats.resident_field_peer_commits, "a canonical writer let a borrowed scalar cross its heap-effect frontier");
        } else {
            require(!stats.resident_field_pair_waves && !stats.resident_field_peer_commits,
                    "actual cancelled sibling minted a paired read");
        }
        std::cout << (window ? "ordinary rooted field window" : "ordinary disjoint fields")
                  << " mode=" << mode << " slice=" << slice << " pairs="
                  << stats.resident_field_pair_waves << " peer=" << stats.resident_field_peer_commits
                  << " revoked=" << stats.resident_field_peer_revoked << " steps=" << b.steps << " ticks=" << b.ticks
                  << " actual_gc_after_pair=" << stats.resident_field_collections_after_pair;
        if (window) std::cout << " local_receipts=" << stats.resident_field_local_receipts
                              << " native_words=" << stats.resident_field_reads;
        std::cout << '\n';
    }
    for (const auto cap : {first, first + 1}) {
        const auto limited = drive(image, 0, true, 1, 7, cap);
        same(drive(image, 0, false, 1, 7, cap), limited);
        require(limited.end.kind == Kind::Trapped && limited.end.trap.kind == nvm::TrapKind::StepLimit &&
                !limited.stats->resident_field_peer_commits &&
                (cap == first ? !limited.stats->resident_field_pair_waves :
                                (limited.stats->resident_field_pair_waves == 1 && limited.stats->resident_field_peer_revoked == 1)),
                "step cap minted or spent an unearned peer result");
    }
    if (window) {
        for (const auto allowance : {2U, 3U}) {
            const auto cap = first + allowance;
            const auto used = drive(image, 0, true, 1, 1, cap);
            same(drive(image, 0, false, 1, 1, cap), used);
            require(used.end.kind == Kind::Trapped && used.end.trap.kind == nvm::TrapKind::StepLimit &&
                    used.stats->resident_field_pair_waves == 1 && used.stats->resident_field_peer_revoked == 1 &&
                    used.stats->resident_field_local_receipts == allowance - 1 &&
                    !used.stats->resident_field_peer_commits, "short budget did not conserve both field windows");
        }
        const auto stopped = drive(image, 3, true, 1, 7);
        same(drive(image, 3, false, 1, 7), stopped);
        require(stopped.end.kind == Kind::Trapped && stopped.end.trap.reason == 1 &&
                stopped.stats->resident_field_pair_waves && stopped.stats->resident_field_local_receipts &&
                stopped.stats->resident_field_peer_revoked && !stopped.stats->resident_field_peer_commits,
                "true arithmetic trap did not retire A prefix and abandon B before selection");
        std::cout << "real arithmetic trap with unspent peer at step=" << stopped.steps << '\n';
    }
    const auto two = drive(image, 0, true, 2, 7);
    same(drive(image, 0, false, 2, 7), two);
    require(!two.stats->resident_field_pair_waves && two.stats->resident_field_reads,
            "unqualified q2 did not keep canonical solo field custody");
    return 0;
} catch (const std::exception& failure) {
    std::cerr << failure.what() << '\n';
    return 1;
}
