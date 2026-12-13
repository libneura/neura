#pragma once

#ifdef __linux__

#include "server/bodyless_app_exchange.hpp"

#include <array>
#include <cerrno>
#include <functional>
#include <limits>
#include <system_error>
#include <sys/socket.h>
#include <unistd.h>

namespace neura::server {

// Test-only bridge for the existing exact BodylessApp profile. The
// approved prepared-worker route never supplies this dependency. The app cannot
// select the endpoint, access a socket handle, or add an import.
class NativeAppResponseGate {
    struct Receipt;
    struct Channel {
        explicit Channel(std::size_t capacity) : limit(capacity) {
            if (!limit || limit > 64) throw std::invalid_argument("invalid native fixture gate capacity");
            if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds.data()) < 0)
                throw std::system_error(errno, std::generic_category(), "open private native response gate");
        }
        ~Channel() { for (const int fd : fds) ::close(fd); }
        std::array<int, 2> fds{-1, -1};
        const std::size_t limit;
        std::uint64_t generation = 0;
        std::size_t owners = 0, receipts = 0;
        std::map<std::uint64_t, std::weak_ptr<Receipt>> pending;
    };

    struct Receipt {
        Receipt(std::weak_ptr<Channel> owner, std::uint64_t generation, std::uint64_t sequence,
                std::shared_ptr<RequestReadiness> readiness)
            : owner(std::move(owner)), readiness(std::move(readiness)), generation(generation), sequence(sequence) {}
        ~Receipt() {
            if (auto channel = owner.lock()) {
                channel->pending.erase(generation);
                --channel->receipts;
            }
        }
        std::weak_ptr<Channel> owner;
        const std::shared_ptr<RequestReadiness> readiness;
        const std::uint64_t generation;
        const std::uint64_t sequence;
        bool ready = false;
        bool revoked = false;
    };

public:
    class Owner {
    public:
        Owner() = default;
        ~Owner() { if (auto channel = channel_.lock()) --channel->owners; }
        Owner(const Owner&) = delete;
        Owner& operator=(const Owner&) = delete;
    private:
        friend class NativeAppResponseGate;
        std::weak_ptr<Channel> channel_;
        std::weak_ptr<Receipt> receipt_;
        bool revoked_ = false;
    };

    struct Frame {
        std::uint64_t generation, sequence;
        bool operator==(const Frame&) const = default;
    };
    using Bytes = std::array<std::uint8_t, 20>;
    static Bytes encode(Frame frame) {
        Bytes bytes{'N', 'A', 'G', '1'};
        for (unsigned i = 0; i < 8; ++i) {
            bytes[4 + i] = static_cast<std::uint8_t>(frame.generation >> (8 * i));
            bytes[12 + i] = static_cast<std::uint8_t>(frame.sequence >> (8 * i));
        }
        return bytes;
    }
    static std::optional<Frame> decode(std::span<const std::uint8_t> bytes) {
        if (bytes.size() != Bytes{}.size() || bytes[0] != 'N' || bytes[1] != 'A' || bytes[2] != 'G' || bytes[3] != '1')
            return {};
        Frame frame{};
        for (unsigned i = 0; i < 8; ++i) {
            frame.generation |= static_cast<std::uint64_t>(bytes[4 + i]) << (8 * i);
            frame.sequence |= static_cast<std::uint64_t>(bytes[12 + i]) << (8 * i);
        }
        if (frame.generation == 0) return {};
        return frame;
    }

    explicit NativeAppResponseGate(std::size_t capacity) : NativeAppResponseGate(capacity, 0, {}) {}
    // Fault fixture only: delay dispatch of the first generations until
    // the actual owner cancels/expires them. The observer is acknowledged
    // only after the dispatcher commits the App's parked turn.
    NativeAppResponseGate(std::size_t capacity, std::uint64_t hold_first, std::function<void()> on_park)
        : channel_(std::make_shared<Channel>(capacity)), hold_first_(hold_first), on_park_(std::move(on_park)) {}
    NativeAppResponseGate(const NativeAppResponseGate&) = delete;
    NativeAppResponseGate& operator=(const NativeAppResponseGate&) = delete;
    int descriptor() const { return channel_ ? channel_->fds[0] : -1; }
    int watch_descriptor() const { return held() ? -1 : descriptor(); }
    std::array<int, 2> fixture_descriptors() const { return channel_ ? channel_->fds : std::array<int, 2>{-1, -1}; }
    std::size_t outstanding() const { return channel_ ? channel_->pending.size() : 0; }
    std::uint64_t forwarded() const { return forwarded_; }
    std::uint64_t stale_received() const { return stale_received_; }
    bool closed() const { return !channel_; }

    void acknowledge_park() {
        if (!unacknowledged_) return;
        --unacknowledged_;
        on_park_();
    }

    void close() {
        if (!channel_) return;
        if (channel_->owners || channel_->receipts || unacknowledged_ || !channel_->pending.empty())
            throw std::logic_error("native response fixture retained an owner or route during close");
        channel_.reset(); // Both private descriptors and unread packets are retired.
    }

    // One response receipt per isolated App. The NWM owner has to
    // revoke this before cancelling/expiring that request. Readiness may
    // already have been latched: revocation never calls the App provider.
    std::shared_ptr<Owner> owner() const {
        auto token = std::make_shared<Owner>();
        if (!channel_) throw std::logic_error("native response owner after close");
        token->channel_ = channel_;
        ++channel_->owners;
        return token;
    }
    void revoke(Owner& owner) {
        if (!channel_ || owner.channel_.lock() != channel_) throw std::invalid_argument("foreign native response owner");
        owner.revoked_ = true;
        if (auto receipt = owner.receipt_.lock()) {
            receipt->revoked = true;
            channel_->pending.erase(receipt->generation);
        }
    }

    struct Pump { std::size_t ready = 0, stale = 0; };
    // The single IO owner drains a bounded batch. It wakes RequestExecution,
    // but never invokes the App's host handler or touches its VM.
    Pump pump(std::size_t budget) {
        Pump out;
        if (!channel_ || held()) return out;
        for (std::size_t i = 0; i < std::min<std::size_t>(budget, 64); ++i) {
            Bytes bytes;
            const auto got = ::recv(descriptor(), bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_TRUNC);
            if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return out;
            if (got != static_cast<ssize_t>(bytes.size())) throw std::runtime_error("invalid native gate datagram size");
            const auto frame = decode(bytes);
            if (!frame) throw std::runtime_error("invalid native gate frame");
            const auto at = channel_->pending.find(frame->generation);
            if (at == channel_->pending.end()) { ++out.stale; ++stale_received_; continue; }
            const auto receipt = at->second.lock();
            if (!receipt || frame->sequence != receipt->sequence || receipt->ready)
                throw std::logic_error("native gate generation/order mismatch");
            receipt->ready = true;
            receipt->readiness->signal();
            ++out.ready;
            ++forwarded_;
        }
        return out;
    }

    static RequestExecution::Services providers(const nvr::Image& image,
                                                 std::shared_ptr<BodylessAppExchange> exchange,
                                                 std::shared_ptr<NativeAppResponseGate> gate,
                                                 std::shared_ptr<Owner> owner) {
        if (!gate || !gate->channel_ || !owner || owner->channel_.lock() != gate->channel_)
            throw std::invalid_argument("missing or foreign native response owner");
        auto services = BodylessAppExchange::providers(image, std::move(exchange));
        bool found = false;
        for (auto& service : services) {
            if (service->signature().name == "neura.http.server.respond" && service->signature().version == 1) {
                service = std::make_unique<GatedResponse>(std::move(service), gate, owner);
                found = true;
            }
        }
        if (!found) throw nvm::BindError("native response fixture requires the exact App respond import");
        return services;
    }

