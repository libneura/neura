#include "nvm/machine.hpp"
#include "nvm/providers.hpp"
#include "nvr/format.hpp"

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

Outcome execute(const nvr::Image& image, std::uint64_t quantum, bool enabled, bool bad_index) {
    Outcome out;
    out.evidence.queued_workers = 2;
    out.evidence.verify_initial_worker_barrier = true;
    out.evidence.verify_wait_for_result = true;
    out.evidence.verify_task_heap_permits = true;
    out.evidence.verify_copied_private_reads = true;
    nvm::StringSink stdout, stderr;
    nvm::StringSource stdin("");
    nvm::ConsoleWriteLine console(stdout);
    nvm::StandardServices services(stdout, stderr, stdin, nvm::Capabilities{});
    nvm::HostRegistry registry;
    services.register_all(registry);
    registry.add(console);
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.task_quantum = quantum;
    limits.max_heap_cells = 650;
    limits.schedule = &out.schedule;
    if (enabled) limits.scalar_pair_evidence = &out.evidence;
    const std::array<std::string, 1> args = {"bad index"};
    out.run = nvm::run(image, nvm::bind(image, registry),
                       std::span(args).first(bad_index ? 1 : 0), limits);
    out.output = stdout.contents();
    return out;
}

void same(const Outcome& reference, const Outcome& tested) {
    const auto& a = reference.run;
    const auto& b = tested.run;
    check(a.completed == b.completed && a.status == b.status && a.steps == b.steps &&
          a.host_requests == b.host_requests && a.peak_heap_cells == b.peak_heap_cells &&
          a.peak_tasks == b.peak_tasks && a.peak_stack_cells == b.peak_stack_cells,
          "copied read changed reference outcome or accounting");
    check(a.trap.kind == b.trap.kind && a.trap.detail == b.trap.detail &&
          a.trap.function == b.trap.function && a.trap.block == b.trap.block &&
          a.trap.callers == b.trap.callers, "copied read changed fault");
    check(reference.schedule == tested.schedule && reference.output == tested.output,
          "copied read changed reference schedule or output");
}
} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected compiled copied read fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot open compiled copied read fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        unsigned prepared = 0, committed = 0, declined_bounds = 0;
        for (auto quantum : {1U, 2U, 3U, 7U, 16U}) {
            const auto regular = execute(image, quantum, true, false);
            same(execute(image, quantum, false, false), regular);
            check(regular.run.completed && regular.run.status == 0, "valid read did not complete");
            prepared += regular.evidence.copied_private_read_packets;
            committed += regular.evidence.copied_private_reads_committed;

            const auto invalid = execute(image, quantum, true, true);
            same(execute(image, quantum, false, true), invalid);
            check(!invalid.run.completed && invalid.run.trap.kind == nvm::TrapKind::IndexOutOfBounds,
                  "invalid read did not deliver ordinary bounds trap");
            declined_bounds += invalid.evidence.copied_private_reads_declined;
        }
        std::cout << "snapshots=" << prepared << " reads_committed=" << committed
                  << " bounds_declined=" << declined_bounds << '\n';
        check(prepared && committed && declined_bounds,
              "compiled worker-read commit or authoritative bounds fallback was not exercised");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
