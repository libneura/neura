#include "nvm/machine.hpp"
#include "nvm/reference_field_transcript.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>

namespace {
using namespace neura;
using Tape = nvm::detail::ReferenceI32FieldTranscript;
using Shape = Tape::Sites;
namespace trace = nvm::parallel_trace;
using Store = nvm::detail::ResidentI32FieldWriteV1;

void require(bool yes, const char* why) {
    if (!yes) throw std::runtime_error(why);
}

std::optional<Shape> find(const nvr::Image& image) {
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        const auto& fn = image.functions[f];
        for (std::uint32_t b = 0; b < fn.blocks.size(); ++b)
            for (std::uint32_t r = 0; r < fn.blocks[b].exits.size(); ++r) {
                const auto& read = fn.blocks[b].exits[r];
                if (read.kind != nvr::ExitKind::State || read.operation != nvr::StateOp::ReadField ||
                    !read.assignments.empty() || read.arguments.size() != 1 || read.resume >= fn.blocks.size()) continue;
                const auto& next = fn.blocks[read.resume];
                for (std::uint32_t w = 0; w < next.exits.size(); ++w) {
                    const auto& write = next.exits[w];
                    if (write.kind == nvr::ExitKind::State && write.operation == nvr::StateOp::WriteField &&
                        write.assignments.empty() && write.arguments.size() == 2 &&
                        read.immediate == write.immediate && read.arguments[0] == write.arguments[0] &&
                        write.arguments[1].kind == nvr::ValueKind::Lanes)
                        return Shape{f, b, r, read.resume, w};
                }
            }
    }
    return {};
}

template <typename Fn> void refused(Fn&& f, Tape::Status status) {
    try {
        f();
    } catch (const Tape::Refused& r) {
        require(r.status == status, "wrong refusal status");
        return;
    }
    throw std::runtime_error("expected field tape refusal");
}

template <typename Change>
std::vector<std::uint8_t> alter(std::span<const std::uint8_t> bytes, Change&& change) {
    trace::Manifest manifest{};
    std::copy_n(bytes.begin() + 8, manifest.size(), manifest.begin());
    auto capture = trace::decode(bytes, manifest, 4);
    change(capture.events);
    trace::Journal journal(manifest, 4);
    for (const auto& event : capture.events) {
        auto ticket = journal.reserve();
        require(ticket && ticket->commit([&]() noexcept { return event.operation; }), "new well-formed adversary row");
    }
    require(journal.finish(capture.outcome), "new valid envelope without recomputing guest semantics");
    return journal.encode();
}

nvm::Event run(nvm::Execution& execution, bool sliced = false) {
    if (!sliced) return execution.advance();
    for (unsigned i = 0; i < 4096; ++i)
        if (auto event = execution.advance_slice(1)) return *event;
    throw std::runtime_error("nonterminating field fence control");
}
}

