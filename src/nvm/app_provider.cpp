#include "app_services.hpp"

#include "provider_internal.hpp"

#include "nvr/format.hpp"

#include <algorithm>
#include <array>

namespace neura::nvm {

using namespace provider;

namespace {

// Header and log fields cross as one list of alternating names and values:
// a host call cannot carry a list of tuples.
HostType header_list() { return text_list(); }

// The fillers write over an earlier answer, whose strings and lists keep
// their storage; each leaves exactly the value the *_value function makes.
void put(HostValue& value, std::uint64_t bits) {
    value.bits = bits;
    value.bytes.clear();
    value.elements.clear();
}

void put(HostValue& value, std::string_view bytes) {
    value.bits = 0;
    value.bytes.assign(bytes);
    value.elements.clear();
}

std::vector<HostValue>& put_elements(HostValue& value, std::size_t count) {
    value.bits = 0;
    value.bytes.clear();
    value.elements.resize(count);
    return value.elements;
}

void put(HostValue& value, const HeaderPairs& pairs) {
    auto& list = put_elements(value, pairs.size() * 2);
    for (std::size_t i = 0; i < pairs.size(); ++i) {
        put(list[2 * i], std::string_view(pairs[i].first));
        put(list[2 * i + 1], std::string_view(pairs[i].second));
    }
}

HostValue& succeed(HostCompletion& completion) {
    completion.success = true;
    completion.exit_status.reset();
    return completion.value;
}

HostValue pairs_value(HeaderPairs&& pairs) {
    HostValue list;
    list.elements.reserve(pairs.size() * 2);
    for (auto& [name, value] : pairs) {
        list.elements.push_back(bytes_value(std::move(name)));
        list.elements.push_back(bytes_value(std::move(value)));
    }
    return list;
}

std::optional<HeaderPairs> pairs_of(const HostValue& value) {
    if (value.elements.size() % 2 != 0) return std::nullopt;
    HeaderPairs pairs;
    pairs.reserve(value.elements.size() / 2);
    for (std::size_t i = 0; i < value.elements.size(); i += 2) {
        const auto& name = value.elements[i].bytes;
        const auto& text = value.elements[i + 1].bytes;
        pairs.emplace_back(name, text);
    }
    return pairs;
}

} // namespace

bool valid_header_name(std::string_view name) {
    static constexpr auto token = [] {
        std::array<bool, 256> table{};
        for (int c = '0'; c <= '9'; ++c) table[static_cast<std::size_t>(c)] = true;
        for (int c = 'a'; c <= 'z'; ++c) table[static_cast<std::size_t>(c)] = true;
        for (int c = 'A'; c <= 'Z'; ++c) table[static_cast<std::size_t>(c)] = true;
        for (const char c : std::string_view("!#$%&'*+-.^_`|~")) table[static_cast<unsigned char>(c)] = true;
        return table;
    }();
    return !name.empty() &&
           std::all_of(name.begin(), name.end(), [](char c) { return token[static_cast<unsigned char>(c)]; });
}

bool valid_metric_name(std::string_view name) {
    if (name.empty() || name.size() > 128) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == ':';
        if (!letter && !(i > 0 && c >= '0' && c <= '9')) return false;
    }
    return true;
}

bool valid_header_value(std::string_view value) {
    return std::none_of(value.begin(), value.end(), [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte == '\r' || byte == '\n' || byte == 0 || (byte < 0x20 && byte != '\t') || byte == 0x7f;
    });
}

namespace {

std::string_view text_of(const HostValue& value) { return value.bytes; }
std::string_view text_of(std::string_view value) { return value; }

template <class Text>
bool valid_header_fields(std::span<const Text> fields) {
    if (fields.size() % 2 != 0) return false;
    for (std::size_t i = 0; i < fields.size(); i += 2) {
        if (!valid_header_name(text_of(fields[i])) || !valid_header_value(text_of(fields[i + 1]))) return false;
    }
    return true;
}

template <class Text>
HeaderPairs header_pairs(std::span<const Text> fields) {
    HeaderPairs headers;
    headers.reserve(fields.size() / 2);
    for (std::size_t i = 0; i < fields.size(); i += 2) headers.emplace_back(text_of(fields[i]), text_of(fields[i + 1]));
    return headers;
}

// The texts of a request cross as text, which must be UTF-8.
bool valid_texts(const ServerRequest& request) {
    bool text = nvr::valid_utf8(request.request_id) && nvr::valid_utf8(request.method) &&
                nvr::valid_utf8(request.target) && nvr::valid_utf8(request.peer) && nvr::valid_utf8(request.scheme);
    for (const auto& [name, value] : request.headers) text = text && nvr::valid_utf8(name) && nvr::valid_utf8(value);
    return text;
}

} // namespace