private:
    bool held() const {
        return channel_ && hold_first_ && !channel_->pending.empty() && channel_->pending.begin()->first <= hold_first_;
    }

    static auto failure(std::uint32_t code) { return nvm::HostCompletion::failed(nvm::HostValue{code, {}}); }

    std::shared_ptr<Receipt> send(Owner& owner, std::uint64_t sequence, std::shared_ptr<RequestReadiness> readiness) {
        if (!channel_ || owner.revoked_ || !owner.receipt_.expired()) return {};
        auto& channel = *channel_;
        if (channel.pending.size() >= channel.limit || channel.generation == std::numeric_limits<std::uint64_t>::max())
            return {};
        const auto generation = ++channel.generation;
        auto receipt = std::make_shared<Receipt>(channel_, generation, sequence, std::move(readiness));
        ++channel.receipts;
        channel.pending.emplace(generation, receipt);
        owner.receipt_ = receipt;
        const auto bytes = encode({generation, sequence});
        const auto written = ::send(channel.fds[1], bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (written == static_cast<ssize_t>(bytes.size())) {
            if (on_park_) ++unacknowledged_;
            return receipt;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return {};
        throw std::runtime_error("native gate socket write failed");
    }

    class GatedResponse final : public AsyncRequestService {
    public:
        GatedResponse(std::unique_ptr<AsyncRequestService> approved, std::shared_ptr<NativeAppResponseGate> gate,
                      std::shared_ptr<Owner> owner)
            : approved_(std::move(approved)), gate_(std::move(gate)), owner_(std::move(owner)) {}
        const nvm::HostSignature& signature() const override { return approved_->signature(); }
        Started begin_async(const nvm::HostRequest& request, std::shared_ptr<RequestReadiness> readiness) override {
            const auto& args = request.arguments;
            // Bound the deferred owned copy independently of the existing
            // App profile's validation when it commits a response.
            if (args.size() != 4 || args[1].elements.size() > 32 || args[2].bytes.size() > 1024 ||
                !args[0].bytes.empty() || !args[0].elements.empty() || !args[1].bytes.empty() ||
                !args[2].elements.empty() || !args[3].bytes.empty() || !args[3].elements.empty())
                return failure(nvm::host_error::too_large);
            std::size_t headers = 512;
            for (const auto& header : args[1].elements) {
                if (!header.elements.empty() || header.bytes.size() > headers) return failure(nvm::host_error::too_large);
                headers -= header.bytes.size();
            }
            auto receipt = gate_->send(*owner_, request.sequence, readiness);
            if (!receipt) return failure(nvm::host_error::busy);
            nvm::PendingOperation operation;
            operation.attempt = [approved = approved_, request, receipt = std::move(receipt)](bool cancelled)
                -> std::optional<nvm::HostCompletion> {
                if (cancelled || receipt->revoked) return failure(nvm::host_error::cancelled);
                if (!receipt->ready) return {};
                auto outcome = approved->begin_async(request, receipt->readiness);
                if (auto* answer = std::get_if<nvm::HostCompletion>(&outcome)) return std::move(*answer);
                throw std::logic_error("approved App response tried to defer a second time");
            };
            return operation;
        }

    private:
        std::shared_ptr<AsyncRequestService> approved_;
        std::shared_ptr<NativeAppResponseGate> gate_;
        std::shared_ptr<Owner> owner_;
    };

    std::shared_ptr<Channel> channel_;
    const std::uint64_t hold_first_;
    const std::function<void()> on_park_;
    std::size_t unacknowledged_ = 0;
    std::uint64_t forwarded_ = 0, stale_received_ = 0;
};

} // namespace neura::server

#endif // __linux__
