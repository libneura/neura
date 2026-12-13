// Test executable only. The verified local fixture runs without credentials
// or external providers here, not in the installed neura-server-host.
#include "server/http_listener.hpp"
#include "server/http_writer_bridge.hpp"
#include "server/scoped_app_registry.hpp"
#include "nvm/providers.hpp"

#include <csignal>
#include <fstream>
#include <future>
#include <iostream>
#include <poll.h>
#include <syncstream>

using namespace neura;
using namespace neura::server;
using namespace std::chrono_literals;
using Clock = ScopedAppRegistry::Clock;
using Receipt = ScopedAppRegistry::Receipt;
using Key = HttpWriterMailbox::Key;
constexpr unsigned lanes = 2;
constexpr unsigned mailbox_slots = 3;
constexpr unsigned bytes = 1024;
constexpr auto no_drain = std::numeric_limits<Clock::duration::rep>::max();

std::atomic<bool> stopping{false};
static_assert(std::atomic<bool>::is_always_lock_free);
extern "C" void stop_host(int) { stopping.store(true, std::memory_order_relaxed); }

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

class Signature final : public nvm::HostService {
public:
    explicit Signature(nvm::HostSignature signature) : signature_(std::move(signature)) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    nvm::HostCompletion invoke(const nvm::HostRequest&) override { throw std::logic_error("fixture handles VM events"); }
private:
    nvm::HostSignature signature_;
};

const nvm::HostType word{nvr::TypeKind::Unsigned, 64};
const nvm::HostType status{nvr::TypeKind::Unsigned, 32};
const nvm::HostType text{nvr::TypeKind::Text};

struct Control {
    std::atomic<Clock::duration::rep> cutoff{no_drain};
    std::atomic<bool> stopped{false};
    std::atomic<bool> failed{false};
};

// Exclusively driver-owned; no HTTP writer, transport socket or request
// pointer is stored here. The actual loopback frontend stays on its own
// connection-owner threads.
class DynamicDriver {
public:
    DynamicDriver(const nvr::Image& image, std::shared_ptr<HttpWriterMailbox> box, Control& state)
        : box_(std::move(box)), watch_(box_->watch()), control_(state), modes_(image.imports.size(), 2),
          vm_(image, std::span<const std::string>{}, limits()), routes_(vm_, lanes) {
        check(image.transferable_layouts.has_value() && !image.native_library && image.callbacks.empty(),
              "dynamic fixture requires a verified non-native scoped image");
        nvm::HostRegistry registry;
        registry.add(receive_);
        registry.add(permit_);
        registry.add(respond_);
        for (auto* service : nvm::bind(image, registry).services) {
            if (service == &receive_) operations_.push_back(Receipt::Kind::Assign);
            else if (service == &permit_) operations_.push_back(Receipt::Kind::Permit);
            else if (service == &respond_) operations_.push_back(Receipt::Kind::Respond);
            else throw std::runtime_error("unexpected App fixture provider");
        }
        receives_.reserve(lanes);
    }

    std::array<std::optional<Key>, lanes + 1> keys() const {
        std::array<std::optional<Key>, lanes + 1> keys{};
        keys.back() = staging_;
        for (unsigned i = 0; i < lanes; ++i) if (links_[i]) keys[i] = links_[i]->physical;
        return keys;
    }

