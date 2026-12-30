#pragma once

// The application host services of a server image (docs/design/Backend030.md,
// "Provider ABI"): neura.http.server.* and neura.app.*. The services are part
// of every runner's registry so that a server image binds anywhere. Only a
// request worker of neura-server-host supplies an exchange; everywhere else,
// and whenever the capability group is not granted, each call answers error 14.

#include "host.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neura::nvm {

using HeaderPairs = std::vector<std::pair<std::string, std::string>>;

enum class SessionOperation : std::uint32_t { Validate = 1, Login, Renew, Logout, BeginLogin };
inline constexpr std::size_t max_session_text = 1024;

// What neura.http.server.next answers.
struct ServerRequest {
    static constexpr std::uint32_t request = 1;
    static constexpr std::uint32_t startup_check = 2;

    std::uint32_t kind = request;
    std::string request_id;
    std::string method;
    std::string target;
    HeaderPairs headers;      // Lowercase names, in arrival order.
    std::int64_t body_length = 0;
    std::string peer;         // The numeric address of the client.
    std::string scheme;       // "http" or "https".
    std::int64_t deadline = 0; // Unix time in nanoseconds.
};

// The header fields of a request where they already are: `at(source, i)`
// gives the name and the value of field `i`, valid while the source is.
struct HeaderViews {
    using Field = std::pair<std::string_view, std::string_view>;
    using At = Field (*)(const void* source, std::size_t index);
    struct Iterator {
        const HeaderViews* fields;
        std::size_t index;
        Field operator*() const { return fields->at(fields->source, index); }
        Iterator& operator++() {
            ++index;
            return *this;
        }
        bool operator!=(const Iterator& other) const { return index != other.index; }
    };

    const void* source = nullptr;
    std::size_t count = 0;
    At at = nullptr;

    std::size_t size() const { return count; }
    Iterator begin() const { return {this, 0}; }
    Iterator end() const { return {this, count}; }
};

// A ServerRequest whose texts lie elsewhere: in the head the connection
// decoded, or in a ServerRequest. They must stay as they are until the run
// that is given the request has ended.
struct ServerRequestView {
    std::uint32_t kind = ServerRequest::request;
    std::string_view request_id{};
    std::string_view method{};
    std::string_view target{};
    HeaderViews headers{};
    std::int64_t body_length = 0;
    std::string_view peer{};
    std::string_view scheme{};
    std::int64_t deadline = 0;

    ServerRequestView() = default;
    ServerRequestView(const ServerRequest& from)
        : kind(from.kind), request_id(from.request_id), method(from.method), target(from.target),
          headers{&from.headers, from.headers.size(),
                  [](const void* source, std::size_t index) -> HeaderViews::Field {
                      return (*static_cast<const HeaderPairs*>(source))[index];
                  }},
          body_length(from.body_length), peer(from.peer), scheme(from.scheme), deadline(from.deadline) {}
    ServerRequestView(ServerRequest&&) = delete; // Its texts would go with it.

    ServerRequest copy() const {
        ServerRequest made{kind, std::string(request_id), std::string(method), std::string(target), {},
                           body_length, std::string(peer), std::string(scheme), deadline};
        made.headers.reserve(headers.size());
        for (const auto& [name, value] : headers) made.headers.emplace_back(name, value);
        return made;
    }
};

