#pragma once

#include "project/bundle.hpp"
#include "server/http_connection.hpp"

#include <memory>

namespace neura::nvr { struct Image; }

namespace neura::server {

// Only exact bundle entries are files. A possible history navigation first
// goes to the server and receives the page only if the server answers 404.
struct WebRoute {
    enum class Kind { Server, File, History, Development };
    Kind kind = Kind::Server;
    std::string file{};
    std::string location{};
};

class WebBundle {
public:
    WebBundle(const std::filesystem::path& root, const std::optional<project::Sha256Digest>& digest, bool development,
              bool render = false, std::uint64_t max_steps = 10'000'000);
    WebRoute route(const http::RequestHead& request) const;
    int respond(http::ResponseWriter& writer, const WebRoute& route, std::size_t limit,
                const std::array<std::uint8_t, 32>& server_digest) const;

private:
    project::VerifiedBundle bundle_;
    std::shared_ptr<const nvr::Image> page_;
    std::uint64_t max_steps_;
};

} // namespace neura::server
