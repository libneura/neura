#pragma once

#include "nvm/app_services.hpp"
#include "nvm/providers.hpp"
#include "nvr/format.hpp"
#include "server/request_execution.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cstring>

namespace neura::server {

// A bounded in-memory ServerExchange for the trusted local bodyless App,
// plus separately authorized fixture ingress. It never owns a socket,
// database, session, environment or ambient console.
class BodylessAppExchange final : public nvm::ServerExchange {
public:
    struct Response {
        std::uint32_t status;
        nvm::HeaderPairs headers;
        std::string body;
    };

    BodylessAppExchange(nvm::ServerRequest request, std::size_t reply_bytes, std::size_t frame_payload, bool timed = false,
                        bool startup = false)
        : request_(std::move(request)), reply_bytes_(reply_bytes), frame_payload_(frame_payload) {
        if (startup && request_->kind == nvm::ServerRequest::startup_check) {
            auto check = *request_;
            check.kind = nvm::ServerRequest::request;
            if (supported(check, /*timed=*/false)) return;
        }
        if (startup || !supported(*request_, timed)) throw std::invalid_argument("unsupported bodyless App request");
    }

    static bool supported(const nvm::ServerRequest& request, bool timed = false) {
        if (request.kind != nvm::ServerRequest::request || request.method != "GET" || request.scheme != "http" ||
            request.target.empty() || request.target.front() != '/' || request.deadline < 0 || (!timed && request.deadline != 0) || request.body_length != 0)
            return false;
        if (!nvr::valid_utf8(request.target) || !nvr::valid_utf8(request.request_id) ||
            !nvr::valid_utf8(request.peer)) return false;
        for (const auto& [name, value] : request.headers) {
            if (!nvm::valid_header_name(name) || !nvm::valid_header_value(value) || !nvr::valid_utf8(value) ||
                !one_of(name, {"host", "accept", "accept-encoding", "user-agent", "content-length"}) ||
                (one_of(name, {"content-length"}) && value != "0")) return false;
        }
        return true;
    }

