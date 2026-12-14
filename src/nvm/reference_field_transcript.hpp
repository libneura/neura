#pragma once

#include "machine.hpp"
#include "reference_field_authority.hpp"
#include "resident_field_write_trace.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

namespace neura::nvm::detail {

// One actual adjacent read/write pair in a normally completed Reference run.
// This deliberately does not accept native writer output or host effects.
class ReferenceI32FieldTranscript final : public ReferenceI32FieldAuthority {
    using Cut = ResidentI32FieldWriteV1;
    using Trace = parallel_trace::Operation;
    static constexpr std::size_t rows = 4;

public:
    enum class Status { Open, Complete, Incomplete, Mismatch };
    class Refused final : public parallel_trace::InvalidCapture {
    public:
        explicit Refused(Status status)
            : InvalidCapture(status == Status::Mismatch ? "private field tape mismatch" :
                                                           "private field tape incomplete"), status(status) {}
        const Status status;
    };

    ReferenceI32FieldTranscript(std::span<const std::uint8_t> media, Sites sites, std::size_t capacity)
        : image_(load(media)), sites_(sites), manifest_(identify(media, sites)),
          journal_(std::in_place, manifest_, checked_capacity(capacity)) { check_shape(); }
    ReferenceI32FieldTranscript(std::span<const std::uint8_t> media, Sites sites,
                                std::span<const std::uint8_t> bytes)
        : image_(load(media)), sites_(sites), manifest_(identify(media, sites)),
          replay_(std::in_place, bytes, manifest_, rows) { check_shape(); }

    std::unique_ptr<Execution> start() { return ReferenceI32FieldAuthority::start(image_, *this); }
    std::vector<std::uint8_t> encode() const {
        if (!journal_ || status_ != Status::Complete) throw Refused(Status::Incomplete);
        return journal_->encode();
    }
    Sites sites() const noexcept override { return sites_; }
    const nvr::Image& image() const noexcept { return image_; }
    Status status() const noexcept { return status_; }
    bool failed() const noexcept override { return status_ == Status::Mismatch || status_ == Status::Incomplete; }
    const std::optional<Word>& observed_read() const noexcept { return read_; }
    const std::optional<Word>& offered_store() const noexcept { return offered_; }
    unsigned writes() const noexcept { return writes_; }

    void attach(const nvr::Image& image) override {
        if (&image_ != &image || attached_ || status_ != Status::Open) fail(Status::Incomplete);
        attached_ = true;
    }

    void read(const Word& current) override {
        if (!attached_ || status_ != Status::Open || read_ || offered_) fail(Status::Incomplete);
        read_ = current;
        const auto encoded = Cut::encode_read(image_, current.site, current.selected, current.handle, current.layout,
                                              current.old_bits);
        if (!encoded) fail(Status::Incomplete);
        if (journal_) {
            // The read has not yet installed its result slot. One fixed credit
            // covers both canonical events; no write can face late saturation.
            auto ticket = journal_->reserve_shared_batch(rows);
            if (!ticket) fail(Status::Incomplete);
            credit_.emplace(std::move(*ticket));
            read_rows_ = *encoded;
        } else {
            expect(*encoded);
        }
    }

    void before_store(const Word& current) override {
        if (status_ != Status::Open || !read_ || offered_ || writes_) fail(Status::Incomplete);
        offered_ = current;
        const auto& pre = *read_;
        if (pre.site.task != current.site.task || pre.site.tick != current.site.tick ||
            pre.site.step == UINT64_MAX || pre.site.step + 1 != current.site.step ||
            pre.site.function != current.site.function || pre.handle != current.handle ||
            pre.layout != current.layout || pre.old_bits != current.old_bits) fail(Status::Incomplete);
        const auto encoded = Cut::encode(image_, current.site, current.selected, current.handle, current.layout,
                                         current.old_bits, current.new_bits);
        if (!encoded) fail(Status::Incomplete);
        if (journal_) {
            const std::array<Trace, rows> exact{read_rows_[0], read_rows_[1], (*encoded)[0], (*encoded)[1]};
            if (!credit_ || !credit_->commit(exact)) fail(Status::Incomplete);
            credit_.reset();
        } else {
            expect(*encoded);
        }
    }

