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

Outcome execute(const nvr::Image& image, std::uint64_t quantum, std::uint64_t heap,
                bool gated, bool text) {
    Outcome out;
    out.evidence.queued_workers = 2;
    out.evidence.verify_initial_worker_barrier = true;
    out.evidence.verify_wait_for_result = true;
    out.evidence.verify_task_heap_permits = true;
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
    limits.max_heap_cells = heap;
    limits.schedule = &out.schedule;
    if (gated) limits.scalar_pair_evidence = &out.evidence;
    const std::array<std::string, 1> args = {"non-region reference"};
    out.run = nvm::run(image, nvm::bind(image, registry),
                       std::span(args).first(text ? 1 : 0), limits);
    out.output = stdout.contents();
    return out;
}

void same(const Outcome& reference, const Outcome& gated) {
    const auto& a = reference.run;
    const auto& b = gated.run;
    check(a.completed && b.completed && a.status == 0 && b.status == 0,
          "private-root fixture must complete without a trap");
    check(a.status == b.status && a.steps == b.steps && a.host_requests == b.host_requests &&
          a.peak_heap_cells == b.peak_heap_cells && a.peak_tasks == b.peak_tasks,
          "private-root proof changed authoritative resource accounting");
    check(reference.schedule == gated.schedule && reference.output == gated.output,
          "private-root proof changed schedule or output");
}

} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected compiled task-root fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "cannot open compiled task-root fixture");
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(bytes);
        unsigned packets = 0, matches = 0, expired = 0, gc_expired = 0, refused = 0;
        for (auto quantum : {1U, 2U, 3U, 7U, 16U}) {
            const auto base = execute(image, quantum, 650, false, false);
            const auto gated = execute(image, quantum, 650, true, false);
            same(base, gated);
            packets += gated.evidence.private_root_packets;
            matches += gated.evidence.private_root_matches;
            expired += gated.evidence.private_root_expirations;
            gc_expired += gated.evidence.private_root_gc_expirations;

            const auto text = execute(image, quantum, 650, true, true);
            same(execute(image, quantum, 650, false, true), text);
            refused += text.evidence.private_root_refusals;
        }
        std::cout << "private_root_packets=" << packets << " private_root_matches=" << matches
                  << " private_root_expirations=" << expired << " gc_expirations=" << gc_expired
                  << " nonregion_refusals=" << refused << '\n';
        check(packets && matches && expired && gc_expired && refused,
              "region admission, revalidation, GC expiry, or non-region refusal not exercised");
        nvm::ScalarPairEvidence incompatible;
        incompatible.verify_task_heap_permits = true;
        nvm::RunLimits limits;
        limits.tier = 0;
        limits.scalar_pair_evidence = &incompatible;
        bool rejected = false;
        try {
            nvm::Execution invalid(image, std::span<const std::string>{}, limits);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        check(rejected, "private-root gate was accepted without a queued worker configuration");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
