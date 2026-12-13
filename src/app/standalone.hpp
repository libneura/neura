#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

// A standalone executable is the platform launcher, a sorted sequence of
// name/data pairs (both length-prefixed), then the payload size, its 64-byte
// lowercase SHA-256, and this versioned footer. Integers are little-endian.
namespace neura::app::standalone {

inline constexpr std::string_view magic = "NEURA-APP-1";
inline constexpr std::size_t footer = 8 + 64 + magic.size();

inline void append_size(std::string& buffer, std::uint64_t size) {
    for (unsigned i = 0; i < 8; ++i) buffer.push_back(static_cast<char>((size >> (8 * i)) & 255));
}

inline void append(std::string& buffer, std::string_view value) {
    append_size(buffer, value.size());
    buffer.append(value);
}

inline std::string_view take(std::string_view& bytes, std::uint64_t size) {
    if (size > bytes.size()) throw std::runtime_error("truncated standalone package");
    const auto value = bytes.substr(0, static_cast<std::size_t>(size));
    bytes.remove_prefix(value.size());
    return value;
}

inline std::uint64_t size_of(std::string_view& bytes) {
    const auto encoded = take(bytes, 8);
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= std::uint64_t(static_cast<unsigned char>(encoded[i])) << (8 * i);
    return value;
}

} // namespace neura::app::standalone
