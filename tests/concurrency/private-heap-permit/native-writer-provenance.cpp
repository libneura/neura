#include "nvm/machine.hpp"
#include "nvm/native_writer_provenance.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvr/format.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace neura;
using Row = nvm::WriterCanonicalRow;
using Probe = nvm::WriterProvenanceProbe;
namespace trace = nvm::parallel_trace;

void require(bool yes, const char* message) {
    if (!yes) throw std::runtime_error(message);
}

struct Oracle final : Probe {
    Oracle() : Probe(Mode::SerialOracle), rows(4097) {}
    std::vector<std::optional<Row>> rows;
    void oracle_row(const Row& row) override {
        require(row.step < rows.size() && !rows[row.step], "one actual canonical observation for each observed step");
        rows[row.step] = row;
    }
    void oracle_effect(std::uint64_t step, Row::Effect effect) override {
        if (step < rows.size() && rows[step]) {
            require(!rows[step]->effect, "multiple field effects in one audited row");
            rows[step]->effect = effect;
        }
    }
};

struct Native final : Probe {
    enum class Plan { Accept, BadRow, Short };
    Native(const Oracle& oracle, Plan plan)
        : Probe(Mode::NativePregrant), oracle(oracle), plan(plan),
          journal({}, plan == Plan::Short ? 1 : trace::Journal::max_shared_batch) {}

    bool pregrant(std::span<const Row> rows) noexcept override {
        ++offered;
        if (ticket) std::terminate();
        std::uint64_t tick = 0;
        unsigned decisions = 0, effects = 0;
        for (const auto& row : rows) {
            if (row.tick != tick) { ++decisions; tick = row.tick; }
            if (row.effect) ++effects;
        }
        if (decisions < 3 || effects != 2 * decisions) { ++unexpected; return false; }
        max_width = std::max(max_width, decisions);
        const auto credits = decisions + rows.size() + 2 * effects;
        try {
            auto permit = journal.reserve_shared_batch(credits);
            if (permit) ticket.emplace(std::move(*permit));
            else ++short_budget;
        } catch (...) {
            ++unexpected;
            return false;
        }
        // The independently executed Reference produced every expected row.
        // Corrupt one actual selected output lane in a private copy and send
        // it to the same exact comparator after acquiring real batch credit.
        for (const auto& row : rows) {
            if (row.step >= oracle.rows.size() || !oracle.rows[row.step]) {
                ++unexpected;
                return false;
            }
            auto expected = *oracle.rows[row.step];
            const bool inject = plan == Plan::BadRow && ticket && !changed && row.wires.count;
            if (inject) expected.wires.words[0] ^= 1;
            if (expected != row) {
                if (inject) ++changed;
                else {
                    std::cerr << "noncanonical writer row at step " << row.step << " fn " << row.function
                              << " pc " << row.pc << " exit " << row.selected << " task " << row.task
                              << " tick " << row.tick << " n=" << row.wires.count << '\n';
                    ++unexpected;
                }
                return false;
            }
            ++compared_rows;
        }
        return ticket.has_value();
    }

    void settled(bool granted) noexcept override {
        if (granted) {
            if (!ticket) std::terminate();
            ++grants;
        } else ++refusals;
        // Deliberately never commit a native tape. This exercises live
        // reservation and exact retraction, not native recording.
        ticket.reset();
    }
    bool fully_returned() {
        return journal.reserve_shared_batch(plan == Plan::Short ? 1 : trace::Journal::max_shared_batch).has_value();
    }
    const Oracle& oracle;
    const Plan plan;
    trace::Journal journal;
    std::optional<trace::Journal::SharedBatch> ticket;
    unsigned offered = 0, compared_rows = 0, max_width = 0, grants = 0, refusals = 0;
    unsigned unexpected = 0, short_budget = 0, changed = 0;
};

