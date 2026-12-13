#pragma once

#include "nvr/format.hpp"

#include <optional>
#include <string>

namespace neura::server {

// A fresh execution stops at the first commit to #app. A page outside the
// server-renderable subset keeps the normal browser-only bootstrap.
struct RenderedPage {
    std::string markup;
    std::string continuation;
};

std::optional<RenderedPage> render_page(const nvr::Image& image, std::string_view location, bool history,
                                       std::uint64_t steps, std::size_t max_bytes,
                                       std::string_view image_digest, std::string_view runtime_digest);

} // namespace neura::server
