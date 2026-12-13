#pragma once

#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace neura::modules {

// NMOD 1. The manifest and both artifacts are protected by the same digest.
// The digest detects damage. It is not a signature or a proof of provenance.
struct Archive {
    std::string id;
    std::string contract;
    std::string provider;
    std::set<std::string> capabilities;
    // Reproducing the image in the SDK requires the original conversion options.
    std::uint32_t flags = 0;
    std::uint32_t certified = 0;
    std::uint32_t tested = 0;
    std::vector<std::uint8_t> evidence;
    std::vector<std::uint8_t> image;
    std::string certificate;
};

inline std::string artifact_digest(std::span<const std::uint8_t> bytes) {
    return util::sha256_hex({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

inline constexpr std::size_t max_bytes = 64U << 20;
inline constexpr std::size_t max_certificate_bytes = 2U << 20;
inline constexpr std::string_view magic = "NMOD0001";

inline std::vector<std::uint8_t> encode(const Archive& archive) {
    std::vector<std::uint8_t> bytes(magic.begin(), magic.end());
    const auto count = [&](std::uint32_t n) {
        for (unsigned shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<std::uint8_t>(n >> shift));
    };
    const auto blob = [&](const auto& data) {
        if (data.size() > max_bytes || bytes.size() + data.size() + 36 > max_bytes)
            throw std::runtime_error("module archive exceeds 64 MiB");
        count(static_cast<std::uint32_t>(data.size()));
        bytes.insert(bytes.end(), data.begin(), data.end());
    };
    blob(archive.id);
    blob(archive.contract);
    blob(archive.provider);
    count(static_cast<std::uint32_t>(archive.capabilities.size()));
    for (const auto& cap : archive.capabilities) blob(cap);
    count(archive.flags | (archive.certificate.empty() ? 0u : 16u));
    count(archive.certified);
    count(archive.tested);
    blob(archive.evidence);
    blob(archive.image);
    if (!archive.certificate.empty()) blob(archive.certificate);
    util::Sha256 hash;
    hash.update(bytes);
    const auto sum = hash.finish();
    bytes.insert(bytes.end(), sum.begin(), sum.end());
    return bytes;
}

inline Archive decode(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < magic.size() + 32 || bytes.size() > max_bytes ||
        !std::equal(magic.begin(), magic.end(), bytes.begin()))
        throw std::runtime_error("invalid or unsupported module archive");
    util::Sha256 hash;
    hash.update(bytes.first(bytes.size() - 32));
    if (!std::ranges::equal(hash.finish(), bytes.last(32)))
        throw std::runtime_error("module archive digest mismatch");
    bytes = bytes.subspan(magic.size(), bytes.size() - magic.size() - 32);
    const auto take = [&](std::size_t size) {
        if (size > bytes.size()) throw std::runtime_error("truncated module archive");
        auto chunk = bytes.first(size);
        bytes = bytes.subspan(size);
        return chunk;
    };
    const auto count = [&] {
        std::uint32_t result = 0;
        unsigned shift = 0;
        for (auto byte : take(4)) {
            result |= std::uint32_t{byte} << shift;
            shift += 8;
        }
        return result;
    };
    const auto text = [&] {
        const auto size = count();
        if (size == 0 || size > 4096) throw std::runtime_error("invalid module manifest field length");
        auto chunk = take(size);
        std::string value(chunk.begin(), chunk.end());
        if (!nvr::valid_utf8(value) || std::ranges::any_of(value, [](unsigned char c) { return c < 32; }))
            throw std::runtime_error("invalid module manifest text");
        return value;
    };
    Archive result;
    result.id = text();
    result.contract = text();
    result.provider = text();
    const auto caps = count();
    if (caps > 32 || result.contract.size() != 64 ||
        result.contract.find_first_not_of("0123456789abcdef") != std::string::npos)
        throw std::runtime_error("invalid module manifest");
    for (std::uint32_t i = 0; i < caps; ++i)
        if (!result.capabilities.insert(text()).second) throw std::runtime_error("duplicate module capability");
    result.flags = count();
    const bool finite = result.flags & 16u;
    result.flags &= ~16u;
    if (result.flags & ~15u) throw std::runtime_error("unsupported module conversion flags");
    result.certified = count();
    result.tested = count();
    const auto proof = take(count());
    if (proof.size() < 8 || !std::equal(proof.begin(), proof.begin() + 4, "NEIR"))
        throw std::runtime_error("missing NeuraIR evidence");
    result.evidence.assign(proof.begin(), proof.end());
    const auto image = take(count());
    result.image.assign(image.begin(), image.end());
    if (finite) {
        const auto table = take(count());
        if (table.empty() || table.size() > max_certificate_bytes) throw std::runtime_error("invalid finite certificate size");
        result.certificate.assign(table.begin(), table.end());
    }
    if (!bytes.empty()) throw std::runtime_error("trailing bytes in module archive");
    return result;
}

inline std::string_view capability(std::string_view service) {
    if (service == "neura.modules.ready") return {};
    if (service.starts_with("neura.console.")) return "console";
    if (service.starts_with("neura.fs.")) return "fs";
    if (service.starts_with("neura.env.")) return "env";
    if (service.starts_with("neura.clock.")) return "clock";
    if (service.starts_with("neura.entropy.")) return "entropy";
    if (service.starts_with("neura.net.") && !service.starts_with("neura.net.raw.")) return "net";
    if (service == "neura.http.fetch") return "http_client";
    throw std::runtime_error("unsupported isolated module service '" + std::string(service) + "'");
}

inline void check_image(const nvr::Image& image, const std::set<std::string>& capabilities) {
    if (image.native_library || image.transferable_layouts)
        throw std::runtime_error("isolated module sessions require a serial image without native code");
    bool ready = false;
    for (const auto& service : image.imports) {
        auto required = capability(service.name);
        if (service.name == "neura.modules.ready") ready = true;
        if (!required.empty() && !capabilities.contains(std::string(required)))
            throw std::runtime_error("undeclared module capability '" + std::string(required) + "'");
    }
    if (!ready) throw std::runtime_error("module image is missing its session entry");
    // Reject an unsupported ABI before code runs. In particular, a function
    // with an unrepresentable result must not mutate state before failing.
    const auto supported = [&](std::uint32_t index) {
        using enum nvr::TypeKind;
        const auto kind = image.types.at(index).kind;
        return kind == Text || kind == Bool || kind == Signed || kind == Unsigned;
    };
    for (const auto& operation : image.callbacks) {
        if (!operation.name.starts_with("neura.module.")) continue;
        const auto& fn = image.functions.at(operation.function);
        if (operation.interface_version != 1 || !fn.more_results.empty() ||
            (!supported(fn.result_type) && image.types.at(fn.result_type).kind != nvr::TypeKind::Void) ||
            !std::all_of(fn.frame_types.begin(), fn.frame_types.begin() + fn.parameter_count, supported))
            throw std::runtime_error("unsupported isolated module signature for '" + operation.name + "'");
    }
}

} // namespace neura::modules
