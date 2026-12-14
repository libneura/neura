#pragma once

#ifdef __linux__
#include "server/bounded_ingress_wire.hpp"

#include <algorithm>
#include <utility>

namespace neura::server::worker::bounded_ingress {

// One already-authenticated request lane and one upload credit. The
// enclosing adapter retains MuxKey, frame/operation order, the original
// deadline and cancellation policy. Moving a packet to a wire queue is a
// commitment only when that queue accepts it; never mark publication/echo
// during backpressure. No wall clock or borrowed RequestBody enters here.
class CreditWindow {
public:
    static std::optional<Credit> next(std::uint32_t after, std::size_t offset, std::size_t total) {
        if (after >= body_limit || total > body_limit || offset >= total) return {};
        return Credit{after + 1, static_cast<std::uint32_t>(offset),
                      static_cast<std::uint32_t>(std::min(chunk_limit,total-offset))};
    }

    // Worker prepares a Call; host receives one already queued to the wire.
    bool prepare(std::uint32_t after, std::size_t offset, std::size_t total) {
        const auto expected = next(after,offset,total);
        if (!expected || credit_) return false;
        credit_ = *expected;
        phase_ = Phase::Offered;
        return true;
    }

    bool accept_published(Credit published, std::uint32_t after, std::size_t offset, std::size_t total) {
        const auto expected = next(after,offset,total);
        if (!expected || *expected != published || credit_) return false;
        credit_ = published;
        phase_ = Phase::Published;
        return true;
    }

    bool mark_published() {
        if (phase_ != Phase::Offered) return false;
        phase_ = Phase::Published;
        return true;
    }

    bool echo(Credit returned) {
        if (phase_ != Phase::Published || credit_ != returned) return false;
        phase_ = Phase::Echoed;
        return true;
    }

    const std::optional<Credit>& pending() const { return credit_; }
    bool offered() const { return phase_ == Phase::Offered; }
    bool echoed() const { return phase_ == Phase::Echoed; }
    bool permits(std::size_t bytes) const {
        return echoed() && credit_ && bytes && bytes <= credit_->maximum;
    }

    // If a worker Call was published but not echoed, keep precisely that
    // late Return tombstone even after Cancel/End. Nothing else can use it.
    void close_worker_input() {
        if (phase_ != Phase::Published) clear();
    }

    void clear() {
        credit_.reset();
        phase_ = Phase::Empty;
    }

private:
    enum class Phase { Empty, Offered, Published, Echoed };
    std::optional<Credit> credit_{};
    Phase phase_ = Phase::Empty;
};

// One bounded owned copy from the HTTP responder. Its request owner holds
// the existing mailbox lock while staging; the reactor preserves it when
// BodyChunk cannot be queued and clears it only on commit/cancellation.
class CreditedChunk {
public:
    bool stage(std::vector<std::uint8_t> bytes) {
        if (!empty() || bytes.empty() || bytes.size()>chunk_limit) return false;
        bytes_ = std::move(bytes);
        return true;
    }
    bool empty() const { return bytes_.empty(); }
    std::size_t size() const { return bytes_.size(); }
    const std::vector<std::uint8_t>& bytes() const { return bytes_; }
    void clear() { bytes_.clear(); }

private:
    std::vector<std::uint8_t> bytes_;
};

} // namespace neura::server::worker::bounded_ingress
#endif
