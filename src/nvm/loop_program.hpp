#pragma once

#include "nvm/tier3.hpp"

#ifndef NEURA_WASM_RUNTIME

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace neura::nvm::tier3 {

// The program of one loop that never touches what tasks share: tier 3's code
// for the blocks of a loop region, run on a copy of the frame. The parallel
// scheduler computes with it before it charges and commits a turn
// (docs/runtime/NVM.md, "Parallel execution"), without the heap lock and
// while other workers mutate the heap. So its graph may hold only operations
// that read and write nothing but values: `value_only` lists them, and a
// graph with any other operation has no loop program.
struct LoopProgram {
    // What the programs refer to.
    std::shared_ptr<const tier2::Region> region;
    // Each has one entry and machine code: the loop's own first, then one for
    // each loop inside it, so that a batch goes on wherever a section ends.
    std::vector<std::unique_ptr<Program>> programs;

    // The program entered at `block`, or null.
    const Program* at(std::uint32_t block) const;
    std::size_t bytes() const;
};

// Whether `op` reads and writes only SSA values, the frame it was entered
// with, the counters and the run's constants: no heap, no global, no helper
// that runs reference code on either, no call and no scheduler.
bool value_only(Op op);

// The loop program of `loop`, whose blocks `form` gives, or null with the
// reason. A block of `loop` with a state, host or scheduler exit is left out:
// the program ends before it, as it does before a call, a return or a trap.
std::unique_ptr<LoopProgram> build_loop_program(const nvr::Image& image, const tier2::Region& loop,
                                                const std::function<tier2::BlockForm(std::uint32_t block)>& form,
                                                bool verify, std::string& reason);

// One worker's frame for loop programs and what their code needs. It holds no
// root: whoever runs it keeps the task's own frame as it was until the commit.
class LoopRunner {
public:
    struct Result {
        // The blocks completed, and the block the loop goes on at.
        std::uint64_t blocks = 0;
        std::uint32_t next = 0;
        // Whether it stopped for want of room, and not to leave the loop.
        bool budget = false;
    };

    // The frame, to be filled before `run` and read after it.
    void size(std::size_t slots);
    std::uint64_t* slots() { return slots_.data(); }
    std::uint8_t* flags() { return flags_.data(); }

    // Whether `program` of `loop` may be entered with the frame: its reads
    // are initialized and fit their types, and no float it takes is a NaN
    // other than the canonical one.
    bool admits(const LoopProgram& loop, const Program& program) const;
    // Runs at most `room` blocks from the program's entry.
    Result run(const LoopProgram& loop, const Program& program, const std::uint64_t* constants, std::uint64_t room);

private:
    static std::uint64_t leave(Context* context, std::uint32_t block);
    static std::uint64_t deoptimize(Context* context, std::uint32_t state, std::uint32_t reason);
    static std::uint64_t evaluate(Context* context, std::uint32_t inst, std::uint64_t a, std::uint64_t b);

    std::vector<std::uint64_t> slots_, values_;
    std::vector<std::uint8_t> flags_;
    std::uint32_t block_ = 0;
    Context context_;
};

} // namespace neura::nvm::tier3

#endif
