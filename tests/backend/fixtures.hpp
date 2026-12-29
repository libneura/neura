#pragma once

#include "ir-optimization/support.hpp"
#include "nvm/host.hpp"
#include "nvm/machine.hpp"
#include "nvr/format.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace neura::testing {

// Paths of backend test inputs.
fs::path backend_dir(const Environment& environment);
fs::path program_path(const Environment& environment, std::string_view name);

// The model a hand-assembled fixture must decode to.
nvr::Image hello_model();
// A second fixture with graphs, a call, a selector, state operations, a
// global, a layout, and a source map. Its entry function returns 7.
nvr::Image logic_model();
// An NVR 1.1 image: allocates a list, reads its structural version, and
// traps with reason 5. version_bytes assembles it with the given header minor
// version.
nvr::Image version_model();
std::vector<std::uint8_t> version_bytes(std::uint16_t minor);
std::vector<std::uint8_t> logic_bytes();
// tests/backend/tier/multi-result.nvra, assembled: an NVR 1.7 image whose
// functions return two and three words (the compiler does not emit them yet).
nvr::Image multi_result_image(const Environment& environment);
// tests/backend/tier/aggregates.nvra, assembled and given the lift hints of its
// graphs: an NVR 1.7 image with arrays and lists of aggregate elements. The
// entry's argument count selects a trap case (1 to 4).
nvr::Image aggregate_image(const Environment& environment);
// tests/backend/tier/region-storage.nvra, assembled and given the lift hints of its
// graphs: an NVR 1.7 image with storage regions (the compiler does not emit them yet).
// The entry's argument count selects a trap case (1 to 9).
nvr::Image region_image(const Environment& environment);
// tests/backend/tier/region-tiers.nvra, assembled and given the lift hints of its graphs:
// storage regions in hot loops, recursion and calls that tiers 2 and 3 compile. The entry's
// argument count selects a trap case (1 or 2).
nvr::Image region_tiers_image(const Environment& environment);
// tests/backend/tier/region-tasks.nvra and region-tasks-token.nvra, assembled: three tasks with
// regions of their own, and the variant in which a child uses the root's token.
nvr::Image region_tasks_image(const Environment& environment, bool token_variant = false);
// tests/backend/tier/aggregate-cells.nvra, assembled: the cell accounting of
// aggregate collections (peak 18 cells, 15 at the end).
nvr::Image aggregate_cells_image(const Environment& environment);

// tests/backend/traps/uninitialized-field.nvra, assembled: a forged image
// whose constructor returns before a store, so that a read of the field traps.
nvr::Image uninitialized_field_image(const Environment& environment);

// One image of the corpus that the decompiler tests use.
struct CorpusImage {
    std::string label;
    std::vector<std::uint8_t> bytes;
    // Whether the compiler built it, rather than a hand-assembled fixture.
    bool compiled = false;
    bool optimized = false;
    bool source_map = false;
};

// Every test and example program that has an entry point, built optimized
// and unoptimized, with and without a source map, plus the hand-assembled
// fixtures. Built once per process.
const std::vector<CorpusImage>& image_corpus(const Environment& environment);

// NEURA_TEST_CORPUS_STRIDE=n, a number from 1 to 16, or 1 without it. The
// address sanitizer job sets it: there the tests that take longest over the
// corpus (the decompiler's trace replay and lift claims, and the placement
// tests) take longer than a CI job may run.
std::size_t corpus_stride();

// The corpus for those tests: every image, or with a stride n every n-th
// compiled image and every hand-assembled fixture. A program's four builds
// are neighbours, so a stride that is not a multiple of two takes a different
// build of each program it reaches.
const std::vector<CorpusImage>& sampled_image_corpus(const Environment& environment);

struct Captured {
    nvm::RunResult result;
    std::string output;
    std::vector<nvm::HostRequest> requests;
};

// The corpus needs only console output. Keep a copy of its requests as well
// as the bytes written, so differential tests can compare both boundaries.
class CapturingConsole final : public nvm::HostService {
public:
    explicit CapturingConsole(std::optional<std::size_t> capacity = std::nullopt);
    const nvm::HostSignature& signature() const override;
    nvm::HostCompletion invoke(const nvm::HostRequest& request) override;
    const std::string& output() const { return sink_.contents(); }

    std::vector<nvm::HostRequest> requests;

private:
    nvm::StringSink sink_;
    nvm::ConsoleWriteLine console_;
};

// Runs an image with neura.console.write_line bound to an in-memory sink.
Captured run_captured(const nvr::Image& image, nvm::RunLimits limits = {},
                      std::optional<std::size_t> capacity = std::nullopt,
                      const std::vector<std::string>& arguments = {});

// Lowers and builds a program the way `neura build` does.
nvr::Image build_program(const std::vector<fs::path>& files, const std::vector<fs::path>& roots = {},
                         bool optimize = true);

// `image`, whose blocks that schedule tasks trap, as an image without a
// scheduler and without polls. One of them anywhere in an image gives every run of it native
// code's form for tasks, also a run that starts none.
nvr::Image without_tasks(nvr::Image image);
// That runs of `image` with `cache` entered native code, and that a program of
// the form the image asks for ran: the one for tasks where it has any.
void check_native_form(const nvr::Image& image, nvm::TierCache& cache, const std::string& label);

std::string describe_trap(const nvm::RunResult& result, const nvr::Image& image);

// Calls `run` with `limits` at tier 0, at tier 1 and tier 2 with a tier cache,
// and at tier 2 with Tier 3 machine code formed at every first use (Tier 3's IR
// interpreter where machine code is not available), each with its label.
void at_every_tier(const nvr::Image& image, nvm::RunLimits limits,
                   const std::function<void(const nvm::RunLimits&, const std::string&)>& run);

} // namespace neura::testing
