#pragma once

#ifdef __linux__

#include "server/worker_mux.hpp"

namespace neura::server::worker {

// Closed proof profile: actual BodyChunk is followed by one typed receipt.
// The producer cannot write again until that exact writer decision returns.
// Both endpoints separately enforce the size/count/total limits.
class PreparedStreamCredit {
public:
    static constexpr std::size_t chunk_limit = 128, chunks_limit = 4, bytes_limit = 256;
    static constexpr std::uint32_t operation = 0x4e535401;
    struct Receipt {
        std::uint32_t call;
        std::uint64_t vm_sequence;
        bool operator==(const Receipt&) const = default;
    };

    bool can_offer(std::size_t bytes) const {
        return !closed_ && !pending_ && bytes > 0 && bytes <= chunk_limit &&
               calls_ < chunks_limit && bytes <= bytes_limit - bytes_;
    }

    std::optional<Receipt> offer(std::size_t bytes, std::uint64_t sequence) {
        if (!can_offer(bytes) || (calls_ && sequence <= previous_)) return {};
        bytes_ += bytes;
        previous_ = sequence;
        return pending_.emplace(Receipt{++calls_, sequence});
    }

    static std::vector<std::uint8_t> encode(Receipt receipt, std::uint32_t code = operation) {
        std::vector<std::uint8_t> bytes;
        mux::append_le(bytes, receipt.call, 4);
        mux::append_le(bytes, code, 4);
        mux::append_le(bytes, receipt.vm_sequence, 8);
        return bytes;
    }

    static std::optional<Receipt> decode(std::span<const std::uint8_t> bytes, std::uint32_t code = operation) {
        if (bytes.size() != 16 || mux::read_le(bytes.subspan(4, 4)) != code) return {};
        const auto numeric = static_cast<std::uint32_t>(mux::read_le(bytes.first(4)));
        if (!numeric || numeric > chunks_limit) return {};
        return Receipt{numeric, mux::read_le(bytes.subspan(8, 8))};
    }

    bool acknowledge(Receipt receipt) {
        if (closed_ || pending_ != receipt) return false;
        pending_.reset();
        return true;
    }

    bool finish() {
        if (closed_ || pending_) return false;
        closed_ = true;
        return true;
    }
    void cancel() { closed_ = true; pending_.reset(); }

private:
    std::optional<Receipt> pending_{};
    std::uint64_t previous_ = 0;
    std::size_t bytes_ = 0;
    std::uint32_t calls_ = 0;
    bool closed_ = false;
};

} // namespace neura::server::worker
#endif
