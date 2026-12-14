#pragma once

#include "parallel_trace.hpp"
#include "resident_fifo_authority.hpp"

#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>

namespace neura::nvm {

// Strict private FIFO replay error. The payload never becomes a guest trap.
class ResidentFifoRejected final : public parallel_trace::InvalidCapture {
public:
    enum class Reason { Incomplete, Mismatch };
    ResidentFifoRejected(Reason reason, const char* detail)
        : InvalidCapture(detail), reason_(reason) {}
    Reason reason() const noexcept { return reason_; }

private:
    Reason reason_;
};

// Only trusted internal callers construct this closed-profile adapter.
// The v5 envelope itself is unchanged: private shared phases are admitted
// only under this profile's manifest and the exact owned image and input.
class ResidentFifoTranscript final : public ResidentFifoAuthority {
public:
    enum class Phase : std::uint8_t { Selected = 224, Block, Completed, Trapped };
    enum class Policy : std::uint8_t { Cohort, NumericAdoption };
    static constexpr std::size_t max_records = 8192;

    ResidentFifoTranscript(std::span<const std::uint8_t> media, std::vector<std::string> arguments,
                           std::size_t capacity, Policy policy = Policy::Cohort)
        : policy_(policy), manifest_(identity(media, arguments, policy)), image_(load(media, policy)),
          arguments_(std::move(arguments)), journal_(std::in_place, manifest_, checked_capacity(capacity)) {}
    ResidentFifoTranscript(std::span<const std::uint8_t> media, std::vector<std::string> arguments,
                           std::span<const std::uint8_t> bytes, Policy policy = Policy::Cohort)
        : policy_(policy), manifest_(identity(media, arguments, policy)),
          image_(load_bound(media, policy, manifest_, bytes)), arguments_(std::move(arguments)) {
        admit_archive(parallel_trace::decode(bytes, manifest_, max_records));
        gate_.emplace(bytes, manifest_, max_records);
    }

    const nvr::Image& image() const noexcept { return image_; }
    const parallel_trace::Manifest& manifest() const noexcept { return manifest_; }
    std::uint64_t incarnation() const noexcept { return incarnation_; }
    const std::optional<ResidentFifoSite>& third_poll() const noexcept { return third_poll_; }
    const std::optional<ResidentFifoSite>& middle_trap() const noexcept { return middle_trap_; }
    const std::optional<ResidentFifoSite>& last_cut() const noexcept { return cut_; }
    const std::optional<Phase>& last_phase() const noexcept { return phase_; }
    std::size_t committed() const noexcept { return committed_; }
    struct AdoptedWave {
        ResidentFifoSite a;
        std::array<ResidentFifoSite, 2> b;
    };
    const std::optional<AdoptedWave>& confirmed_adoption() const noexcept { return confirmed_adoption_; }
    const std::optional<ResidentFifoSite>& first_adoption_offer() const noexcept { return first_adoption_offer_; }
    std::size_t cancelled_adoption_offers() const noexcept { return cancelled_adoption_offers_; }
    bool numeric_adoption() const noexcept override { return policy_ == Policy::NumericAdoption; }

    void reserve_adoption(const ResidentFifoSite& site) override {
        set_cut(site, Phase::Block);
        if (!numeric_adoption() || !recording() || pending_ || admission_ || !site.task)
            fail(Reason::Incomplete, "invalid adopted A journal admission");
        if (!first_adoption_offer_) first_adoption_offer_ = site;
        auto granted = journal_->reserve();
        if (!granted) fail(Reason::Incomplete, "FIFO journal exhausted before adopting A");
        adoption_credit_.emplace(std::move(*granted));
        admission_ = site;
    }

    void cancel_adoption(const ResidentFifoSite& site) noexcept override {
        if (!admission_) return; // Consumed by exact begin, or cleared by abandon.
        if (*admission_ != site || !adoption_credit_) std::terminate();
        admission_.reset();
        adoption_credit_.reset();
        ++cancelled_adoption_offers_;
    }

