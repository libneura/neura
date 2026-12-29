#pragma once

// The host owns the session store and cookies. A worker can authorize the
// request it was assigned and stage one mutation for its successful reply.
// No operation takes a caller-supplied session id.

#include "nvm/app_services.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace neura::server {

class SessionHost {
public:
    using Config = std::map<std::string, std::string, std::less<>>;
    // Validates the `origin` and `sessions.*` settings; throws with the
    // reason. Without `open_store` it opens no session database: a check
    // made before the host opens SQL pools or applies migrations.
    SessionHost(const Config& config, const std::filesystem::path& base, bool open_store = true);
    ~SessionHost();

    class Request {
    public:
        Request(SessionHost& host, const nvm::ServerRequestView& request);
        std::vector<std::uint8_t> answer(std::span<const std::uint8_t> call);
        std::uint32_t answer(nvm::SessionOperation op, std::string_view policy, std::string_view identity,
                             std::string& principal);
        // Called once before the response head goes on the wire. A nonzero
        // result replaces that response with a failure of the given status.
        int finish(std::uint32_t status, nvm::HeaderPairs& headers);
        bool needs_finish() const noexcept { return forbidden_ || checked_ || sensitive_; }
        void mark_finished() noexcept { finished_ = true; }

    private:
        std::uint32_t apply(nvm::SessionOperation op, std::string_view policy, std::string_view identity,
                            std::string& principal);
        SessionHost& host_;
        const nvm::ServerRequestView request_;
        bool checked_ = false;
        bool sensitive_ = false;
        bool finished_ = false;
        bool forbidden_ = false;
        std::optional<nvm::SessionOperation> pending_;
        std::string digest_;
        std::string policy_;
        std::string identity_;
    };

    // Remove the host's cookies, and a legacy cookie or Bearer header that
    // carries a configured static token, before the assignment crosses the
    // worker channel. Application cookies and other request fields stay.
    nvm::ServerRequest assignment(const nvm::ServerRequestView& request) const;
    static bool needs_filtering(const nvm::ServerRequestView& request) noexcept {
        for (const auto& [name, value] : request.headers) {
            if (name == "cookie" || name == "authorization") return true;
        }
        return false;
    }

    // The configured `origin` entries, and whether a Host header names one
    // of them (always true when none is configured).
    const std::vector<std::string>& origins() const { return origins_; }
    bool allowed_host(std::string_view host) const;

private:
    bool static_token(std::string_view value) const;
    class Store;
    std::unique_ptr<Store> store_;
    const Config& config_;
    std::string origin_;
    bool secure_ = true;
    std::int64_t ttl_ = 1800;
    std::int64_t lifetime_ = 28800;
    std::size_t capacity_ = 10000;
    std::size_t per_principal_ = 16;
    std::size_t per_peer_ = 0; // Derived from capacity unless configured.
    std::vector<std::string> origins_;
    std::vector<std::string> hosts_;
};

} // namespace neura::server