    // This separate internal input profile accepts only already framed,
    // plain local POSTs with a canonical bounded declared length. The wire
    // uses -1 so a revoked partial upload can end without inventing bytes.
    // The actual SDK observes the validated positive declared length.
    static constexpr std::size_t max_bounded_ingress = 256;
    static std::optional<std::size_t> bounded_ingress_size(const nvm::ServerRequest& request) {
        if (request.kind != nvm::ServerRequest::request || request.method != "POST" || request.scheme != "http" ||
            request.target.empty() || request.target.front() != '/' || request.deadline < 0 || request.body_length != -1 ||
            !nvr::valid_utf8(request.target) || !nvr::valid_utf8(request.request_id) || !nvr::valid_utf8(request.peer))
            return {};
        std::optional<std::size_t> length;
        for (const auto& [name, value] : request.headers) {
            if (!nvm::valid_header_name(name) || !nvm::valid_header_value(value) || !nvr::valid_utf8(value) ||
                !one_of(name, {"host", "accept", "accept-encoding", "user-agent", "content-length", "content-type"}))
                return {};
            if (one_of(name, {"content-length"})) {
                if (length || value.empty() || value.front() == '0') return {};
                std::size_t checked = 0;
                const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), checked);
                if (ec != std::errc{} || end != value.data() + value.size() || !checked || checked > max_bounded_ingress)
                    return {};
                length = checked;
            }
        }
        return length;
    }

    static std::shared_ptr<BodylessAppExchange> bounded_ingress(
            nvm::ServerRequest request, std::size_t reply_bytes, std::size_t frame_payload,
            std::function<void(std::uint64_t)> on_park) {
        const auto length = bounded_ingress_size(request);
        if (!length) throw std::invalid_argument("unsupported bounded App ingress");
        request.body_length = static_cast<std::int64_t>(*length);
        return std::shared_ptr<BodylessAppExchange>(
            new BodylessAppExchange(std::move(request), reply_bytes, frame_payload, *length, std::move(on_park)));
    }

    bool ingress_bytes(std::span<const std::uint8_t> part) {
        require_owner();
        if (!ingress_ || ingress_->revoked || ingress_->end || part.empty() || part.size() > ingress_->expected - ingress_->received)
            return false;
        std::memcpy(ingress_->data.data() + ingress_->received, part.data(), part.size());
        ingress_->received += part.size();
        wake_body();
        return true;
    }

    bool ingress_end() {
        require_owner();
        if (!ingress_ || ingress_->revoked || ingress_->end || ingress_->expected != ingress_->received) return false;
        ingress_->end = true;
        wake_body();
        return true;
    }

    void revoke_ingress() {
        require_owner();
        if (!ingress_) return;
        ingress_->revoked = true;
        ingress_->readiness.reset();
        ingress_->data.fill(0);
        discard_response();
    }

    std::optional<nvm::ServerRequest> next() override {
        require_owner();
        return std::exchange(request_, {});
    }
    std::uint32_t read_body(std::size_t max, std::string& out) override {
        require_owner();
        out.clear();
        if (!ingress_) return 0;
        if (ingress_->revoked) return nvm::host_error::cancelled;
        if (!body_ready()) return nvm::host_error::busy; // defensive, no synchronous fallback
        const auto count = std::min(max, ingress_->received - ingress_->read);
        out.assign(ingress_->data.data() + ingress_->read, count);
        ingress_->read += count;
        return 0;
    }

    std::uint32_t respond(std::uint32_t status, const nvm::HeaderPairs& headers, std::string_view body, bool complete) override {
        require_owner();
        if (!complete) return nvm::host_error::unsupported;
        if (ingress_ && ingress_->revoked) return nvm::host_error::cancelled;
        if (status < 200 || status > 599 || response_) return nvm::host_error::invalid_input;
        if (body.size() > reply_bytes_ || body.size() > frame_payload_) return nvm::host_error::too_large;
        // Mirrors encode_head's fixed fields and two 32-bit string lengths
        // per header. The host is the only future HTTP framing authority.
        if (frame_payload_ < 16) return nvm::host_error::too_large;
        auto left = frame_payload_ - 16;
        for (const auto& [name, value] : headers) {
            if (!one_of(name, {"content-type", "cache-control"})) return nvm::host_error::invalid_input;
            if (left < 8 || name.size() > left - 8 || value.size() > left - 8 - name.size())
                return nvm::host_error::too_large;
            left -= 8 + name.size() + value.size();
        }
        if ((status == 204 || status == 304) && !body.empty()) return nvm::host_error::invalid_input;
        response_.emplace(Response{status, headers, std::string(body)});
        return 0;
    }

    std::uint32_t write_body(std::string_view) override { return nvm::host_error::unsupported; }
    std::uint32_t close_body() override { return nvm::host_error::unsupported; }
    std::optional<std::string> config(std::string_view) override { return std::nullopt; }
    std::uint32_t session(nvm::SessionOperation, std::string_view, std::string_view, std::string&) override {
        return nvm::host_error::capability_denied;
    }
    void log(std::uint32_t, std::string_view, const nvm::HeaderPairs&) override {}
    std::uint32_t metric(std::string_view, std::uint32_t, std::int64_t) override {
        return nvm::host_error::capability_denied;
    }

    std::optional<Response> take_response() {
        require_owner();
        return std::exchange(response_, {});
    }

    static RequestExecution::Services providers(const nvr::Image& image,
                                                 std::shared_ptr<BodylessAppExchange> exchange) {
        if (image.transferable_layouts || image.native_library || !image.callbacks.empty())
            throw std::invalid_argument("bodyless App profile requires a verified serial image without native interoperability");
        return bind_local(image, std::move(exchange), {}, Profile::Bodyless);
    }

