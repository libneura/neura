// In-memory HTTP/1.1 transport and worker protocol diagnostics. No sockets,
// TLS, app execution, scheduler, worker startup, database or daemon timing.
// This is not a server throughput benchmark or an NPI workload.
//
// From the repository root on Linux (Bash):
//   files=(src/server/{http_wire,http_connection,worker_messages,worker_wire}.cpp)
//   c++ -std=c++20 -O3 -DNDEBUG -Isrc tests/benchmarks/server-wire.cpp "${files[@]}" -o /tmp/server-wire
//   /tmp/server-wire
// Each row: workload, iterations, total elapsed nanoseconds after warmup.
// Build this same harness against both revisions. Interleave repeated runs
// on the same core, comparing ns per iteration within each row.
#include "server/http_connection.hpp"
#include "server/worker_messages.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using namespace neura::server;
using namespace neura::server::http;

void check(bool ok) {
    if (!ok) throw std::runtime_error("unexpected HTTP or worker payload");
}

class Stream final : public ConnectionStream {
public:
    Stream(std::string_view wire, std::size_t requests, std::size_t fragment)
        : wire_(wire), remaining_(requests), fragment_(fragment) {}
    StreamRead read(std::span<char> output, ConnectionClock::time_point) override {
        if (remaining_ == 0) {
            check(sent_ == 0);
            return {StreamStatus::End};
        }
        const auto n = std::min({output.size(), fragment_, wire_.size() - pos_});
        std::memcpy(output.data(), wire_.data() + pos_, n);
        pos_ += n;
        if (pos_ == wire_.size()) {
            --remaining_;
            pos_ = 0;
        }
        return {StreamStatus::Ready, n};
    }
    StreamStatus write_all(std::string_view input, ConnectionClock::time_point) override {
        constexpr std::string_view expected =
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\n"
            "Content-Length: 11\r\n\r\n{\"ok\":true}";
        check(input == expected.substr(sent_, input.size()));
        sent_ += input.size();
        if (sent_ == expected.size()) {
            ++responses;
            sent_ = 0;
        }
        return StreamStatus::Ready;
    }
    void close_after_response() override { check(false); }
    std::size_t responses = 0;

private:
    std::string_view wire_;
    std::size_t remaining_, fragment_, pos_ = 0, sent_ = 0;
};

template<class Operation>
void measure(std::string_view name, std::size_t n, Operation op) {
    op(n / 20);
    const auto start = ConnectionClock::now();
    op(n);
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(ConnectionClock::now() - start).count();
    std::cout << name << ' ' << n << ' ' << ns << '\n';
}

void bench_http(std::string_view name, std::size_t n, std::string_view wire, std::size_t fragment = 16384) {
    measure(name, n, [&](std::size_t count) {
        Stream stream(wire, count, fragment);
        const auto end = serve_connection(stream, [](const RequestHead& head, std::string_view body) {
            check(head.target == "/items/19?q=first" && !head.headers.empty() &&
                  head.headers.front().value == "example.test");
            check((head.method == "GET" && body.empty()) || (head.method == "POST" && body == "{\"n\":12}"));
            return BufferedResponse{200, "{\"ok\":true}",
                                    {{"Content-Type", "application/json"}, {"Cache-Control", "no-store"}}};
        });
        check(end == ConnectionEnd::PeerClosed && stream.responses == count);
    });
}

} // namespace

int main() {
    const std::string minimal = "GET /items/19?q=first HTTP/1.1\r\nHost: example.test\r\n";
    const std::string fields = "Accept: application/json, text/plain, */*\r\n"
                               "Accept-Encoding: gzip, deflate, br\r\nAccept-Language: en-US,en;q=0.9\r\n"
                               "User-Agent: Neura test client/1.0 (x86_64; Linux)\r\n"
                               "Referer: https://example.test/items\r\nX-Request-Id: 0c82aed4b17391fa\r\n";
    bench_http("get", 70000, minimal + "\r\n");
    bench_http("get-headers", 40000, minimal + fields + "\r\n");
    bench_http("get-4k", 8000, minimal + fields + "X-Metadata: " + std::string(4096, 'm') + "\r\n\r\n");
    bench_http("get-13B-reads", 15000, minimal + fields + "\r\n", 13);
    bench_http("get-1B-reads", 6000, minimal + "\r\n", 1);
    bench_http("chunked", 30000, "POST /items/19?q=first HTTP/1.1\r\nHost: example.test\r\n" + fields +
               "Transfer-Encoding: chunked\r\n\r\n5\r\n{\"n\":\r\n3\r\n12}\r\n0\r\nX-End: 1\r\n\r\n");

    neura::nvm::ServerRequest r;
    r.request_id = "0c82aed4b17391fa";
    r.method = "GET";
    r.target = "/items/19?q=first";
    r.peer = "127.0.0.1";
    r.scheme = "https";
    r.deadline = 1000000000;
    RequestDecoder decoder;
    check(decoder.consume(minimal + fields + "\r\n").event == ReadEvent::HeadReady);
    for (const auto& h : decoder.head().headers) r.headers.emplace_back(h.name, h.value);
    const worker::ResponseHead response{200, {{"Content-Type", "application/json"}, {"Cache-Control", "no-store"}}, 11};
    const auto assign = worker::encode_assign(r);
    const auto head = worker::encode_head(response);
    const auto req = worker::decode_assign(assign);
    const auto res = worker::decode_head(head);
    check(req && req->headers == r.headers && req->method == r.method && req->request_id == r.request_id &&
          req->target == r.target && req->scheme == r.scheme && req->peer == r.peer && req->deadline == r.deadline &&
          req->body_length == r.body_length && req->kind == r.kind);
    check(res && res->headers == response.headers && res->status == 200 && res->body_length == 11);
    measure("assign+head", 140000, [&](std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) {
            check(worker::encode_assign(r) == assign);
            check(worker::encode_head(response) == head);
        }
    });
}
