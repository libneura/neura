#pragma once

#ifdef __linux__
#include "server/http_connection.hpp"
#include "server/prepared_mux_worker.hpp"
#include "server/private_app_lifecycle.hpp"

#include <filesystem>
#include <string_view>
#include <utility>

namespace neura::server {

// Internal authenticated known-length upload embedding. No listener,
// installed flag, ambient provider, body replay or automatic retry.
class PreparedCreditedIngress {
public:
    using Clock = worker::Clock;
    using Lifecycle = ColdPrivateApp;
    enum class Result { Complete, Timeout, Disconnected, Unavailable };
    enum class Stop { Running, Drained, Forced, Lost };
    struct Snapshot {
        std::size_t occupied, accepted, retired, lost, canceled, sent_chunks, max_chunk;
        std::size_t waiting_owners;
        pid_t child; // diagnosis only, not a stable signaling handle
    };

    // The caller is a trusted operator, not the App or its client. The
    // manifest binds one digest to this exact closed role and cold-per-
    // request initialization. A digest is a content pin, not a signature
    // or an OS sandbox/namespace/CPU/memory policy.
    class Approval {
    public:
        static constexpr auto role=Lifecycle::role;
        static constexpr auto initialization=Lifecycle::initialization;
        static Approval pin(const std::filesystem::path&, std::string_view manifest);
    private:
        friend class PreparedCreditedIngress;
        explicit Approval(worker::PreparedMuxImage image) : image_(std::move(image)) {}
        worker::PreparedMuxImage image_;
    };

    static std::unique_ptr<PreparedCreditedIngress> prepare(Approval);
    ~PreparedCreditedIngress();
    PreparedCreditedIngress(const PreparedCreditedIngress&) = delete;
    PreparedCreditedIngress& operator=(const PreparedCreditedIngress&) = delete;

    // Called by the actual HTTP/1 connection owner, with a body that can
    // be interrupted by wake_on(). The caller enforces bind/Host/peer policy
    // and keeps this supervisor alive until every connection owner returns.
    Result serve_loopback(const http::RequestHead&, http::RequestBody&, http::ResponseWriter&,
                          std::string_view peer, Clock::time_point deadline,
                          const std::function<bool()>& disconnected = {});
    Snapshot snapshot() const;
    void begin_drain(Clock::time_point cutoff);
    Stop join();

private:
    PreparedCreditedIngress(worker::PreparedMuxProcess, Clock::time_point start, Clock::time_point ready_by);
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace neura::server
#endif
