// A fuzz driver for the C kernels (src/kernels, docs/runtime/Kernels.md), for
// gap 20 of docs/design/MemorySafety031.md. Kernels are trusted to respect the
// lengths they are given, and the capacities and state sizes the generated
// table says: this driver calls every kernel of the table with random and
// boundary arguments in exactly sized allocations, so that a build with
// AddressSanitizer and UndefinedBehaviorSanitizer reports any access past a
// length, a capacity or a state size.
//
// It lays arguments out as Machine::run_kernel does (machine.cpp, "Kernel
// exits"): the binding's roles decide which parameters are arguments, scratch
// or outputs, the buffer formulas give each capacity, and a NEED_CAPACITY
// answer is retried once with the length it asked for. Every buffer is its own
// allocation of exactly the bytes the argument has (a zero length gets an
// allocation of zero bytes, which no access may touch). Each call is made
// twice, the second time with every output and scratch buffer filled with a
// different byte, and the two must agree: status, result, the bytes below an
// output's length, writable views, and state (scratch buffers are not compared). A kernel is pure and writes only
// what it is given, so a difference is a read of uninitialized or foreign
// memory, or nondeterminism. A length that an output may not report and a
// wrong result of a decoder are reported as differences too.
//
// Usage: neura_kernel_fuzz run [--seed N] [--iterations N] [--kernel NAME]
//        neura_kernel_fuzz exponents      (every exponent of a double through the float64 kernels)
//        neura_kernel_fuzz list
// The seed names the whole run: a pure function of it, with no clock.
// Exit status 0 when no difference was found (a sanitizer report ends the
// process by itself), 1 on a difference, 2 on a usage error.

#include "kernel_binding.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace neura::kernels;

