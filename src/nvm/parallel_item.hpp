#pragma once

#include "heap.hpp"
#include "machine.hpp"

#include <algorithm>
#include <unordered_map>

namespace neura::nvm {

// A transferable value detached from any heap: scalars as their bits,
// and the objects and texts a reference reaches as numbered nodes. A
// parallel item receives its argument and returns its result in this
// form, so it shares no heap with the run that started it.
struct PortableGraph {
    struct Node {
        EntryKind kind = EntryKind::Object;
        std::uint32_t type = 0;
        std::string bytes;
        // A scalar field's bits, or for a reference field the number of
        // the node it names plus one; zero is nil.
        std::vector<std::uint64_t> cells;
        std::vector<std::uint8_t> initialized;
        std::vector<std::uint8_t> reference;
    };
    std::vector<Node> nodes;
    std::uint64_t root = 0;
    bool reference = false;

    std::uint64_t cells() const {
        std::uint64_t total = 1;
        for (const auto& node : nodes) total += 1 + node.cells.size() + node.bytes.size();
        return total;
    }
};

using GlobalsSnapshot = std::vector<std::pair<std::uint32_t, PortableGraph>>;

// One isolated item of a parallel map (Concurrency.md section 12).
struct ParallelItem {
    void run(const nvr::Image&, const RunLimits&);
    std::uint64_t id = 0;
    // The item's position in its map, for diagnostics.
    std::uint64_t index = 0;
    std::uint32_t function = 0;
    PortableGraph argument;
    std::shared_ptr<const GlobalsSnapshot> globals;
    // The steps the item may take: its declared limit, or the steps the run
    // had left when it started if that is fewer (`clamped`).
    std::uint64_t max_steps = 0;
    bool clamped = false;
    // The heap cells the item may hold: its declared limit, or the cells the
    // run had left when it started if that is fewer (`clamped_cells`).
    std::uint64_t max_cells = 0;
    bool clamped_cells = false;
    std::uint64_t charged_cells = 0;
    // The run's live cells when the item started (after the collection
    // that bounds its budget, if one ran), with the item's charged cells
    // counted, and the peak of the item's own heap, set when it ends by
    // any path. Their sum, at the join, is a bound on the limit the item
    // needs, and goes into the run's peak (docs/runtime/NVM.md, "Heap").
    std::uint64_t start_live_cells = 0;
    std::uint64_t own_peak_cells = 0;
    bool started = false;
    bool done = false;
    bool trapped = false;
    bool call_limit_trap = false;
    Trap trap;
    PortableGraph result;
    std::uint64_t steps = 0;
};

inline PortableGraph detach_value(const nvr::Image& image_, Heap& heap_, std::uint64_t value,
                                  std::uint32_t value_type, auto typed_entry, auto scheduler_object, auto fault) {
    PortableGraph graph;
    if (!nvr::is_reference(image_.types[value_type].kind)) {
        graph.root = value;
        return graph;
    }
    graph.reference = true;
    std::unordered_map<std::uint64_t, std::uint64_t> numbers;
    std::vector<std::uint64_t> handles;
    const auto visit = [&](std::uint64_t handle, std::uint32_t static_type) -> std::uint64_t {
        if (handle == 0 && image_.types[static_type].kind == nvr::TypeKind::Object) return 0;
        if (const auto found = numbers.find(handle); found != numbers.end()) return found->second;
        typed_entry(handle, static_type);
        handles.push_back(handle);
        numbers.emplace(handle, handles.size());
        return handles.size();
    };
    graph.root = visit(value, value_type);
    for (std::size_t i = 0; i < handles.size(); ++i) {
        const auto item = heap_.find(handles[i]);
        PortableGraph::Node node;
        node.kind = heap_.kind(item);
        node.type = heap_.type(item);
        switch (heap_.kind(item)) {
        case EntryKind::Text:
        case EntryKind::Bytes:
            node.bytes = heap_.text(item);
            break;
        case EntryKind::Object: {
            if (!std::ranges::binary_search(*image_.transferable_layouts, heap_.type(item)) ||
                scheduler_object(handles[i]) || heap_.is_storage_handle(handles[i])) {
                fault(TrapKind::InvalidTaskOperation, "a value that enters or leaves a parallel item is not transferable");
            }
            const auto& fields = image_.layouts[heap_.type(item)].fields;
            node.cells.assign(fields.size(), 0);
            node.initialized.assign(fields.size(), 0);
            node.reference.assign(fields.size(), 0);
            for (std::uint32_t field = 0; field < fields.size(); ++field) {
                if (!heap_.initialized(item, field)) continue;
                node.initialized[field] = 1;
                if (nvr::is_reference(image_.types[fields[field]].kind)) {
                    node.reference[field] = 1;
                    node.cells[field] = visit(heap_.field(item, field), fields[field]);
                } else {
                    node.cells[field] = heap_.field(item, field);
                }
            }
            break;
        }
        default:
            fault(TrapKind::InvalidTaskOperation, "a value that enters or leaves a parallel item is not transferable");
        }
        graph.nodes.push_back(std::move(node));
    }
    return graph;
}

} // namespace neura::nvm
