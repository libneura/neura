#include "page_render.hpp"
#include "render_channel.hpp"
#include "render_confinement.hpp"

#include "nvm/machine.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <map>
#include <vector>

namespace neura::server {
namespace {

// Decode the version-1 commit stream (Providers.md and hosts/web/ui-wire.mjs).
// Only an initial HTML tree can be serialized. Fall back to client rendering
// for unsupported operations, attributes or elements. No markup in an image
// or a route field is ever copied directly into the HTML.
struct ClientOnly {};

struct Reader {
    std::string_view bytes;

    std::string_view take(std::size_t count) {
        if (count > bytes.size()) throw ClientOnly{};
        auto result = bytes.substr(0, count);
        bytes.remove_prefix(count);
        return result;
    }

    unsigned byte() { return static_cast<unsigned char>(take(1)[0]); }

    std::uint32_t number() {
        std::uint32_t value = 0;
        for (unsigned i = 0; i < 4; ++i) value |= static_cast<std::uint32_t>(byte()) << (8 * i);
        return value;
    }

    std::string_view text() {
        const auto value = take(number());
        if (!nvr::valid_utf8(value) || value.find('\0') != std::string_view::npos) throw ClientOnly{};
        return value;
    }
};

struct Node {
    std::string_view tag;
    std::string prevent;
    std::string_view text;
    std::vector<std::uint32_t> children;
    std::map<std::string_view, std::string_view> attributes;
    std::size_t depth = 0;
};

// A select's value property has no HTML attribute that sets the initial
// selection. Mark its first matching option until the browser takes over.
bool matches_option(const Node& option, const std::map<std::uint32_t, Node>& nodes, std::string_view value) {
    if (const auto it = option.attributes.find("value"); it != option.attributes.end()) return it->second == value;
    // Without a value attribute the browser collapses ASCII whitespace.
    std::string text;
    bool space = false;
    for (const auto id : option.children) {
        const auto& child = nodes.at(id);
        if (!child.tag.empty()) throw ClientOnly{};
        for (const auto c : child.text) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
                space = !text.empty();
            } else {
                if (space) text += ' ';
                space = false;
                text += c;
            }
        }
    }
    return text == value;
}

bool member(std::string_view name, std::string_view allowed) {
    return !name.empty() && name.size() <= 64 && name.find(' ') == std::string_view::npos &&
           allowed.find(" " + std::string(name) + " ") != std::string_view::npos;
}

bool permitted(std::string_view tag) {
    return member(tag, " main section article aside header footer nav address search hgroup h1 h2 h3 h4 h5 h6 "
                       "div p hr pre blockquote ol ul menu li dl dt dd figure figcaption a em strong small s cite "
                       "q dfn abbr data time code var samp kbd sub sup i b u mark bdi bdo span br wbr ruby rt rp "
                       "ins del img picture source audio video track table caption colgroup col thead tbody tfoot "
                       "tr th td form label input button select optgroup option output progress meter fieldset "
                       "legend datalist details summary dialog textarea ");
}

bool attribute(std::string_view tag, std::string_view key, std::string_view value) {
    if (key == "href") {
        return tag == "a" && (value.starts_with('#') || (value.starts_with('/') && !value.starts_with("//"))) &&
               std::ranges::none_of(value, [](unsigned char c) { return c <= 32 || c == 127 || c == '\\'; });
    }
    if (key.starts_with("aria-") || key.starts_with("data-"))
        return std::ranges::all_of(key, [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        });
    return member(key, " id class title lang dir hidden tabindex role inert enterkeyhint inputmode spellcheck "
                       "translate type name value disabled checked selected readonly required multiple placeholder "
                       "alt width height min max step for open label scope colspan rowspan datetime autocomplete ");
}

void escaped(std::string& result, std::string_view value) {
    for (char c : value) {
        switch (c) {
        case '&': result += "&amp;"; break;
        case '<': result += "&lt;"; break;
        case '>': result += "&gt;"; break;
        case '"': result += "&quot;"; break;
        case '\r': result += "&#13;"; break;
        default: result += c;
        }
    }
}

