// Standalone, native-only SATB log checks. No VM worker or reclamation.
#include "nvm/gc_journal.hpp"
#include "nvm/heap.hpp"
#include "nvm/mark_probe.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <utility>
#include <vector>

namespace {

using neura::nvm::Heap;
using neura::nvm::detail::GcJournal;
using neura::nvm::detail::MarkSnapshot;
using Handles = std::vector<std::uint64_t>;

void check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "gc journal: %s\n", message);
        std::exit(EXIT_FAILURE);
    }
}

// All objects in the fixture have [reference, scalar] layout. The scalar
// deliberately names an existing handle, but is never a reference.
constexpr std::array<std::size_t, 1> references{0};

MarkSnapshot capture(const Heap& heap, Handles roots) {
    MarkSnapshot image;
    image.roots = std::move(roots);
    heap.for_each([&](std::uint64_t handle, Heap::Ref ref) {
        const auto first = static_cast<std::uint32_t>(image.edges.size());
        heap.visit_fields(ref, references, [&](std::uint64_t edge) { image.edges.push_back(edge); });
        image.nodes.push_back({handle, first, static_cast<std::uint32_t>(image.edges.size())});
    });
    return image;
}

void overwritten_edge() {
    Heap heap;
    const auto owner = heap.create_object(0, 2);
    const auto old = heap.create_object(0, 2);
    const auto child = heap.create_object(0, 2);
    const auto replacement = heap.create_object(0, 2);
    const auto scalar = heap.create_object(0, 2);
    const auto ref = heap.find(owner);
    heap.set_field(ref, 0, old);
    heap.set_field(ref, 1, scalar);
    heap.set_field(heap.find(old), 0, child);
    heap.set_field(heap.find(child), 0, old);

    // Keep replacement rooted from the start. The expected sets are
    // explicit, not derived from either the trace visitor or serial GC.
    const Handles roots{owner, replacement};
    const Handles at_start{owner, old, child, replacement};
    check(capture(heap, roots).reachable() == at_start, "initial graph includes the old cycle only");

    GcJournal journal{1};
    journal.begin_epoch();
    heap.visit_fields(ref, references, [&](std::uint64_t handle) { journal.record(handle); });
    heap.set_field(ref, 0, replacement);
    heap.set_field(ref, 1, 0);
    check(journal.finish_epoch() && !journal.active(), "exactly full journal completes");
    check(journal.entries().size() == 1 && journal.entries()[0] == old, "only the old typed edge is logged");

    auto after = capture(heap, roots);
    check(after.reachable() == roots, "current graph has lost the old cycle");
    const auto entries = journal.entries();
    after.roots.insert(after.roots.end(), entries.begin(), entries.end());
    journal.begin_epoch();
    check(journal.entries().empty(), "next epoch cannot see the previous log");
    check(after.reachable() == at_start, "copied SATB root restores the old cycle but not the scalar");
}

void rejection_and_recovery() {
    GcJournal journal{1};
    check(!journal.record(22) && !journal.finish_epoch(), "no epoch before begin");
    journal.begin_epoch();
    check(journal.record(22) && journal.record(0), "nil does not overflow a full journal");
    check(!journal.record(33) && !journal.record(44), "overflow stops recording");
    journal.reject();
    check(!journal.active() && !journal.complete() && journal.entries().empty(), "no partial log on overflow");
    check(!journal.finish_epoch(), "overflow requires exact serial fallback");

    journal.begin_epoch();
    check(journal.record(55), "epoch after overflow records again");
    journal.reject();
    journal.reject();
    check(!journal.finish_epoch() && journal.entries().empty(), "unsupported mutation rejects the whole log");

    journal.begin_epoch();
    check(journal.record(66) && journal.finish_epoch(), "fresh epoch succeeds after rejection");
    check(!journal.record(77) && journal.finish_epoch(), "finished epoch is frozen and finish is idempotent");
    check(journal.entries().size() == 1 && journal.entries()[0] == 66, "no stale handles after reset");
    const auto& c = journal.counts();
    check(c.epochs == 3 && c.writes == 5 && c.recorded == 3 && c.overflows == 1 &&
          c.rejected == 2 && c.completed == 1, "lifetime counters count each rejection once");
}

void bounds() {
    GcJournal disabled{0};
    disabled.begin_epoch();
    disabled.reject();
    check(!disabled.active() && !disabled.record(1) && !disabled.finish_epoch(), "zero capacity disables the log");
    const auto& c = disabled.counts();
    check(!c.epochs && !c.writes && !c.recorded && !c.overflows && !c.rejected && !c.completed,
          "disabled control has no activity");

    GcJournal bounded{std::numeric_limits<std::size_t>::max()};
    check(bounded.capacity() == GcJournal::max_capacity, "caller cannot exceed the storage limit");
    bounded.begin_epoch();
    for (std::size_t i = 0; i < bounded.capacity(); ++i) check(bounded.record(1), "duplicates fit up to the bound");
    check(!bounded.record(1) && !bounded.complete(), "duplicate writes also respect the bound");
}

} // namespace

int main() {
    overwritten_edge();
    rejection_and_recovery();
    bounds();
}
