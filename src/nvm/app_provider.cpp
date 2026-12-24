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

bool valid_header_fields(std::span<const HostValue> fields) {
    if (fields.size() % 2 != 0) return false;
    for (std::size_t i = 0; i < fields.size(); i += 2) {
        if (!valid_header_name(fields[i].bytes) || !valid_header_value(fields[i + 1].bytes)) return false;
    }
    return true;
}

} // namespace

std::uint32_t ServerExchange::respond_fields(std::uint32_t status, std::span<const HostValue> fields,
                                             std::string_view body, bool complete) {
    HeaderPairs headers;
    headers.reserve(fields.size() / 2);
    for (std::size_t i = 0; i < fields.size(); i += 2) headers.emplace_back(fields[i].bytes, fields[i + 1].bytes);
    return respond(status, headers, body, complete);
}

namespace {

// A service whose function writes its answer over an earlier one
// (HostService::answer). A type of its own, because a one-shot worker builds
// every service of the registry: FunctionService stays as small as it is.
template <typename Fill>
class FillingService final : public HostService {
public:
    FillingService(HostSignature signature, Fill fill) : signature_(std::move(signature)), fill_(std::move(fill)) {}
    const HostSignature& signature() const override { return signature_; }
    HostCompletion invoke(const HostRequest& request) override {
        HostCompletion completion;
        fill_(request, completion);
        return completion;
    }
    void answer(const HostRequest& request, HostCompletion& completion) override { fill_(request, completion); }
    bool in_place() const override { return true; }

private:
    HostSignature signature_;
    Fill fill_;
};

} // namespace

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
    : state_(std::make_shared<State>()) {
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
    const auto add_filling = [this](HostSignature signature, auto fill) {
        services_.push_back(std::make_unique<FillingService<decltype(fill)>>(std::move(signature), std::move(fill)));
    };
    const auto add_in_place = [this](HostSignature signature, FunctionService::Handler handler) {
        auto service = std::make_unique<FunctionService>(std::move(signature), std::move(handler));
        service->set_in_place(true);
        services_.push_back(std::move(service));
    };

    add_filling(signature("neura.http.server.next", {},
                  tuple({uint32(), text(), text(), text(), header_list(), int64(), text(), text(), int64()})),
        [state](const HostRequest&, HostCompletion& completion) {
            const auto refuse = [&](std::uint32_t code) { completion = fail(code); };
            if (!state->http_server) return refuse(host_error::capability_denied);
            if (state->assigned) return refuse(host_error::invalid_input);
            state->assigned = true;
            if (const auto* view = state->exchange->peek_next()) {
                bool text = nvr::valid_utf8(view->request_id) && nvr::valid_utf8(view->method) &&
                            nvr::valid_utf8(view->target) && nvr::valid_utf8(view->peer) &&
                            nvr::valid_utf8(view->scheme);
                for (const auto& [name, value] : view->headers) text = text && nvr::valid_utf8(name) && nvr::valid_utf8(value);
                if (!text) return refuse(host_error::invalid_input);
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
            bool text = nvr::valid_utf8(request->request_id) && nvr::valid_utf8(request->method) &&
                        nvr::valid_utf8(request->target) && nvr::valid_utf8(request->peer) &&
                        nvr::valid_utf8(request->scheme);
            for (const auto& [name, value] : request->headers) text = text && nvr::valid_utf8(name) && nvr::valid_utf8(value);
            if (!text) return refuse(host_error::invalid_input);
            completion = HostCompletion::ok(tuple_value({
                scalar(request->kind), bytes_value(std::move(request->request_id)),
                bytes_value(std::move(request->method)), bytes_value(std::move(request->target)),
                pairs_value(std::move(request->headers)), int64_value(request->body_length),
                bytes_value(std::move(request->peer)), bytes_value(std::move(request->scheme)),
                int64_value(request->deadline)}));
        });

    add_filling(signature("neura.http.server.body.read", {int32()}, byte_list()), [state](const HostRequest& request, HostCompletion& completion) {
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

    // A complete body is the buffered response of S-7.
    const auto admit = [state](std::size_t bytes) { return bytes <= state->response_bytes; };

    add_in_place(signature("neura.http.server.respond", {uint32(), header_list(), byte_list(), boolean()}, void_type()),
        [state, admit](const HostRequest& request) {
            if (!state->http_server) return denied();
            if (!state->assigned || state->response != State::Response::None) return fail(host_error::invalid_input);
            const auto status = static_cast<std::uint32_t>(request.arguments.at(0).bits);
            const auto& headers = request.arguments.at(1).elements;
            if (status < 100 || status > 599 || !valid_header_fields(headers)) return fail(host_error::invalid_input);
            const auto& body = request.arguments.at(2).bytes;
            const bool complete = as_bool(request.arguments.at(3));
            if (complete && !admit(body.size())) return fail(host_error::too_large);
            state->response = complete ? State::Response::Ended : State::Response::Head;
            const auto code = state->exchange->respond_fields(status, headers, body, complete);
            return code == 0 ? HostCompletion::ok() : fail(code);
        });

    add_in_place(signature("neura.http.server.body.write", {byte_list()}, void_type()),
        [state](const HostRequest& request) {
            if (!state->http_server) return denied();
            if (state->response != State::Response::Head) return fail(host_error::invalid_input);
            const auto& bytes = request.arguments.at(0).bytes;
            const auto code = state->exchange->write_body(bytes);
            return code == 0 ? HostCompletion::ok() : fail(code);
        });

    add_in_place(signature("neura.http.server.body.close", {}, void_type()), [state](const HostRequest&) {
        if (!state->http_server) return denied();
        if (state->response != State::Response::Head) return fail(host_error::invalid_input);
        state->response = State::Response::Ended;
        const auto code = state->exchange->close_body();
        return code == 0 ? HostCompletion::ok() : fail(code);
    });

    add_filling(signature("neura.app.config", {text()}, tuple({boolean(), text()})),
                 [state](const HostRequest& request, HostCompletion& completion) {
        if (!state->app) {
            completion = denied();
            return;
        }
        const auto value = state->exchange->config(request.arguments.at(0).bytes);
        // A value that is not UTF-8 (an environment variable) is an error, not a trap.
        if (value && !nvr::valid_utf8(*value)) {
            completion = fail(host_error::invalid_input);
            return;
        }
        auto& found = put_elements(succeed(completion), 2);
        put(found[0], std::uint64_t{value.has_value()});
        put(found[1], value ? std::string_view(*value) : std::string_view{});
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