std::string first_commit(std::string_view operations, std::size_t max_bytes) {
    Reader in{operations};
    if (in.byte() != 1) throw ClientOnly{};
    const auto count = in.number();
    if (count > 100'000) throw ClientOnly{};
    std::map<std::uint32_t, Node> nodes;
    nodes[0].tag = "div";
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto op = in.byte();
        const auto id = in.number();
        if (!id) throw ClientOnly{};
        if (op == 2 || op == 3) {
            const auto parent = in.number();
            if (in.number() != 0 || nodes.contains(id) || !nodes.contains(parent)) throw ClientOnly{};
            auto& container = nodes.at(parent);
            if (container.depth >= 64 || container.tag.empty()) throw ClientOnly{};
            auto& node = nodes[id];
            node.depth = container.depth + 1;
            if (op == 2) {
                if (in.byte() != 0) throw ClientOnly{}; // SVG uses a different parsing context.
                node.tag = in.text();
                if (!permitted(node.tag)) throw ClientOnly{};
            } else node.text = in.text();
            container.children.push_back(id);
            continue;
        }
        if (!nodes.contains(id)) throw ClientOnly{};
        auto& node = nodes.at(id);
        if (node.tag.empty()) throw ClientOnly{};
        if (op == 8) {
            const auto event = in.text();
            in.take(8);
            const auto flags = in.byte();
            if (flags > 31) throw ClientOnly{};
            if (flags & 1) {
                if (!node.prevent.empty()) node.prevent += ' ';
                node.prevent += event;
            }
            continue;
        }
        if (op != 6 && op != 9) throw ClientOnly{};
        const auto key = in.text();
        const auto flag = in.byte();
        if (flag > 1) throw ClientOnly{};
        std::string_view value;
        if (op == 6 && !flag) {
            node.attributes.erase(key);
            continue;
        }
        if (op == 9 && flag) {
            const auto enabled = in.byte();
            if (enabled > 1) throw ClientOnly{};
            if (!enabled) {
                node.attributes.erase(key);
                continue;
            }
        } else value = in.text();
        if (!attribute(node.tag, key, value)) throw ClientOnly{};
        node.attributes[key] = value;
    }
    if (!in.bytes.empty() || nodes.size() == 1) throw ClientOnly{};
    for (const auto& [id, select] : nodes) {
        if (select.tag != "select" || !select.attributes.contains("value")) continue;
        const auto value = select.attributes.at("value");
        Node* first = nullptr;
        const auto visit = [&](const auto& self, const Node& parent) -> void {
            for (const auto child : parent.children) {
                auto& option = nodes.at(child);
                if (option.tag == "optgroup") self(self, option);
                if (option.tag != "option") continue;
                if (option.attributes.contains("selected")) throw ClientOnly{};
                if (!first && matches_option(option, nodes, value)) first = &option;
            }
        };
        visit(visit, select);
        if (first) first->attributes["selected"] = "";
    }
    std::string result;
    const auto emit = [&](const auto& self, const Node& parent) -> void {
        bool after_text = false;
        for (const auto id : parent.children) {
            const auto& node = nodes.at(id);
            if (node.tag.empty()) {
                if (after_text) result += "<!--n-->"; // Keep adjacent text nodes distinct in the HTML parser.
                if (node.text.empty()) result += "<!--empty-->";
                else escaped(result, node.text);
            } else {
                result += '<';
                result += node.tag;
                if (!node.prevent.empty()) {
                    result += " neura-prevent=\"";
                    escaped(result, node.prevent);
                    result += '"';
                }
                for (const auto& [name, value] : node.attributes) {
                    if (node.tag == "textarea" && name == "value") continue;
                    result += ' ';
                    result += name;
                    result += "=\"";
                    escaped(result, value);
                    result += '"';
                }
                result += '>';
                if (member(node.tag, " br col hr img input source track wbr ")) {
                    if (!node.children.empty()) throw ClientOnly{};
                } else {
                    if (node.tag == "textarea") {
                        if (!node.children.empty()) throw ClientOnly{};
                        if (const auto it = node.attributes.find("value"); it != node.attributes.end()) {
                            // HTML strips the first newline of a textarea.
                            if (it->second.starts_with('\n')) result += '\n';
                            escaped(result, it->second);
                        }
                    } else self(self, node);
                    result += "</";
                    result += node.tag;
                    result += '>';
                }
            }
            if (result.size() > max_bytes) throw ClientOnly{};
            after_text = node.tag.empty();
        }
    };
    emit(emit, nodes.at(0));
    return result;
}

