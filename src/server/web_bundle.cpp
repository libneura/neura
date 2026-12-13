#include "web_bundle.hpp"
#include "page_render.hpp"

#include <algorithm>
#include <charconv>
#include <string_view>

namespace neura::server {
namespace {

project::VerifiedBundle open_web(const std::filesystem::path& root,
                                 const std::optional<project::Sha256Digest>& digest, bool dev) {
    project::BundleVerification check;
    check.expected_kind = project::TargetKind::Web;
    check.manifest_digest = digest;
    check.supported_requirements = {{"browser_adapter", 1}, {"ui_host", 1}};
    check.allow_dev = dev;
    return project::verify_bundle_directory(root, check);
}

// Never let escaped separators select a file. They can occur in a typed
// route's string parameters, so still consider a history navigation. Look
// for reserved prefixes and dot segments on the decoded path. The API
// always sees the original request target.
std::string path_of(std::string_view target, bool& escaped_separator) {
    target = target.substr(0, target.find_first_of("?#"));
    if (!target.starts_with('/')) return {};
    std::string path;
    path.reserve(target.size());
    for (std::size_t i = 0; i < target.size(); ++i) {
        char c = target[i];
        if (c == '%') {
            if (target.size() - i < 3) return {};
            unsigned value = 0;
            const auto first = target.data() + i + 1;
            const auto [end, error] = std::from_chars(first, first + 2, value, 16);
            if (error != std::errc{} || end != first + 2) return {};
            if (value == '/') escaped_separator = true;
            c = static_cast<char>(value);
            i += 2;
        }
        if (static_cast<unsigned char>(c) < 32 || c == 127 || c == '\\') return {};
        path += c;
    }
    if (path.find("//") != std::string::npos || path.find("/./") != std::string::npos ||
        path.find("/../") != std::string::npos || path.ends_with("/.") || path.ends_with("/..")) return {};
    return path;
}

bool navigation(const http::RequestHead& head, bool ambiguous_file) {
    bool explicit_navigation = false;
    for (const auto& header : head.headers) {
        if (header.name == "sec-fetch-mode") {
            if (header.value != "navigate") return false;
            explicit_navigation = true;
        }
        if (header.name == "accept") {
            if (header.value.find("text/html") != std::string::npos) explicit_navigation = true;
            else if (header.value.find("*/*") == std::string::npos) return false;
        }
    }
    return !ambiguous_file || explicit_navigation;
}

// Whether an If-None-Match value names this entity tag (or is "*").
bool names_tag(std::string_view list, std::string_view tag) {
    while (!list.empty()) {
        const auto comma = list.find(',');
        auto item = list.substr(0, comma);
        while (item.starts_with(' ') || item.starts_with('\t')) item.remove_prefix(1);
        while (item.ends_with(' ') || item.ends_with('\t')) item.remove_suffix(1);
        if (item.starts_with("W/")) item.remove_prefix(2);
        if (item == "*" || item == tag) return true;
        if (comma == list.npos) break;
        list.remove_prefix(comma + 1);
    }
    return false;
}

// The page may not be framed by another site (clickjacking): the CSP
// directive, which a <meta> policy cannot carry, and the older header.
std::string header_policy(const std::string& csp) { return csp + "; frame-ancestors 'none'"; }

int send(http::ResponseWriter& writer, int status, std::vector<http::Header> headers, std::string_view body) {
    if (writer.start(status, headers, body.size()) == http::StreamStatus::Ready &&
        writer.write(body) == http::StreamStatus::Ready)
        (void)writer.finish();
    return status;
}

} // namespace

WebBundle::WebBundle(const std::filesystem::path& root, const std::optional<project::Sha256Digest>& digest,
                     bool development, bool render, std::uint64_t max_steps, const std::filesystem::path& executable)
    : bundle_(open_web(root, digest, development)), executable_(executable), max_steps_(max_steps) {
    if (render) {
        page_ = bundle_.read_file(bundle_.manifest().image.path);
        (void)nvr::load(page_); // Retain startup validation, but never execute in the host.
    }
}

WebRoute WebBundle::route(const http::RequestHead& request) const {
    using Kind = WebRoute::Kind;
    if ((request.method != "GET" && request.method != "HEAD") || request.framing == http::BodyFraming::Chunked ||
        request.content_length != 0 || std::ranges::any_of(request.headers, [](const http::Header& header) {
            return header.name == "neura-version";
        })) return {};
    const auto& manifest = bundle_.manifest();
    bool escaped_separator = false;
    const auto path = path_of(request.target, escaped_separator);
    if (!escaped_separator && manifest.dev.value_or(false) && path == "/__neura/dev") return {Kind::Development};
    const auto base = manifest.base.value_or("/");
    if (!path.starts_with(base)) return {};
    auto file = path.substr(base.size());
    if (file.empty()) file = "index.html";
    const auto location = [&] {
        if (page_.empty() || manifest.routing != "history" || !request.target.starts_with(base)) return std::string("/");
        return "/" + std::string(request.target.substr(base.size()));
    };
    // The API's paths are never files: a manifest entry under api/ cannot
    // shadow an endpoint.
    if (file == "api" || file.starts_with("api/")) return {};
    if (!escaped_separator && manifest.files.contains(file)) {
        WebRoute found{Kind::File, std::move(file), location()};
        for (const auto& header : request.headers)
            if (header.name == "if-none-match") found.if_none_match = header.value;
        return found;
    }
    if (manifest.routing == "history" && !file.starts_with("assets/") &&
        !file.starts_with("styles/") && !file.starts_with("__neura/") &&
        navigation(request, file.find('.') != std::string::npos))
        return {Kind::History, "index.html", location()};
    return {};
}

int WebBundle::respond(http::ResponseWriter& writer, const WebRoute& route, std::size_t limit,
                       const std::array<std::uint8_t, 32>& server_digest) const {
    const auto& manifest = bundle_.manifest();
    if (route.kind == WebRoute::Kind::Development) {
        const auto version = std::string(bundle_.digest().hex()) +
                             std::string(project::Sha256Digest::from_bytes(server_digest).hex());
        return send(writer, 200, {{"Content-Type", "application/json"}, {"Cache-Control", "no-store"}},
                    "{\"version\":\"" + version + "\",\"stylesOnly\":false,\"styles\":[]}");
    }
    const auto& file = manifest.files.at(route.file);
    if (file.bytes > limit) return send(writer, 500, {}, {});
    // Verify the exact bytes sent again. Never fall back to the page if a
    // listed file has disappeared or changed after startup.
    std::vector<std::uint8_t> bytes;
    try {
        bytes = bundle_.read_file(route.file);
    } catch (const std::exception&) {
        return send(writer, 500, {{"Cache-Control", "no-store"}}, {});
    }
    const bool html = file.media_type == "text/html";
    const bool rendered = html && !page_.empty() && route.file == "index.html";
    // A navigation over the render limit gets the page as built; it runs
    // the application in the browser alone.
    struct Slot {
        std::atomic<unsigned>* count = nullptr;
        ~Slot() { if (count) count->fetch_sub(1); }
    } slot;
    if (rendered && route.location.size() <= 8192 && rendering_->fetch_add(1) < render_slots) slot.count = rendering_.get();
    else if (rendered && route.location.size() <= 8192) rendering_->fetch_sub(1);
    if (slot.count) {
        constexpr std::string_view mount = "<div id=\"app\"></div>";
        constexpr std::string_view start = "<div id=\"app\" data-neura-ssr>";
        std::string body(bytes.begin(), bytes.end());
        const auto at = body.find(mount);
        if (at != std::string::npos && limit - bytes.size() > start.size()) {
            const auto runtime = std::ranges::find_if(manifest.files, [](const auto& entry) {
                return entry.second.initial && entry.first.ends_with(".wasm");
            });
            const auto frame = render_page(executable_, page_, route.location, manifest.routing == "history",
                                           max_steps_, limit - bytes.size() - start.size(), manifest.image.digest.hex(),
                                           runtime == manifest.files.end() ? std::string_view{} : runtime->second.sha256.hex());
            if (frame) {
                body.replace(at, mount.size(), frame->continuation + std::string(start) + frame->markup + "</div>");
                return send(writer, 200, {{"Content-Type", "text/html; charset=utf-8"},
                                          {"X-Content-Type-Options", "nosniff"},
                                          {"Cache-Control", "no-store"},
                                          {"Content-Security-Policy", header_policy(*manifest.csp)},
                                          {"X-Frame-Options", "DENY"}}, body);
            }
        }
    }
    std::vector<http::Header> headers{
        {"Content-Type", html ? "text/html; charset=utf-8" : file.media_type},
        {"X-Content-Type-Options", "nosniff"},
        {"Cache-Control", manifest.dev.value_or(false) ? "no-store" : "no-cache"},
        {"ETag", "\"" + std::string(file.sha256.hex()) + "\""},
    };
    if (html) {
        headers.push_back({"Content-Security-Policy", header_policy(*manifest.csp)});
        headers.push_back({"X-Frame-Options", "DENY"});
    }
    // A cached copy that is still current (the tag is the file's SHA-256).
    // A page the host may render is never answered from a cache.
    if (!rendered && !route.if_none_match.empty() &&
        names_tag(route.if_none_match, "\"" + std::string(file.sha256.hex()) + "\""))
        return send(writer, 304, std::move(headers), {});
    return send(writer, 200, std::move(headers),
                bytes.empty() ? std::string_view{} :
                std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

} // namespace neura::server
