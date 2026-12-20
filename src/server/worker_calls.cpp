#include "server/worker_calls.hpp"

#include "nvm/app_services.hpp"
#include "nvm/providers.hpp"

#include <limits>

namespace neura::server::worker {

namespace {

std::uint32_t get32(std::span<const std::uint8_t> body, std::size_t at) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) value |= static_cast<std::uint32_t>(body[at + i]) << (8 * i);
    return value;
}

void put32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

std::string text_at(std::span<const std::uint8_t> body, std::size_t at) {
    return std::string(reinterpret_cast<const char*>(body.data()) + at, body.size() - at);
}

std::uint32_t decode_metric(std::span<const std::uint8_t> body, MetricTable& metrics, std::mutex& metrics_mutex) {
    // uint32 kind, int64 value, text name; the name is the rest of the body.
    if (body.size() < 24 || body.size() - 24 != get32(body, 20)) return nvm::host_error::invalid_input;
    const auto kind = get32(body, 8);
    std::uint64_t bits = 0;
    for (int i = 0; i < 8; ++i) bits |= static_cast<std::uint64_t>(body[12 + i]) << (8 * i);
    const auto value = static_cast<std::int64_t>(bits);
    const std::string_view name(reinterpret_cast<const char*>(body.data() + 24), body.size() - 24);
    return apply_metric(name, kind, value, metrics, metrics_mutex);
}

} // namespace

std::uint32_t apply_metric(std::string_view name, std::uint32_t kind, std::int64_t value,
                           MetricTable& metrics, std::mutex& metrics_mutex) {
    if (!nvm::valid_metric_name(name) || (kind != 1 && kind != 2) || (kind == 1 && value < 0)) {
        return nvm::host_error::invalid_input;
    }
    std::lock_guard lock(metrics_mutex);
    auto found = metrics.find(name);
    if (found == metrics.end()) {
        if (metrics.size() >= max_application_metrics) return nvm::host_error::too_large;
        found = metrics.emplace(name, ApplicationMetric{}).first;
    }
    auto& entry = found->second;
    if (entry.kind != 0 && entry.kind != kind) return nvm::host_error::invalid_input;
    entry.kind = kind;
    // A counter only grows (its amounts are at least 0) and saturates.
    if (kind == 1) {
        entry.value = value > std::numeric_limits<std::int64_t>::max() - entry.value
            ? std::numeric_limits<std::int64_t>::max() : entry.value + value;
    } else {
        entry.value = value;
    }
    return 0;
}

std::vector<std::uint8_t> config_call_arguments(std::string_view key) {
    std::vector<std::uint8_t> out;
    put32(out, static_cast<std::uint32_t>(key.size()));
    out.insert(out.end(), key.begin(), key.end());
    return out;
}

std::vector<std::uint8_t> metric_call_arguments(std::uint32_t kind, std::int64_t value, std::string_view name) {
    std::vector<std::uint8_t> out;
    put32(out, kind);
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(static_cast<std::uint64_t>(value) >> (8 * i)));
    put32(out, static_cast<std::uint32_t>(name.size()));
    out.insert(out.end(), name.begin(), name.end());
    return out;
}

std::vector<std::uint8_t> answer_call(std::span<const std::uint8_t> body, const ConfigLookup& lookup,
                                      MetricTable& metrics, std::mutex& metrics_mutex) {
    std::vector<std::uint8_t> out;
    put32(out, body.size() >= 4 ? get32(body, 0) : 0);
    const std::uint32_t operation = body.size() >= 8 ? get32(body, 4) : 0;
    if (operation == metric_call_operation) {
        put32(out, decode_metric(body, metrics, metrics_mutex));
        return out;
    }
    if (body.size() < 12 || operation != config_call_operation || body.size() - 12 != get32(body, 8)) {
        put32(out, nvm::host_error::invalid_input);
        out.push_back(0);
        put32(out, 0);
        return out;
    }
    const auto key = text_at(body, 12);
    // SQL and authentication settings stay in the host. Never let a NUL
    // truncate the key when it reaches an environment lookup.
    const auto value = key.starts_with("sql.") || key.starts_with("auth.") || key.starts_with("sessions.") ||
                       key.find('\0') != key.npos ? std::nullopt : lookup(key);
    put32(out, 0);
    out.push_back(value ? 1 : 0);
    put32(out, value ? static_cast<std::uint32_t>(value->size()) : 0);
    if (value) out.insert(out.end(), value->begin(), value->end());
    return out;
}

} // namespace neura::server::worker
