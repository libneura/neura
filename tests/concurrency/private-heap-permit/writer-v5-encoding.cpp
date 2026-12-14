#include "nvm/resident_field_write_trace.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <fstream>
#include <iostream>
#include <iterator>

namespace {
using namespace neura;
using Cut = nvm::detail::ResidentI32FieldWriteV1;
namespace trace = nvm::parallel_trace;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Selected {
    nvm::ResidentFifoSite site;
    std::uint32_t exit, layout, field;
};

std::optional<Selected> find_dependent_writer(const nvr::Image& image) {
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        const auto& fn = image.functions[f];
        for (const auto& block : fn.blocks) for (const auto& read : block.exits) {
            if (read.kind != nvr::ExitKind::State || read.operation != nvr::StateOp::ReadField ||
                read.arguments.size() != 1 || read.resume >= fn.blocks.size()) continue;
            const auto& next = fn.blocks[read.resume];
            for (std::uint32_t selected = 0; selected < next.exits.size(); ++selected) {
                const auto& write = next.exits[selected];
                if (write.kind != nvr::ExitKind::State || write.operation != nvr::StateOp::WriteField ||
                    write.arguments.size() != 2 || read.arguments[0] != write.arguments[0] ||
                    read.immediate != write.immediate || write.arguments[1].kind != nvr::ValueKind::Lanes) continue;
                bool reads_slot = false;
                for (const auto& input : next.inputs)
                    reads_slot |= input.kind == nvr::ValueKind::Slot && input.index == read.result_slot;
                if (!reads_slot) continue;
                const auto type = image.types[write.arguments[0].type];
                const Selected choice{{7, 8, 9, f, read.resume}, selected, type.reference, write.immediate};
                if (Cut::encode(image, choice.site, choice.exit, 10, choice.layout, 71, 72)) return choice;
            }
        }
    }
    return {};
}

trace::Manifest manifest(std::string_view policy, std::span<const std::uint8_t> media) {
    util::Sha256 hash;
    hash.update(policy);
    hash.update(media);
    return hash.finish();
}
}

int main(int argc, char** argv) {
    try {
        require(argc == 2, "pass the ordinary compiled writer fixture");
        std::ifstream file(argv[1], std::ios::binary);
        require(bool(file), "read fixture");
        const std::vector<std::uint8_t> media((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(media);
        const auto selected = find_dependent_writer(image);
        require(selected.has_value(), "ordinary input must contain real checked read-dependent writer");
        const auto& c = *selected;
        const auto make = [&](std::uint64_t handle, std::optional<std::uint32_t> old, std::uint32_t value) {
            return Cut::encode(image, c.site, c.exit, handle, c.layout, old, value);
        };
        require(!make(0, 71, 72) && !make(10, {}, 72) &&
                !Cut::encode(image, c.site, nvr::absent, 10, c.layout, 71, 72) &&
                !Cut::encode(image, c.site, c.exit, 10, nvr::absent, 71, 72),
                "absent logical handle, uninitialized old word or wrong shape cannot encode");
        const auto rows = make(10, 71, 72);
        require(rows && (*rows)[0].result == ((std::uint64_t(c.layout) << 32) | c.field) &&
                (*rows)[1].result % (1ULL << 32) == 72, "typed exact field and result on wire");
        const auto token = manifest(Cut::manifest_domain, media);
        trace::Journal journal(token, rows->size());
        auto ticket = journal.reserve_shared_batch(rows->size());
        require(ticket && ticket->commit(*rows) && journal.finish(0), "record one prospective canonical field effect");
        const auto bytes = journal.encode();
        trace::Gate success(bytes, token, rows->size());
        require(success.commit_shared_batch(*rows).status == trace::GateStatus::committed &&
                success.finish(0).status == trace::GateStatus::complete, "one authority matches independently computed effect");
        const auto rejected = [&](const Cut::Rows& wrong, trace::GateStatus status, std::uint64_t seq) {
            trace::Gate gate(bytes, token, rows->size());
            const auto result = gate.commit_shared_batch(wrong);
            require(result.status == status && result.sequence == seq, "exact typed pre-effect code and cut");
        };
        rejected(*make(11, 71, 72), trace::GateStatus::identity_mismatch, 0);
        rejected(*make(10, 70, 72), trace::GateStatus::input_mismatch, 1);
        rejected(*make(10, 71, 73), trace::GateStatus::result_mismatch, 1);
        bool refused_legacy = false;
        try {
            trace::Gate legacy(bytes, manifest("older profile", media), rows->size());
        } catch (const trace::InvalidCapture&) { refused_legacy = true; }
        require(refused_legacy, "other manifests reject before consuming any effect");
        std::cout << "ordinary decoded fn " << c.site.function << " block " << c.site.block
                  << " exit " << c.exit << " layout " << c.layout << " field " << c.field
                  << ": exact V5 typed effect cut (codec/authority prerequisite only)\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