// Length-delimited fields never become HTML, JSON, or executable source.
// The checksum detects corruption. The page and its code have the same
// trust boundary as the other resources delivered by the serving origin.
struct Continuation {
    std::size_t limit;
    std::string bytes;

    void field(std::string_view value) {
        if (bytes.size() + 4 + value.size() > limit) throw ClientOnly{};
        for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<char>(value.size() >> (8 * i)));
        bytes.append(value);
    }

    std::string script() const {
        constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string result = "<script type=\"application/octet-stream\" id=\"neura-resume\" data-digest=\"" +
                             util::sha256_hex(bytes) + "\">";
        unsigned value = 0, bits = 0;
        for (unsigned char byte : bytes) {
            value = (value << 8) | byte;
            bits += 8;
            while (bits >= 6) {
                bits -= 6;
                result += alphabet[(value >> bits) & 63];
            }
        }
        if (bits) result += alphabet[(value << (6 - bits)) & 63];
        if (bits == 2) result += "==";
        if (bits == 4) result += '=';
        result += "</script>";
        return result;
    }
};

std::optional<std::string> execute_page(const nvr::Image& image, std::string_view location,
                                        bool history, std::uint64_t steps) {
    // An isolated execution, with synchronous imports and no native
    // providers. Only the UI calls required to construct a first frame are
    // answered. No filesystem, console, clock, SQL or network is available.
    nvm::RunLimits limits;
    limits.max_steps = std::min<std::uint64_t>(steps, 10'000'000);
    limits.max_heap_cells = 1u << 22;
    limits.max_stack_cells = 1u << 20;
    limits.max_frames = 1024;
    limits.max_tasks = 256;
    limits.max_queued_messages = 4096;
    limits.max_pending_requests = 64;
    limits.max_handles = 1u << 22;
    limits.tier = 1;
    nvm::Execution execution(image, std::span<const std::string>{}, limits);
    using Kind = nvm::Event::Kind;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    Continuation transfer{render::max_transfer, {}};
    std::uint64_t handle = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto next = execution.advance_slice(16'384);
        if (!next || next->kind == Kind::Poll) continue;
        if (next->kind != Kind::HostRequest || next->overlapping) return std::nullopt;
        const auto& request = next->request;
        const auto& service = image.imports.at(request.import);
        const auto& args = request.arguments;
        nvm::HostValue answer;
        if (service.interface_version != 1 && !(service.name == "neura.ui.root.open" && service.interface_version == 2))
            return std::nullopt;
        if (service.name == "neura.ui.root.open" && !handle && args.size() == 1 && args[0].bytes == "#app") {
            answer.bits = ++handle;
        } else if (service.name == "neura.ui.template" && handle && args.size() == 2 && args[0].bits == 1) {
            if (args[1].bytes.empty()) return std::nullopt;
            transfer.field(args[1].bytes);
            answer.bits = ++handle;
        } else if (service.name == "neura.history.current" && args.empty()) {
            answer.bytes = history ? std::string(location) : "/";
        } else if (service.name == "neura.history.link" && args.size() == 1 && valid_route_path(args[0].bytes)) {
            answer.bytes = (history ? "" : "#") + args[0].bytes;
        } else if (service.name == "neura.ui.commit" && handle && args.size() == 2 && args[0].bits == 1) {
            transfer.field({});
            transfer.field(args[1].bytes);
            transfer.field(execution.suspend_ui(transfer.limit - transfer.bytes.size()));
            return std::move(transfer.bytes);
        } else return std::nullopt;
        execution.complete(nvm::HostCompletion::ok(std::move(answer)));
    }
    return std::nullopt;
}

} // namespace