int main(int argc, char** argv) {
    try {
        require(argc == 2, "pass verified compiler fixture");
        std::ifstream file(argv[1], std::ios::binary);
        require(bool(file), "open fixture");
        const std::vector<std::uint8_t> media((std::istreambuf_iterator<char>(file)), {});
        const auto image = nvr::load(media);
        const auto found = find(image);
        require(found.has_value(), "compiler emitted a real eligible read and successor field write");
        const auto shape = *found;
        const auto& exit = image.functions[shape.function].blocks[shape.write_block].exits[shape.write_exit];

        nvm::RunLimits limits;
        limits.tier = 0;
        limits.jit = jit::Mode::Off;
        limits.task_quantum = 1;
        limits.max_tasks = 3;
        limits.max_steps = 4096;
        limits.profile = true;
        nvm::Execution plain(image, std::span<const std::string>{}, limits);
        const auto reference = run(plain);
        require(reference.kind == nvm::Event::Kind::Completed && reference.status == 0 && plain.peak_tasks() == 2,
                "actual plain Reference source has one child and verifies target and neighbor");
        const auto same = [&](const nvm::Execution& vm, const nvm::Event& end) {
            require(end.kind == reference.kind && end.status == reference.status && vm.steps() == plain.steps() &&
                    vm.tick() == plain.tick() && vm.peak_tasks() == plain.peak_tasks(),
                    "field tape changed canonical Reference outcome, resource accounting or ready choices");
        };
        const auto field = [&](const nvm::Execution& vm, const Tape::Word& word, std::uint32_t expected) {
            const auto values = vm.debug_children(exit.arguments[0].type, word.handle, exit.immediate, 2);
            require(values.size() == 2 && values[0].initialized && values[0].bits == expected &&
                    values[1].initialized && values[1].bits == 83,
                    "inspect real field, initialized bit and neighbor without applying a repair");
        };

        Tape capture(media, shape, 4);
        const auto recorder = capture.start();
        try {
            nvm::Execution::GraphStep inject;
            (void)recorder->begin_step(inject);
            require(false, "external wires must not bypass canonical compute");
        } catch (const std::logic_error&) {}
        for (unsigned i = 0; i < 4096 && !capture.writes(); ++i)
            require(!recorder->advance_slice(1), "capture reaches real store before terminal");
        require(capture.writes() == 1 && capture.observed_read() && capture.offered_store(),
                "both callbacks crossed actual ordinary guest effect");
        const auto& read = *capture.observed_read();
        const auto& write = *capture.offered_store();
        require(read.handle && read.site.task && read.old_bits == 71 && write.old_bits == 71 &&
                write.new_bits == 76 && write.site.step == read.site.step + 1 && write.site.tick == read.site.tick &&
                recorder->steps() == write.site.step, "actual selected write and step accounting");
        field(*recorder, write, 76);
        refused([&] { (void)capture.encode(); }, Tape::Status::Incomplete);
        same(*recorder, run(*recorder));
        const auto encoded = capture.encode();
        {
            Tape second_capture(media, shape, 4);
            const auto second = second_capture.start();
            same(*second, run(*second));
            require(second_capture.encode() == encoded, "independent runs record identical actual effect bytes");
        }

        Tape replay(media, shape, encoded);
        const auto verifier = replay.start();
        for (unsigned i = 0; i < 4096 && !replay.writes(); ++i)
            require(!verifier->advance_slice(1), "fresh replay reaches store");
        require(replay.writes() == 1 && replay.offered_store(), "replay independently computed exactly one store");
        field(*verifier, *replay.offered_store(), 76);
        same(*verifier, run(*verifier));
        require(replay.status() == Tape::Status::Complete, "fresh replay seal");

        const auto refuse_write = [&](auto&& change) {
            const auto bad = alter(encoded, change);
            Tape tape(media, shape, bad);
            const auto vm = tape.start();
            refused([&] { (void)run(*vm, true); }, Tape::Status::Mismatch);
            require(tape.offered_store() && !tape.writes() && vm->steps() == write.site.step &&
                    vm->tick() == write.site.tick, "refusal followed checked charge but precedes actual write");
            field(*vm, *tape.offered_store(), 71);
            try { (void)vm->advance(); require(false, "cannot resume denied writer"); }
            catch (const std::invalid_argument&) {}
        };
        refuse_write([](auto& events) { ++events[2].operation.object; });       // wrong logical owner
        refuse_write([](auto& events) { ++events[3].operation.input; });        // wrong initialized preimage
        refuse_write([](auto& events) { ++events[3].operation.result; });       // wrong computed new word
        refuse_write([](auto& events) { events.pop_back(); });                 // well-framed but incomplete group
        {
            const auto bad_read = alter(encoded, [](auto& events) { ++events[1].operation.result; });
            Tape tape(media, shape, bad_read);
            const auto vm = tape.start();
            refused([&] { (void)run(*vm); }, Tape::Status::Mismatch);
            require(tape.observed_read() && !tape.offered_store() && !tape.writes() &&
                    vm->steps() == read.site.step, "wrong read result cannot be supplied to the guest");
            field(*vm, *tape.observed_read(), 71);
        }
        {
            Tape short_capture(media, shape, 3);
            const auto vm = short_capture.start();
            refused([&] { (void)run(*vm); }, Tape::Status::Incomplete);
            require(short_capture.observed_read() && !short_capture.writes() && !short_capture.offered_store() &&
                    vm->steps() == read.site.step, "short journal denies before read result transition or visiting store");
            field(*vm, *short_capture.observed_read(), 71);
            refused([&] { (void)short_capture.encode(); }, Tape::Status::Incomplete);
        }
        {
            Tape abandoned(media, shape, 4);
            {
                const auto vm = abandoned.start();
                while (!abandoned.observed_read()) require(!vm->advance_slice(1), "reach reserved read before abandon");
            }
            require(abandoned.status() == Tape::Status::Incomplete && !abandoned.writes(),
                    "destructor cancels live reservation without a write or exported capture");
            refused([&] { (void)abandoned.encode(); }, Tape::Status::Incomplete);
        }
        {
            auto wrong_shape = shape;
            wrong_shape.read_exit++;
            try {
                Tape incompatible(media, wrong_shape, encoded);
                require(false, "changed closed manifest must be rejected before a run can exist");
            } catch (const trace::InvalidCapture&) {}
        }
        std::cout << "actual serial field " << exit.immediate << " from 71 to 76: task " << write.site.task
                  << " tick " << write.site.tick << " read/write steps " << read.site.step << '/' << write.site.step
                  << "; plain/capture/fresh-replay " << plain.steps() << " charged steps, " << plain.tick()
                  << " ticks; five read/write mismatches preserve field 71 and untouched neighbor 83\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