class Random {
public:
    explicit Random(std::uint64_t seed) : state_(seed) {}
    std::uint64_t next() {
        std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    std::uint64_t below(std::uint64_t n) { return n == 0 ? 0 : next() % n; }
    bool chance(unsigned in) { return below(in) == 0; }

private:
    std::uint64_t state_;
};

// An allocation of exactly `size` bytes (none for zero), owned by the call.
struct Block {
    explicit Block(std::size_t n = 0) : size(n), data(new std::uint8_t[n]) {}
    std::size_t size;
    std::unique_ptr<std::uint8_t[]> data;
};

// One argument of a call, as the thunk wants it.
struct Argument {
    Kind kind{};
    Role role{};
    alignas(8) unsigned char scalar[8]{};     // a scalar's bytes
    Block block;                              // text, bytes, view, state, scratch or output storage
    neura_bytes view{};                       // {data, len} of a text, bytes or view
    neura_out_bytes out{};                    // an output
    neura_out_bytes* out_pointer = nullptr;
    neura_state state{};
    neura_state* state_pointer = nullptr;
    alignas(8) unsigned char result[8]{};     // a result or error offset
    void* result_pointer = nullptr;
    std::uint64_t length = 0;                 // elements, for the formulas
};

std::size_t element_size(Kind kind) {
    const auto element = element_kind(kind);
    return scalar_width(element) / 8;
}

std::uint64_t scalar_for_formula(Kind kind, const unsigned char* bytes) {
    const auto width = scalar_width(kind) / 8;
    std::uint64_t bits = 0;
    std::memcpy(&bits, bytes, width);
    if (float_kind(kind)) {
        double value = 0;
        if (kind == Kind::F32) {
            float single = 0;
            std::memcpy(&single, bytes, 4);
            value = single;
        } else {
            std::memcpy(&value, bytes, 8);
        }
        if (!(value > 0)) return 0;
        return value >= 18446744073709551615.0 ? UINT64_MAX : static_cast<std::uint64_t>(value);
    }
    if (signed_kind(kind) && ((bits >> (scalar_width(kind) - 1)) & 1U) != 0) return 0;
    return bits;
}

void edge_scalar(Random& random, Kind kind, unsigned char* out) {
    const auto width = scalar_width(kind) / 8;
    std::uint64_t bits = 0;
    if (float_kind(kind)) {
        static const double specials[] = {0.0, -0.0, 1.0, -1.0, 0.5, 1e-300, 1e300, -1e300, 3.0e9, 1.8446744073709552e19,
                                          std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
                                          std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::denorm_min(),
                                          std::numeric_limits<double>::max(), 4096.0, 255.0, 36.0, 37.0, 2.0};
        const double value = random.chance(3) ? specials[random.below(sizeof specials / sizeof *specials)]
                                              : std::ldexp(static_cast<double>(random.next() >> 11) / 9007199254740992.0,
                                                           static_cast<int>(random.below(80)) - 40) *
                                                    (random.chance(2) ? -1 : 1);
        if (kind == Kind::F32) {
            const float single = static_cast<float>(value);
            std::memcpy(out, &single, 4);
        } else {
            std::memcpy(out, &value, 8);
        }
        return;
    }
    static const std::uint64_t edges[] = {0, 1, 2, 3, 7, 8, 9, 10, 15, 16, 35, 36, 37, 63, 64, 65, 127, 128, 255, 256,
                                          1000, 65535, 65536, 0x7fffffffULL, 0x80000000ULL, 0xffffffffULL,
                                          0x7fffffffffffffffULL, 0x8000000000000000ULL, 0xffffffffffffffffULL,
                                          0xfffffffffffffffeULL, 0x7ffffffffffffffeULL};
    switch (random.below(4)) {
    case 0: bits = edges[random.below(sizeof edges / sizeof *edges)]; break;
    case 1: bits = random.below(70); break;
    case 2: bits = static_cast<std::uint64_t>(-static_cast<std::int64_t>(random.below(70))); break;
    default: bits = random.next(); break;
    }
    if (kind == Kind::Bool) bits = bits & 1U;
    std::memcpy(out, &bits, width);
}

// Random valid UTF-8 (a neura_text is valid by contract), with some multi-byte
// scalars and, as a bytes view needs, no restriction when `any`.
void fill_text(Random& random, Block& block, bool any) {
    std::size_t i = 0;
    while (i < block.size) {
        if (any) {
            block.data[i++] = static_cast<std::uint8_t>(random.chance(3) ? random.below(4) * 64 : random.next());
            continue;
        }
        const auto left = block.size - i;
        const auto pick = random.below(10);
        if (pick < 6 || left < 2) {
            static const char alphabet[] = "abcAB 01-+.xyz\n\t";
            block.data[i++] = static_cast<std::uint8_t>(alphabet[random.below(sizeof alphabet - 1)]);
        } else if (pick < 8 || left < 3) {
            block.data[i++] = static_cast<std::uint8_t>(0xC2 + random.below(30));
            block.data[i++] = static_cast<std::uint8_t>(0x80 + random.below(64));
        } else if (left < 4) {
            block.data[i++] = 'e';
        } else {
            block.data[i++] = 0xE2;
            block.data[i++] = static_cast<std::uint8_t>(0x82 + random.below(8));
            block.data[i++] = static_cast<std::uint8_t>(0x80 + random.below(64));
        }
    }
}

// The text encoding `bytes` for one of the decoders, in random letter case
// for hex, and with the alphabet and padding the call asks for in base64.
std::string encoded(Random& random, const std::vector<std::uint8_t>& bytes, bool hex, bool url, bool padded) {
    std::string text;
    if (hex) {
        for (const auto byte : bytes) {
            for (const int shift : {4, 0}) {
                text += (random.chance(2) ? "0123456789abcdef" : "0123456789ABCDEF")[(byte >> shift) & 15];
            }
        }
        return text;
    }
    const std::string alphabet = std::string("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") +
                                 (url ? "-_" : "+/");
    unsigned bits = 0;
    unsigned held = 0;
    for (const auto byte : bytes) {
        bits = bits << 8 | byte;
        for (held += 8; held >= 6; held -= 6) text += alphabet[(bits >> (held - 6)) & 63];
    }
    if (held != 0) text += alphabet[(bits << (6 - held)) & 63];
    while (padded && text.size() % 4 != 0) text += '=';
    return text;
}

std::uint64_t pick_length(Random& random) {
    switch (random.below(8)) {
    case 0: return 0;
    case 1: return 1 + random.below(3);
    case 2: return 64 + random.below(3) - 1;
    case 3: return 256 + random.below(5);
    default: return random.below(48);
    }
}

struct Outcome {
    bool called = false;
    std::vector<std::uint8_t> bytes;  // everything a kernel wrote, concatenated
    neura_status status = NEURA_OK;
    unsigned char returned[8]{};
    // An output length that breaks the rules of neura_kernel.h, or a valid
    // encoding decoded to other bytes.
    bool bad_output = false;
};

const KernelInfo* find_by_name(const char* name) {
    for (const auto& info : kKernels) {
        if (std::strcmp(info.name, name) == 0) return &info;
    }
    return nullptr;
}

constexpr std::uint64_t buffer_limit = 1ULL << 22;

// One call. `second` fills outputs and scratch with another byte. Returns
// false when the arguments were refused as too large.
bool call_once(const KernelInfo& info, const Binding& binding, std::uint64_t seed, std::uint64_t variant,
               bool second, Outcome& outcome) {
    Random random(seed);
    const auto count = info.param_count;
    std::vector<Argument> args(count);
    std::vector<std::uint64_t> values(count, 0);
    std::vector<std::uint64_t> sizes(count, 0);
    const std::uint8_t fill = second ? 0x5A : 0xA5;

    // Arguments first: the formulas see their lengths and values.
    for (std::size_t p = 0; p < count; ++p) {
        auto& a = args[p];
        a.kind = info.params[p];
        a.role = binding.roles[p];
        if (a.role != Role::Argument) continue;
        if (scalar_kind(a.kind)) {
            edge_scalar(random, a.kind, a.scalar);
            values[p] = scalar_for_formula(a.kind, a.scalar);
            continue;
        }
        if (a.kind == Kind::State) continue;  // sized by its formula below
        const auto width = a.kind == Kind::Text || a.kind == Kind::Bytes ? 1 : element_size(a.kind);
        a.length = pick_length(random);
        values[p] = a.length;
        a.block = Block(static_cast<std::size_t>(a.length * width));
        if (a.kind == Kind::Text) fill_text(random, a.block, false);
        else fill_text(random, a.block, true);
    }
    // Random text almost never decodes, so most decoder calls get a valid
    // encoding, whose bytes the result must equal, or one with one byte
    // changed.
    const bool hex = std::strcmp(info.name, "neura.encoding.hex_decode") == 0;
    std::optional<std::vector<std::uint8_t>> decoded;
    if ((hex || std::strcmp(info.name, "neura.encoding.base64_decode") == 0) && !random.chance(4)) {
        decoded.emplace(static_cast<std::size_t>(pick_length(random)));
        for (auto& byte : *decoded) byte = static_cast<std::uint8_t>(random.next());
        auto text = encoded(random, *decoded, hex, !hex && values[1] != 0, !hex && values[2] != 0);
        if (!text.empty() && random.chance(3)) {
            text[random.below(text.size())] = "0fF/g:@G`=+-_~ A"[random.below(16)];
            decoded.reset();
        }
        args[0].length = values[0] = text.size();
        args[0].block = Block(text.size());
        std::copy(text.begin(), text.end(), args[0].block.data.get());
    }
    for (std::size_t i = 0; i < info.buffer_count; ++i) {
        const auto p = info.buffers[i].param;
        sizes[p] = evaluate(info.buffers[i].size, values.data());
        if (sizes[p] > buffer_limit) return false;
    }
    // States: the exact size; valid contents from the family's init kernel, or
    // random bytes (an image can pass any bytes).
    for (std::size_t p = 0; p < count; ++p) {
        auto& a = args[p];
        if (a.kind != Kind::State) continue;
        a.length = sizes[p];
        values[p] = sizes[p];
        a.block = Block(static_cast<std::size_t>(sizes[p]));
        for (std::size_t b = 0; b < a.block.size; ++b) a.block.data[b] = static_cast<std::uint8_t>(random.next());
    }
    if (variant % 2 == 0) {
        // Valid state: run the family's init kernel over it, when there is one.
        for (std::size_t p = 0; p < count; ++p) {
            if (args[p].kind != Kind::State) continue;
            std::string init = info.name;
            const auto cut = init.rfind('_');
            const auto dot = init.rfind('.');
            const auto at = std::max(cut == std::string::npos ? 0 : cut, dot == std::string::npos ? 0 : dot);
            if (at == 0) continue;
            init = init.substr(0, at) + "_init";
            const auto* family = find_by_name(init.c_str());
            if (!family || family == &info || family->param_count != 1 || family->params[0] != Kind::State) continue;
            neura_state record{args[p].block.data.get(), args[p].block.size};
            neura_state* pointer = &record;
            void* init_args[1] = {&pointer};
            alignas(8) unsigned char returned[8]{};
            family->thunk(init_args, returned);
        }
    }

    for (std::size_t p = 0; p < count; ++p) {
        auto& a = args[p];
        if (a.role == Role::Scratch) {
            a.block = Block(static_cast<std::size_t>(sizes[p] * element_size(a.kind)));
            std::memset(a.block.data.get(), fill, a.block.size);
            a.length = sizes[p];
        } else if (a.role == Role::Output && (a.kind == Kind::OutText || a.kind == Kind::OutBytes)) {
            // Sometimes smaller than the formula says, to exercise the retry.
            auto capacity = sizes[p];
            if (variant % 5 == 1 && capacity > 0) capacity = random.below(capacity);
            a.block = Block(static_cast<std::size_t>(capacity));
            std::memset(a.block.data.get(), fill, a.block.size);
            a.out = neura_out_bytes{a.block.data.get(), 0, capacity};
        } else if (a.role == Role::Output || a.role == Role::ErrorOffset) {
            std::memset(a.result, second ? 0x33 : 0xCC, sizeof a.result);
        }
    }

    auto wire = [&](std::vector<void*>& pointers) {
        pointers.assign(count, nullptr);
        for (std::size_t p = 0; p < count; ++p) {
            auto& a = args[p];
            if (a.role == Role::Argument && scalar_kind(a.kind)) {
                pointers[p] = a.scalar;
            } else if (a.role == Role::Argument && a.kind == Kind::State) {
                a.state = neura_state{a.block.data.get(), a.block.size};
                a.state_pointer = &a.state;
                pointers[p] = &a.state_pointer;
            } else if (a.role == Role::Argument || a.role == Role::Scratch) {
                a.view = neura_bytes{a.block.data.get(), a.length};
                pointers[p] = &a.view;
            } else if (a.kind == Kind::OutText || a.kind == Kind::OutBytes) {
                a.out_pointer = &a.out;
                pointers[p] = &a.out_pointer;
            } else {
                a.result_pointer = a.result;
                pointers[p] = &a.result_pointer;
            }
        }
    };
    std::vector<void*> pointers;
    wire(pointers);
    alignas(8) unsigned char returned[8]{};
    neura_status status = NEURA_OK;
    bool retried = false;
    for (int attempt = 0;; ++attempt) {
        info.thunk(pointers.data(), returned);
        if (info.result != Kind::Status) break;
        std::memcpy(&status, returned, sizeof status);
        if (status != NEURA_NEED_CAPACITY || attempt == 1 || binding.value_param == Binding::none) break;
        auto& a = args[binding.value_param];
        if (a.kind != Kind::OutText && a.kind != Kind::OutBytes) break;
        if (a.out.len <= a.out.cap) break;
        if (a.out.len > buffer_limit) return false;
        const auto wanted = a.out.len;
        a.block = Block(static_cast<std::size_t>(wanted));
        std::memset(a.block.data.get(), fill, a.block.size);
        a.out = neura_out_bytes{a.block.data.get(), 0, wanted};
        retried = true;
    }
    if (info.result == Kind::Status) std::memcpy(&outcome.status, returned, sizeof outcome.status);
    std::memcpy(outcome.returned, returned, sizeof returned);
    outcome.called = true;

    // What the kernel produced: outputs below their length, result slots,
    // writable views, scratch, states.
    for (std::size_t p = 0; p < count; ++p) {
        auto& a = args[p];
        auto keep = [&](const void* data, std::size_t n) {
            const auto* b = static_cast<const std::uint8_t*>(data);
            outcome.bytes.insert(outcome.bytes.end(), b, b + n);
        };
        if (a.kind == Kind::OutText || a.kind == Kind::OutBytes) {
            const auto n = static_cast<std::size_t>(std::min(a.out.len, a.out.cap));
            keep(&a.out.len, sizeof a.out.len);
            // The runtime reads as many bytes as the kernel reports, so a
            // success reports no more than there is room for, too little room
            // reports more, and a failure leaves the length at zero.
            const auto answer = info.result == Kind::Status ? outcome.status : NEURA_OK;
            // The length it asked for is the exact one.
            const bool length_holds = answer == NEURA_OK ? (retried ? a.out.len == a.out.cap : a.out.len <= a.out.cap)
                                      : answer == NEURA_NEED_CAPACITY ? a.out.len > a.out.cap
                                                                      : a.out.len == 0;
            if (!length_holds) outcome.bad_output = true;
            if (decoded && (answer != NEURA_OK || n != decoded->size() ||
                            !std::equal(decoded->begin(), decoded->end(), a.block.data.get()))) {
                outcome.bad_output = true;
            }
            if (info.result != Kind::Status || outcome.status == NEURA_OK) keep(a.block.data.get(), n);
        } else if (a.role == Role::ErrorOffset) {
            // Read by the runtime only for an error status (an NEURA_ERR_*).
            if (outcome.status >= NEURA_ERR_INVALID_START_BYTE && outcome.status < NEURA_TRAP_OFFSET_OUT_OF_RANGE)
                keep(a.result, sizeof a.result);
        } else if (a.role == Role::Output) {
            // A result slot a failing kernel did not write is not compared.
            if (outcome.status == NEURA_OK || info.result != Kind::Status) keep(a.result, sizeof a.result);
        } else if (a.role == Role::Argument && (a.kind == Kind::State || mut_kind(a.kind))) {
            // Scratch is not compared: what a kernel leaves in it is unspecified.
            keep(a.block.data.get(), a.block.size);
        }
    }
    return true;
}

int run(const std::vector<std::string>& only, std::uint64_t seed, std::uint64_t iterations) {
    std::map<std::string, std::uint64_t> calls;
    std::map<std::string, std::uint64_t> refused;
    std::map<std::string, std::uint64_t> statuses;
    std::uint64_t differences = 0;
    for (const auto& info : kKernels) {
        if (!only.empty() && std::find(only.begin(), only.end(), info.name) == only.end()) continue;
        const auto binding = plan_binding(info);
        if (binding.problem) {
            std::cout << "skipped " << info.name << ": " << binding.problem << '\n';
            continue;
        }
        Random choose(seed ^ std::hash<std::string>{}(info.name));
        for (std::uint64_t i = 0; i < iterations; ++i) {
            const auto call_seed = choose.next();
            Outcome first;
            Outcome second;
            if (!call_once(info, binding, call_seed, i, false, first)) {
                ++refused[info.name];
                continue;
            }
            call_once(info, binding, call_seed, i, true, second);
            ++calls[info.name];
            ++statuses[std::string(info.name) + " status " + std::to_string(first.status)];
            const bool same = !first.bad_output && !second.bad_output && first.bytes == second.bytes && first.status == second.status &&
                              (info.result == Kind::Status || std::memcmp(first.returned, second.returned, 8) == 0);
            if (!same) {
                ++differences;
                if (differences <= 20) {
                    std::cout << "DIFFERENCE " << info.name << " seed " << call_seed << " iteration " << i
                              << ": status " << first.status << "/" << second.status << ", " << first.bytes.size() << "/"
                              << second.bytes.size() << " bytes\n";
                }
            }
        }
    }
    std::uint64_t total = 0;
    for (const auto& [name, n] : calls) total += n;
    std::uint64_t refusals = 0;
    for (const auto& [name, n] : refused) refusals += n;
    std::cout << "seed " << seed << ": " << calls.size() << " kernels, " << total << " calls (each twice), " << refusals
              << " refused as larger than 4 MiB, " << differences << " differences\n";
    for (const auto& [what, n] : statuses) std::cout << "  " << what << ": " << n << '\n';
    return differences == 0 ? 0 : 1;
}

// Every float64 kernel (the math functions) with every biased exponent of a
// double, from 0 (zero and the denormals) to 2047 (infinities and NaNs), and
// for each exponent the extreme mantissas and a few between, with both signs.
// fdlibm's argument reduction for sin, cos and tan (neura_math.c, the port of
// __kernel_rem_pio2) indexes fixed arrays by values derived from the
// argument's exponent, a finite domain, so this is the whole domain of those
// indices, not a sample. A two-argument kernel takes the swept value as each
// argument in turn, the other from a few fixed values. Under ASan and UBSan an
// index out of an array is reported; the result is also required to be the
// same when called again (a kernel is pure).
int sweep_exponents() {
    static const std::uint64_t mantissas[] = {0x0000000000000ULL, 0x0000000000001ULL, 0x0000000000002ULL,
                                              0x8000000000000ULL, 0x7FFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFULL,
                                              0xFFFFFFFFFFFFEULL, 0x5555555555555ULL, 0xAAAAAAAAAAAAAULL,
                                              0x921FB54442D18ULL /* the mantissa of pi */, 0x0000100000000ULL};
    static const double others[] = {0.0, 1.0, 0.5, -3.0, 1e10, 3.141592653589793, 1e-300};
    std::uint64_t calls = 0;
    std::uint64_t kernels = 0;
    std::uint64_t differences = 0;
    std::string names;
    for (const auto& info : kKernels) {
        if (info.result != Kind::F64 || info.param_count == 0 || info.param_count > 2) continue;
        bool all_float = true;
        for (std::size_t p = 0; p < info.param_count; ++p) all_float = all_float && info.params[p] == Kind::F64;
        if (!all_float) continue;
        ++kernels;
        names += std::string(names.empty() ? "" : ", ") + info.name;
        for (std::uint64_t exponent = 0; exponent < 2048; ++exponent) {
            for (const auto mantissa : mantissas) {
                for (const std::uint64_t sign : {0ULL, 1ULL}) {
                    const std::uint64_t bits = sign << 63 | exponent << 52 | mantissa;
                    double swept;
                    std::memcpy(&swept, &bits, sizeof swept);
                    for (std::size_t position = 0; position < info.param_count; ++position) {
                        for (const double other : others) {
                            double values[2] = {other, other};
                            values[position] = swept;
                            void* arguments[2] = {&values[0], &values[1]};
                            alignas(8) unsigned char first[8]{};
                            alignas(8) unsigned char second[8]{};
                            info.thunk(arguments, first);
                            info.thunk(arguments, second);
                            ++calls;
                            if (std::memcmp(first, second, 8) != 0) ++differences;
                            if (info.param_count == 1) break;
                        }
                    }
                }
            }
        }
    }
    std::cout << "exponent sweep: " << kernels << " float64 kernels, 2048 exponents x " << sizeof mantissas / sizeof *mantissas
              << " mantissas x 2 signs, " << calls << " calls, " << differences << " differences\n  kernels: " << names << "\n";
    return differences == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::string(argv[1]) == "exponents") return sweep_exponents();
    if (argc >= 2 && std::string(argv[1]) == "list") {
        for (const auto& info : kKernels) std::cout << info.name << " v" << info.version << '\n';
        return 0;
    }
    if (argc < 2 || std::string(argv[1]) != "run") {
        std::cerr << "usage: neura_kernel_fuzz run [--seed N] [--iterations N] [--kernel NAME] | list\n";
        return 2;
    }
    std::uint64_t seed = 1;
    std::uint64_t iterations = 1000;
    std::vector<std::string> only;
    for (int i = 2; i < argc; ++i) {
        const std::string option = argv[i];
        if (i + 1 >= argc) {
            std::cerr << "missing value for " << option << '\n';
            return 2;
        }
        if (option == "--seed") seed = std::strtoull(argv[++i], nullptr, 10);
        else if (option == "--iterations") iterations = std::strtoull(argv[++i], nullptr, 10);
        else if (option == "--kernel") only.push_back(argv[++i]);
        else {
            std::cerr << "unknown option " << option << '\n';
            return 2;
        }
    }
    return run(only, seed, iterations);
}