int run_render_worker(int argc, char** argv) try {
    if (platform::ensure_sockets()) return 1;
#ifdef _WIN32
    if (argc != 3) return 1;
    platform::native_socket socket;
    const std::string_view argument(argv[2]);
    const auto end = argument.data() + argument.size();
    const auto [ptr, error] = std::from_chars(argument.data(), end, socket);
    if (error != std::errc{} || ptr != end) return 1;
#else
    (void)argv;
    if (argc != 2) return 1;
    // The IPC channel is stdin; stdout/stderr are /dev/null. Drop even
    // descriptors opened without close-on-exec by an embedding launcher.
#if defined(__FreeBSD__) || (defined(__GLIBC__) && (__GLIBC__ * 100 + __GLIBC_MINOR__ >= 234))
    ::closefrom(3);
#else
    const long limit = ::sysconf(_SC_OPEN_MAX);
    if (limit < 0) return 1;
    for (long fd = 3; fd < limit; ++fd) ::close(static_cast<int>(fd));
#endif
    constexpr auto socket = STDIN_FILENO;
#endif
    render::Channel channel(socket, render::Clock::now() + render::timeout);
    render::Request request{};
    channel.receive(request.data(), request.size() * sizeof(request[0]));
    const auto [version, image_size, route_size, steps, history] = request;
    if (version != render::protocol || image_size > nvr::LoadLimits{}.max_image_bytes ||
        route_size > 8192 || history > 1) return 1;
    std::vector<std::uint8_t> image(static_cast<std::size_t>(image_size));
    std::string route(static_cast<std::size_t>(route_size), '\0');
    channel.receive(image.data(), image.size());
    channel.receive(route.data(), route.size());
    if (!confinement::restrict_renderer()) return 1;
    const auto data = execute_page(nvr::load(image), route, history != 0, steps);
    if (!data) return 1;
    const std::uint64_t size = data->size();
    channel.send(&size, sizeof(size));
    channel.send(data->data(), data->size());
    return 0;
} catch (const ClientOnly&) {
    return 1;
} catch (const std::exception&) {
    return 1;
}

std::optional<RenderedPage> render_page(const std::filesystem::path& executable, std::span<const std::uint8_t> image,
                                       std::string_view location, bool history, std::uint64_t steps,
                                       std::size_t max_bytes, std::string_view image_digest,
                                       std::string_view runtime_digest) try {
    // The child supplies operations, never HTML. Validate and escape the
    // same commit that will be delivered to the browser; bind the envelope
    // to the host's verified digests and the requested route.
    const auto data = render::run(executable, image, location, history, steps);
    Continuation transfer{std::min(max_bytes, render::max_transfer), {}};
    transfer.field("neura-ui/1");
    transfer.field(image_digest);
    transfer.field(runtime_digest);
    transfer.field(history ? location : "/");
    if (data.size() > transfer.limit - transfer.bytes.size()) return std::nullopt;
    Reader in{data};
    // Match the browser's template budget and require the empty sentinel.
    for (unsigned templates = 0; !in.take(in.number()).empty(); ++templates)
        if (templates >= 4096) return std::nullopt;
    auto markup = first_commit(in.take(in.number()), max_bytes);
    if (in.take(in.number()).empty() || !in.bytes.empty()) return std::nullopt;
    transfer.bytes.append(data);
    auto script = transfer.script();
    if (script.size() + markup.size() > max_bytes) return std::nullopt;
    return RenderedPage{std::move(markup), std::move(script)};
} catch (const ClientOnly&) {
    return std::nullopt;
} catch (const std::exception&) {
    return std::nullopt;
}

} // namespace neura::server