    void refuse_unavailable_adoption_effect() override {
        fail(recording() ? Reason::Incomplete : Reason::Mismatch,
             "unsupported actual operation in adopted numeric FIFO");
    }

    bool recording() const noexcept override { return journal_.has_value(); }
    bool failed() const noexcept override { return rejected_; }
    bool complete() const noexcept { return complete_; }
    const std::optional<ResidentFifoAbortedWave>& abandoned_wave() const noexcept { return abandoned_wave_; }

    std::vector<std::uint8_t> encode() const {
        if (!journal_ || !complete_ || rejected_)
            throw ResidentFifoRejected(ResidentFifoRejected::Reason::Incomplete, "FIFO capture is not sealed");
        return journal_->encode();
    }

    void attach(const nvr::Image& image, std::span<const std::string> args) override {
        if (attached_ || rejected_ || &image != &image_ || !std::ranges::equal(args, arguments_))
            fail(Reason::Mismatch, "FIFO replay requires its exact owned image and input");
        attached_ = true;
    }

    void start(std::uint64_t coordinator) override {
        if (!attached_ || !coordinator || incarnation_)
            fail(Reason::Incomplete, "FIFO transcript has no fresh coordinator");
        incarnation_ = coordinator;
    }

    void select(const ResidentFifoSite& site, std::uint64_t scope, std::uint64_t ready) override {
        set_cut(site, Phase::Selected);
        if (!ready || pending_) fail(Reason::Incomplete, "FIFO selection with unfinished block");
        single({site.task, pc(site), site.tick, scope, site.step, ready, Kind::shared, tag(Phase::Selected)});
    }

    void begin(const ResidentFifoSite& site) override {
        set_cut(site, Phase::Block);
        if (pending_) fail(Reason::Incomplete, "FIFO block charge with unfinished predecessor");
        const auto expected = key(operation(site, 0, 0));
        if (gate_) {
            const auto next = gate_->inspect();
            if (next.status != parallel_trace::GateStatus::ready || next.expected != expected)
                fail(Reason::Mismatch, "FIFO block identity before logical charge");
        } else if (admission_) {
            if (*admission_ != site || !adoption_credit_)
                fail(Reason::Incomplete, "adopted row does not own its exact reserved block credit");
            block_credit_.emplace(std::move(*adoption_credit_));
            adoption_credit_.reset();
            admission_.reset();
        } else {
            auto ticket = journal_->reserve();
            if (!ticket) fail(Reason::Incomplete, "FIFO journal capacity before logical block charge");
            block_credit_.emplace(std::move(*ticket));
        }
        pending_ = site;
    }

    void native_proof(const ResidentFifoSite& site, NativeProof proof) noexcept override {
        const bool adopted = proof == NativeProof::adopted_poll || proof == NativeProof::adopted_peer;
        if (!recording() || !pending_ || *pending_ != site || native_ || adopted != numeric_adoption())
            std::terminate();
        native_ = proof;
    }

