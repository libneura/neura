#include "nvm/private_writer_timeline.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>

namespace {
using namespace neura;
using Tape = nvm::detail::PrivateWriterTimeline;
namespace trace = nvm::parallel_trace;

void require(bool yes, const char* message) {
    if (!yes) throw std::runtime_error(message);
}

template<typename Fn> void refusal(Fn&& f, Tape::Status why) {
    try { f(); }
    catch (const Tape::Refused& error) {
        require(error.why == why, "wrong refusal reason");
        return;
    }
    throw std::runtime_error("expected closed writer timeline refusal");
}

trace::Manifest manifest(std::span<const std::uint8_t> tape) {
    trace::Manifest identity{};
    std::copy_n(tape.begin() + 8, identity.size(), identity.begin());
    return identity;
}

std::vector<std::uint8_t> edited(const trace::Capture& original, std::size_t position) {
    trace::Journal altered(original.manifest, original.events.size());
    for (const auto& event : original.events) {
        auto row = event.operation;
        if (event.sequence == position) ++row.result;
        auto ticket = altered.reserve();
        require(ticket && ticket->commit([&]() noexcept { return row; }), "make exact checksum correct but incorrect operation");
    }
    require(altered.finish(original.outcome), "seal synthetic wrong event");
    return altered.encode();
}

void inspect(const nvm::Execution& vm, const nvr::Image& image, std::uint64_t handle,
             std::uint32_t layout, std::uint32_t field, std::uint64_t prior) {
    for (std::uint32_t i = 0; i < image.types.size(); ++i) {
        if (image.types[i] != nvr::Type{nvr::TypeKind::Object, 0, layout}) continue;
        const auto cells = vm.debug_children(i, handle, field, 1);
        require(cells.size() == 1 && cells[0].initialized && cells[0].bits == prior,
                "refused trace wrote the actual still-initialized guest field");
        return;
    }
    throw std::runtime_error("missing actual guest object type for refusal inspection");
}
}

int main(int argc, char** argv) {
    try {
        require(argc == 2, "pass actual installed-compiler writer image");
        std::ifstream file(argv[1], std::ios::binary);
        require(bool(file), "open fixture");
        const std::vector<std::uint8_t> media((std::istreambuf_iterator<char>(file)), {});
        Tape capture(media);
        const auto wide = capture.start();
        const auto original = wide->advance();
        require(original.kind == nvm::Event::Kind::Completed && original.status == 0, "actual writer must complete");
        require(capture.native_groups() == 1 && capture.evidence().native_writes == 3 &&
                capture.first_group() > 0 && capture.first_group_rows() > 0 &&
                capture.rows() > capture.first_group() + capture.first_group_rows(),
                "whole seal must contain an actual native write cohort with both ordinary prefix and suffix");
        const auto bytes = capture.encode();
        const auto archived = trace::decode(bytes, manifest(bytes), 24'000);
        Tape replay(media, bytes);
        const auto narrow = replay.start();
        std::optional<nvm::Event> outcome;
        for (unsigned i = 0; i <= 4096 && !outcome; ++i) outcome = narrow->advance_slice(1);
        require(outcome && outcome->kind == original.kind && outcome->status == original.status &&
                narrow->steps() == wide->steps() && narrow->tick() == wide->tick() &&
                narrow->collections() == wide->collections() &&
                narrow->peak_heap_cells() == wide->peak_heap_cells() && narrow->function_steps() == wide->function_steps() &&
                !replay.native_groups() && !replay.evidence().native_writes &&
                replay.ordinary_blocks() == wide->steps() && replay.rows() == capture.rows(),
                "fresh W1 recomputation must reproduce all chosen raw blocks, effects and accounting");
        {
            Tape second(media);
            const auto again = second.start();
            require(again->advance().kind == nvm::Event::Kind::Completed && second.encode() == bytes,
                    "native scheduling and independent instances change no logical tape byte");
        }

        const auto group_begin = capture.first_group(), group_end = group_begin + capture.first_group_rows();
        const auto prove_wrong_field = [&](std::size_t begin, std::size_t end) {
            for (std::size_t i = begin; i + 1 < end; ++i) {
                const auto& identity = archived.events[i].operation;
                const auto& words = archived.events[i+1].operation;
                if (identity.phase != 248 || words.phase != 249 || (identity.result & 1U) == 0) continue;
                const auto broken = edited(archived, i + 1);
                Tape refused(media, broken);
                const auto verifier = refused.start();
                refusal([&] { (void)verifier->advance(); }, Tape::Status::Diverged);
                require(refused.last_effect() && refused.last_effect()->step == words.occurrence &&
                        verifier->steps() == words.occurrence && !refused.evidence().native_writes,
                        "newly computed effect failed at exact charged row before mutation");
                inspect(*verifier, refused.image(), identity.object, static_cast<std::uint32_t>(identity.input >> 32),
                        static_cast<std::uint32_t>(identity.input), words.input);
                return;
            }
            require(false, "cannot demonstrate malformed native or later ordinary initialized write");
        };
        prove_wrong_field(group_begin, group_end);
        prove_wrong_field(group_end, archived.events.size());
        {
            const auto& choice = archived.events[group_begin].operation;
            require(choice.phase == 244 && choice.result > 1, "actual native group begins with exact FIFO ready count");
            const auto broken = edited(archived, group_begin);
            Tape refused(media, broken);
            const auto verifier = refused.start();
            refusal([&] { (void)verifier->advance(); }, Tape::Status::Diverged);
            require(verifier->steps() == choice.input && verifier->tick() + 1 == choice.occurrence &&
                    !refused.evidence().native_writes,
                    "wrong ready count must be refused before the actual canonical selection retires");
        }

        {
            const auto broken = edited(archived, archived.events.size() - 1);
            Tape refused(media, broken);
            const auto verifier = refused.start();
            refusal([&] { (void)verifier->advance(); }, Tape::Status::Diverged);
        }
        {
            Tape short_capture(media, group_end - 1);
            const auto vm = short_capture.start();
            refusal([&] { (void)vm->advance(); }, Tape::Status::Incomplete);
            require(short_capture.cap_refusals() == 1 && short_capture.rows() == group_begin &&
                    !short_capture.native_groups() && !short_capture.evidence().native_writes &&
                    short_capture.evidence().returned_steps,
                    "whole wave capacity rejection must reclaim every credit and leave journal prefix and stores untouched");
            unsigned cells = 0;
            for (std::size_t i = group_begin; i + 1 < group_end; ++i) {
                const auto& identity = archived.events[i].operation;
                if (identity.phase == 248 && (identity.result & 1U) != 0) {
                    inspect(*vm, short_capture.image(), identity.object, static_cast<std::uint32_t>(identity.input >> 32),
                            static_cast<std::uint32_t>(identity.input), archived.events[i+1].operation.input);
                    ++cells;
                }
            }
            require(cells == 3, "capacity refusal leaves all three actual rooted initialized words unchanged");
            refusal([&] { (void)short_capture.encode(); }, Tape::Status::Incomplete);
        }
        std::cout << "native W3 to fresh Reference: journal rows " << capture.rows()
                  << ", actual contiguous native group " << group_begin << '+' << capture.first_group_rows()
                  << ", actual native writes 3; serial blocks " << replay.ordinary_blocks() << ", field effects "
                  << replay.ordinary_field_effects() << "; steps/ticks/GC " << wide->steps() << '/' << wide->tick()
                  << '/' << wide->collections() << "; per-effect and terminal refutations plus exact cap rollback\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
