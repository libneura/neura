#pragma once

#ifdef __linux__
#include "server/http_connection.hpp"
#include "server/prepared_mux_worker.hpp"

namespace neura::server {

// Internal authenticated known-length upload embedding. No listener,
// installed flag, ambient provider, body replay or automatic retry.
class PreparedCreditedIngress {
public:
    using Clock = worker::Clock;
    enum class Result { Complete, Timeout, Disconnected, Unavailable };
    enum class Stop { Running, Drained, Forced, Lost };
    struct Snapshot {
        std::size_t occupied, accepted, retired, lost, canceled, sent_chunks, max_chunk;
        std::size_t waiting_owners;
        pid_t child; // diagnosis only, not a stable signaling handle
    };

    static std::unique_ptr<PreparedCreditedIngress> prepare(const worker::PreparedMuxImage&);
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
