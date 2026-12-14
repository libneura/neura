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

std::vector<std::uint8_t> edited(const trace::Capture& original, std::size_t position,
                                  bool old_value = false, bool cut_before = false) {
    trace::Journal altered(original.manifest, original.events.size());
    for (const auto& event : original.events) {
        if (cut_before && event.sequence == position) break;
        auto row = event.operation;
        if (event.sequence == position) {
            if (old_value) ++row.input;
            else ++row.result;
        }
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
void prove_two_waves(std::span<const std::uint8_t> media, Tape::WavePolicy policy, const char* archive_path = nullptr) {
    const bool four = policy == Tape::WavePolicy::WidthFourDistinctReadyV3;
    const unsigned width = four ? 4 : 3;
    Tape capture(media, 24'000, policy);
    const auto wide = capture.start();
    const auto original = wide->advance();
    const auto group = capture.groups();
    require(original.kind == nvm::Event::Kind::Completed && original.status == 0 &&
            group.size() == 2 && capture.evidence().native_grants == 2 && capture.evidence().native_writes == 2 * width,
            "exactly two actual ordered native writer cohorts and all physical stores");
    const auto& first = group[0];
    const auto& second = group[1];
    require(first.first != 0 && second.first > first.first + first.rows &&
            second.first_step > first.last_step + 1 &&
            second.ordinary_blocks_before > first.ordinary_blocks_before &&
            capture.rows() > second.first + second.rows,
            "two real native groups must be separated by actual ordinary Reference retirement");
    const auto raw = capture.encode();
    const auto archived = trace::decode(raw, manifest(raw), 24'000);
    if (four) {
        require(first.ready == 5 && second.ready == 4, "genuine main task departure leaves four still-ready child writers");
        bool parent_joined_between = false;
        for (std::size_t i = first.first + first.rows; i < second.first; ++i) {
            const auto& row = archived.events[i].operation;
            if (row.phase != 245 || row.task != 0) continue;
            const auto function = static_cast<std::uint32_t>(row.site >> 32);
            const auto pc = static_cast<std::uint32_t>(row.site);
            const auto& exit = capture.image().functions[function].blocks[pc].exits[static_cast<std::uint32_t>(row.object)];
            parent_joined_between |= exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::Join;
        }
        require(parent_joined_between, "actual parent Join occurs in ordinary Reference between distinct cohort choices");
    }
    std::size_t ordinal = 0;
    std::array<std::uint64_t, 4> first_tasks{};
    for (const auto& wave : group) {
        const auto& open = archived.events[wave.first].operation;
        const auto& close = archived.events[wave.first + wave.rows - 1].operation;
        require(open.phase == 254 && close.phase == 255 && open.object == ordinal && close.object == ordinal &&
                open.input + 1 == wave.first_step && open.result == wave.ready && close.input == wave.last_step &&
                close.result == wave.last_step - wave.first_step + 1,
                "v2 archive carries exact logical begin/end evidence for each actual native wave");
        ++ordinal;
        unsigned stores = 0, decisions = 0;
        std::array<std::uint64_t, 4> tasks{};
        std::uint64_t last_tick = 0;
        for (const auto& event : std::span(archived.events).subspan(wave.first, wave.rows)) {
            const auto& operation = event.operation;
            if (operation.phase == 244) {
                require(decisions < width && operation.occurrence > last_tick && operation.result == wave.ready &&
                        std::find(tasks.begin(), tasks.end(), operation.task) == tasks.end(),
                        "recorded actual independent tasks retain the canonical FIFO cut");
                tasks[decisions++] = operation.task;
                last_tick = operation.occurrence;
            }
            stores += operation.phase == 248;
        }
        require(decisions == width && stores == width, "every real native member appears exactly once as choice and write");
        if (four) {
            std::ranges::sort(tasks);
            if (ordinal == 1) first_tasks = tasks;
            else require(tasks == first_tasks, "ready inventory changed because the parent left, not because a writer was replaced");
        }
    }
    require(archived.events.back().operation.phase == 253 &&
            archived.events.back().operation.occurrence == wide->steps(), "actual exact terminal beyond both groups");

    Tape replay(media, raw, policy);
    const auto narrow = replay.start();
    std::optional<nvm::Event> result;
    for (unsigned i = 0; i <= 4096 && !result; ++i) result = narrow->advance_slice(1);
    require(result && result->kind == original.kind && result->status == original.status &&
            narrow->steps() == wide->steps() && narrow->tick() == wide->tick() &&
            narrow->collections() == wide->collections() && narrow->peak_heap_cells() == wide->peak_heap_cells() &&
            narrow->function_steps() == wide->function_steps() && replay.rows() == capture.rows() &&
            replay.ordinary_blocks() == wide->steps() && !replay.evidence().native_writes,
            "fresh Reference recomputation compares all choices, effects and terminal, no native reexecution");
    {
        Tape same(media, 24'000, policy);
        const auto vm = same.start();
        require(vm->advance().kind == original.kind && same.encode() == raw &&
                std::ranges::equal(same.groups(), group), "independently repeat both genuine groups and all archive bytes");
    }
    {
        Tape legacy(media);
        const auto vm = legacy.start();
        require(vm->advance().kind == original.kind && legacy.native_groups() == 1, "closed v1 still runs exactly one actual group");
        const auto legacy_bytes = legacy.encode();
        Tape old_replay(media, legacy_bytes);
        require(old_replay.start()->advance().status == original.status, "existing private v1 replay continues to work");
        const auto rejected = [&](const auto& bytes, Tape::WavePolicy alternate) {
            try {
                Tape wrong(media, bytes, alternate);
                require(false, "a different manifest policy was accepted");
            } catch (const trace::InvalidCapture&) {}
        };
        rejected(raw, Tape::WavePolicy::SingleV1);
        rejected(legacy_bytes, policy);
        if (four) {
            constexpr auto v2_policy = Tape::WavePolicy::NonadjacentPairV2;
            Tape v2(media, 24'000, v2_policy);
            const auto vv = v2.start();
            require(vv->advance().status == original.status && v2.native_groups() == 2,
                    "ordinary v2 on this fixture remains independent of the four-owner profile");
            rejected(v2.encode(), policy);
            rejected(raw, v2_policy);
        }
    }

    {
        const auto wrong_terminal = edited(archived, archived.events.size() - 1);
        Tape refused(media, wrong_terminal, policy);
        const auto verifier = refused.start();
        refusal([&] { (void)verifier->advance(); }, Tape::Status::Diverged);
        require(verifier->steps() == wide->steps() && verifier->tick() == wide->tick(),
                "fresh Reference recomputes the actual full terminal rather than accepting a trace outcome");
    }

    const auto second_end = second.first + second.rows;
    for (const auto marker : {second.first, second_end - 1}) {
        const auto malformed = edited(archived, marker);
        Tape refused(media, malformed, policy);
        const auto vm = refused.start();
        refusal([&] { (void)vm->advance(); }, Tape::Status::Diverged);
        require(vm->steps() == archived.events[marker].operation.input &&
                !refused.evidence().native_writes,
                "second wave marker must match independently determined entry or closing charged step");
    }

    unsigned compared = 0;
    for (std::size_t i = second.first; i + 1 < second_end; ++i) {
        const auto& identity = archived.events[i].operation;
        const auto& words = archived.events[i+1].operation;
        if (identity.phase != 248 || words.phase != 249 || (identity.result & 1U) == 0) continue;
        for (const bool cut : {false, true}) {
            const auto forged = edited(archived, i + 1, true, cut);
            Tape refused(media, forged, policy);
            const auto vm = refused.start();
            refusal([&] { (void)vm->advance(); }, Tape::Status::Diverged);
            require(refused.rows() == i && vm->steps() == words.occurrence &&
                    refused.last_effect() && refused.last_effect()->step == words.occurrence &&
                    words.occurrence > first.last_step && !refused.evidence().native_writes,
                    "wrong old word or valid-envelope truncated second field fails exactly at the later effect group");
            inspect(*vm, refused.image(), identity.object, static_cast<std::uint32_t>(identity.input >> 32),
                    static_cast<std::uint32_t>(identity.input), words.input);
        }
        ++compared;
    }
    require(compared == width, "each actual later native member independently tested before mutation");
    {
        auto truncated = raw;
        truncated.pop_back();
        try {
            Tape refused(media, truncated, policy);
            require(false, "physically truncated archive accepted before creating execution");
        } catch (const trace::InvalidCapture&) {}
    }

    Tape short_capture(media, second_end - 1, policy);
    const auto short_vm = short_capture.start();
    refusal([&] { (void)short_vm->advance(); }, Tape::Status::Incomplete);
    require(short_capture.cap_refusals() == 1 && short_capture.groups().size() == 1 &&
            short_capture.groups().front() == first && short_capture.evidence().native_grants == 1 &&
            short_capture.evidence().native_writes == width && short_capture.rows() == second.first &&
            short_vm->steps() == second.first_step - 1 &&
            short_capture.evidence().returned_steps >= (second.last_step - second.first_step + 1),
            "group-two capacity refusal spends no later step or row and preserves exact first group");
    unsigned cells = 0;
    for (std::size_t i = second.first; i + 1 < second_end; ++i) {
        const auto& effect = archived.events[i].operation;
        if (effect.phase == 248 && (effect.result & 1U) != 0) {
            inspect(*short_vm, short_capture.image(), effect.object, static_cast<std::uint32_t>(effect.input >> 32),
                    static_cast<std::uint32_t>(effect.input), archived.events[i+1].operation.input);
            ++cells;
        }
    }
    require(cells == width, "each later physical target remained exactly at its legitimate preimage");
    refusal([&] { (void)short_capture.encode(); }, Tape::Status::Incomplete);

    std::cout << "native W" << width << " two waves to fresh Reference: rows " << capture.rows()
              << ", first " << first.first << '+' << first.rows << ", second " << second.first << '+' << second.rows
              << ", " << (second.ordinary_blocks_before - first.ordinary_blocks_before)
              << " ordinary blocks between, native writes " << 2 * width
              << "; second-wave cap preserves first " << width << " with no later write; steps/ticks/GC "
              << wide->steps() << '/' << wide->tick() << '/' << wide->collections();
    if (four) std::cout << "; ready " << first.ready << "->" << second.ready << " across actual parent Join";
    std::cout << '\n';
    if (archive_path) {
        std::ofstream file(archive_path, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
        file.close();
        require(bool(file), "close the actual recorded native v3 tape on disk");
    }
}

void reopen_four(std::span<const std::uint8_t> media, const char* archive_path) {
    std::ifstream file(archive_path, std::ios::binary);
    require(bool(file), "fresh verifier opens the original on-disk v3 tape");
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
    const auto archived = trace::decode(bytes, manifest(bytes), 24'000);
    Tape replay(media, bytes, Tape::WavePolicy::WidthFourDistinctReadyV3);
    const auto vm = replay.start();
    const auto terminal = vm->advance();
    require(terminal.kind == nvm::Event::Kind::Completed && !terminal.status && !replay.evidence().native_writes &&
            !replay.evidence().native_grants && replay.rows() == archived.events.size() &&
            vm->steps() == replay.ordinary_blocks() && vm->steps() == archived.events.back().operation.occurrence,
            "cold one-worker run independently verifies every archived row and actual terminal without native writes");
    std::cout << "cold W1 reopens " << bytes.size() << " bytes, verifies " << replay.rows()
              << " exact records; steps/ticks/GC " << vm->steps() << '/' << vm->tick() << '/' << vm->collections()
              << "; native replay writes 0\n";
}

}

int main(int argc, char** argv) {
    try {
        const std::string_view mode = argc >= 3 ? argv[2] : "";
        require(argc == 2 || (argc == 3 && (mode == "--two" || mode == "--four")) ||
                (argc == 4 && (mode == "--record-four" || mode == "--replay-four")),
                "pass actual installed-compiler writer image and explicit private fixture mode");
        std::ifstream file(argv[1], std::ios::binary);
        require(bool(file), "open fixture");
        const std::vector<std::uint8_t> media((std::istreambuf_iterator<char>(file)), {});
        if (argc == 4) {
            if (mode == "--record-four")
                prove_two_waves(media, Tape::WavePolicy::WidthFourDistinctReadyV3, argv[3]);
            else reopen_four(media, argv[3]);
            return 0;
        }
        if (argc == 3) {
            prove_two_waves(media, mode == "--four"
                ? Tape::WavePolicy::WidthFourDistinctReadyV3 : Tape::WavePolicy::NonadjacentPairV2);
            return 0;
        }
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
