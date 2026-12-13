#pragma once

#include "server/bodyless_app_exchange.hpp"
#include "nvm/reactor_wakeup.hpp"
#include "server/prepared_mux_worker.hpp"
#include "server/prepared_stream_credit.hpp"
#include "server/worker_mux_socket.hpp"

#include <poll.h>
#include <sys/random.h>

namespace neura::testing::outbound {
using namespace std::chrono_literals;
using namespace server::worker;

constexpr MuxKey route{0, 1};
constexpr MuxLimits limits{1, 1024, 1024, 4, 4, 1, PreparedStreamCredit::bytes_limit};
constexpr std::string_view media = "text/plain; charset=utf-8";

class Wire {
public:
    struct Incoming {
        Frame frame;
        std::optional<MuxDeadline> deadline;
    };
    explicit Wire(int descriptor, PeerRole role)
        : socket_(descriptor, role, limits, 768, 23),
          outbound_(role == PeerRole::Host ? Direction::HostToWorker : Direction::WorkerToHost) {}

    bool send(FrameKind kind, std::vector<std::uint8_t> data, Clock::time_point until,
              std::optional<MuxDeadline> grant = {}) {
        if (Clock::now() >= until || socket_.queue({route, outbound_, sent_, kind, std::move(data), grant}) != MuxResult::Accepted)
            return false;
        ++sent_;
        while (socket_.writing() && Clock::now() < until) {
            const auto io = socket_.write_once();
            if (io == MuxIo::WouldBlock) {
                if (!wait(POLLOUT)) return false;
            } else if (io != MuxIo::Retry && io != MuxIo::Progress) return false;
        }
        return !socket_.writing();
    }

    std::optional<Incoming> read(Clock::time_point until, const std::function<bool()>& disconnected = {}) {
        while (Clock::now() < until && (!disconnected || !disconnected())) {
            const auto io = socket_.read_once();
            if (const auto received = socket_.received()) {
                if (*received != route) return {};
                auto frame = socket_.pop(*received);
                if (!frame) return {};
                return Incoming{std::move(*frame), socket_.received_deadline()};
            }
            if (io == MuxIo::WouldBlock) {
                if (!wait(POLLIN)) return {};
            } else if (io != MuxIo::Retry && io != MuxIo::Progress) return {};
        }
        return {};
    }

    int fd() const { return socket_.descriptor(); }

private:
    bool wait(short events) const {
        pollfd entry{fd(), events, 0};
        return ::poll(&entry, 1, 2) >= 0 || errno == EINTR;
    }

    WorkerMuxSocket socket_;
    Direction outbound_;
    std::uint64_t sent_ = 0;
};

class Exchange final : public nvm::ServerExchange {
public:
    Exchange(nvm::ServerRequest request, Wire* wire, Clock::time_point end)
        : request_(std::move(request)), wire_(wire), end_(end) {}

    std::optional<nvm::ServerRequest> next() override { return std::exchange(request_, {}); }
    std::uint32_t read_body(std::size_t, std::string& out) override { out.clear(); return 0; }

    std::uint32_t respond(std::uint32_t status, const nvm::HeaderPairs& headers, std::string_view body, bool complete) override {
        if (failed_ || headed_ || !body.empty()) return fail(nvm::host_error::unsupported);
        if (!wire_) {
            if (!complete || status != 204) return fail(nvm::host_error::unsupported);
            closed_ = true;
            return 0;
        }
        if (complete || status != 200 || headers != nvm::HeaderPairs{{"Content-Type", std::string(media)}})
            return fail(nvm::host_error::unsupported);
        if (!wire_->send(FrameKind::Head, encode_head({status, headers, -1}), end_))
            return fail(nvm::host_error::cancelled);
        headed_ = true;
        return 0;
    }

    std::uint32_t write_body(std::string_view bytes) override {
        if (failed_ || !headed_ || closed_ || !wire_) return fail(nvm::host_error::unsupported);
        const auto receipt = credit_.offer(bytes.size(), sequence);
        if (!receipt) return fail(nvm::host_error::too_large);
        if (!wire_->send(FrameKind::BodyChunk, {bytes.begin(), bytes.end()}, end_) ||
            !wire_->send(FrameKind::Call, PreparedStreamCredit::encode(*receipt), end_))
            return fail(nvm::host_error::cancelled);
        const auto ack = wire_->read(end_);
        if (!ack || ack->frame.kind != FrameKind::Return ||
            PreparedStreamCredit::decode(ack->frame.body, 0) != receipt || !credit_.acknowledge(*receipt))
            return fail(nvm::host_error::cancelled);
        return 0;
    }

    std::uint32_t close_body() override {
        if (failed_ || !headed_ || closed_ || !credit_.finish()) return fail(nvm::host_error::unsupported);
        closed_ = true;
        return 0; // Do not send a terminal close before the App completes.
    }

    std::optional<std::string> config(std::string_view) override { return {}; }
    std::uint32_t session(nvm::SessionOperation, std::string_view, std::string_view, std::string&) override {
        return nvm::host_error::capability_denied;
    }
    void log(std::uint32_t, std::string_view, const nvm::HeaderPairs&) override {}
    std::uint32_t metric(std::string_view, std::uint32_t, std::int64_t) override {
        return nvm::host_error::capability_denied;
    }

    bool completed() const { return closed_ && !failed_; }
    std::uint64_t sequence = 0;

private:
    std::uint32_t fail(std::uint32_t reason) {
        failed_ = true;
        credit_.cancel();
        return reason;
    }