    void after_store() noexcept override {
        if (status_ != Status::Open || !offered_ || writes_) std::terminate();
        ++writes_;
    }
    void reject() override { fail(Status::Incomplete); }

    void finish(std::optional<std::uint32_t> status) override {
        if (!status) { abandon(); return; } // Keep the canonical guest trap, never export the partial cut.
        if (status_ != Status::Open || !read_ || !offered_ || writes_ != 1 || credit_) fail(Status::Incomplete);
        if (journal_) {
            if (!journal_->finish(*status)) fail(Status::Incomplete);
        } else if (replay_->finish(*status).status != parallel_trace::GateStatus::complete) {
            fail(Status::Mismatch);
        }
        status_ = Status::Complete;
    }

    void abandon() noexcept override {
        if (status_ == Status::Open) status_ = Status::Incomplete;
        credit_.reset();
        if (journal_) journal_->mark_incomplete();
    }

private:
    static std::size_t checked_capacity(std::size_t value) {
        if (value > rows) throw Refused(Status::Incomplete);
        return value;
    }

    static nvr::Image load(std::span<const std::uint8_t> media) {
        if (media.size() > (2U << 20)) throw Refused(Status::Incomplete);
        return nvr::load(media);
    }

    static parallel_trace::Manifest identify(std::span<const std::uint8_t> media, Sites sites) {
        util::Sha256 hash;
        hash.update(Cut::manifest_domain);
        hash.update("Reference-serial-read-before-single-effect-v1: tier0 off q1 tasks3 steps4096 empty-argv");
        for (auto value : {sites.function, sites.read_block, sites.read_exit, sites.write_block, sites.write_exit}) {
            std::array<std::uint8_t, 4> word{};
            for (auto& byte : word) { byte = static_cast<std::uint8_t>(value); value >>= 8; }
            hash.update(word);
        }
        hash.update(media);
        return hash.finish();
    }

    void check_shape() {
        if (sites_.function >= image_.functions.size()) fail(Status::Incomplete);
        const auto& fn = image_.functions[sites_.function];
        if (sites_.read_block >= fn.blocks.size() || sites_.write_block >= fn.blocks.size() ||
            sites_.read_exit >= fn.blocks[sites_.read_block].exits.size() ||
            sites_.write_exit >= fn.blocks[sites_.write_block].exits.size()) fail(Status::Incomplete);
        const auto& read = fn.blocks[sites_.read_block].exits[sites_.read_exit];
        const auto& write_block = fn.blocks[sites_.write_block];
        const auto& write = write_block.exits[sites_.write_exit];
        if (read.arguments.size() != 1 || write.arguments.size() != 2 || !write.assignments.empty() ||
            read.arguments[0] != write.arguments[0] || read.resume != sites_.write_block ||
            read.immediate != write.immediate || write.arguments[1].kind != nvr::ValueKind::Lanes ||
            read.arguments[0].type >= image_.types.size()) fail(Status::Incomplete);
        bool feeds_write_graph = false;
        for (const auto& value : write_block.inputs)
            feeds_write_graph |= value.kind == nvr::ValueKind::Slot && value.index == read.result_slot;
        const auto layout = image_.types[read.arguments[0].type].reference;
        if (!feeds_write_graph ||
            !Cut::encode_read(image_, {1, 1, 1, sites_.function, sites_.read_block}, sites_.read_exit, 1, layout, 0) ||
            !Cut::encode(image_, {1, 1, 2, sites_.function, sites_.write_block}, sites_.write_exit, 1, layout, 0, 0))
            fail(Status::Incomplete);
    }

    void expect(const Cut::Rows& records) {
        if (replay_->commit_shared_batch(records).status != parallel_trace::GateStatus::committed)
            fail(Status::Mismatch);
    }

    [[noreturn]] void fail(Status status) {
        status_ = status;
        abandon();
        throw Refused(status);
    }

    const nvr::Image image_;
    const Sites sites_;
    const parallel_trace::Manifest manifest_;
    std::optional<parallel_trace::Journal> journal_;
    std::optional<parallel_trace::Gate> replay_;
    std::optional<parallel_trace::Journal::SharedBatch> credit_;
    Cut::Rows read_rows_{};
    std::optional<Word> read_, offered_;
    Status status_ = Status::Open;
    bool attached_ = false;
    unsigned writes_ = 0;
};

} // namespace neura::nvm::detail
