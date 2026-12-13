#pragma once

#include "nvr/format.hpp"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace neura::server {

// A fresh execution stops at the first commit to #app. A page outside the
// server-renderable subset keeps the normal browser-only bootstrap.
struct RenderedPage {
    std::string markup;
    std::string continuation;
};

// The route path rule of Std.Ui.Routing's check_path and ui.mjs's validPath
// (Providers.md, history services): absolute, not '//' or '/\' (scheme-
// relative, another site), at most 8 KiB, and no control characters, which a
// browser strips from a URL (so '/\t/evil.example' would become
// '//evil.example'). A page whose link breaks it is rendered by the browser.
inline bool valid_route_path(std::string_view path) {
    if (!path.starts_with('/') || path.starts_with("//") || path.starts_with("/\\") || path.size() > 8192)
        return false;
    return std::ranges::none_of(path, [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte < 32 || byte == 127;
    });
}

int run_render_worker(int argc, char** argv);
std::optional<RenderedPage> render_page(const std::filesystem::path& executable, std::span<const std::uint8_t> image,
                                       std::string_view location, bool history,
                                       std::uint64_t steps, std::size_t max_bytes,
                                       std::string_view image_digest, std::string_view runtime_digest);

} // namespace neura::server