std::uint32_t ServerExchange::respond_fields(std::uint32_t status, std::span<const HostValue> fields,
                                             std::string_view body, bool complete) {
    return respond(status, header_pairs(fields), body, complete);
}

std::uint32_t ServerExchange::respond_views(std::uint32_t status, std::span<const std::string_view> fields,
                                            std::string_view body, bool complete) {
    return respond(status, header_pairs(fields), body, complete);
}

struct ApplicationServices::State {
    enum class Response { None, Head, Ended };
    ServerExchange* exchange = nullptr;
    bool http_server = false;
    bool app = false;
    std::uint64_t response_bytes = default_response_bytes;
    bool assigned = false;
    Response response = Response::None;
    std::uint64_t sent = 0;
};

ApplicationServices::ApplicationServices(ServerExchange* exchange, bool http_server, bool app,
                                         std::uint64_t response_bytes)
    : state_(provider::make_service_state<State>()) {
    state_->exchange = exchange;
    state_->http_server = http_server && exchange;
    state_->app = app && exchange;
    state_->response_bytes = response_bytes;
    const auto state = state_;
    const auto add = [this](HostSignature signature, FunctionService::Handler handler) {
        services_.push_back(std::make_unique<FunctionService>(std::move(signature), std::move(handler)));
    };
    // A service native code may have answered from inside itself: it reads or
    // changes the exchange and calls nothing of the run (HostService::in_place).
    const auto add_in_place = [this](HostSignature signature, auto handler) {
        auto service = std::make_unique<FunctionService>(std::move(signature), std::move(handler));
        service->set_in_place(true);
        services_.push_back(std::move(service));
    };
    // The answer in views (HostService::answer_views) of the service added
    // last: the same checks in the same order, and the same effects.
    const auto and_in_views = [this](FunctionService::Viewer viewer) {
        static_cast<FunctionService&>(*services_.back()).set_views(std::move(viewer));
    };

    add_in_place(signature("neura.http.server.next", {},
                  tuple({uint32(), text(), text(), text(), header_list(), int64(), text(), text(), int64()})),
        [state](const HostRequest&, HostCompletion& completion) {
            const auto refuse = [&](std::uint32_t code) { completion = fail(code); };
            if (!state->http_server) return refuse(host_error::capability_denied);
            if (state->assigned) return refuse(host_error::invalid_input);
            state->assigned = true;
            if (const auto* view = state->exchange->peek_next()) {
                if (!valid_texts(*view)) return refuse(host_error::invalid_input);
                auto& fields = put_elements(succeed(completion), 9);
                put(fields[0], std::uint64_t{view->kind});
                put(fields[1], view->request_id);
                put(fields[2], view->method);
                put(fields[3], view->target);
                put(fields[4], view->headers);
                put(fields[5], static_cast<std::uint64_t>(view->body_length));
                put(fields[6], view->peer);
                put(fields[7], view->scheme);
                put(fields[8], static_cast<std::uint64_t>(view->deadline));
                return;
            }
            auto request = state->exchange->next();
            if (!request) return refuse(host_error::unexpected_end);
            // The fields cross as text, and a text completion that is not
            // UTF-8 traps the program. The host answers such a request 400
            // before any worker runs; should one arrive anyway, it is an
            // error the program sees, never a trap.
            if (!valid_texts(*request)) return refuse(host_error::invalid_input);
            completion = HostCompletion::ok(tuple_value({
                scalar(request->kind), bytes_value(std::move(request->request_id)),
                bytes_value(std::move(request->method)), bytes_value(std::move(request->target)),
                pairs_value(std::move(request->headers)), int64_value(request->body_length),
                bytes_value(std::move(request->peer)), bytes_value(std::move(request->scheme)),
                int64_value(request->deadline)}));
        });
    and_in_views([state](std::span<const HostView>, HostViewAnswer& answer) {
        const auto refuse = [&](std::uint32_t code) { answer.fail(code); return true; };
        if (!state->http_server) return refuse(host_error::capability_denied);
        if (state->assigned) return refuse(host_error::invalid_input);
        const auto* view = state->exchange->peek_next();
        if (!view) return false;
        state->assigned = true;
        if (!valid_texts(*view)) return refuse(host_error::invalid_input);
        answer.succeed(9, true);
        answer.utf8 = true;
        answer.texts.reserve(view->headers.size() * 2);
        for (const auto& [name, value] : view->headers) {
            answer.texts.push_back(name);
            answer.texts.push_back(value);
        }
        auto& fields = answer.parts;
        fields[0].bits = view->kind;
        fields[1].bytes = view->request_id;
        fields[2].bytes = view->method;
        fields[3].bytes = view->target;
        fields[4].texts = answer.texts;
        fields[5].bits = static_cast<std::uint64_t>(view->body_length);
        fields[6].bytes = view->peer;
        fields[7].bytes = view->scheme;
        fields[8].bits = static_cast<std::uint64_t>(view->deadline);
        return true;
    });

    add_in_place(signature("neura.http.server.body.read", {int32()}, byte_list()), [state](const HostRequest& request, HostCompletion& completion) {
        const auto refuse = [&](std::uint32_t code) { completion = fail(code); };
        if (!state->http_server) return refuse(host_error::capability_denied);
        if (!state->assigned) return refuse(host_error::invalid_input);
        const auto max = as_int32(request.arguments.at(0));
        if (max < 1) return refuse(host_error::invalid_input);
        auto& chunk = succeed(completion);
        put(chunk, std::string_view{});
        const auto code = state->exchange->read_body(std::min<std::size_t>(static_cast<std::size_t>(max), max_read_bytes),
                                                     chunk.bytes);
        if (code != 0) refuse(code);
    });
    and_in_views([state](std::span<const HostView> arguments, HostViewAnswer& answer) {
        const auto refuse = [&](std::uint32_t code) { answer.fail(code); return true; };
        if (!state->http_server) return refuse(host_error::capability_denied);
        if (!state->assigned) return refuse(host_error::invalid_input);
        const auto max = static_cast<std::int32_t>(static_cast<std::uint32_t>(arguments[0].bits));
        if (max < 1) return refuse(host_error::invalid_input);
        std::string_view chunk;
        std::uint32_t code = 0;
        if (!state->exchange->view_body(std::min<std::size_t>(static_cast<std::size_t>(max), max_read_bytes), chunk, code))
            return false;
        if (code != 0) return refuse(code);
        answer.succeed(1);
        answer.parts[0].bytes = chunk;
        return true;
    });

    // A complete body is the buffered response of S-7.
    const auto admit = [state](std::size_t bytes) { return bytes <= state->response_bytes; };

    add_in_place(signature("neura.http.server.respond", {uint32(), header_list(), byte_list(), boolean()}, void_type()),
        [state, admit](const HostRequest& request) {
            if (!state->http_server) return denied();
            if (!state->assigned || state->response != State::Response::None) return fail(host_error::invalid_input);
            const auto status = static_cast<std::uint32_t>(request.arguments.at(0).bits);
            const auto& headers = request.arguments.at(1).elements;
            if (status < 100 || status > 599 || !valid_header_fields(std::span<const HostValue>(headers))) return fail(host_error::invalid_input);
            const auto& body = request.arguments.at(2).bytes;
            const bool complete = as_bool(request.arguments.at(3));
            if (complete && !admit(body.size())) return fail(host_error::too_large);
            state->response = complete ? State::Response::Ended : State::Response::Head;
            const auto code = state->exchange->respond_fields(status, headers, body, complete);
            return code == 0 ? HostCompletion::ok() : fail(code);
        });
    // Nothing for success, or the error `code`.
    const auto done = [](HostViewAnswer& answer, std::uint32_t code) {
        if (code != 0) answer.fail(code);
        return true;
    };
    and_in_views([state, admit, done](std::span<const HostView> arguments, HostViewAnswer& answer) {
        if (!state->http_server) return done(answer, host_error::capability_denied);
        if (!state->assigned || state->response != State::Response::None) return done(answer, host_error::invalid_input);
        const auto status = static_cast<std::uint32_t>(arguments[0].bits);
        const auto headers = arguments[1].texts;
        if (status < 100 || status > 599 || !valid_header_fields(headers)) return done(answer, host_error::invalid_input);
        const auto body = arguments[2].bytes;
        const bool complete = arguments[3].bits != 0;
        if (complete && !admit(body.size())) return done(answer, host_error::too_large);
        state->response = complete ? State::Response::Ended : State::Response::Head;
        return done(answer, state->exchange->respond_views(status, headers, body, complete));
    });

    add_in_place(signature("neura.http.server.body.write", {byte_list()}, void_type()),
        [state](const HostRequest& request) {
            if (!state->http_server) return denied();
            if (state->response != State::Response::Head) return fail(host_error::invalid_input);
            const auto& bytes = request.arguments.at(0).bytes;
            const auto code = state->exchange->write_body(bytes);
            return code == 0 ? HostCompletion::ok() : fail(code);
        });
    and_in_views([state, done](std::span<const HostView> arguments, HostViewAnswer& answer) {
        if (!state->http_server) return done(answer, host_error::capability_denied);
        if (state->response != State::Response::Head) return done(answer, host_error::invalid_input);
        return done(answer, state->exchange->write_body(arguments[0].bytes));
    });

    add_in_place(signature("neura.http.server.body.close", {}, void_type()), [state](const HostRequest&) {
        if (!state->http_server) return denied();
        if (state->response != State::Response::Head) return fail(host_error::invalid_input);
        state->response = State::Response::Ended;
        const auto code = state->exchange->close_body();
        return code == 0 ? HostCompletion::ok() : fail(code);
    });
    and_in_views([state, done](std::span<const HostView>, HostViewAnswer& answer) {
        if (!state->http_server) return done(answer, host_error::capability_denied);
        if (state->response != State::Response::Head) return done(answer, host_error::invalid_input);
        state->response = State::Response::Ended;
        return done(answer, state->exchange->close_body());
    });

    add_in_place(signature("neura.app.config", {text()}, tuple({boolean(), text()})),
        [state](const HostRequest& request, HostCompletion& completion) {
            if (!state->app) {
                completion = denied();
                return;
            }
            auto& fields = put_elements(succeed(completion), 2);
            put(fields[1], std::string_view{});
            const bool found = state->exchange->config_into(request.arguments.at(0).bytes, fields[1].bytes);
            // A value that is not UTF-8 (an environment variable) is an error, not a trap.
            if (found && !nvr::valid_utf8(fields[1].bytes)) {
                completion = fail(host_error::invalid_input);
                return;
            }
            if (!found) fields[1].bytes.clear();
            put(fields[0], std::uint64_t{found});
        });
    and_in_views([state, done](std::span<const HostView> arguments, HostViewAnswer& answer) {
        if (!state->app) return done(answer, host_error::capability_denied);
        const auto found = state->exchange->view_config(arguments[0].bytes, answer.bytes);
        if (found && !nvr::valid_utf8(*found)) return done(answer, host_error::invalid_input);
        answer.count = 2;
        answer.tuple = answer.utf8 = true;
        answer.parts[0].bits = found.has_value();
        if (found) answer.parts[1].bytes = *found;
        return true;
    });

    add(signature("neura.app.session", {uint32(), text(), text()}, text()), [state](const HostRequest& request) {
        if (!state->app || !state->http_server) return denied();
        if (!state->assigned || state->response != State::Response::None) return fail(host_error::invalid_input);
        const auto op = static_cast<SessionOperation>(request.arguments.at(0).bits);
        const auto& policy = request.arguments.at(1).bytes;
        const auto& identity = request.arguments.at(2).bytes;
        if (op < SessionOperation::Validate || op > SessionOperation::BeginLogin ||
            policy.size() > max_session_text || identity.size() > max_session_text)
            return fail(host_error::invalid_input);
        std::string principal;
        if (const auto error = state->exchange->session(op, policy, identity, principal)) return fail(error);
        if (!nvr::valid_utf8(principal)) return fail(host_error::invalid_input);
        return HostCompletion::ok(bytes_value(std::move(principal)));
    });

    add_in_place(signature("neura.app.log", {uint32(), text(), header_list()}, void_type()),
        [state](const HostRequest& request) {
            if (!state->app) return denied();
            const auto level = static_cast<std::uint32_t>(request.arguments.at(0).bits);
            const auto fields = pairs_of(request.arguments.at(2));
            if (level > 4 || !fields) return fail(host_error::invalid_input);
            // The keys the host writes itself (src/server/json_line.hpp): a
            // field may not stand in for the level, the request or the
            // message of its own record.
            for (const auto& [name, value] : *fields) {
                for (const std::string_view reserved : {"time_ms", "level", "request_id", "message", "truncated"}) {
                    if (name == reserved) return fail(host_error::invalid_input);
                }
            }
            state->exchange->log(level, request.arguments.at(1).bytes, *fields);
            return HostCompletion::ok();
        });

    add_in_place(signature("neura.app.metric", {text(), uint32(), int64()}, void_type()), [state](const HostRequest& request) {
        if (!state->app) return denied();
        const auto& name = request.arguments.at(0).bytes;
        const auto kind = static_cast<std::uint32_t>(request.arguments.at(1).bits);
        const auto value = static_cast<std::int64_t>(request.arguments.at(2).bits);
        if (!valid_metric_name(name) || (kind != 1 && kind != 2) || (kind == 1 && value < 0)) {
            return fail(host_error::invalid_input);
        }
        const auto code = state->exchange->metric(name, kind, value);
        return code == 0 ? HostCompletion::ok() : fail(code);
    });
}

void ApplicationServices::register_all(HostRegistry& registry) {
    for (auto& service : services_) registry.add(*service);
}

void ApplicationServices::reset(ServerExchange* exchange, bool http_server, bool app, std::uint64_t response_bytes) {
    state_->exchange = exchange;
    state_->http_server = http_server && exchange;
    state_->app = app && exchange;
    state_->response_bytes = response_bytes;
    state_->assigned = false;
    state_->response = State::Response::None;
    state_->sent = 0;
}

} // namespace neura::nvm