private:
    friend class VersionedAppRoot;
    friend class InitializedAppSeed;
    friend class InitializedAppRecord;

    enum class Profile { Bodyless, VersionedPreview, PureSeed, PureRecordCheckpoint };

    // Separately verified fixture profiles may authorize these exact
    // private names only. None can override a stock App role, widen the
    // installed bodyless profile, or opt in just by guest import naming.
    static bool extension_allowed(Profile profile, const nvm::HostSignature& signature) {
        if (signature.version != 1) return false;
        if (profile == Profile::VersionedPreview)
            return signature.name == "neura.service.preview.read_i64" ||
                   signature.name == "neura.service.preview.stage_i64" ||
                   signature.name == "neura.service.preview.await_i64";
        if (profile == Profile::PureSeed) return signature.name == "neura.service.snapshot.seed_i64";
        if (profile == Profile::PureRecordCheckpoint)
            return signature.name == "neura.service.snapshot.record_i64_pair" ||
                   signature.name == "neura.service.snapshot.record_i64_owned_leaf";
        return false;
    }

    static RequestExecution::Services bind_local(const nvr::Image& image,
                                                  std::shared_ptr<BodylessAppExchange> exchange,
                                                  RequestExecution::Services services, Profile profile) {
        if (!exchange) throw std::invalid_argument("missing bodyless App provider owner");
        auto state = std::make_shared<AppState>(std::move(exchange));
        nvm::HostRegistry allowed;
        for (const auto& service : services) {
            if (!service || !extension_allowed(profile, service->signature()) || service->background())
                throw std::invalid_argument("ineligible private bodyless App provider");
            allowed.add(*service);
        }
        for (const auto& import : image.imports) {
            if (allowed.find(import.name, import.interface_version)) continue;
            std::unique_ptr<Local> service;
            if (import.name == "neura.console.write" && import.interface_version == 1) {
                // Std.App.run's diagnostic fallback is a recognized ABI
                // stub only. It never writes inherited stdout/stderr.
                service = std::make_unique<Local>(state, console_signature(), nullptr);
            } else if (const auto role = provider_role(import.name); role != ProviderRole::Ineligible) {
                if (auto* existing = state->registry.find(import.name, import.interface_version)) {
                    // Retain the real ABI's compatibility, not the App
                    // logger capability. No stdout, callback or exporter.
                    service = std::make_unique<Local>(state, existing->signature(),
                        role == ProviderRole::DeniedEffect ? nullptr : existing);
                }
            }
            if (!service) throw nvm::BindError("unsupported bodyless App provider: " + import.name);
            allowed.add(*service);
            services.push_back(std::move(service));
        }
        // Validate the full image ABI before admission, including the
        // known stubs. This is not a bind from arbitrary imported types.
        (void)nvm::bind(image, allowed);
        return services;
    }

    enum class ProviderRole { OwnedExchange, RestrictedBody, DeniedEffect, Ineligible };

    static ProviderRole provider_role(std::string_view name) {
        if (name == "neura.http.server.next" || name == "neura.http.server.respond")
            return ProviderRole::OwnedExchange;
        // The real App API sees empty reads and no streaming; these are
        // bounded compatibility adapters, not permission for transport I/O.
        if (name == "neura.http.server.body.read" || name == "neura.http.server.body.close" ||
            name == "neura.http.server.body.write")
            return ProviderRole::RestrictedBody;
        if (name == "neura.app.log") return ProviderRole::DeniedEffect;
        // No fallback to the ordinary registry for config, sessions,
        // metrics, blocking native providers or future provider families.
        return ProviderRole::Ineligible;
    }

    struct Ingress {
        Ingress(std::size_t size, std::function<void(std::uint64_t)> observe_park)
            : expected(size), report_park(std::move(observe_park)) {}
        std::array<char, max_bounded_ingress> data{};
        const std::size_t expected;
        std::function<void(std::uint64_t)> report_park;
        std::size_t received = 0, read = 0;
        std::weak_ptr<RequestReadiness> readiness;
        bool end = false, revoked = false;
    };

    BodylessAppExchange(nvm::ServerRequest request, std::size_t reply_bytes, std::size_t frame_payload,
                        std::size_t ingress_bytes, std::function<void(std::uint64_t)> on_park)
        : request_(std::move(request)), reply_bytes_(reply_bytes), frame_payload_(frame_payload),
          ingress_(std::make_unique<Ingress>(ingress_bytes, std::move(on_park))) {}

    bool body_ready() const {
        return ingress_ && (ingress_->revoked || ingress_->end || ingress_->received != ingress_->read);
    }

    void wake_body() {
        if (auto pending = ingress_->readiness.lock()) pending->signal();
    }
    void discard_response() { response_.reset(); }

    struct OwnerToken {};
    static const std::shared_ptr<const OwnerToken>& owner_thread() {
        static thread_local const auto owner = std::make_shared<const OwnerToken>();
        return owner;
    }

    void require_owner() const {
        // A recycled OS/C++ thread id must not inherit a retired owner's
        // authority. This identity remains distinct while an exchange lives.
        if (owner_.get() != owner_thread().get())
            throw std::logic_error("bodyless App provider must run on its owner thread");
    }

    class BindingLease {
    public:
        explicit BindingLease(std::shared_ptr<BodylessAppExchange> owner) : exchange(std::move(owner)) {
            exchange->require_owner();
            if (exchange->live_binding_.exchange(true))
                throw std::invalid_argument("bodyless App exchange already has a live provider binding");
        }
        BindingLease(const BindingLease&) = delete;
        BindingLease& operator=(const BindingLease&) = delete;
        ~BindingLease() { exchange->live_binding_.store(false); }
        const std::shared_ptr<BodylessAppExchange> exchange;
    };

    struct AppState {
        // Last to destruct, after virtual provider and registry state has
        // been dropped. There is no external resource or completion debt.
        const BindingLease lease;
        nvm::ApplicationServices services;
        nvm::HostRegistry registry;

        explicit AppState(std::shared_ptr<BodylessAppExchange> owned)
            : lease(std::move(owned)), services(lease.exchange.get(), /*http_server=*/true, /*app=*/false,
                                             lease.exchange->reply_bytes_) {
            services.register_all(registry);
        }
    };

    // Calling invoke is safe only for these exact App bindings and this
    // exchange. We never wrap arbitrary HostService implementations.
    class Local final : public AsyncRequestService {
    public:
        Local(std::shared_ptr<AppState> state, nvm::HostSignature signature, nvm::HostService* service)
            : state_(std::move(state)), signature_(std::move(signature)), service_(service) {}
        const nvm::HostSignature& signature() const override { return signature_; }
        Started begin_async(const nvm::HostRequest& request, std::shared_ptr<RequestReadiness> readiness) override {
            auto& app = *state_->lease.exchange;
            app.require_owner();
            if (!service_) return nvm::HostCompletion::failed({nvm::host_error::capability_denied, {}, {}});
            if (!app.ingress_ || signature_.name != "neura.http.server.body.read" || signature_.version != 1 ||
                app.request_ || request.arguments.size() != 1 ||
                std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(request.arguments.front().bits)) < 1 ||
                app.body_ready())
                return service_->invoke(request);
            if (!app.ingress_->readiness.expired())
                throw std::logic_error("bounded App waited on two input operations");
            app.ingress_->readiness = readiness;
            if (auto report = std::exchange(app.ingress_->report_park, {})) report(request.sequence);
            nvm::PendingOperation op;
            op.attempt = [state = state_, service = service_, request](bool cancelled) -> std::optional<nvm::HostCompletion> {
                auto& exchange = *state->lease.exchange;
                exchange.require_owner();
                if (cancelled || exchange.ingress_->revoked) {
                    exchange.ingress_->readiness.reset();
                    return nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}});
                }
                if (!exchange.body_ready()) return std::nullopt;
                exchange.ingress_->readiness.reset();
                return service->invoke(request); // exact installed App ABI conversion
            };
            return op;
        }
    private:
        const std::shared_ptr<AppState> state_;
        const nvm::HostSignature signature_;
        nvm::HostService* const service_;
    };

    static nvm::HostSignature console_signature() {
        using Kind = nvr::TypeKind;
        const nvm::HostType i32{Kind::Signed, 32}, u32{Kind::Unsigned, 32}, u8{Kind::Unsigned, 8};
        return {"neura.console.write", 1, {i32, nvm::HostType{Kind::List, {u8}}}, i32, u32};
    }

    static bool one_of(std::string_view name, std::initializer_list<std::string_view> choices) {
        for (auto choice : choices) {
            if (std::ranges::equal(name, choice, [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b; }))
                return true;
        }
        return false;
    }

    const std::shared_ptr<const OwnerToken> owner_ = owner_thread();
    std::atomic<bool> live_binding_{false};
    std::optional<nvm::ServerRequest> request_;
    const std::size_t reply_bytes_, frame_payload_;
    std::optional<Response> response_;
    std::unique_ptr<Ingress> ingress_;
};

} // namespace neura::server
