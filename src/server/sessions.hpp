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

namespace neura::server {

class SessionHost {
public:
    using Config = std::map<std::string, std::string, std::less<>>;
    explicit SessionHost(const Config& config, const std::filesystem::path& base);
    ~SessionHost();

    class Request {
    public:
        Request(SessionHost& host, const nvm::ServerRequest& request);
        std::vector<std::uint8_t> answer(std::span<const std::uint8_t> call);
        // Called once before the response head goes on the wire. A nonzero
        // result replaces that response with a failure of the given status.
        int finish(std::uint32_t status, nvm::HeaderPairs& headers);

    private:
        std::uint32_t apply(nvm::SessionOperation op, std::string_view policy, std::string_view identity,
                            std::string& principal);
        SessionHost& host_;
        const nvm::ServerRequest& request_;
        bool checked_ = false;
        bool sensitive_ = false;
        bool finished_ = false;
        bool forbidden_ = false;
        std::optional<nvm::SessionOperation> pending_;
        std::string digest_;
        std::string policy_;
        std::string identity_;
    };

    // Remove the host's cookies before the assignment crosses the worker
    // channel. Application cookies and other request fields stay available.
    static nvm::ServerRequest assignment(const nvm::ServerRequest& request);

private:
    class Store;
    std::unique_ptr<Store> store_;
    const Config& config_;
    std::string origin_;
    bool secure_ = true;
    std::int64_t ttl_ = 1800;
    std::int64_t lifetime_ = 28800;
    std::size_t capacity_ = 10000;
};

} // namespace neura::server
