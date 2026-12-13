#include "server/scoped_streaming_app.hpp"
#include "http_writer_mailbox_fixture.hpp"

#include <fstream>
#include <future>
#include <iostream>

namespace {
using namespace neura;
using namespace server;
using namespace std::chrono_literals;
namespace tcp = neura::testing::http_writer_fixture;
using Deadline = ScopedAppStreams::Clock;
using Lease = ScopedStreamLease;

void check(bool good, std::string_view detail) {
    if (!good) throw std::runtime_error(std::string(detail));
}

class Driver {
public:
    explicit Driver(std::shared_ptr<const nvr::Image> image) : app_(std::move(image)) {
        until([&] { return app_.ready(); });
    }

    ScopedAppStreams::Admission admit(std::string_view target) {
        auto admission = app_.enqueue(target, Deadline::now() + 3s);
        check(admission.has_value(), "valid streaming App route not admitted");
        return *admission;
    }

    template<class Predicate>
    void until(Predicate done) {
        const auto bound = Deadline::now() + 1800ms;
        while (Deadline::now() < bound) {
            app_.step();
            check(!app_.failed(), "actual streaming App failed its closed runtime contract");
            if (done()) return;
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        throw std::runtime_error("actual same-heap App did not progress before the bound");
    }

    Lease::Terminal take(ScopedAppRegistry::Key key) {
        std::optional<Lease::Terminal> state;
        until([&] { state = app_.take(key); return state.has_value(); });
        return *state;
    }

    bool can_take(ScopedAppRegistry::Key key) { return app_.take(key).has_value(); }

    void until_failure() {
        const auto bound = Deadline::now() + 1800ms;
        while (!app_.failed() && Deadline::now() < bound) {
            app_.step();
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        check(app_.failed(), "unexpected absence of a hard post-close VM fault");
    }

    void drain() {
        app_.begin_drain(Deadline::now());
        until([&] { return app_.completed(); });
    }

private:
    ScopedStreamingAppV2 app_;
};

struct Held {
    std::promise<Lease::Receipt> ready;
    std::atomic<bool> released{false}, aborted{false};
};

class Connection {
public:
    explicit Connection(ScopedAppStreams::Admission admission, std::string_view target, Held* held = nullptr)
        : lease(std::move(admission.writer)), client(open(target, held)) {}

    void close() {
        if (client.value >= 0) platform::close_socket(client.take());
    }
    void join() {
        close();
        for (auto& thread : responders) if (thread.joinable()) thread.join();
        if (failure) std::rethrow_exception(failure);
    }

    std::string read_to(std::string_view marker, bool eof = false) {
        std::string bytes;
        const auto end = Deadline::now() + 2s;
        while (Deadline::now() < end && bytes.size() < 2048) {
            char piece[256];
            const auto n = ::recv(client.value, piece, sizeof(piece), MSG_DONTWAIT);
            if (n > 0) {
                bytes.append(piece, n);
                if (!marker.empty() && bytes.find(marker) != std::string::npos) return bytes;
            } else if (n == 0 && eof) return bytes;
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) std::this_thread::sleep_for(1ms);
            else break;
        }
        throw std::runtime_error("same-heap loopback response missing expected boundary: " + bytes);
    }

    std::shared_ptr<Lease> lease;

private:
    tcp::Fd open(std::string_view target, Held* held) {
        sockaddr_in at{};
        const auto listener = tcp::listen(at);
        return tcp::connect_using(at, listener.value, target, [this, target = std::string(target), held](
                   const auto& head, auto& writer, auto until, const std::function<bool()>& disconnected) {
            try {
                check(head.method == "GET" && head.target == target && head.framing == http::BodyFraming::None,
                      "fixture HTTP writer did not own the expected App lease");
                check(lease->claim_writer(), "duplicate or cross-thread stream writer claim");
                check(!lease->claim_writer(), "writer claim was not once-only");
                bool hold_done = false;
                while (Deadline::now() < until) {
                    using Term = Lease::Terminal;
                    if (disconnected()) lease->disconnect();
                    if (lease->terminal() != Term::Pending) return;
                    auto offer = lease->take();
                    if (!offer) { std::this_thread::sleep_for(1ms); continue; }
                    auto mixed = offer->receipt;
                    ++mixed.request.generation;
                    check(!lease->authorize(mixed), "later request generation authorized old writer output");
                    if (!lease->authorize(offer->receipt)) continue;
                    auto rc = http::StreamStatus::Failed;
                    if (offer->receipt.kind == Lease::Kind::Open)
                        rc = writer.start(200, {{"Content-Type", "text/plain; charset=utf-8"}}, {});
                    if (offer->receipt.kind == Lease::Kind::Chunk) {
                        rc = writer.write(offer->bytes);
                        if (held && !hold_done) {
                            held->ready.set_value(offer->receipt);
                            hold_done = true;
                            while (!held->released.load() && Deadline::now() < until) {
                                if (disconnected()) {
                                    lease->disconnect();
                                    held->aborted = true;
                                }
                                std::this_thread::sleep_for(1ms);
                            }
                        }
                    }
                    if (offer->receipt.kind == Lease::Kind::Finish) rc = writer.finish();
                    mixed = offer->receipt;
                    ++mixed.scope.scope;
                    check(!lease->complete(mixed, true), "cross-scope writer ACK reclaimed live stream credit");
                    check(lease->complete(offer->receipt, rc == http::StreamStatus::Ready) &&
                          !lease->complete(offer->receipt, true), "writer receipt did not release exactly once");
                }
                lease->disconnect();
            } catch (...) {
                failure = std::current_exception();
                lease->disconnect();
            }
        }, responders, 3s);
    }

    std::exception_ptr failure;
    std::vector<std::jthread> responders;
public:
    tcp::Fd client;
};

void verify(std::shared_ptr<const nvr::Image> image) {
    bool refused = false;
    try { (void)ScopedAppProfileV1::verify(image); } catch (const std::invalid_argument&) { refused = true; }
    check(refused, "buffered v1 profile admitted new v2 stream imports");
    Driver driver(image);
    Held held;
    auto ready = held.ready.get_future();
    auto a = driver.admit("/?alpha");
    Connection alpha(a, "/?alpha", &held);
    driver.until([&] { return ready.wait_for(0ms) == std::future_status::ready; });
    const auto old = ready.get();
    check(!a.writer->complete(old, true) && a.writer->owns_physical(old) && alpha.read_to("/?alpha:11").find("|done") == std::string::npos,
          "first stream did not expose only its prefix before blocking its writer ACK");

    auto b = driver.admit("/?beta");
    Connection beta(b, "/?beta");
    check(driver.take(b.key) == Lease::Terminal::Complete && a.writer->owns_physical(old) &&
          beta.read_to("0\r\n\r\n").find("/?beta:12") != std::string::npos,
          "another stream did not advance in the same heap while alpha's physical chunk was held");
    beta.join();
    held.released = true;
    check(driver.take(a.key) == Lease::Terminal::Complete &&
          alpha.read_to("0\r\n\r\n").find("|done") != std::string::npos,
          "held real stream did not resume then finish after its structured request exited");
    alpha.join();

    Held reset;
    auto under_reset = reset.ready.get_future();
    auto c = driver.admit("/?reset");
    Connection lost(c, "/?reset", &reset);
    driver.until([&] { return under_reset.wait_for(0ms) == std::future_status::ready; });
    const auto debt = under_reset.get();
    (void)lost.read_to("/?reset:13");
    const linger immediate{1, 0};
    check(::setsockopt(lost.client.value, SOL_SOCKET, SO_LINGER, &immediate, sizeof(immediate)) == 0,
          "could not trigger exact loopback TCP reset");
    lost.close();
    driver.until([&] { return reset.aborted.load(); });
    check(c.writer->terminal() == Lease::Terminal::Truncated && c.writer->owns_physical(debt) && !driver.can_take(c.key),
          "TCP reset released writer-owned debt before the exact physical ACK");

    auto d = driver.admit("/?peer");
    check(d.key.slot != c.key.slot, "cancelled slot was reused while physically owned");
    Connection peer(d, "/?peer");
    check(driver.take(d.key) == Lease::Terminal::Complete &&
          peer.read_to("0\r\n\r\n").find("/?peer:14") != std::string::npos,
          "reset of one request contaminated its surviving App peer");
    peer.join();
    reset.released = true;
    check(driver.take(c.key) == Lease::Terminal::Truncated, "cancelled stream gained a successful finish");
    lost.join();

    auto e = driver.admit("/?oversize");
    check(e.key.slot == c.key.slot && e.key.generation != c.key.generation &&
          !e.writer->owns_physical(debt), "retired receipt still owned the recycled slot");
    Connection excess(e, "/?oversize");
    check(driver.take(e.key) == Lease::Terminal::Truncated, "oversize response was represented as a complete stream");
    const auto prefix = excess.read_to("", true);
    check(prefix.find("/?oversize:15") != std::string::npos && prefix.find("0\r\n\r\n") == std::string::npos,
          "oversize response erased its visible prefix or sent an invalid terminal chunk");
    excess.join();

    auto f = driver.admit("/?soft-cut");
    Connection soft(f, "/?soft-cut");
    check(driver.take(f.key) == Lease::Terminal::Truncated, "soft allowance exhaustion completed a published stream");
    const auto withheld = soft.read_to("", true);
    check(withheld.find("/?soft-cut:16") != std::string::npos && withheld.find("|soft") == std::string::npos &&
          withheld.find("0\r\n\r\n") == std::string::npos, "soft allowance exposed prohibited bytes or a finish");
    soft.join();
    auto g = driver.admit("/?healthy");
    Connection healthy(g, "/?healthy");
    check(driver.take(g.key) == Lease::Terminal::Complete && healthy.read_to("0\r\n\r\n").find("/?healthy:17") != std::string::npos,
          "soft writer cancellation killed the App root or changed its prior committed state");
    healthy.join();
    driver.drain();

    // The VM acknowledged close intent, then a descendant exhausted its
    // hard scope allowance. The staged close was not an HTTP terminator.
    Driver faulty(std::move(image));
    auto h = faulty.admit("/?post-close-fault");
    Connection unfinished(h, "/?post-close-fault");
    faulty.until_failure();
    const auto partial = unfinished.read_to("", true);
    check(h.writer->terminal() == Lease::Terminal::Truncated &&
          partial.find("/?post-close-fault:11") != std::string::npos && partial.find("|done") != std::string::npos &&
          partial.find("0\r\n\r\n") == std::string::npos,
          "a hard fault after close intent forged a successful HTTP terminator");
    unfinished.join();
}
} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected compiled v2 streaming SDK App");
        std::ifstream input(argv[1], std::ios::binary);
        check(bool(input), "unable to open compiled App");
        const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(input), {}};
        verify(std::make_shared<const nvr::Image>(nvr::load(bytes)));
        std::cout << "scoped stream v2 same-heap loopback passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