// The worker's side of one assigned request. Every method returns zero or a
// host error code. Implementations check nothing the services already check.
class ServerExchange {
public:
    virtual ~ServerExchange() = default;
    // The assigned request. Called at most once per execution.
    virtual std::optional<ServerRequest> next() = 0;
    // Optional zero-copy view of the assigned request, valid until the run
    // ends; nothing falls back to next().
    virtual std::optional<ServerRequestView> peek_next() { return std::nullopt; }
    // Up to `max` further bytes of the request body into `out`, waiting for
    // them if needed; empty at its end. Nonzero when the body cannot be read
    // to its end (the deadline passed or the client left).
    virtual std::uint32_t read_body(std::size_t max, std::string& out) = 0;
    // The same, viewed where the bytes are, until the next call of the
    // exchange. False, and nothing done, when it cannot: read_body() can.
    virtual bool view_body(std::size_t max, std::string_view& out, std::uint32_t& code) {
        static_cast<void>(max);
        static_cast<void>(out);
        static_cast<void>(code);
        return false;
    }
    // Sends the response head and its first body bytes; with `complete` the
    // body ends there.
    virtual std::uint32_t respond(std::uint32_t status, const HeaderPairs& headers, std::string_view body,
                                  bool complete) = 0;
    // As respond(), which it calls unless overridden, with the fields as the
    // program gave them: `fields` alternates names and values in `bytes`.
    virtual std::uint32_t respond_fields(std::uint32_t status, std::span<const HostValue> fields,
                                         std::string_view body, bool complete);
    // The same with the fields in views.
    virtual std::uint32_t respond_views(std::uint32_t status, std::span<const std::string_view> fields,
                                        std::string_view body, bool complete);
    virtual std::uint32_t write_body(std::string_view bytes) = 0;
    virtual std::uint32_t close_body() = 0;
    // The configuration value of `key`, when the host exposes one.
    virtual std::optional<std::string> config(std::string_view key) = 0;
    // The same, written into storage the caller keeps. Without a value it
    // answers false, and what `value` holds then means nothing.
    virtual bool config_into(std::string_view key, std::string& value) {
        auto found = config(key);
        if (!found) return false;
        value = std::move(*found);
        return true;
    }
    // The same as a view: of a value that does not change while the host
    // serves, or else of `storage`.
    virtual std::optional<std::string_view> view_config(std::string_view key, std::string& storage) {
        if (!config_into(key, storage)) return std::nullopt;
        return storage;
    }
    // Validate uses this request's credentials. Mutations take effect only on
    // a successful response. The returned identity is never a session token.
    virtual std::uint32_t session(SessionOperation op, std::string_view policy, std::string_view identity,
                                  std::string& principal) = 0;
    virtual void log(std::uint32_t level, std::string_view message, const HeaderPairs& fields) = 0;
    // Adds `value` to the counter `name` (kind 1) or sets the gauge `name`
    // (kind 2) in the host's metrics.
    virtual std::uint32_t metric(std::string_view name, std::uint32_t kind, std::int64_t value) = 0;
};

// The most bytes of response body one execution may send (Apps030 S-7).
inline constexpr std::uint64_t default_response_bytes = 8ull * 1024 * 1024;

// neura.http.server.next() -> [uint32 kind, string id, string method, string target,
//                              List<string> headers, int64 body length, string peer,
//                              string scheme, int64 deadline]
// neura.http.server.body.read(int32 max) -> List<uint8>
// neura.http.server.respond(uint32 status, List<string> headers, List<uint8> body,
//                           bool complete) -> void
// neura.http.server.body.write(List<uint8> bytes) -> void
// neura.http.server.body.close() -> void
// neura.app.config(string key) -> [bool found, string value]
// neura.app.session(uint32 operation, string policy, string identity) -> string
// neura.app.log(uint32 level, string message, List<string> fields) -> void
// neura.app.metric(string name, uint32 kind, int64 value) -> void
//
// Header and log fields are flat lists of alternating names and values.
// All version 1 with a uint32 error. The http.server group needs the
// http_server capability, the app group the app capability. Session calls
// require both groups and a current request before its response. A call out of
// order (a second next, a respond before next or after the head, a body
// write after the body ended), a status outside 100 through 599, or a header
// name or value the HTTP wire cannot carry answers invalid_input (4). A
// complete response body given to respond beyond `response_bytes` (S-7, the
// buffered body) answers too_large (16); a streamed body (respond with
// `complete` false, then body.write) is not buffered and not counted. A
// metric name outside [A-Za-z_:][A-Za-z0-9_:]* (at most 128 bytes), a kind
// other than 1 (counter) or 2 (gauge), or a negative counter increment
// answers invalid_input.
class ApplicationServices {
public:
    ApplicationServices(ServerExchange* exchange, bool http_server, bool app,
                        std::uint64_t response_bytes = default_response_bytes);
    ApplicationServices(const ApplicationServices&) = delete;
    ApplicationServices& operator=(const ApplicationServices&) = delete;
    void register_all(HostRegistry& registry);
    void reset(ServerExchange* exchange, bool http_server, bool app,
               std::uint64_t response_bytes = default_response_bytes);

private:
    struct State;
    std::vector<std::unique_ptr<HostService>> services_;
    std::shared_ptr<State> state_;
};

// Whether `name` is an HTTP field name (an RFC 9110 token) and `value` a
// field value without CR, LF or NUL.
bool valid_header_name(std::string_view name);
bool valid_header_value(std::string_view value);
// Whether `name` is a Prometheus metric name of at most 128 bytes.
bool valid_metric_name(std::string_view name);

} // namespace neura::nvm
