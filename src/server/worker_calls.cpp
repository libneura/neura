#include "server/worker_calls.hpp"

#include "nvm/app_services.hpp"
#include "nvm/providers.hpp"
#include "nvr/image.hpp"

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

// The host's answer to a Call for `key`.
std::optional<std::string> answer_config(const std::string& key, const ConfigLookup& lookup) {
    // SQL and authentication settings stay in the host. Never let a NUL
    // truncate the key when it reaches an environment lookup.
    if (key.starts_with("sql.") || key.starts_with("auth.") || key.starts_with("sessions.") ||
        key.find('\0') != key.npos)
        return std::nullopt;
    return lookup(key);
}

} // namespace

ConfigSnapshot config_snapshot(const nvr::Image& image, const ConfigLookup& lookup) {
    // Bounds on what a zygote is sent; a key past them is asked for by Call.
    constexpr std::size_t max_key = 128, max_keys = 4096, max_value_bytes = 1 << 20;
    ConfigSnapshot snapshot;
    std::size_t value_bytes = 0;
    const auto add = [&](std::string key) {
        // An environment lookup reads a name only up to "=".
        if (key.empty() || key.size() > max_key || key.find('=') != key.npos || snapshot.size() >= max_keys ||
            key.find('\0') != key.npos)
            return;
        auto value = answer_config(key, lookup);
        if (value) {
            if (value->size() > max_value_bytes - value_bytes) return;
            value_bytes += value->size();
        }
        snapshot.emplace(std::move(key), std::move(value));
    };
    add("log.credential_cookies");
    for (const auto& constant : image.constants) {
        if (constant.type < image.types.size() && image.types[constant.type].kind == nvr::TypeKind::Text)
            add(std::string(constant.payload.begin(), constant.payload.end()));
    }
    return snapshot;
}

// Each entry: uint32 key length, key, uint8 found, and when found uint32
// value length, value.
std::vector<std::uint8_t> encode_config_snapshot(const ConfigSnapshot& snapshot) {
    std::vector<std::uint8_t> out;
    for (const auto& [key, value] : snapshot) {
        put32(out, static_cast<std::uint32_t>(key.size()));
        out.insert(out.end(), key.begin(), key.end());
        out.push_back(value ? 1 : 0);
        if (value) {
            put32(out, static_cast<std::uint32_t>(value->size()));
            out.insert(out.end(), value->begin(), value->end());
        }
    }
    return out;
}

std::optional<ConfigSnapshot> decode_config_snapshot(std::span<const std::uint8_t> bytes) {
    ConfigSnapshot snapshot;
    std::size_t at = 0;
    const auto text = [&]() -> std::optional<std::string> {
        if (bytes.size() - at < 4) return std::nullopt;
        const auto size = get32(bytes, at);
        at += 4;
        if (bytes.size() - at < size) return std::nullopt;
        std::string out(reinterpret_cast<const char*>(bytes.data()) + at, size);
        at += size;
        return out;
    };
    while (at < bytes.size()) {
        auto key = text();
        if (!key || at == bytes.size()) return std::nullopt;
        std::optional<std::string> value;
        if (bytes[at++] != 0) {
            value = text();
            if (!value) return std::nullopt;
        }
        snapshot.emplace(std::move(*key), std::move(value));
    }
    return snapshot;
}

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
    const auto value = answer_config(key, lookup);
    put32(out, 0);
    out.push_back(value ? 1 : 0);
    put32(out, value ? static_cast<std::uint32_t>(value->size()) : 0);
    if (value) out.insert(out.end(), value->begin(), value->end());
    return out;
}

} // namespace neura::server::worker
