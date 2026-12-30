#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace neura::nvm::tier3 {
struct Function;
}

namespace neura::jit::native {

// The code generator of tier 3 (docs/runtime/NVM.md, "Execution tiers"):
// the IR of a native program (src/nvm/tier3.hpp) lowered to machine IR on
// virtual registers (tier3_lower.cpp), allocated by the linear-scan
// allocator (regalloc.hpp), and emitted with the x86-64 encoder (x64.hpp,
// tier3_emit.cpp). The code does, op for op, what the IR interpreter
// (src/nvm/tier3_interp.cpp) does, through the helpers of
// nvm::tier3::NativeHelpers where that runs reference code.
//
// - Registers: r13 holds the context (nvm::tier3::Context), r12 the block
//   counter C, r15 the slots of the innermost frame (reloaded after every
//   helper and native call), r11 and xmm15 are scratch; rax, rcx, rdx, rbx,
//   rbp, rsi, rdi, r8-r10 and r14 are allocated.
// - Each IR entry's code is a native function: it takes the context in r13,
//   C in r12 and the frame in r15, and returns an nvm::tier3::Outcome in ecx,
//   with a returned value in rax and C in r12. A native call enters the
//   callee's entry 0 this way; any outcome but Return ends the caller too.
// - The trampoline is what the executor calls, as void(Context*, const void*
//   entry): it saves the callee-saved registers, enters the entry, and stores
//   the outcome in the context.
// - The code of an entry into the middle of a loop or at a loop head is a
//   unit of its own (the allocator takes only loops entered at their head),
//   made the first time a run enters there and loaded on its own: most such
//   entries are never entered, as calls between native programs continue in
//   the caller's code.
// - Every check jumps to a stub that stores the values its frame state names
//   into the context's value array and calls the deoptimization helper.
//
// The bytes depend only on the IR and the processor's features below: the
// same function gives the same code on the same machine. What the code does
// is the same on every one.

// Instructions beyond x86-64's baseline that the code may use, when the
// processor has them. NEURA_TIER3_CPU=baseline uses none.
struct Features {
    bool bmi = false;  // BMI1 and BMI2: andn, rorx
    bool ssse3 = false;  // SSSE3: pmaddubsw, in the hash of a text
    bool avx = false;  // AVX, enabled by the system: scalar floats with three operands
};
const Features& features();

struct Code {
    std::vector<std::uint8_t> bytes;
    // The offset of each IR entry's code (Function::entries order), or
    // `lazy`, and of the trampoline.
    std::vector<std::uint32_t> entries;
    std::uint32_t trampoline = 0;
    // The stack frame of one activation, in bytes.
    std::uint32_t frame_bytes = 0;
    // An estimate of the time a run spends in the code: its instructions and
    // the allocator's moves, each loop counted as eight turns. It depends
    // only on the IR and compares two codes of the same entry.
    std::uint64_t cost = 0;
    // The runs of appends whose checks and counts are made once.
    std::uint32_t append_runs = 0;
    // Of those, runs that store the bytes of one word in a single move.
    std::uint32_t packed_append_runs = 0;
    // The branches with no way on to the next block whose conditional jump is
    // the one that goes back, into a loop.
    std::uint32_t back_branches = 0;
    // The texts of the joins of more than four texts made inline.
    std::uint32_t long_join_texts = 0;
};

// Optional Linux perf map and jitdump for a successfully loaded unit.
void profile(const nvm::tier3::Function& ir, std::uint32_t entry, const char* kind,
             const std::uint8_t* address, const Code& code) noexcept;

struct Generated {
    Code code;
    // Why there is no code: the lowering refused the IR, the allocator
    // rejected it, the code is over 1 MiB, or the frame over 2 KiB.
    std::string failure;
};

inline constexpr std::size_t max_code_bytes = std::size_t{1} << 20;
inline constexpr std::uint32_t max_frame_bytes = 2048;

// Whether this build generates tier-3 code: x86-64 Linux.
bool supported();

// The code of `function`'s entry 0 (tier3_lower.hpp, entry_units) and the
// trampoline; every other entry is `lazy`: its code, which is the code its
// entry reaches, is made by generate_entry when a run first enters there. With `verify`, the register
// allocation is checked (mir::check), and a failure aborts the process with
// the checker's report.
Generated generate(const nvm::tier3::Function& function, bool verify);
// Tests: how many register allocations this process has checked. The code is
// the same with and without the check.
std::uint64_t allocations_verified_for_testing();

// The trampoline alone, for a program whose entries are all made later.
Generated generate_trampoline();

// The code of a `lazy` entry of `function`, at offset `entries[entry]`; no
// trampoline (the one generate made enters it).
Generated generate_entry(const nvm::tier3::Function& function, std::uint32_t entry, bool verify);

} // namespace neura::jit::native