    void commit(std::uint64_t selected, std::span<const std::int64_t> wires, std::uint64_t failed_node) override {
        if (!pending_) fail(Reason::Incomplete, "FIFO block has no prepared identity");
        const auto fault = selected == UINT64_MAX;
        if (native_ == NativeProof::adopted_poll || native_ == NativeProof::adopted_peer) {
            const auto index = static_cast<std::uint32_t>(selected);
            const auto& block = image_.functions[pending_->function].blocks[pending_->block];
            if (fault || (selected >> 32) != static_cast<unsigned>(nvr::ExitKind::Continue) ||
                index >= block.exits.size() || block.exits[index].kind != nvr::ExitKind::Continue ||
                block.exits[index].poll != (native_ == NativeProof::adopted_poll))
                fail(Reason::Incomplete, "invalid native adoption proof for canonical block");
        }
        util::Sha256 hash;
        if (!fault) for (const auto lane : wires) append(hash, static_cast<std::uint64_t>(lane));
        const auto row = operation(*pending_, selected, fault ? failed_node : reduce(hash));
        if (gate_) expect(row);
        else {
            if (!block_credit_ || !block_credit_->commit([&]() noexcept { return row; }))
                fail(Reason::Incomplete, "FIFO journal lost its reserved block");
            block_credit_.reset();
        }
        if (native_ == NativeProof::third_poll) third_poll_ = pending_;
        if (native_ == NativeProof::middle_trap) middle_trap_ = pending_;
        if (native_ == NativeProof::adopted_poll) {
            adopted_a_ = pending_;
            adopted_b_.reset();
        } else if (native_ == NativeProof::adopted_peer) {
            if (!adopted_a_ || adopted_a_->task == pending_->task || pending_->tick != adopted_a_->tick + 1)
                std::terminate();
            if (!adopted_b_) {
                if (pending_->step != adopted_a_->step + 1) std::terminate();
                adopted_b_ = pending_;
            } else {
                if (adopted_b_->task != pending_->task || pending_->step != adopted_b_->step + 1)
                    std::terminate();
                if (!confirmed_adoption_) confirmed_adoption_ = AdoptedWave{*adopted_a_, {*adopted_b_, *pending_}};
                adopted_a_.reset();
                adopted_b_.reset();
            }
        }
        native_.reset();
        last_block_ = pending_;
        pending_.reset();
        ++committed_;
    }

    void terminal(const ResidentFifoSite& site, bool trapped, std::uint64_t code,
                  std::uint64_t result, const std::string& detail) override {
        const auto phase = trapped ? Phase::Trapped : Phase::Completed;
        set_cut(site, phase);
        if (pending_) fail(recording() ? Reason::Incomplete : Reason::Mismatch,
                           "FIFO terminal crossed an uncommitted block");
        if (numeric_adoption()) {
            if (trapped || (recording() && !confirmed_adoption_))
                fail(recording() ? Reason::Incomplete : Reason::Mismatch,
                     "adopted FIFO requires a completed run and genuine A and two B rows for capture");
        } else if (recording() && ((trapped && middle_trap_ != site) || (!trapped && !third_poll_))) {
            fail(Reason::Incomplete, "FIFO capture lacks the required actual multiworker terminal witness");
        }
        if (trapped) {
            util::Sha256 hash;
            hash.update(detail);
            result = reduce(hash);
        }
        single({site.task, pc(site), site.step, site.tick, code, result, Kind::shared, tag(phase)});
        // Refuse a malformed terminal footer before exposing actual terminal
        // state. Capture seals only after the VM reports successful teardown.
        if (gate_ && gate_->finish(0).status != parallel_trace::GateStatus::complete)
            fail(Reason::Mismatch, "FIFO archive footer did not match the actual terminal");
        terminal_ = true;
    }

    void finished() override {
        if (rejected_ || !terminal_ || complete_ || (journal_ && !journal_->finish(0)))
            fail(Reason::Incomplete, "FIFO VM did not settle its pending terminal");
        complete_ = true;
    }

    void restored_unspent(const ResidentFifoAbortedWave& pulse) noexcept override {
        if (!recording() || !rejected_ || abandoned_wave_ || !pulse.restored || pulse.restored > 2)
            std::terminate();
        // The physical cut must name the *same* last block this journal
        // authorized: a prior wave's evidence cannot qualify this refusal.
        if (pulse.accepted_poll && last_block_ == pulse.accepted_poll) abandoned_wave_ = pulse;
    }

    void abandon() noexcept override {
        if (complete_ || rejected_) return;
        rejected_ = true;
        if (journal_) journal_->mark_incomplete();
        block_credit_.reset();
        adoption_credit_.reset();
        admission_.reset();
    }

private:
    using Reason = ResidentFifoRejected::Reason;
    using Kind = parallel_trace::Kind;
    using Operation = parallel_trace::Operation;