struct Result {
    nvm::Event end;
    std::uint64_t steps, tick, collections, peak_heap;
    std::vector<std::uint64_t> schedule, functions;
};
Result run(const nvr::Image& image, nvm::ReferencePairReservationEvidence& evidence) {
    nvm::RunLimits limits;
    Result result{};
    limits.tier = 0;
    limits.jit = jit::Mode::Off;
    limits.task_quantum = 1;
    limits.schedule = &result.schedule;
    limits.max_steps = 4096;
    limits.profile = true;
    limits.reference_pair_reservation = &evidence;
    nvm::Execution vm(image, std::span<const std::string>{}, limits);
    result.end = vm.advance();
    result.steps = vm.steps();
    result.tick = vm.tick();
    result.functions = vm.function_steps();
    result.collections = vm.collections();
    result.peak_heap = vm.peak_heap_cells();
    return result;
}

void same(const Result& candidate, const Result& reference) {
    require(candidate.end.kind == reference.end.kind && candidate.end.status == reference.end.status &&
            candidate.steps == reference.steps && candidate.tick == reference.tick &&
            candidate.schedule == reference.schedule && candidate.functions == reference.functions &&
            candidate.collections == reference.collections && candidate.peak_heap == reference.peak_heap,
            "writer audit changed legal execution, FIFO decisions or logical credit/GC");
}
}

int main(int argc, char** argv) {
    try {
        require(argc == 2, "pass installed-compiler NVR image");
        std::ifstream file(argv[1], std::ios::binary);
        require(bool(file), "input");
        const auto media = std::vector<std::uint8_t>((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(media);
        Oracle oracle;
        nvm::ReferencePairReservationEvidence context;
        context.writer_provenance = &oracle;
        const auto reference = run(image, context);
        require(reference.end.kind == nvm::Event::Kind::Completed && !reference.end.status &&
                !context.completed && !context.native_grants, "actual serial oracle preferred no native path");
        for (const unsigned width : {3u, 4u}) {
            for (const auto plan : {Native::Plan::Accept, Native::Plan::BadRow, Native::Plan::Short}) {
                Native probe(oracle, plan);
                nvm::ReferencePairReservationEvidence evidence;
                evidence.verify_native_stores = true;
                evidence.verify_native_scalar_object_stores = true;
                evidence.native_scalar_object_width = width;
                evidence.use_worker_writer_projection = true;
                evidence.use_worker_writer_snapshot = true;
                evidence.writer_provenance = &probe;
                const auto actual = run(image, evidence);
                same(actual, reference);
                require(probe.offered && probe.compared_rows && probe.max_width == width && probe.fully_returned() &&
                        !probe.unexpected && probe.offered == probe.grants + probe.refusals,
                        "all real armed waves require exact complete canonical row proofs and returned tickets");
                if (plan == Native::Plan::Short) {
                    require(probe.short_budget && !probe.grants && !evidence.native_writes && evidence.returned_steps &&
                            evidence.native_writer_provenance_refusals >= probe.short_budget,
                            "short reservation must withdraw every armed lane without writes or charged credits");
                } else {
                    require(probe.grants && evidence.native_writes == probe.grants * width &&
                            evidence.native_writer_snapshot_stores == evidence.native_writes,
                            "accepted actual audited native stores follow exact physical cohort provenance");
                    if (plan == Native::Plan::BadRow)
                        require(probe.changed == 1 && probe.refusals >= 1 && evidence.returned_steps &&
                                evidence.native_writer_provenance_refusals, "one discrepant full wire vector revokes all owners");
                }
                std::cout << "width " << width << " mode " << static_cast<unsigned>(plan) << " canonical rows "
                          << probe.compared_rows << " wave grants/refusals " << probe.grants << '/' << probe.refusals
                          << " stores " << evidence.native_writes << " credits returned " << evidence.returned_steps
                          << " baseline steps/ticks/GC " << reference.steps << '/' << reference.tick << '/'
                          << reference.collections << '\n';
            }
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