    void run(const std::function<void()>& ready) {
        const auto limit = Clock::now() + 20s;
        bool ready_sent = false;
        while (Clock::now() < limit) {
            box_->consume_wake();
            const auto cut = control_.cutoff.load();
            const bool draining = cut != no_drain;
            if (draining) routes_.begin_drain(Clock::time_point(Clock::duration(cut)));
            routes_.expire();
            for (auto& link : links_) if (link && box_->take_cancellation(link->physical))
                routes_.cancel(link->logical);

            for (auto& link : links_) if (link) {
                if (auto out = routes_.take(link->logical)) {
                    std::optional<http::BufferedResponse> buffered;
                    if (out->result == ScopedAppRegistry::Result::Response && out->response) {
                        buffered.emplace();
                        buffered->status = static_cast<int>(out->response->status);
                        buffered->headers.push_back({"Content-Type", "text/plain; charset=utf-8"});
                        buffered->body = std::move(out->response->body);
                    }
                    check(box_->complete(link->physical, std::move(buffered)), "physical HTTP mailbox route went stale");
                    link.reset();
                }
            }

            if (!draining) attach();
            const bool physical = std::ranges::any_of(links_, [](const auto& link) { return link.has_value(); });
            if (!draining && box_->has_queued() && std::ranges::all_of(links_, [](const auto& link) { return bool(link); })) {
                if (!reported_queued_) std::osyncstream(std::cout) << "queued HTTP work\n" << std::flush_emit;
                reported_queued_ = true;
            } else reported_queued_ = false;
            for (auto it = receives_.begin(); it != receives_.end();) {
                if (auto receipt = routes_.assign(*it)) {
                    if (!routes_.settle(*receipt)) routes_.expire(); // Clock can pass while the local receipt is prepared.
                    it = receives_.erase(it);
                } else if (draining && !physical) {
                    // No scope will be assigned after drain. Return the
                    // exact receive error so its enclosing lane can close.
                    vm_.deliver(it->request.sequence, nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}}));
                    it = receives_.erase(it);
                } else ++it;
            }
            if (!ready_sent && receives_.size() == lanes) {
                ready();
                ready_sent = true;
            }

            const auto event = vm_.advance_slice(64);
            if (!event) continue;
            switch (event->kind) {
            case nvm::Event::Kind::HostRequest: host(*event); continue;
            case nvm::Event::Kind::Cancel: {
                const auto link = std::ranges::find_if(links_, [&](const auto& candidate) {
                    return candidate && candidate->held && candidate->held->sequence == event->sequence;
                });
                check(routes_.cancellation_event(*event), "unexpected live service cancellation route");
                if (link != links_.end()) std::osyncstream(std::cout) << "cancel " << (*link)->target << '\n' << std::flush_emit;
                continue;
            }
            case nvm::Event::Kind::Completed:
                check(draining && !physical && receives_.empty() && event->status == 0,
                      "App service root exited without a complete drain");
                return;
            case nvm::Event::Kind::Trapped:
                throw std::runtime_error("fixture App trapped: " + event->trap.detail);
            case nvm::Event::Kind::Poll:
                check(!event->timer, "fixture profile does not permit VM timers");
                continue;
            case nvm::Event::Kind::Waiting:
                check(!event->timer, "fixture profile does not permit VM timers");
                break;
            }

            // Park the owner when every request lane is idle or waiting.
            // The writer mailbox and drain wake it without a per-task fd.
            pollfd wait{watch_.descriptor(), POLLIN, 0};
            if (::poll(&wait, 1, 10) < 0 && errno != EINTR)
                throw std::runtime_error("fixture mailbox wait failed");
        }
        throw std::runtime_error("dynamic fixture hard run limit exceeded");
    }

private:
    struct Link {
        Key physical;
        ScopedAppRegistry::Key logical;
        std::string target;
        std::optional<Receipt> held{};
    };

    nvm::RunLimits limits() const {
        nvm::RunLimits l;
        l.tier = 0;
        l.jit = jit::Mode::Off;
        l.tier_check_off = "local dynamic App fixture";
        l.host_scope_tracking = true;
        l.host_modes = &modes_;
        l.max_steps = 2'000'000;
        l.max_heap_cells = 65'536;
        l.max_tasks = 8;
        l.max_pending_requests = lanes;
        l.max_queued_messages = 16;
        return l;
    }

    void attach() {
        for (auto& link : links_) if (!link) {
            auto pending = box_->take();
            if (!pending) return;
            staging_ = pending->key;
            auto logical = routes_.enqueue(pending->request.target, pending->deadline);
            if (logical) link.emplace(Link{pending->key, *logical, std::move(pending->request.target)});
            else check(box_->complete(pending->key, std::nullopt), "could not reject unmapped HTTP scope");
            staging_.reset();
        }
    }

    void host(const nvm::Event& event) {
        check(event.request.import < operations_.size() &&
              vm_.scoped_host_request_scope(event.task, event.request.sequence),
              "fixture guest host call lacked actual request-scope authority");
        const auto& args = event.request.arguments;
        switch (operations_[event.request.import]) {
        case Receipt::Kind::Assign:
            check(receives_.size() < lanes, "guest exceeded declared receive capacity");
            receives_.push_back(event);
            return;
        case Receipt::Kind::Permit: {
            check(args.size() == 1, "invalid guest permit arguments");
            auto route = routes_.permit(event, args[0].bits);
            if (!route) {
                // An already-expired/disconnected slot may reach this
                // cooperative host boundary before a VM Cancel event.
                vm_.deliver(event.request.sequence, nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}}));
                return;
            }
            const auto found = std::ranges::find_if(links_, [&](const auto& link) { return link && link->logical == route->request; });
            check(found != links_.end(), "scoped provider escaped its HTTP ownership");
            if ((*found)->target.starts_with("/?hold-")) {
                (*found)->held = *route;
                std::osyncstream(std::cout) << "held " << (*found)->target << '\n' << std::flush_emit;
            } else if (!routes_.settle(*route)) routes_.expire();
            return;
        }
        case Receipt::Kind::Respond: {
            check(args.size() == 3 && args[1].bits <= UINT32_MAX, "invalid guest response arguments");
            auto route = routes_.respond(event, args[0].bits, static_cast<std::uint32_t>(args[1].bits), args[2].bytes);
            if (!route) {
                vm_.deliver(event.request.sequence, nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}}));
                return;
            }
            if (!routes_.settle(*route)) routes_.expire();
            return;
        }
        }
    }

    std::shared_ptr<HttpWriterMailbox> box_;
    nvm::ReactorWakeup::Watch watch_;
    Control& control_;
    const std::vector<std::uint8_t> modes_;
    nvm::Execution vm_;
    ScopedAppRegistry routes_;
    Signature receive_{{"neura.service.scoped.receive", 1, {}, {nvr::TypeKind::Object, {word, text}}, status}};
    Signature permit_{{"neura.service.scoped.permit", 1, {word}, {}, status}};
    Signature respond_{{"neura.service.scoped.respond", 1, {word, status, text}, {}, status}};
    std::vector<Receipt::Kind> operations_;
    std::vector<nvm::Event> receives_;
    std::array<std::optional<Link>, lanes> links_{};
    std::optional<Key> staging_{};
    bool reported_queued_ = false;
};

