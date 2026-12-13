#include "nvm/machine.hpp"
#include "nvm/private_array_transaction.hpp"
#include "nvm/providers.hpp"
#include "nvm/trace_file.hpp"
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

Outcome execute(const nvr::Image& image, std::uint64_t quantum, bool enabled, bool bad_index,
                bool corrupt_transaction = false) {
    Outcome out;
    out.evidence.queued_workers = 2;
    out.evidence.verify_initial_worker_barrier = true;
    out.evidence.verify_wait_for_result = true;
    out.evidence.verify_task_heap_permits = true;
    out.evidence.verify_copied_private_writes = true;
    out.evidence.verify_reject_first_private_transaction = corrupt_transaction;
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
          "copied write changed reference outcome or accounting");
    check(a.trap.kind == b.trap.kind && a.trap.detail == b.trap.detail &&
          a.trap.function == b.trap.function && a.trap.block == b.trap.block &&
          a.trap.callers == b.trap.callers, "copied write changed fault");
    check(reference.schedule == tested.schedule && reference.output == tested.output,
          "copied write changed reference schedule or output");
}
nvm::Trace record_writes(const nvr::Image& image, bool enabled, bool corrupt_transaction = false) {
    nvm::ScalarPairEvidence evidence;
    evidence.queued_workers = 2;
    evidence.verify_initial_worker_barrier = true;
    evidence.verify_wait_for_result = true;
    evidence.verify_task_heap_permits = true;
    evidence.verify_copied_private_writes = true;
    evidence.verify_reject_first_private_transaction = corrupt_transaction;
    nvm::StringSink stdout, stderr;
    nvm::StringSource stdin("");
    nvm::ConsoleWriteLine console(stdout);
    nvm::StandardServices services(stdout, stderr, stdin, nvm::Capabilities{});
    nvm::HostRegistry registry;
    services.register_all(registry);
    registry.add(console);
    nvm::RunLimits limits;
    limits.tier = 0;
    limits.task_quantum = 3;
    limits.max_heap_cells = 650;
    if (enabled) limits.scalar_pair_evidence = &evidence;
    auto trace = nvm::record(image, nvm::bind(image, registry), {}, limits);
    if (enabled) check(evidence.copied_private_writes_committed > 0, "no write proposal committed during recording");
    if (corrupt_transaction) check(evidence.private_transaction_rejections == 1,
                                   "worker mutation did not decline during recording");
    check(nvm::replay(image, trace, {}, limits).matches, "task-private write trace did not replay");
    return trace;
}

void verify_transaction() {
    const std::array<std::uint64_t, 4> before{11, 22, 33, 44};
    nvm::PrivateArrayTransaction fresh(before);
    fresh.write(1, 0);
    check(fresh.consume(before, 1, 0) == 0, "zero replacement was not preserved");
    check(!fresh.consume(before, 1, 0), "transaction committed twice");

    nvm::PrivateArrayTransaction stale(before);
    stale.write(1, 234);
    auto updated = before;
    updated[0] = 999;
    check(!stale.consume(updated, 1, 234), "stale neighboring cell did not invalidate transaction");
    check(!stale.consume(before, 1, 234), "declined stale transaction remained authorized");

    nvm::PrivateArrayTransaction repeated(before);
    repeated.write(1, 234);
    repeated.write(2, 789);
    check(!repeated.consume(before, 1, 234), "multiple writes accepted by single-write transaction");

    nvm::PrivateArrayTransaction bounds(before);
    bounds.write(before.size(), 78);
    check(!bounds.consume(before, before.size(), 78), "bounds miss was accepted");

    nvm::PrivateArrayTransaction wrong_operation(before);
    wrong_operation.write(3, 234);
    check(!wrong_operation.consume(before, 3, 789), "different replacement accepted");

    const std::array<std::uint64_t, nvm::PrivateArrayTransaction::max_cells + 1> oversized{};
    nvm::PrivateArrayTransaction over_capacity(oversized);
    over_capacity.write(0, 111);
    check(!over_capacity.consume(oversized, 0, 111), "oversized packet was accepted");
}

} // namespace

int main(int argc, char** argv) {
    try {
        verify_transaction();
        check(argc == 2, "expected compiled copied write fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot open compiled copied write fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        unsigned prepared = 0, committed = 0, declined_bounds = 0;
        for (auto quantum : {1U, 2U, 3U, 7U, 16U}) {
            const auto regular = execute(image, quantum, true, false);
            same(execute(image, quantum, false, false), regular);
            check(regular.run.completed && regular.run.status == 0, "valid write did not complete");
            prepared += regular.evidence.copied_private_write_packets;
            committed += regular.evidence.copied_private_writes_committed;

            const auto invalid = execute(image, quantum, true, true);
            same(execute(image, quantum, false, true), invalid);
            check(!invalid.run.completed && invalid.run.trap.kind == nvm::TrapKind::IndexOutOfBounds,
                  "invalid write did not deliver ordinary bounds trap");
            declined_bounds += invalid.evidence.copied_private_writes_declined;
        }
        const auto corrupt = execute(image, 3, true, false, true);
        check(corrupt.evidence.private_transaction_rejections == 1 &&
              corrupt.evidence.copied_private_writes_committed > 0,
              "invalid worker write escaped validation or all writes fell back");
        same(execute(image, 3, false, false), corrupt);
        const auto trace = nvm::write_trace(record_writes(image, false));
        check(trace == nvm::write_trace(record_writes(image, true)) &&
              trace == nvm::write_trace(record_writes(image, true, true)),
              "worker mutation or failed transaction changed the authoritative replay trace");
        std::cout << "snapshots=" << prepared << " writes_committed=" << committed
                  << " worker_image_rejected=" << corrupt.evidence.private_transaction_rejections
                  << " bounds_declined=" << declined_bounds << '\n';
        check(prepared && committed && declined_bounds,
              "compiled worker-write commit or authoritative bounds fallback was not exercised");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
