#pragma once

// The calls a request worker makes over its channel, other than SQL
// (sql_channel.hpp): operation 1, a configuration lookup, operation 3,
// an application metric and operation 4, a request-bound session operation
// (docs/design/Backend030.md, "Message bodies"). SessionHost handles 4.
// The worker encodes operations 1 and 3 with the *_call_arguments functions.
// The host answers them with answer_call. A worker
// is the less trusted side, so the host checks each length before using it,
// keeps the metric table bounded, and answers a body it cannot decode with
// invalid_input.
//
// Call body: uint32 call identifier, uint32 operation, then
//   1: uint32 key length and the key;
//   3: uint32 kind (1 counter, 2 gauge), int64 value, uint32 name length and
//      the name;
//   4: uint32 session operation, uint32 policy length, policy, identity.
//      Returns a principal as the remaining bytes after the error code.
// Return body: uint32 call identifier, uint32 error code, then for operation
// 1 uint8 found, uint32 value length
// and the value. All integers are little-endian.

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace neura::nvr {
struct Image;
}

namespace neura::server::worker {

inline constexpr std::uint32_t config_call_operation = 1;
inline constexpr std::uint32_t metric_call_operation = 3;
inline constexpr std::uint32_t session_call_operation = 4;
inline constexpr std::size_t max_application_metrics = 1024;

// The arguments after the call identifier and operation.
std::vector<std::uint8_t> config_call_arguments(std::string_view key);
std::vector<std::uint8_t> metric_call_arguments(std::uint32_t kind, std::int64_t value, std::string_view name);

struct ApplicationMetric {
    std::uint32_t kind = 0; // 1 counter, 2 gauge
    std::int64_t value = 0;
};
using MetricTable = std::map<std::string, ApplicationMetric, std::less<>>;

// The same validation and bounded update for worker and in-process calls.
std::uint32_t apply_metric(std::string_view name, std::uint32_t kind, std::int64_t value,
                           MetricTable& metrics, std::mutex& metrics_mutex);

// The host's value for a configuration key, or nothing. Never asked for a
// key that starts with "sql.", "auth." or "sessions.". Host secrets stay there.
using ConfigLookup = std::function<std::optional<std::string>(const std::string& key)>;

// The answers to configuration lookups that a worker is given in advance, so
// that it need not ask over its channel: a value, or nothing for a key that
// has none. A key not in it is asked for as before. Configuration does not
// change while the host runs.
using ConfigSnapshot = std::map<std::string, std::optional<std::string>, std::less<>>;

// The answers for the keys the image names: its text constants, and the key
// the worker itself reads. Each is what a Call for it would answer, and no
// other setting is in it, so a worker still never receives the configuration.
ConfigSnapshot config_snapshot(const nvr::Image& image, const ConfigLookup& lookup);

// The snapshot as bytes, and back; nothing for bytes that are not one.
std::vector<std::uint8_t> encode_config_snapshot(const ConfigSnapshot& snapshot);
std::optional<ConfigSnapshot> decode_config_snapshot(std::span<const std::uint8_t> bytes);

// The Return body for a Call body that is not an SQL call. A metric updates
// `metrics` under `metrics_mutex`; the table never holds more than
// max_application_metrics names, and a counter saturates at the largest
// int64.
std::vector<std::uint8_t> answer_call(std::span<const std::uint8_t> body, const ConfigLookup& lookup,
                                      MetricTable& metrics, std::mutex& metrics_mutex);

} // namespace neura::server::worker
