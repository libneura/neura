#pragma once

#include "nvr/image.hpp"

#include <cstdint>
#include <utility>
#include <vector>

namespace neura::nvm {

// Dynamic object layouts a synchronous first frame can construct. Unlike
// cross-task transfer, a continuation can contain ordinary mutable classes.
// Walk verified exits, not source names or ids supplied by the continuation.
// Explore both arms of branches and assume calls may return. This is a
// conservative schema, not proof that a particular execution took an edge.
class UiLayouts {
public:
    explicit UiLayouts(const nvr::Image& image) : storage_(image.layouts.size()) {
        using Kind = nvr::ExitKind;
        using Op = nvr::StateOp;
        std::vector<std::vector<bool>> visited(image.functions.size());
        std::vector<std::pair<std::uint32_t, std::uint32_t>> work;
        const auto visit = [&](std::uint32_t function, std::uint32_t block) {
            auto& seen = visited.at(function);
            if (seen.empty()) seen.resize(image.functions.at(function).blocks.size());
            if (!seen.at(block)) {
                seen[block] = true;
                work.emplace_back(function, block);
            }
        };
        visit(image.entry, 0);
        while (!work.empty()) {
            const auto [function, block] = work.back();
            work.pop_back();
            for (const auto& exit : image.functions[function].blocks[block].exits) {
                switch (exit.kind) {
                case Kind::Call:
                    visit(exit.target, 0);
                    break;
                case Kind::State:
                    if (exit.operation == Op::AllocateObject || exit.operation == Op::TextFromUtf8)
                        storage_.at(exit.immediate) |= heap;
                    if (exit.operation == Op::RegionObject) storage_.at(exit.immediate) |= region;
                    // A pure kernel may allocate an outcome object. Its
                    // immediate names a kernel, not the outcome layout.
                    if (exit.operation == Op::Kernel) {
                        const auto& kernel = image.kernels.at(exit.immediate);
                        const auto& result = image.types.at(kernel.result_type);
                        if (result.kind == nvr::TypeKind::Object) storage_.at(result.reference) |= heap;
                    }
                    break;
                case Kind::Host: {
                    // The renderer only completes these imports successfully.
                    // It suspends on commit, and starts no callbacks or tasks.
                    const auto& service = image.imports.at(exit.target);
                    if (service.name == "neura.ui.root.open") {
                        if (service.interface_version != 1 && service.interface_version != 2) continue;
                    } else if (service.interface_version != 1 ||
                               (service.name != "neura.ui.template" && service.name != "neura.history.current" &&
                                service.name != "neura.history.link")) {
                        continue;
                    }
                    break;
                }
                case Kind::Continue:
                case Kind::Scheduler:
                    break;
                default:
                    continue;
                }
                visit(function, exit.resume);
            }
        }
    }

    bool allows(std::uint32_t layout) const { return layout < storage_.size() && storage_[layout]; }
    bool allows(std::uint32_t layout, bool in_region) const {
        return allows(layout) && (storage_[layout] & (in_region ? region : heap));
    }

private:
    static constexpr std::uint8_t heap = 1, region = 2;
    std::vector<std::uint8_t> storage_;
};

} // namespace neura::nvm
