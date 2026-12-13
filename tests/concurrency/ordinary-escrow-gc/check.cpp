#include "nvm/machine.hpp"
#include "nvm/providers.hpp"
#include "nvr/format.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace neura;

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct Outcome {
    nvm::RunResult run;
    nvm::ScalarPairEvidence evidence;
    std::vector<std::uint64_t> schedule;
    std::string output;
};

Outcome execute(const nvr::Image& image, unsigned quantum, unsigned arguments, bool enabled, unsigned width = 2) {
    Outcome out;
    out.evidence.exclusive_scalar_lease = true;
    out.evidence.overlapping_scalar_escrows = true;
    out.evidence.verify_escrow_overlap = true;
    out.evidence.overlap_worker_count = width;
    nvm::StringSink stdout, stderr;
    nvm::StringSource stdin("");
    nvm::ConsoleWriteLine console(stdout);
    nvm::StandardServices services(stdout, stderr, stdin, nvm::Capabilities{});
    nvm::HostRegistry registry;
    services.register_all(registry);
    registry.add(console);
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.jit = jit::Mode::Off;
    limits.task_quantum = quantum;
    limits.max_heap_cells = 900;
    limits.schedule = &out.schedule;
    if (enabled) limits.scalar_pair_evidence = &out.evidence;
    const std::array<std::string, 2> args{"limit", "trap"};
    out.run = nvm::run(image, nvm::bind(image, registry), std::span(args).first(arguments), limits);
    out.output = stdout.contents();
    return out;
}

void same(const Outcome& a, const Outcome& b) {
    check(a.run.completed == b.run.completed && a.run.status == b.run.status &&
          a.run.steps == b.run.steps && a.run.host_requests == b.run.host_requests &&
          a.run.peak_heap_cells == b.run.peak_heap_cells && a.run.peak_stack_cells == b.run.peak_stack_cells &&
          a.run.peak_tasks == b.run.peak_tasks && a.schedule == b.schedule && a.output == b.output,
          "overlap GC altered reference result, schedule, or accounting");
    check(a.run.trap.kind == b.run.trap.kind && a.run.trap.detail == b.run.trap.detail &&
          a.run.trap.function == b.run.trap.function && a.run.trap.block == b.run.trap.block &&
          a.run.trap.callers == b.run.trap.callers, "overlap GC altered reference trap");
    check(b.evidence.escrow_packets_registered == b.evidence.escrow_packets_unpinned &&
          b.evidence.leases_issued == b.evidence.leases_settled,
          "escrow packet or worker lease remained live after run");
}

} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2 || argc == 3, "expected compiled ordinary-escrow pressure image [width]");
        const auto width = argc == 3 ? static_cast<unsigned>(std::stoul(argv[2])) : 2U;
        check(width == 2 || width == 4 || width == 8, "unsupported test width");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot open compiled ordinary-escrow image");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        unsigned collections = 0, both = 0, survived = 0, cap = 0, limit_discards = 0, trap_discards = 0;
        for (auto quantum : {1U, 2U, 3U, 4U, 7U, 16U, 32U}) {
            const auto success = execute(image, quantum, 0, true, width);
            same(execute(image, quantum, 0, false), success);
            check(success.run.completed && success.run.status == 0, "ordinary pressure did not finish");
            collections += success.evidence.escrow_ordinary_collections;
            both += success.evidence.escrow_ordinary_both_rooted;
            survived += success.evidence.escrow_ordinary_surviving_roots;
            cap = std::max(cap, success.evidence.escrow_ordinary_max_rooted_packets);
            if (width > 2) continue; // Limit/trap coverage is the dedicated width-two fixture.
            const auto limited = execute(image, quantum, 1, true);
            same(execute(image, quantum, 1, false), limited);
            check(!limited.run.completed && limited.run.trap.kind == nvm::TrapKind::HeapLimit,
                  "expected the authority allocation-limit trap");
            check(limited.evidence.leases_issued >= limited.evidence.overlap_frames_dispatched,
                  "dispatch count outlived limit registry");
            limit_discards += limited.evidence.leases_issued - limited.evidence.overlap_frames_dispatched;
            const auto failed = execute(image, quantum, 2, true);
            same(execute(image, quantum, 2, false), failed);
            check(!failed.run.completed && failed.run.trap.kind == nvm::TrapKind::Program,
                  "expected the authority arithmetic trap");
            check(failed.evidence.leases_issued >= failed.evidence.overlap_frames_dispatched,
                  "dispatch count outlived trap registry");
            trap_discards += failed.evidence.leases_issued - failed.evidence.overlap_frames_dispatched;
        }
        std::cout << "ordinary_collections=" << collections << " both_packets_rooted=" << both
                  << " surviving_root_ids=" << survived << " peak_rooted_packets=" << cap
                  << " limit_discarded=" << limit_discards
                  << " trap_discarded=" << trap_discards << '\n';
        check(collections && both && survived && cap >= width,
              "ordinary GC did not preserve the requested number of live packets");
        if (width == 2) check(limit_discards && trap_discards, "fail-closed revocation was not exercised");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
