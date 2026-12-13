#include "server/service_replay.hpp"

#include "server/bodyless_app_exchange.hpp"
#include "server/worker_mux.hpp"
#include "util/sha256.hpp"

namespace neura::server::service_replay {
namespace {
namespace trace = nvm::parallel_trace;
using worker::Direction;
constexpr auto inbound = Direction::HostToWorker;
constexpr std::size_t payload_limit = 512;
constexpr std::size_t event_limit = 256;
constexpr unsigned type_depth = 4;
constexpr std::uint64_t request_scope = 1;

[[noreturn]] void reject(const char* message) {
    throw trace::InvalidCapture(message);
}

std::uint64_t consume(std::span<const std::uint8_t>& bytes, unsigned width) {
    if (bytes.size() < width) reject("truncated typed provider value");
    const auto value = worker::mux::read_le(bytes.first(width));
    bytes = bytes.subspan(width);
    return value;
}

void append(std::vector<std::uint8_t>& bytes, std::uint64_t value, unsigned width) {
    if (bytes.size() + width > payload_limit) reject("typed provider payload limit");
    worker::mux::append_le(bytes, value, width);
}

void serialize(std::vector<std::uint8_t>& bytes, const nvm::HostValue& value, unsigned depth) {
    if (depth > type_depth || value.bytes.size() > payload_limit - bytes.size() ||
        value.elements.size() > payload_limit / 12) reject("typed provider value outside local profile");
    append(bytes, value.bits, 8);
    append(bytes, value.bytes.size(), 2);
    append(bytes, value.elements.size(), 2);
    if (value.bytes.size() > payload_limit - bytes.size()) reject("typed provider byte limit");
    bytes.insert(bytes.end(), value.bytes.begin(), value.bytes.end());
    for (const auto& item : value.elements) serialize(bytes, item, depth + 1);
}

nvm::HostValue deserialize(std::span<const std::uint8_t>& bytes, unsigned depth) {
    if (depth > type_depth) reject("nested provider value outside local profile");
    nvm::HostValue value;
    value.bits = consume(bytes, 8);
    const auto length = consume(bytes, 2);
    const auto elements = consume(bytes, 2);
    if (length > bytes.size() || elements > (bytes.size() - length) / 12) reject("invalid typed provider value length");
    value.bytes.assign(bytes.begin(), bytes.begin() + length);
    bytes = bytes.subspan(length);
    value.elements.reserve(elements);
    for (std::size_t i = 0; i < elements; ++i) value.elements.push_back(deserialize(bytes, depth + 1));
    return value;
}

struct Input {
    nvm::ServerRequest request;
    worker::MuxKey key;
    trace::Manifest manifest;
};

Input input(std::span<const std::uint8_t> image, Identity identity, std::size_t capacity) {
    if (image.size() > (8U << 20) || identity.assign.size() > 1024 ||
        identity.body_end.size() > 128 || capacity == 0 || capacity > event_limit) {
        reject("local App capture bound exceeded");
    }
    const auto assign = worker::decode_mux(identity.assign, inbound);
    const auto end = worker::decode_mux(identity.body_end, inbound);
    if (!assign || !end || assign->kind != worker::FrameKind::Assign || end->kind != worker::FrameKind::BodyEnd ||
        assign->key != end->key || assign->deadline || !end->body.empty()) reject("invalid NWM2 App request envelope");
    worker::WorkerMux wire({2, 2048, 4096, 4, 8, 1, 512});
    if (wire.accept(identity.assign, inbound) != worker::MuxResult::Accepted ||
        wire.accept(identity.body_end, inbound) != worker::MuxResult::Accepted) reject("invalid NWM2 request lifecycle");
    auto request = worker::decode_assign(assign->body);
    if (!request || !BodylessAppExchange::supported(*request) || request->request_id.empty()) {
        reject("unsupported isolated App request");
    }
    util::Sha256 manifest;
    manifest.update("NVM isolated local NWM2 App v1; 128-turn, 200000-steps, 65536-cells\n");
    // Assign and BodyEnd are independently length-delimited by the protocol.
    manifest.update(identity.assign);
    manifest.update(identity.body_end);
    manifest.update(image);
    return {std::move(*request), assign->key, manifest.finish()};
}

struct Audit {
    trace::Gate* gate = nullptr;
    std::vector<trace::Journal::Ticket> tickets;
    std::size_t used = 0;
    std::uint64_t boundaries = 0, calls = 0, responses = 0;
    trace::Manifest response{};

    void commit(trace::Operation op) {
        if (gate) {
            if (gate->commit(op).status != trace::GateStatus::committed) reject("isolated App replay divergence");
        } else if (used == tickets.size() || !tickets[used++].commit([&]() noexcept { return op; })) {
            reject("incomplete isolated App capture: no reserved trace record");
        }
    }

