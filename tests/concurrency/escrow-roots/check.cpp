#include "nvm/machine.hpp"
#include "nvm/providers.hpp"
#include "nvr/format.hpp"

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

Outcome execute(const nvr::Image& image, unsigned quantum, bool enabled, unsigned workers = 2) {
    Outcome out;
    out.evidence.exclusive_scalar_lease = true;
    out.evidence.dual_scalar_escrow = true;
    out.evidence.verify_dual_escrow_roots = true;
    out.evidence.simulate_startup_failure_after = workers;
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
    limits.schedule = &out.schedule;
    if (enabled) limits.scalar_pair_evidence = &out.evidence;
    out.run = nvm::run(image, nvm::bind(image, registry), {}, limits);
    out.output = stdout.contents();
    return out;
}

void same(const Outcome& a, const Outcome& b) {
    check(a.run.completed && b.run.completed && a.run.status == 0 && b.run.status == 0,
          "escrow fixture must complete");
    check(a.run.steps == b.run.steps && a.run.host_requests == b.run.host_requests &&
          a.run.peak_heap_cells == b.run.peak_heap_cells && a.run.peak_stack_cells == b.run.peak_stack_cells &&
          a.run.peak_tasks == b.run.peak_tasks && a.schedule == b.schedule && a.output == b.output,
          "escrow-root collection changed reference scheduling, output or resource accounting");
}
} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected compiled escrow root fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot open escrow root fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        unsigned collections = 0, rooted_pairs = 0, roots = 0, packets = 0;
        for (const auto quantum : {1U, 2U, 3U, 7U, 16U}) {
            const auto base = execute(image, quantum, false);
            const auto tested = execute(image, quantum, true);
            same(base, tested);
            const auto& e = tested.evidence;
            check(e.escrow_packets_registered == e.escrow_packets_unpinned,
                  "escrow registration leaked across settlement");
            collections += e.escrow_packet_collections;
            rooted_pairs += e.escrow_pairs_with_live_roots;
            roots += e.escrow_packet_roots;
            packets += e.escrow_packets_registered;
        }
        const auto failed = execute(image, 1, true, 1);
        same(execute(image, 1, false), failed);
        check(failed.evidence.escrow_packets_registered == failed.evidence.escrow_packets_unpinned &&
              failed.evidence.escrow_packet_collections == 0, "startup failure exposed escrow roots");
        std::cout << "packet_collections=" << collections << " both_packets_nonempty=" << rooted_pairs
                  << " collected_root_ids=" << roots << " registered_and_unpinned=" << packets << '\n';
        check(collections && rooted_pairs && roots && packets, "real collector did not consume two live escrow packets");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
