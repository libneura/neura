#pragma once

#include "project/bundle.hpp"
#include "server/http_connection.hpp"

#include <atomic>
#include <memory>

namespace neura::server {

// Only exact bundle entries are files. A possible history navigation first
// goes to the server and receives the page only if the server answers 404.
struct WebRoute {
    enum class Kind { Server, File, History, Development };
    Kind kind = Kind::Server;
    std::string file{};
    std::string location{};
    // The request's If-None-Match, for a File.
    std::string if_none_match{};
};

class WebBundle {
public:
    // At most this many navigations render at once in workers (S-1 worker
    // slots are separate); another gets the page without a first frame.
    static constexpr unsigned render_slots = 2;

    WebBundle(const std::filesystem::path& root, const std::optional<project::Sha256Digest>& digest, bool development,
              bool render, std::uint64_t max_steps, const std::filesystem::path& executable);
    WebRoute route(const http::RequestHead& request) const;
    int respond(http::ResponseWriter& writer, const WebRoute& route, std::size_t limit,
                const std::array<std::uint8_t, 32>& server_digest) const;

private:
    project::VerifiedBundle bundle_;
    std::filesystem::path executable_;
    std::vector<std::uint8_t> page_;
    std::uint64_t max_steps_;
    // Held behind a pointer: the bundle is moved into the host.
    std::shared_ptr<std::atomic<unsigned>> rendering_ = std::make_shared<std::atomic<unsigned>>(0);
};

} // namespace neura::server