    static std::size_t checked_capacity(std::size_t capacity) {
        if (capacity > max_records) throw parallel_trace::InvalidCapture("FIFO capture capacity exceeds profile limit");
        return capacity;
    }
    static nvr::Image load_bound(std::span<const std::uint8_t> media, Policy policy,
                                 const parallel_trace::Manifest& manifest, std::span<const std::uint8_t> bytes) {
        // A foreign, truncated or unsealed new-profile archive cannot
        // reach image parsing or any actual Execution/guest argv.
        if (policy == Policy::NumericAdoption) (void)parallel_trace::decode(bytes, manifest, max_records);
        return load(media, policy);
    }
    static nvr::Image load(std::span<const std::uint8_t> media, Policy policy) {
        if (media.size() > (2U << 20)) throw parallel_trace::InvalidCapture("oversized FIFO image");
        auto image = nvr::load(media);
        if (!image.transferable_layouts || !image.imports.empty() || !image.callbacks.empty() || image.native_library)
            throw parallel_trace::InvalidCapture("FIFO transcript cannot bind foreign effects");
        if (policy == Policy::NumericAdoption) {
            for (const auto& fn : image.functions) {
                if (fn.max_steps) throw parallel_trace::InvalidCapture("adopted FIFO cannot bind call budgets");
                for (const auto& block : fn.blocks) for (const auto& exit : block.exits)
                    // PairControls includes latent cancellation and
                    // standard-library message-trap code. The active VM
                    // rejects either selected exit before commitment.
                    if (!admissible_numeric_exit(exit) && exit.kind != nvr::ExitKind::MessageTrap &&
                        !(exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::ScopeCancel))
                        throw parallel_trace::InvalidCapture("adopted FIFO image contains unsupported operation");
            }
        }
        return image;
    }
    static void append(util::Sha256& hash, std::uint64_t value) {
        std::array<std::uint8_t, 8> bytes{};
        for (auto& byte : bytes) { byte = static_cast<std::uint8_t>(value); value >>= 8; }
        hash.update(bytes);
    }
    static std::uint64_t reduce(util::Sha256& hash) {
        const auto bytes = hash.finish();
        std::uint64_t value = 0;
        for (unsigned i = 0; i < 8; ++i) value |= std::uint64_t(bytes[i]) << (8 * i);
        return value;
    }
    static parallel_trace::Manifest identity(std::span<const std::uint8_t> media, const std::vector<std::string>& args,
                                             Policy policy) {
        if (media.size() > (2U << 20)) throw parallel_trace::InvalidCapture("oversized FIFO image");
        if (args.size() > 8) throw parallel_trace::InvalidCapture("too many FIFO arguments");
        util::Sha256 hash;
        if (policy == Policy::NumericAdoption) {
            if (!args.empty()) throw parallel_trace::InvalidCapture("adopted FIFO accepts only the closed empty-argv profile");
            hash.update("Resident numeric adoption logical cuts 1: Tier0 q1 W2-record W1-replay host-free max32 tasks max100000 steps; fixed default resources; completed only");
        } else {
            hash.update("Resident FIFO logical cuts 1: Tier0 q1 host-free max32 tasks max100000 steps; fixed default resource limits");
        }
        append(hash, args.size());
        for (const auto& arg : args) {
            if (arg.size() > 127) throw parallel_trace::InvalidCapture("oversized FIFO argument");
            append(hash, arg.size());
            hash.update(arg);
        }
        append(hash, media.size());
        hash.update(media);
        return hash.finish();
    }
    static std::uint64_t pc(const ResidentFifoSite& site) noexcept {
        return (std::uint64_t{site.function} << 32) | site.block;
    }
    static std::uint8_t tag(Phase phase) noexcept { return static_cast<std::uint8_t>(phase); }
    static Operation operation(const ResidentFifoSite& site, std::uint64_t selected, std::uint64_t result) noexcept {
        return {site.task, pc(site), site.step, site.tick, selected, result, Kind::shared, tag(Phase::Block)};
    }
    static parallel_trace::EventKey key(const Operation& row) noexcept {
        return {row.task, row.site, row.occurrence, row.object, row.kind, row.phase};
    }