int serve(const nvr::Image& image) {
    std::signal(SIGTERM, stop_host);
    std::signal(SIGINT, stop_host);
    nvm::ResourceAmounts allowances{};
    allowances[static_cast<unsigned>(nvm::RetainedResource::QueuedWork)] = mailbox_slots;
    allowances[static_cast<unsigned>(nvm::RetainedResource::ManagedBytes)] = mailbox_slots * bytes * 2;
    auto box = std::make_shared<HttpWriterMailbox>(mailbox_slots, bytes, bytes, nvm::ResourceBudget(allowances));
    Control control;
    std::promise<void> app_initialized;
    auto ready = app_initialized.get_future();
    std::jthread owner([&] {
        bool announced = false;
        std::unique_ptr<DynamicDriver> driver;
        try {
            driver = std::make_unique<DynamicDriver>(image, box, control);
            driver->run([&] { app_initialized.set_value(); announced = true; });
        } catch (...) {
            auto keys = driver ? driver->keys() : std::array<std::optional<Key>, lanes + 1>{};
            driver.reset(); // Retire the whole failed VM before physical credit release.
            for (const auto key : keys) if (key) box->complete(*key, std::nullopt);
            box->begin_drain();
            control.failed.store(true);
            if (!announced) app_initialized.set_exception(std::current_exception());
            else try { throw; } catch (const std::exception& e) { std::cerr << e.what() << '\n'; }
        }
        control.stopped.store(true);
    });

    std::stop_source close_connections;
    struct Responder { std::jthread worker; std::shared_ptr<std::atomic<bool>> done; };
    std::vector<Responder> active;
    auto drain = [&] {
        const auto deadline = Clock::now() + 1s;
        control.cutoff.store(deadline.time_since_epoch().count());
        box->begin_drain(); // Also wakes the VM owner.
        if (owner.joinable()) owner.join();
        while (box->active() && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
        close_connections.request_stop();
        active.clear();
    };

    try {
        check(ready.wait_for(2s) == std::future_status::ready, "guest request lanes never reached initial readiness");
        ready.get();
        http::ListenerLimits limits;
        limits.connections = 8;
        limits.http.http2.tls = false;
        limits.http.request_timeout = 1200ms;
        const http::ListenEndpoint bind{"127.0.0.1", 0, std::nullopt};
        http::ListenerSet listener(std::span(&bind, 1), limits);
        const auto port = listener.endpoints().front().port;
        const std::string authority = "127.0.0.1:" + std::to_string(port);
        std::osyncstream(std::cout) << "dynamic scoped App ready " << port << '\n' << std::flush_emit;

        while (!stopping.load(std::memory_order_relaxed) && !control.stopped.load()) {
            std::erase_if(active, [](const Responder& owner) { return owner.done->load(); });
            auto result = listener.accept_until(Clock::now() + 20ms);
            if (result.status != http::AcceptStatus::Accepted) continue;
            auto done = std::make_shared<std::atomic<bool>>(false);
            auto connection = std::move(*result.connection);
            if (connection.peer_address() != "127.0.0.1") continue;
            const auto stop = close_connections.get_token();
            active.push_back({std::jthread([done, box, authority, stop, connection = std::move(connection)]() mutable {
                try {
                    (void)std::move(connection).serve_observed([&](const http::RequestHead& head, http::RequestBody&,
                        http::ResponseWriter& writer, Clock::time_point deadline, const http::TcpFailureProbe& failed) {
                        if (std::ranges::count_if(head.headers, [](const auto& header) { return header.name == "host"; }) != 1 ||
                            std::ranges::none_of(head.headers, [&](const auto& header) {
                                return header.name == "host" && header.value == authority;
                            })) {
                            if (writer.start(421, {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
                            return;
                        }
                        nvm::ServerRequest request;
                        request.method = head.method;
                        request.target = head.target;
                        request.scheme = "http";
                        request.peer = "127.0.0.1";
                        for (const auto& [name, value] : head.headers) {
                            if (name == "connection" && (value == "close" || value == "keep-alive")) continue;
                            request.headers.emplace_back(name, value);
                        }
                        serve_bodyless_mailbox(box, std::move(request), head, writer, deadline, failed);
                    }, stop);
                } catch (...) {}
                done->store(true);
            }), done});
        }
    } catch (...) {
        drain();
        throw;
    }
    drain();
    return control.failed.load() ? 1 : 0;
}

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected compiled dynamic scoped SDK App fixture");
        std::ifstream file(argv[1], std::ios::binary);
        check(static_cast<bool>(file), "could not read SDK App fixture");
        const std::vector<std::uint8_t> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>{});
        return serve(nvr::load(code));
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
