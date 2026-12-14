#pragma once

#include "resident_receipt_table.hpp"
#include "resident_spawn_authority.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

namespace neura::nvm {

// Concrete, SDK-fixture-only implementation. The runtime uses the private
// authority interface, so the conservative codec is not part of its ABI.
class ResidentVmSpawnReplay final : public ResidentSpawnAuthority {
public:
    enum class Stop { None, AfterSpawnGrant, AfterReturnPreparation };
    ResidentVmSpawnReplay(std::span<const std::uint8_t> binary, bool argument, std::size_t records,
                          Stop stop = Stop::None)
        : image_(load(binary)), manifest_(identity(binary, argument)), argument_(argument),
          records_(records), stop_(stop) {
        if (records_ > 4) fail("unsupported resident VM capture capacity");
    }
    ResidentVmSpawnReplay(std::span<const std::uint8_t> binary, bool argument, std::span<const std::uint8_t> archive)
        : image_(load(binary)), manifest_(identity(binary, argument)), argument_(argument),
          records_(4), stop_(Stop::None),
          admitted_(parallel_trace::ResidentReceiptTable::admit_archive(archive, manifest_, records_, 1)) {}

    const nvr::Image& image() const noexcept { return image_; }
    const parallel_trace::Manifest& manifest() const noexcept { return manifest_; }
    const std::optional<ResidentSpawnCut>& last_cut() const noexcept { return cut_; }
    std::uint64_t incarnation() const noexcept { return incarnation_; }
    std::vector<std::uint8_t> encode() const {
        if (!table_ || failed_) throw parallel_trace::InvalidCapture("resident VM replay has no sealed archive");
        return table_->encode();
    }

    void attach(const nvr::Image& image, std::span<const std::string> args) override {
        if (attached_ || failed_ || &image != &image_ || args.size() != (argument_ ? 1u : 0u) ||
            (!args.empty() && args.front() != "offset"))
            fail("resident replay requires its owned image and exact input");
        attached_ = true;
    }
    std::uint32_t expected_seed() const noexcept override { return argument_ ? 7 : 5; }

    void start(std::uint64_t incarnation) override {
        if (!attached_ || failed_ || table_ || !incarnation) fail("invalid resident replay start");
        incarnation_ = incarnation;
        if (admitted_) table_.emplace(std::move(*admitted_), incarnation_);
        else table_.emplace(manifest_, records_, 1, incarnation_);
    }

    void prepare_spawn(std::uint64_t scope, std::uint64_t tick, std::uint32_t function,
                       std::uint32_t block, std::uint32_t target, ResidentSpawnCut cut) override {
        cut_ = cut;
        if (!table_ || lease_ || cut.next != 1 || cut.live != 1 || cut.child_scope || cut.submitted != 1 ||
            cut.owning_claim || cut.strict_parent_wait)
            fail("unexpected resident VM issue authority");
        lease_ = table_->prepare_issue({0, scope, 1, tick, function, block, target, 1, true},
                                       {0, scope, 1, true, true});
    }
    bool grant_native_issue() const noexcept override { return stop_ != Stop::AfterSpawnGrant; }
    void publish_spawn(const ParallelWorkers::Task& accepted) override { table_->publish_issue(*lease_, accepted); }

    void prepare_return(std::uint64_t tick, std::uint32_t result, ParallelWorkers& workers,
                        const ParallelWorkers::Claim& claim, ResidentSpawnCut cut) override {
        cut_ = cut;
        if (!lease_ || cut.live != 2 || cut.child_scope != 1 || cut.parent_wait != 1 || !cut.strict_parent_wait ||
            cut.owning_claim != 1 || cut.frame_count != 1 || cut.regions || cut.submitted != 2 || cut.retired)
            fail("unexpected resident VM terminal authority");
        table_->prepare_terminal(*lease_, {1, tick, result}, workers, 0, claim);
        if (stop_ == Stop::AfterReturnPreparation) fail("abandoned authorized resident terminal");
    }
    void publish_return() override {
        table_->publish_terminal(*lease_, true); // After the exact native and canonical terminal succeeded.
        lease_.reset();
    }

    void finish(std::uint32_t status) override {
        if (!table_ || lease_) fail("resident replay has undelivered authority");
        try { table_->finish(status); }
        catch (...) { abandon(); throw; }
    }
    void abandon() noexcept override {
        failed_ = true;
        if (table_) table_->abandon();
    }
    bool failed() const noexcept override { return failed_; }

private:
    static nvr::Image load(std::span<const std::uint8_t> bytes) {
        if (bytes.size() > (1u << 20)) throw parallel_trace::InvalidCapture("oversized resident replay image");
        auto image = nvr::load(bytes);
        using S = nvr::SchedulerOp;
        unsigned spawn = 0, join = 0;
        for (const auto& fn : image.functions) for (const auto& block : fn.blocks) for (const auto& exit : block.exits) {
            if (exit.kind != nvr::ExitKind::Scheduler) continue;
            switch (exit.scheduler) {
            case S::Spawn: ++spawn; break;
            case S::Join: ++join; break;
            case S::ScopeEnter:
            case S::ScopeExit:
                if (exit.arguments.empty()) break;
                [[fallthrough]];
            default:
                throw parallel_trace::InvalidCapture("unrepresented resident replay scheduler action");
            }
        }
        if (spawn != 1 || join != 1 || !image.imports.empty() || !image.callbacks.empty() || image.native_library)
            throw parallel_trace::InvalidCapture("unsupported resident replay image");
        return image;
    }

    static parallel_trace::Manifest identity(std::span<const std::uint8_t> bytes, bool input) {
        util::Sha256 hash;
        hash.update("Resident VM spawn/i32 terminal protocol 1; W1 Tier0 JIT off q1 tasks2 steps100000 default heap/frame caps");
        hash.update(std::array{static_cast<std::uint8_t>(input)});
        if (input) hash.update("offset");
        hash.update(bytes);
        return hash.finish();
    }
    [[noreturn]] void fail(const char* reason) {
        abandon();
        throw parallel_trace::InvalidCapture(reason);
    }

    const nvr::Image image_;
    const parallel_trace::Manifest manifest_;
    const bool argument_;
    const std::size_t records_;
    const Stop stop_;
    std::optional<parallel_trace::ResidentReceiptTable::AdmittedArchive> admitted_;
    std::optional<parallel_trace::ResidentReceiptTable> table_;
    std::optional<parallel_trace::ResidentReceiptTable::Lease> lease_;
    std::optional<ResidentSpawnCut> cut_;
    std::uint64_t incarnation_ = 0;
    bool attached_ = false, failed_ = false;
};

} // namespace neura::nvm