    void admit_archive(const parallel_trace::Capture& capture) const {
        if (capture.events.empty() || capture.outcome != 0)
            throw parallel_trace::InvalidCapture("FIFO archive missing its terminal");
        std::uint64_t task = 0, tick = 0, step = 0;
        bool terminal = false;
        for (std::size_t i = 0; i < capture.events.size(); ++i) {
            const auto& op = capture.events[i].operation;
            if (op.kind != Kind::shared || op.task == UINT64_MAX || terminal)
                throw parallel_trace::InvalidCapture("foreign or post-terminal FIFO operation");
            const auto function = static_cast<std::uint32_t>(op.site >> 32);
            const auto cursor = static_cast<std::uint32_t>(op.site);
            const bool has_block = function < image_.functions.size() && cursor < image_.functions[function].blocks.size();
            switch (static_cast<Phase>(op.phase)) {
            case Phase::Selected:
                if (has_block && op.occurrence == tick + 1 && op.input == step && op.result && op.result <= 32) {
                    task = op.task;
                    ++tick;
                    continue;
                }
                break;
            case Phase::Block:
                if (has_block && op.task == task && op.object == tick && op.occurrence == step + 1) {
                    const auto& block = image_.functions[function].blocks[cursor];
                    const auto index = static_cast<std::uint32_t>(op.input);
                    if (op.input == UINT64_MAX ? op.result < image_.graphs[block.graph].nodes.size() :
                        index < block.exits.size() && (op.input >> 32) == static_cast<unsigned>(block.exits[index].kind)) {
                        ++step;
                        continue;
                    }
                }
                break;
            case Phase::Completed:
            case Phase::Trapped:
                if (numeric_adoption() && op.phase == tag(Phase::Trapped)) break;
                if (has_block && op.task == task && op.object == tick && op.occurrence == step &&
                    (op.phase != tag(Phase::Completed) || (!op.task && !op.input))) {
                    terminal = true;
                    continue;
                }
                break;
            }
            throw parallel_trace::InvalidCapture("illegal FIFO archive grammar");
        }
        if (!terminal) throw parallel_trace::InvalidCapture("FIFO archive has no final terminal");
    }

    void set_cut(const ResidentFifoSite& site, Phase phase) {
        if (!incarnation_ || rejected_ || terminal_ || complete_)
            fail(Reason::Incomplete, "FIFO transition outside the active authority");
        cut_ = site;
        phase_ = phase;
    }
    void expect(const Operation& row) {
        if (gate_->commit(row).status != parallel_trace::GateStatus::committed)
            fail(Reason::Mismatch, "FIFO operation diverged before canonical publication");
    }
    void single(const Operation& row) {
        if (gate_) expect(row);
        else {
            auto credit = journal_->reserve();
            if (!credit || !credit->commit([&]() noexcept { return row; }))
                fail(Reason::Incomplete, "FIFO journal exhausted before canonical publication");
        }
        ++committed_;
    }
    [[noreturn]] void fail(Reason code, const char* message) {
        abandon();
        throw ResidentFifoRejected(code, message);
    }

    const Policy policy_;
    const parallel_trace::Manifest manifest_;
    const nvr::Image image_;
    const std::vector<std::string> arguments_;
    std::optional<parallel_trace::Journal> journal_;
    std::optional<parallel_trace::Gate> gate_;
    std::optional<parallel_trace::Journal::Ticket> block_credit_, adoption_credit_;
    std::optional<ResidentFifoSite> admission_, first_adoption_offer_, adopted_a_, adopted_b_;
    std::optional<AdoptedWave> confirmed_adoption_;
    std::size_t cancelled_adoption_offers_ = 0;
    std::optional<ResidentFifoSite> pending_, cut_, third_poll_, middle_trap_, last_block_;
    std::optional<ResidentFifoAbortedWave> abandoned_wave_;
    std::optional<NativeProof> native_;
    std::optional<Phase> phase_;
    std::size_t committed_ = 0;
    std::uint64_t incarnation_ = 0;
    bool attached_ = false, terminal_ = false, complete_ = false, rejected_ = false;
};

} // namespace neura::nvm