    std::optional<nvm::ServerRequest> request_;
    Wire* wire_;
    Clock::time_point end_;
    PreparedStreamCredit credit_;
    bool headed_ = false, closed_ = false, failed_ = false;
};

class DeniedConsole final : public nvm::HostService {
public:
    const nvm::HostSignature& signature() const override {
        using K = nvr::TypeKind;
        static const nvm::HostSignature value{"neura.console.write", 1, {{K::Signed, 32}, {K::List, {{K::Unsigned, 8}}}},
                                              {K::Signed, 32}, {K::Unsigned, 32}};
        return value;
    }
    nvm::HostCompletion invoke(const nvm::HostRequest&) override {
        return nvm::HostCompletion::failed({nvm::host_error::capability_denied, {}, {}});
    }
};

inline bool execute(const nvr::Image& image, nvm::ServerRequest request, Wire* wire, Clock::time_point end) {
    Exchange exchange(std::move(request), wire, end);
    nvm::ApplicationServices app(&exchange, true, false, PreparedStreamCredit::bytes_limit);
    DeniedConsole console;
    nvm::HostRegistry registry;
    app.register_all(registry);
    registry.add(console);
    // Reject before executing any guest code; the larger stock registry is
    // used only for these exact closed signatures, never for fallback.
    const std::array<std::string_view, 7> names{"neura.http.server.next", "neura.http.server.respond",
        "neura.http.server.body.read", "neura.http.server.body.write", "neura.http.server.body.close",
        "neura.app.log", "neura.console.write"};
    if (image.transferable_layouts || image.native_library || !image.callbacks.empty())
        throw nvm::BindError("outbound fixture requires a serial App without native bindings");
    for (const auto& import : image.imports)
        if (import.interface_version != 1 || std::ranges::find(names, import.name) == names.end())
            throw nvm::BindError("provider outside the outbound App fixture ABI");
    const auto bindings = nvm::bind(image, registry);
    nvm::RunLimits budget;
    budget.tier = 0;
    budget.jit = jit::Mode::Off;
    budget.max_steps = 200'000;
    budget.max_frames = 128;
    budget.max_heap_cells = 65'536;
    nvm::Execution program(image, std::span<const std::string>{}, budget);
    while (Clock::now() < end) {
        const auto event = program.advance_slice(128);
        if (!event) continue;
        if (event->kind == nvm::Event::Kind::Completed) return !event->status && exchange.completed();
        if (event->kind != nvm::Event::Kind::HostRequest || event->overlapping) return false;
        exchange.sequence = event->request.sequence;
        program.complete(bindings.services.at(event->request.import)->invoke(event->request));
    }
    return false;
}

class Child final : public PreparedScopedFixture {
public:
    Child(int descriptor, std::shared_ptr<const nvr::Image> image, std::size_t count)
        : wire_(descriptor, PeerRole::Worker), image_(std::move(image)) {
        if (!image_ || count != 1) throw std::invalid_argument("outbound fixture accepts exactly one request");
    }

    int wake_descriptor() const override { return wake_.watch().descriptor(); }
    void check_ready(Clock::time_point until) override {
        nvm::ServerRequest probe;
        probe.kind = nvm::ServerRequest::startup_check;
        probe.method = "GET";
        probe.target = "/";
        probe.scheme = "http";
        if (!execute(*image_, std::move(probe), nullptr, until))
            throw std::runtime_error("outbound App fixture failed startup");
    }

    bool run(Clock::time_point hard) override {
        const auto boot = Clock::now();
        const auto limit = std::min(hard, boot + 5s);
        const auto anchor = MuxClock::now();
        MuxClock::Anchors tokens{};
        std::uint64_t seed{};
        if (!anchor || ::getrandom(&seed, sizeof(seed), GRND_NONBLOCK) != sizeof(seed)) return false;
        seed &= 0x00ff'ffff'ffff'ffffULL;
        for (auto& token : tokens) token = ++seed;
        const auto bytes = MuxClock::encode_anchor(tokens);
        std::size_t sent = 0;
        while (sent < bytes.size() && Clock::now() < limit) {
            const auto amount = ::send(wire_.fd(), bytes.data() + sent, bytes.size() - sent, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (amount > 0) sent += static_cast<std::size_t>(amount);
            else if (amount < 0 && errno == EINTR) continue;
            else if (amount < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd output{wire_.fd(), POLLOUT, 0};
                if (::poll(&output, 1, 2) < 0 && errno != EINTR) return false;
            } else return false;
        }
        if (sent != bytes.size()) return false;
        const auto first = wire_.read(limit);
        if (!first || first->frame.kind != FrameKind::Assign || !first->deadline) return false;
        auto request = decode_assign(first->frame.body);
        const auto before = Clock::now();
        const auto observed = MuxClock::now();
        const auto due = observed ? MuxClock::anchored_due(*anchor, *observed, tokens, *first->deadline) : std::nullopt;
        if (!request || !server::BodylessAppExchange::supported(*request, true) || !due || *due <= *observed ||
            *due - *observed > 5'000'000'000ULL) return false;
        const auto deadline = std::min(limit, before + std::chrono::nanoseconds(*due - *observed));
        const auto end = wire_.read(deadline);
        if (!end || end->frame.kind != FrameKind::BodyEnd || !execute(*image_, std::move(*request), &wire_, deadline))
            return false;
        return wire_.send(FrameKind::BodyEnd, {}, deadline) && wire_.send(FrameKind::Done, {}, deadline);
    }

private:
    Wire wire_;
    const std::shared_ptr<const nvr::Image> image_;
    nvm::ReactorWakeup wake_{1};
};

} // namespace neura::testing::outbound
