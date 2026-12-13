#pragma once

#include "nvm/app_services.hpp"
#include "nvm/providers.hpp"
#include "nvr/format.hpp"
#include "server/request_execution.hpp"

namespace neura::server {

// A bounded in-memory ServerExchange for the trusted local W1 profile.
// It has no socket, database, session, environment or ambient console.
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

    std::optional<nvm::ServerRequest> next() override { return std::exchange(request_, {}); }
    std::uint32_t read_body(std::size_t, std::string& out) override { out.clear(); return 0; }

    std::uint32_t respond(std::uint32_t status, const nvm::HeaderPairs& headers, std::string_view body, bool complete) override {
        if (!complete) return nvm::host_error::unsupported;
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

    std::optional<Response> take_response() { return std::exchange(response_, {}); }

    static RequestExecution::Services providers(const nvr::Image& image,
                                                 std::shared_ptr<BodylessAppExchange> exchange) {
        if (image.transferable_layouts || image.native_library || !image.callbacks.empty())
            throw std::invalid_argument("bodyless App profile requires a verified serial image without native interoperability");
        return bind_local(image, std::move(exchange), {});
    }

private:
    friend class VersionedAppRoot;
    friend class InitializedAppSeed;

    // A different, explicit embedding profile may contribute separately
    // validated typed local services. The request-isolated profile above
    // keeps its existing serial/no-extra-provider preflight.
    static RequestExecution::Services bind_local(const nvr::Image& image,
                                                  std::shared_ptr<BodylessAppExchange> exchange,
                                                  RequestExecution::Services services) {
        auto state = std::make_shared<AppState>(std::move(exchange));
        nvm::HostRegistry allowed;
        for (const auto& service : services) allowed.add(*service);
        for (const auto& import : image.imports) {
            if (allowed.find(import.name, import.interface_version)) continue;
            std::unique_ptr<Local> service;
            if (import.name == "neura.console.write" && import.interface_version == 1) {
                // Std.App.run's diagnostic fallback is a recognized ABI
                // stub only. It never writes inherited stdout/stderr.
                service = std::make_unique<Local>(state, console_signature(), nullptr);
            } else if (one_of(import.name, {"neura.http.server.next", "neura.http.server.body.read",
                                             "neura.http.server.respond", "neura.http.server.body.close",
                                             "neura.http.server.body.write", "neura.app.log"})) {
                if (auto* existing = state->registry.find(import.name, import.interface_version))
                    service = std::make_unique<Local>(state, existing->signature(), existing);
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

    struct AppState {
        const std::shared_ptr<BodylessAppExchange> exchange;
        nvm::ApplicationServices services;
        nvm::HostRegistry registry;

        explicit AppState(std::shared_ptr<BodylessAppExchange> owned)
            : exchange(std::move(owned)), services(exchange.get(), /*http_server=*/true, /*app=*/false,
                                                   exchange->reply_bytes_) {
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
        Started begin_async(const nvm::HostRequest& request, std::shared_ptr<RequestReadiness>) override {
            return service_ ? service_->invoke(request)
                            : nvm::HostCompletion::failed({nvm::host_error::capability_denied, {}, {}});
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

    std::optional<nvm::ServerRequest> request_;
    const std::size_t reply_bytes_, frame_payload_;
    std::optional<Response> response_;
};

} // namespace neura::server