    std::uint64_t observe(trace::Operation op, unsigned width) {
        if (!gate) {
            commit(op);
            return op.result;
        }
        const auto answer = gate->observe(op, [](std::uint64_t value, const void* max) noexcept {
            return value <= *static_cast<const std::uint64_t*>(max);
        }, &max_for(width));
        if (answer.status != trace::GateStatus::committed) reject("invalid archived App observation");
        return *answer.observation;
    }

    static const std::uint64_t& max_for(unsigned width) {
        static constexpr std::array<std::uint64_t, 9> ones{
            0, 0xff, 0xffff, 0xff'ffff, 0xffff'ffff, 0xff'ffff'ffff, 0xffff'ffff'ffff,
            0xff'ffff'ffff'ffff, UINT64_MAX};
        return ones.at(width);
    }
};

nvm::HostValue expected_request(const nvm::ServerRequest& request) {
    auto text = [](const std::string& value) { return nvm::HostValue{0, value, {}}; };
    auto number = [](std::uint64_t value) { return nvm::HostValue{value, {}, {}}; };
    nvm::HostValue headers;
    for (const auto& [name, value] : request.headers) {
        headers.elements.push_back(text(name));
        headers.elements.push_back(text(value));
    }
    return {0, {}, {number(request.kind), text(request.request_id), text(request.method),
        text(request.target), std::move(headers), number(request.body_length), text(request.peer),
        text(request.scheme), number(static_cast<std::uint64_t>(request.deadline))}};
}

bool supported_response(const std::vector<nvm::HostValue>& args) {
    if (args.size() != 4 || args[0] != nvm::HostValue{200, {}, {}} ||
        args[3] != nvm::HostValue{1, {}, {}} || args[2].bytes.size() > 256 ||
        args[1].elements.size() % 2 != 0) return false;
    for (std::size_t i = 0; i < args[1].elements.size(); i += 2) {
        const auto& name = args[1].elements[i].bytes;
        const auto& value = args[1].elements[i + 1].bytes;
        if (!nvm::valid_header_value(value) ||
            !(name == "Content-Type" || name == "Cache-Control" || name == "content-type" || name == "cache-control")) {
            return false;
        }
    }
    return true;
}

class Effect final : public AsyncRequestService {
public:
    Effect(nvm::HostSignature signature, Audit& audit, const nvm::HostValue& expected,
           std::unique_ptr<AsyncRequestService> inner)
        : signature_(std::move(signature)), audit_(audit), expected_(expected), inner_(std::move(inner)) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    Started begin_async(const nvm::HostRequest& request, std::shared_ptr<RequestReadiness> wake) override {
        constexpr std::uint64_t next = 2;
        constexpr std::uint64_t read_body = 3;
        constexpr std::uint64_t respond = 4;
        const auto site = signature_.name == "neura.http.server.next" ? next :
                          signature_.name == "neura.http.server.body.read" ? read_body :
                          signature_.name == "neura.http.server.respond" ? respond : 0;
        if (!site || request.callbacks || request.sequence != audit_.boundaries)
            throw trace::InvalidCapture("unrepresented App operation: " + signature_.name + " sequence=" +
                std::to_string(request.sequence) + " at=" + std::to_string(audit_.boundaries));
        std::vector<std::uint8_t> arguments;
        append(arguments, request.arguments.size(), 2);
        for (const auto& value : request.arguments) serialize(arguments, value, 0);
        util::Sha256 hash;
        hash.update(arguments);
        const auto digest = hash.finish();
        if (site == next && (audit_.boundaries != 0 || !request.arguments.empty())) {
            reject("unexpected request projection");
        }
        if (site == read_body && (audit_.boundaries != 1 ||
            request.arguments != std::vector<nvm::HostValue>{{65'536, {}, {}}})) {
            reject("expected one bodyless EOF read");
        }
        if (site == respond) {
            if (audit_.boundaries != 2 || audit_.responses++ || !supported_response(request.arguments))
                reject("response outside local buffered success profile");
            audit_.response = digest;
        }
        const auto occurrence = audit_.boundaries++;
        for (unsigned i = 0; i < digest.size() / 8; ++i) {
            const auto word = worker::mux::read_le(std::span(digest).subspan(i * 8, 8));
            audit_.commit({request_scope, site, occurrence, i, word, 0, trace::Kind::intent, 0});
        }

        std::vector<std::uint8_t> bytes;
        if (inner_) {
            // Only the capture owns an in-memory BodylessAppExchange.
            // Reserve a complete worst-case answer before invoking it.
            if (audit_.tickets.size() - audit_.used < 1 + payload_limit / 8)
                reject("insufficient reserve for a complete provider response");
            auto started = inner_->begin_async(request, std::move(wake));
            ++audit_.calls;
            const auto* answer = std::get_if<nvm::HostCompletion>(&started);
            if (!answer || answer->exit_status) reject("unsupported asynchronous App completion");
            append(bytes, answer->success ? 1 : 0, 1);
            serialize(bytes, answer->value, 0);
        }
        auto length = audit_.observe({request_scope, site, occurrence, 0, 0, bytes.size(), trace::Kind::answer, 0}, 2);
        if (length == 0 || length > payload_limit) reject("archived response length outside local profile");
        if (!inner_) bytes.reserve(static_cast<std::size_t>(length));
        for (std::size_t at = 0; at < length; at += 8) {
            const auto width = static_cast<unsigned>(std::min<std::uint64_t>(8, length - at));
            auto value = inner_ ? worker::mux::read_le(std::span(bytes).subspan(at, width)) : 0;
            value = audit_.observe({request_scope, site, occurrence, at, width, value, trace::Kind::answer, 1}, width);
            if (!inner_) append(bytes, value, width);
        }
        auto remaining = std::span<const std::uint8_t>(bytes);
        const auto success = consume(remaining, 1);
        auto value = deserialize(remaining, 0);
        if (success != 1 || !remaining.empty() || value != (site == next ? expected_ : nvm::HostValue{}))
            reject("invalid typed provider completion or request projection");
        return nvm::HostCompletion::ok(std::move(value));
    }
private:
    nvm::HostSignature signature_;
    Audit& audit_;
    const nvm::HostValue& expected_;
    std::unique_ptr<AsyncRequestService> inner_;
};

void run(std::span<const std::uint8_t> image_bytes, const Input& input, Audit& audit,
         const std::shared_ptr<BodylessAppExchange>& capture_exchange) {
    nvr::LoadLimits limits;
    limits.max_image_bytes = 8U << 20;
    const auto image = std::make_shared<const nvr::Image>(nvr::load(image_bytes, limits));
    // Reuse the real ABI validator. In replay the temporary local exchange
    // and all services are discarded after copying signatures; the VM
    // receives only providers with no delegate and no physical effects.
    auto source = BodylessAppExchange::providers(*image, capture_exchange ? capture_exchange :
        std::make_shared<BodylessAppExchange>(input.request, 256, 512));
    const auto expected = expected_request(input.request);
    RequestExecution::Services effects;
    for (auto& service : source) {
        const auto signature = service->signature();
        effects.push_back(std::make_unique<Effect>(signature, audit, expected,
            capture_exchange ? std::move(service) : nullptr));
    }
    source.clear();
    nvm::ResourceAmounts budget{};
    budget[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = 1;
    auto dispatch = std::make_shared<RequestExecution::Dispatch>(1, nvm::ResourceBudget(budget));
    bool finished = false;
    auto context = std::make_unique<RequestExecution>(image, std::span<const std::string>{}, std::move(effects),
        RequestExecution::Limits{128, 200'000, 65'536, 1}, [&](std::optional<nvm::Event> event) {
            if (!event || event->kind != nvm::Event::Kind::Completed || event->status != 0 ||
                audit.responses != 1) reject("incomplete isolated App request");
            audit.commit({request_scope, 1, 1, input.key.generation, input.key.slot, 0, trace::Kind::terminal, 0});
            finished = true;
        });
    if (!dispatch->admit(context)) reject("could not admit isolated request");
    audit.commit({request_scope, 1, 0, input.key.generation, input.key.slot, 0, trace::Kind::spawn, 0});
    while (dispatch->active()) {
        if (!dispatch->run_one([&](RequestExecution& execution, auto ticket, bool cancelled) {
            return execution.step(ticket, cancelled, dispatch);
        })) reject("isolated App profile cannot replay a parked external operation");
    }
    if (!finished) reject("isolated App request did not retire");
}
} // namespace

Capture record(std::span<const std::uint8_t> image, Identity identity, std::size_t events) {
    const auto request = input(image, identity, events);
    trace::Journal journal(request.manifest, events);
    Audit audit;
    audit.tickets.reserve(events);
    for (std::size_t i = 0; i < events; ++i) {
        auto ticket = journal.reserve();
        if (!ticket) reject("could not pre-reserve isolated App trace");
        audit.tickets.push_back(std::move(*ticket));
    }
    const auto exchange = std::make_shared<BodylessAppExchange>(request.request, 256, 512);
    run(image, request, audit, exchange);
    const auto response = exchange->take_response();
    if (!response || response->status != 200) reject("unsupported response outside buffered success profile");
    audit.tickets.clear();
    if (!journal.finish(0)) reject("unsealed isolated App capture");
    return {{audit.boundaries, audit.calls, audit.response}, journal.encode(), response->body};
}

Report replay(std::span<const std::uint8_t> image, Identity identity,
              std::span<const std::uint8_t> bytes, std::size_t events) {
    const auto request = input(image, identity, events);
    trace::Gate gate(bytes, request.manifest, events);
    Audit audit;
    audit.gate = &gate;
    run(image, request, audit, nullptr);
    if (gate.finish(0).status != trace::GateStatus::complete || audit.calls != 0)
        reject("incomplete or effectful isolated App replay");
    return {audit.boundaries, audit.calls, audit.response};
}

} // namespace neura::server::service_replay
