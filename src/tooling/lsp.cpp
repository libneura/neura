#include "neura-ir/attributes.hpp"
#include "lsp.hpp"
#include "analysis.hpp"
#include "cli/module_path.hpp"
#include "cli/source_loader.hpp"
#include "formatter.hpp"
#include "neura-ir/class_hooks.hpp"
#include "neura-ir/tags.hpp"
#include "neura/version.hpp"
#include "protocol.hpp"
#include "refactor.hpp"
#include "util/work_counts.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace neura::tooling {
namespace {
namespace fs = std::filesystem;

struct RequestError : std::runtime_error {
    int code;
    RequestError(int number, std::string message) : std::runtime_error(std::move(message)), code(number) {}
};
Json strings(const std::vector<std::string> &values) {
    Json::Array result;
    for (const auto &value : values)
        result.emplace_back(value);
    return result;
}

std::string file_text(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
void write_file_text(const fs::path &path, const std::string &text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
    if (!output) throw std::runtime_error("cannot write " + path.string());
}
// The offset in `text` of what is at `offset` in util::normalize_crlf(text)
// (W08): an offset at the LF of a CR LF pair is the CR's.
std::size_t unnormalized_offset(std::string_view text, std::size_t offset) {
    std::size_t at = 0;
    for (std::size_t normalized = 0; at < text.size() && normalized < offset; ++at)
        if (text[at] != '\r' || at + 1 >= text.size() || text[at + 1] != '\n')
            ++normalized;
    return at;
}

class Server {
  public:
    explicit Server(std::filesystem::path library = {}) : own_library_(std::move(library)) {}
    int run() {
        // Keep reading cancellation while compiler work is in progress. Analysis
        // stays serialized so snapshots and compiler session state never race.
        std::deque<Json> pending;
        std::condition_variable ready;
        bool finished = false;
        std::exception_ptr reader_error;
        std::thread reader([&] {
            try {
                for (;;) {
                    std::optional<Json> incoming;
                    try {
                        incoming = read_message(std::cin);
                    } catch (const InvalidMessage &error) {
                        // JSON-RPC's parse error, with a null id: the frame
                        // was whole, so the next message can still be read.
                        reply_error(Json{}, -32700, std::string("Parse error: ") + error.what());
                        continue;
                    }
                    if (!incoming)
                        break;
                    if (const auto problem = invalid_request(*incoming)) {
                        // JSON-RPC's invalid request. A response is never
                        // answered: this server sends no requests, so none
                        // is awaited, and it is dropped.
                        if (*problem != Invalid::Response)
                            reply_error(request_id(*incoming), -32600, "Invalid request: " + invalid_text(*problem));
                        continue;
                    }
                    const auto method = (*incoming)["method"].string();
                    std::unique_lock lock(input_mutex_);
                    if (method == "$/cancelRequest") {
                        if (cancelled_.size() >= 256)
                            cancelled_.erase(cancelled_.begin());
                        cancelled_.insert((*incoming)["params"]["id"].dump());
                        continue;
                    }
                    ready.wait(lock, [&] { return pending.size() < 32; });
                    pending.push_back(std::move(*incoming));
                    ready.notify_all();
                    if (method == "exit")
                        break;
                }
            } catch (...) {
                reader_error = std::current_exception();
            }
            const std::lock_guard lock(input_mutex_);
            finished = true;
            ready.notify_all();
        });
        int status = 1;
        for (;;) {
            Json message;
            {
                std::unique_lock lock(input_mutex_);
                ready.wait(lock, [&] { return finished || !pending.empty(); });
                if (pending.empty())
                    break;
                message = std::move(pending.front());
                pending.pop_front();
                ready.notify_all();
            }
            const auto id = message["id"];
            const auto method = message["method"].string();
            const auto params = message["params"];
            try {
                if (method == "exit") {
                    status = shutdown_ ? 0 : 1;
                    break;
                }
                if (!id.is_null() && take_cancel(id)) {
                    reply_error(id, -32800, "Request cancelled");
                    continue;
                }
                if (shutdown_) {
                    if (!id.is_null())
                        reply_error(id, -32600, "Server is shutting down");
                    continue;
                }
                auto result = dispatch(method, params);
                if (!id.is_null()) {
                    if (take_cancel(id))
                        reply_error(id, -32800, "Request cancelled");
                    else
                        write_message(std::cout, Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}});
                }
            } catch (const RequestError &error) {
                if (!id.is_null())
                    reply_error(id, error.code, error.what());
            } catch (const Diagnostic &error) {
                if (!id.is_null())
                    reply_error(id, -32803, error.what());
                else
                    log(error.what());
            } catch (const std::exception &error) {
                if (!id.is_null())
                    reply_error(id, -32603, error.what());
                else
                    log(error.what());
            }
        }
        reader.join();
        if (reader_error)
            std::rethrow_exception(reader_error);
        return status;
    }

  private:
    AnalysisSession session_;
    // The standard library beside the server's executable.
    std::filesystem::path own_library_;
    // Class hooks (docs/design/Hooks030.md): a class's hover lists its
    // effective clauses and where each comes from.
    std::string hook_summary(const EditorSymbol &symbol) const {
        if (!session_.program || symbol.compiler_id == no_symbol ||
            symbol.compiler_id >= session_.program->symbols.size())
            return {};
        const auto &program = *session_.program;
        if (program.symbols[symbol.compiler_id].kind != SymbolKind::Class)
            return {};
        std::string result;
        for (const auto kind : {HookKind::Get, HookKind::Set}) {
            const auto function = effective_hook(program, symbol.compiler_id, kind);
            if (function == no_symbol)
                continue;
            const auto owner = hook_owner(program.symbols[function]);
            result += std::string(result.empty() ? "\n\nClass hooks: " : "; ") + "`" + hook_word(kind) + "` " +
                      (owner == symbol.compiler_id ? "declared here"
                                                   : "inherited from `" + program.symbols[owner].name + "`");
        }
        return result.empty() ? result : result + ".";
    }
    // The clause that `.override` at `offset` replaces, for navigation.
    std::optional<Span> overridden_hook(const EditorDocument &doc, std::size_t offset) const {
        if (!session_.program)
            return std::nullopt;
        const auto &program = *session_.program;
        for (const auto &symbol : session_.symbols) {
            if (!symbol.declaration || symbol.file != doc.path || symbol.compiler_id == no_symbol ||
                symbol.compiler_id >= program.symbols.size())
                continue;
            for (const auto &clause : symbol.declaration->hooks) {
                if (!clause.override_word || offset < clause.override_word->offset ||
                    offset > clause.override_word->offset + clause.override_word->length)
                    continue;
                const auto base = program.symbols[symbol.compiler_id].base;
                const auto inherited =
                    effective_hook(program, base, clause.setter ? HookKind::Set : HookKind::Get);
                if (inherited == no_symbol)
                    return std::nullopt;
                return program.symbols[inherited].span;
            }
        }
        return std::nullopt;
    }
    bool initialized_{}, shutdown_{};
    bool change_annotations_{};
    bool code_lens_enabled_{true};
    InlayOptions inlay_options_;
    std::set<std::string> cancelled_;
    std::mutex input_mutex_;
    bool take_cancel(const Json &id) {
        const std::lock_guard lock(input_mutex_);
        return cancelled_.erase(id.dump()) != 0;
    }
    std::map<std::string, std::int64_t> published_;
    std::map<std::string, std::set<std::string>> dependencies_;
    std::map<std::string, std::map<std::string, Json>> diagnostic_reports_;
    // The imported files, not open in the editor, whose diagnostics were
    // last published non-empty: they are published again, empty, to clear.
    std::set<std::string> unopened_published_;
    // The languageId each document was opened with, by path (by URI for a
    // document without a file, such as `untitled:`). A document is a root,
    // analyzed as a program of its own, when its path ends in `.nra`, whatever
    // languageId a client sent, or when it was opened as "neura". Any other
    // file reaches analysis through the programs that import it.
    std::map<std::string, std::string> language_ids_;
    static std::string document_key(const std::string &uri) {
        auto path = uri_path(uri);
        return path.empty() ? uri : path;
    }
    bool root(const std::string &uri) const {
        if (fs::path(uri_path(uri)).extension() == ".nra")
            return true;
        const auto found = language_ids_.find(document_key(uri));
        return found != language_ids_.end() && found->second == "neura";
    }
    // A user file a program depends on that the editor has not opened: an
    // imported `.nra` file, an external template (`html() from "./t.html"`)
    // or a stylesheet (`css from "./s.css"`), never a library file. Its
    // errors have no open document to show in, so they are published under
    // its own address.
    static bool unopened_user_file(const EditorDocument &doc) { return !doc.open && !doc.library; }
    // Why a whole JSON message is not a request or notification this server
    // can take (JSON-RPC 2.0, section 4); the reader answers -32600.
    enum class Invalid { NotObject, Batch, NoMethod, MethodNotString, BadId, Response };
    static std::optional<Invalid> invalid_request(const Json &message) {
        if (message.is_array())
            return Invalid::Batch;
        if (!message.is_object())
            return Invalid::NotObject;
        if (!message.contains("method"))
            return message.contains("result") || message.contains("error") ? Invalid::Response : Invalid::NoMethod;
        if (!message["method"].is_string())
            return Invalid::MethodNotString;
        const auto &id = message["id"];
        if (message.contains("id") && !id.is_null() && !id.is_string() && !id.is_number())
            return Invalid::BadId;
        return std::nullopt;
    }
    static std::string invalid_text(Invalid problem) {
        switch (problem) {
        case Invalid::NotObject: return "the message is not an object";
        case Invalid::Batch: return "batches are not supported";
        case Invalid::NoMethod: return "the message has no method";
        case Invalid::MethodNotString: return "the method is not a string";
        case Invalid::BadId: return "the id is not a string, a number or null";
        case Invalid::Response: return "the message is a response";
        }
        return {};
    }
    // The id to answer an invalid request with: its own when usable, else null.
    static Json request_id(const Json &message) {
        if (!message.is_object())
            return Json{};
        const auto &id = message["id"];
        return id.is_string() || id.is_number() ? id : Json{};
    }
    static void reply_error(const Json &id, int code, std::string message) {
        write_message(
            std::cout,
            Json{{"jsonrpc", "2.0"}, {"id", id}, {"error", Json{{"code", code}, {"message", std::move(message)}}}});
    }
    static void log(std::string message) {
        write_message(std::cout, Json{{"jsonrpc", "2.0"},
                                      {"method", "window/logMessage"},
                                      {"params", Json{{"type", 2}, {"message", std::move(message)}}}});
    }
    void publish(const std::string &uri) {
        const auto changed = uri_path(uri);
        std::set<std::string> roots;
        for (const auto &[root_uri, dependencies] : dependencies_)
            if (dependencies.contains(changed))
                roots.insert(root_uri);
        // A template or stylesheet open in the editor is analyzed through the
        // programs that import it, never as a program of its own.
        if (root(uri))
            roots.insert(uri);
        for (const auto &root_uri : roots) {
            session_.analyze(root_uri);
            auto &dependencies = dependencies_[root_uri];
            dependencies.clear();
            for (const auto &source : session_.sources.files())
                dependencies.insert(source->name());
            auto &reports = diagnostic_reports_[root_uri];
            reports.clear();
            for (const auto &[path, doc] : session_.documents)
                if ((doc.open && (dependencies.contains(path) || doc.uri == root_uri)) ||
                    (dependencies.contains(path) && unopened_user_file(doc)))
                    reports[path] = session_.diagnostics_for(doc);
        }
        publish_reports();
    }

    // Publishes, for every open document and every unopened imported file
    // that has or had diagnostics, the union of what each analyzed root reported for it,
    // so that two programs sharing a template do not clear each other's.
    void publish_reports() {
        for (const auto &[path, doc] : session_.documents) {
            const bool unopened = unopened_user_file(doc);
            if (!doc.open && !unopened)
                continue;
            Json::Array combined;
            std::set<std::string> seen;
            for (const auto &[root_uri, reports] : diagnostic_reports_) {
                const auto report = reports.find(path);
                if (report == reports.end())
                    continue;
                for (const auto &item : report->second.items())
                    if (seen.insert(item.dump()).second)
                        combined.push_back(item);
            }
            if (unopened) {
                if (combined.empty() && !unopened_published_.contains(path))
                    continue;
                if (combined.empty())
                    unopened_published_.erase(path);
                else
                    unopened_published_.insert(path);
                write_message(std::cout, Json{{"jsonrpc", "2.0"},
                                              {"method", "textDocument/publishDiagnostics"},
                                              {"params", Json{{"uri", doc.uri}, {"diagnostics", combined}}}});
                continue;
            }
            write_message(
                std::cout,
                Json{{"jsonrpc", "2.0"},
                     {"method", "textDocument/publishDiagnostics"},
                     {"params", Json{{"uri", doc.uri}, {"version", doc.version}, {"diagnostics", combined}}}});
            published_[doc.uri] = doc.version;
        }
    }

    Json initialize(const Json &params) {
        if (initialized_)
            throw RequestError(-32600, "Server already initialized");
        initialized_ = true;
        change_annotations_ = params["capabilities"]["workspace"]["workspaceEdit"]["changeAnnotationSupport"].is_object();
        auto root_uri = params["rootUri"].string();
        if (root_uri.empty() && !params["workspaceFolders"].items().empty())
            root_uri = params["workspaceFolders"][std::size_t{0}]["uri"].string();
        auto root = uri_path(root_uri);
        if (root.empty())
            root = params["initializationOptions"]["workspaceRoot"].string();
        session_.root = root.empty() ? fs::current_path() : fs::path(root);
        const auto &options = params["initializationOptions"];
        session_.trusted = options["trusted"].boolean(false);
        code_lens_enabled_ = options["codeLens"]["enabled"].boolean(true);
        inlay_options_.types = options["inlayHints"]["types"].boolean(true);
        inlay_options_.parameter_names = options["inlayHints"]["parameterNames"].boolean(true);
        inlay_options_.accessors = options["inlayHints"]["accessors"].boolean(false);
        inlay_options_.captures = options["inlayHints"]["captures"].boolean(false);
        for (const auto &path : options["sourceRoots"].items()) {
            fs::path candidate(path.string());
            if (candidate.is_relative())
                candidate = session_.root / candidate;
            session_.source_roots.push_back(fs::weakly_canonical(candidate));
        }
        if (session_.source_roots.empty())
            session_.source_roots.push_back(session_.root);
        if (options["stdlibPath"].is_string())
            session_.library = options["stdlibPath"].string();
        if (session_.library.empty()) {
            std::vector<fs::path> candidates{session_.root / "stdlib", fs::current_path() / "stdlib"};
            if (const char *executable = std::getenv("NEURA_EXECUTABLE")) {
                auto prefix = fs::weakly_canonical(fs::path(executable)).parent_path().parent_path();
                candidates.push_back(prefix / "share/neura/stdlib");
                candidates.push_back(prefix / "stdlib");
            }
            if (options["executable"].is_string()) {
                auto prefix =
                    fs::weakly_canonical(fs::path(options["executable"].string())).parent_path().parent_path();
                candidates.push_back(prefix / "share/neura/stdlib");
                candidates.push_back(prefix / "stdlib");
            }
            if (!own_library_.empty())
                candidates.push_back(own_library_);
            for (const auto &candidate : candidates)
                if (fs::is_directory(candidate / "std")) {
                    session_.library = fs::weakly_canonical(candidate);
                    break;
                }
        }
        if (!session_.library.empty() && !fs::is_directory(session_.library))
            throw RequestError(-32602, "Configured standard library directory does not exist");
        Json capabilities{
            {"positionEncoding", "utf-16"},
            {"textDocumentSync", Json{{"openClose", true}, {"change", 2}, {"save", Json{{"includeText", false}}}}},
            {"completionProvider", Json{{"triggerCharacters", Json::Array{".", ":", " "}}, {"resolveProvider", false}}},
            {"hoverProvider", true},
            {"definitionProvider", true},
            {"declarationProvider", true},
            {"typeDefinitionProvider", true},
            {"implementationProvider", true},
            {"referencesProvider", true},
            {"callHierarchyProvider", true},
            {"typeHierarchyProvider", true},
            {"documentHighlightProvider", true},
            {"documentSymbolProvider", true},
            {"workspaceSymbolProvider", true},
            {"renameProvider", Json{{"prepareProvider", true}}},
            {"foldingRangeProvider", true},
            {"selectionRangeProvider", true},
            {"signatureHelpProvider",
             Json{{"triggerCharacters", Json::Array{"(", ","}}, {"retriggerCharacters", Json::Array{","}}}},
            {"codeLensProvider", Json{{"resolveProvider", false}}},
            {"codeActionProvider",
             Json{{"codeActionKinds", Json::Array{"quickfix", "source.fixAll.neura", "source.organizeImports",
                                                  "refactor.rewrite", "refactor.extract", "refactor.inline"}},
                  {"resolveProvider", false}}},
            {"documentFormattingProvider", true},
            {"documentRangeFormattingProvider", true},
            {"inlayHintProvider", true},
            {"semanticTokensProvider", Json{{"legend", Json{{"tokenTypes", strings(semantic_types)},
                                                            {"tokenModifiers", strings(semantic_modifiers)}}},
                                            {"full", true},
                                            {"range", false}}},
            {"workspace", Json{{"workspaceFolders", Json{{"supported", false}, {"changeNotifications", false}}}}},
            {"experimental", Json{{"neuraEntryPoints", true}, {"neuraSourceOverlays", true}}}};
        return Json{{"capabilities", capabilities},
                    {"serverInfo", Json{{"name", "Neura Language Server"}, {"version", neura::version::full}}}};
    }
    static bool valid_identifier(std::string_view name) {
        if (name.empty() || !(std::isalpha(static_cast<unsigned char>(name.front())) || name.front() == '_'))
            return false;
        for (char c : name)
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_'))
                return false;
        try {
            auto tokens = lex(name, "<rename>");
            return tokens.size() == 2 && tokens.front().kind == TokenKind::Identifier;
        } catch (const Diagnostic &) {
            return false;
        }
    }
    // docs/design/Records030.md, Tooling: a property is one name across an
    // interface requirement, every field that satisfies it and every
    // `let.override` of those fields. The family of a field is every field of
    // that name whose owner is a subtype or a supertype of the owner of a
    // member of the family.
    std::set<SymbolId> property_family(SymbolId field) const {
        std::set<SymbolId> family;
        if (!session_.program || field >= session_.program->symbols.size()) return family;
        const auto &symbols = session_.program->symbols;
        if (symbols[field].kind != SymbolKind::Field) return family;
        const auto &name = symbols[field].name;
        const std::function<bool(SymbolId, SymbolId, unsigned)> below = [&](SymbolId type, SymbolId super,
                                                                            unsigned depth) {
            if (type == super) return true;
            if (type >= symbols.size() || depth > 64) return false;
            if (symbols[type].base != no_symbol && below(symbols[type].base, super, depth + 1)) return true;
            return std::ranges::any_of(symbols[type].interfaces, [&](const IrType &item) {
                return item.symbol != no_symbol && below(item.symbol, super, depth + 1);
            });
        };
        family.insert(field);
        for (bool grew = true; grew;) {
            grew = false;
            for (SymbolId id = 0; id < symbols.size(); ++id) {
                if (family.contains(id) || symbols[id].kind != SymbolKind::Field || symbols[id].name != name)
                    continue;
                const auto owner = symbols[id].owner;
                if (owner == no_symbol) continue;
                const auto kind = symbols[owner].kind;
                if (kind != SymbolKind::Class && kind != SymbolKind::Interface) continue;
                if (std::ranges::any_of(family, [&](SymbolId member) {
                        const auto other = symbols[member].owner;
                        return below(owner, other, 0) || below(other, owner, 0);
                    })) {
                    family.insert(id);
                    grew = true;
                }
            }
        }
        return family;
    }
    // The compiler symbol of the variant that declares `symbol`, when
    // `symbol` is a named payload field, which has none of its own.
    std::optional<SymbolId> payload_variant(const EditorSymbol &symbol) const {
        if (!session_.program || symbol.kind != 13 || symbol.parent >= session_.symbols.size()) return std::nullopt;
        const auto &variant = session_.symbols[symbol.parent];
        if (variant.kind != 22 || variant.compiler_id >= session_.program->symbols.size() || !variant.declaration ||
            !variant.declaration->named_payload)
            return std::nullopt;
        return variant.compiler_id;
    }
    // Whether only the file that declares `selected` can name it: a local,
    // a parameter or a type parameter, or a member of a class, interface or
    // module that is not exported.
    bool file_private(const EditorSymbol &selected) const {
        if (!session_.program || selected.compiler_id >= session_.program->symbols.size()) return false;
        const auto &symbols = session_.program->symbols;
        const auto &symbol = symbols[selected.compiler_id];
        if (symbol.kind == SymbolKind::Parameter || symbol.kind == SymbolKind::Local ||
            symbol.kind == SymbolKind::TypeParameter)
            return true;
        if (symbol.exported || symbol.owner >= symbols.size()) return false;
        const auto owner = symbols[symbol.owner].kind;
        return owner == SymbolKind::Class || owner == SymbolKind::Module || owner == SymbolKind::Interface;
    }
    // The files among `sources` (path and text) that can name a
    // declaration of `file`: the file and, in turn, each file whose imports
    // name the file or one of its top-level declarations, which includes
    // every file that imports it directly, by `import *` or through a
    // re-export. Naming is read from the text, so the set may hold more
    // files than import one, never fewer. Names compare without case, `_`
    // and `-`, as a module path names a file (`Std.Text.UnicodeCase` and
    // `unicode_case.nra`).
    static std::set<std::string> files_seeing(const std::string &file,
                                              const std::map<std::string, std::string_view, std::less<>> &sources) {
        const auto folded = [](std::string_view word) {
            std::string result;
            for (const char c : word)
                if (c != '_' && c != '-') result += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return result;
        };
        const auto word_char = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
        const auto words_in = [&](std::string_view text, std::set<std::string> &into) {
            for (std::size_t i = 0; i < text.size();) {
                if (!word_char(text[i])) { ++i; continue; }
                std::size_t j = i;
                while (j < text.size() && word_char(text[j])) ++j;
                into.insert(folded(text.substr(i, j - i)));
                i = j;
            }
        };
        std::map<std::string, std::set<std::string>, std::less<>> imported;
        for (const auto &[path, text] : sources) {
            auto &words = imported[path];
            for (auto at = text.find("import"); at != std::string_view::npos; at = text.find("import", at + 6)) {
                if ((at && word_char(text[at - 1])) || (at + 6 < text.size() && word_char(text[at + 6]))) continue;
                const auto end = text.find(';', at);
                words_in(text.substr(at + 6, end == std::string_view::npos ? std::string_view::npos : end - at - 6),
                         words);
            }
        }
        std::set<std::string> seeing{file};
        std::vector<std::string> work{file};
        while (!work.empty()) {
            const auto current = work.back();
            work.pop_back();
            std::set<std::string> names{folded(fs::path(current).stem().string())};
            // A top-level declaration starts a line: `let M`, `export let M`.
            if (const auto found = sources.find(current); found != sources.end()) {
                const auto text = found->second;
                for (std::size_t line = 0; line < text.size();) {
                    auto end = text.find('\n', line);
                    if (end == std::string_view::npos) end = text.size();
                    auto rest = text.substr(line, end - line);
                    for (const auto prefix : {"export ", "static ", "sealed ", "synchronized ", "extension "})
                        while (rest.starts_with(prefix)) rest.remove_prefix(std::string_view(prefix).size());
                    for (const auto introducer : {"let ", "const ", "last "})
                        if (rest.starts_with(introducer)) {
                            rest.remove_prefix(std::string_view(introducer).size());
                            std::size_t length = 0;
                            while (length < rest.size() && word_char(rest[length])) ++length;
                            if (length) names.insert(folded(rest.substr(0, length)));
                        }
                    line = end + 1;
                }
            }
            for (const auto &[path, words] : imported)
                if (!seeing.contains(path) &&
                    std::ranges::any_of(names, [&](const std::string &name) { return words.contains(name); })) {
                    seeing.insert(path);
                    work.push_back(path);
                }
        }
        return seeing;
    }
    // The user files that can name `selected`.
    std::set<std::string> rename_scope_;
    std::vector<Span> all_references(const EditorSymbol &selected, bool declarations,
                                     std::vector<DiagnosticEdit>* schema_edits = nullptr,
                                     const std::string& new_name = {}) {
        const auto key_file = selected.file;
        const auto key_offset = selected.selection.offset;
        std::vector<Span> spans;
        if (declarations)
            spans.push_back(selected.selection);
        const bool private_name = file_private(selected);
        session_.index_workspace();
        // A library declaration is named by library files, and by user
        // files, which a user declaration never is.
        const auto declaring = session_.documents.find(key_file);
        const bool library_symbol =
            session_.in_library(key_file) || (declaring != session_.documents.end() && declaring->second.library);
        std::map<std::string, std::string_view, std::less<>> sources;
        if (library_symbol)
            for (const auto &[path, text] : session_.library_sources()) sources.emplace(path, text);
        for (const auto &[path, doc] : session_.documents)
            if (!doc.library || library_symbol) sources.insert_or_assign(path, std::string_view(doc.source));
        rename_scope_ = private_name ? std::set<std::string>{key_file} : files_seeing(key_file, sources);
        // The user files are analyzed; the library files that spell the
        // name are read from their syntax, so a request lowers no program of
        // the library's own (AnalysisSession::library_uses).
        std::vector<std::string> roots, library_files;
        for (const auto &[path, text] : sources)
            if (rename_scope_.contains(path) &&
                (text.find(selected.name) != std::string::npos ||
                 (schema_edits && text.find("derive") != std::string::npos))) {
                const auto document = session_.documents.find(path);
                if (library_symbol && (session_.in_library(path) ||
                                       (document != session_.documents.end() && document->second.library)))
                    library_files.push_back(path);
                else
                    roots.push_back(path_uri(path));
            }
        for (const auto &uri : roots) {
            session_.analyze(uri);
            std::optional<std::size_t> found;
            for (std::size_t i = 0; i < session_.symbols.size(); ++i)
                if (session_.symbols[i].file == key_file && session_.symbols[i].selection.offset == key_offset) {
                    found = i;
                    break;
                }
            if (!found)
                continue;
            std::set<std::size_t> family{*found};
            if (session_.program && session_.symbols[*found].compiler_id != no_symbol) {
                // A function is renamed with what it overrides and what
                // overrides it, and with the other overloads of its name,
                // which `or` declares under that one name.
                const auto root_of = [&](SymbolId id) {
                    std::set<SymbolId> visited;
                    while (id < session_.program->symbols.size() && visited.insert(id).second) {
                        const auto &item = session_.program->symbols[id];
                        if (item.overload_group != no_symbol && item.overload_group != id)
                            id = item.overload_group;
                        else if (item.overrides != no_symbol)
                            id = item.overrides;
                        else
                            break;
                    }
                    return id;
                };
                const auto target = session_.symbols[*found].compiler_id;
                if (schema_edits) {
                    // A record component and its generated constructor parameter
                    // share a source span. Both identify the same wire field.
                    auto wire_target = target;
                    const auto& symbols = session_.program->symbols;
                    if (symbols[target].kind == SymbolKind::Parameter && symbols[target].owner != no_symbol) {
                        const auto& ctor = symbols[symbols[target].owner];
                        if (ctor.name == "init" && ctor.owner != no_symbol &&
                            find_attribute(symbols[ctor.owner], AttributeId::ClassRecord)) {
                            for (SymbolId field = 0; field < symbols.size(); ++field)
                                if (symbols[field].owner == ctor.owner && symbols[field].kind == SymbolKind::Field &&
                                    symbols[field].name == symbols[target].name) wire_target = field;
                        }
                    }
                    for (const auto& codec : session_.program->derived_codecs) {
                        for (const auto& member : codec.members) {
                            if (member.symbol != wire_target || !member.payload_field.empty() || member.pinned) continue;
                            auto insertion = codec.close_brace.value_or(codec.declaration);
                            if (!codec.close_brace) insertion.offset += insertion.length - 1;
                            insertion.length = 0;
                            const auto separator = member.path.rfind('.');
                            const auto owner = member.path.substr(0, separator + 1);
                            const auto pin = std::string(member.variant ? "variant " : "field ") + owner + new_name +
                                             ": \"" + member.wire + "\";";
                            const auto text = codec.close_brace ? " " + pin + " " : " { " + pin + " }";
                            const auto add_edit = [&](const Span& at, const std::string& replacement) {
                                const auto duplicate = std::ranges::any_of(*schema_edits, [&](const auto& prior) {
                                    return prior.span.file == at.file && prior.span.offset == at.offset &&
                                           prior.replacement == replacement;
                                });
                                if (!duplicate) schema_edits->push_back({at, replacement});
                            };
                            add_edit(insertion, text);
                            for (const auto& [alias, source] : codec.schema_imports) {
                                if (!member.path.starts_with(alias + ".")) continue;
                                auto at = codec.declaration;
                                at.length = 0;
                                add_edit(at, "import " + source + " as " + alias + ";\n");
                            }
                        }
                    }
                }
                // A property renames with its requirement, the fields that
                // satisfy it and their `let.override` clauses, whose hidden
                // accessors serve one of those fields.
                if (session_.program->symbols[target].kind == SymbolKind::Field ||
                    (session_.program->symbols[target].kind == SymbolKind::Function &&
                     find_attribute(session_.program->symbols[target], AttributeId::AccessorOf) &&
                     session_.symbols[*found].name != session_.program->symbols[target].name)) {
                    auto field = target;
                    if (const auto *of = find_attribute(session_.program->symbols[target], AttributeId::AccessorOf);
                        of && !of->value.items.empty())
                        field = of->value.items.front().symbol;
                    const auto fields = property_family(field);
                    // A property is renamed everywhere or not at all.
                    if (schema_edits)
                        for (const auto member : fields) {
                            const auto &item = session_.program->symbols[member];
                            const auto at = session_.documents.find(item.span.file);
                            if (at == session_.documents.end() || at->second.library)
                                throw RequestError(-32803, "Rename would change the property '" + item.name +
                                                               "' of '" + session_.program->symbols[item.owner].name +
                                                               "', which is declared outside the workspace");
                        }
                    for (std::size_t i = 0; i < session_.symbols.size(); ++i) {
                        const auto id = session_.symbols[i].compiler_id;
                        if (id == no_symbol || id >= session_.program->symbols.size() || i == *found) continue;
                        const auto &candidate = session_.program->symbols[id];
                        bool member = fields.contains(id);
                        if (!member && candidate.kind == SymbolKind::Function &&
                            session_.symbols[i].name == session_.symbols[*found].name)
                            if (const auto *of = find_attribute(candidate, AttributeId::AccessorOf);
                                of && !of->value.items.empty())
                                member = fields.contains(of->value.items.front().symbol);
                        if (!member) continue;
                        family.insert(i);
                        if (declarations) spans.push_back(session_.symbols[i].selection);
                    }
                }
                if (session_.program->symbols[target].kind == SymbolKind::Function) {
                    const auto root = root_of(target);
                    for (std::size_t i = 0; i < session_.symbols.size(); ++i) {
                        const auto id = session_.symbols[i].compiler_id;
                        if (id != no_symbol && session_.program->symbols[id].kind == SymbolKind::Function &&
                            root_of(id) == root) {
                            family.insert(i);
                            if (declarations)
                                spans.push_back(session_.symbols[i].selection);
                        }
                    }
                }
            }
            // A named payload field (docs/design/Records030.md, Tooling): its
            // references come from the syntax (AnalysisSession::index_compiler),
            // and a derivation that reaches it unpinned gets the mapping that
            // keeps its wire name.
            if (const auto variant = payload_variant(session_.symbols[*found]); variant && schema_edits)
                for (const auto &codec : session_.program->derived_codecs)
                    for (const auto &member : codec.members) {
                        if (member.symbol != *variant || member.payload_field != selected.name || member.pinned)
                            continue;
                        auto insertion = codec.close_brace.value_or(codec.declaration);
                        if (!codec.close_brace) insertion.offset += insertion.length - 1;
                        insertion.length = 0;
                        const auto owner = member.path.substr(0, member.path.rfind('.') + 1);
                        const auto pin = "field " + owner + new_name + ": \"" + member.wire + "\";";
                        const auto text = codec.close_brace ? " " + pin + " " : " { " + pin + " }";
                        if (std::ranges::none_of(*schema_edits, [&](const auto &prior) {
                                return prior.span.file == insertion.file && prior.span.offset == insertion.offset &&
                                       prior.replacement == text;
                            }))
                            schema_edits->push_back({insertion, text});
                        for (const auto &[alias, source] : codec.schema_imports) {
                            if (!member.path.starts_with(alias + ".")) continue;
                            auto at = codec.declaration;
                            at.length = 0;
                            const auto import = "import " + source + " as " + alias + ";\n";
                            if (std::ranges::none_of(*schema_edits, [&](const auto &prior) {
                                    return prior.span.file == at.file && prior.span.offset == at.offset &&
                                           prior.replacement == import;
                                }))
                                schema_edits->push_back({at, import});
                        }
                    }
            for (const auto &reference : session_.references)
                if (family.contains(reference.symbol))
                    spans.push_back(reference.span);
        }
        for (const auto &path : library_files)
            for (const auto &span : session_.library_uses(path, selected.name, key_file, key_offset))
                spans.push_back(span);
        // An overload declared after `or` writes no name of its own.
        std::erase_if(spans, [](const Span &span) { return span.length == 0; });
        std::sort(spans.begin(), spans.end(),
                  [](const auto &a, const auto &b) { return std::tie(a.file, a.offset) < std::tie(b.file, b.offset); });
        spans.erase(std::unique(spans.begin(), spans.end(),
                                [](const auto &a, const auto &b) { return a.file == b.file && a.offset == b.offset; }),
                    spans.end());
        return spans;
    }
    // The edits of renaming the symbol at `offset` to `name`, checked: a
    // missed reference or capture must never produce an apparently
    // successful rename, so every affected input is lowered with the edits
    // applied before they are returned.
    struct RenamePlan {
        std::vector<DiagnosticEdit> edits;
        // The mappings and imports inserted to keep a derived wire name
        // (docs/design/Records030.md, Tooling).
        std::vector<DiagnosticEdit> schema_edits;
        std::optional<std::pair<std::string, std::string>> moved;
    };
    // The import statement written without 'as' whose binding is the
    // segment at `span`, in any document of the session.
    const Declaration *implicit_import_at(const Span &span) const {
        const auto document = session_.documents.find(span.file);
        if (document == session_.documents.end()) return nullptr;
        const Declaration *found = nullptr;
        const std::function<void(const Declaration &)> visit = [&](const Declaration &declaration) {
            if ((declaration.import_form == Declaration::ImportForm::Module ||
                 declaration.import_form == Declaration::ImportForm::Path) &&
                declaration.initializer && declaration.name_span && declaration.name_span->offset == span.offset &&
                declaration.name_span->offset >= declaration.initializer->span.offset &&
                declaration.name_span->offset < declaration.initializer->span.offset + declaration.initializer->span.length)
                found = &declaration;
            for (const auto &member : declaration.members) visit(member);
        };
        for (const auto &statement : document->second.syntax.statements)
            if (statement.declaration) visit(*statement.declaration);
        return found;
    }
    RenamePlan plan_rename(EditorDocument &doc, std::size_t offset, const std::string &name) {
        const auto *found = session_.symbol_at(doc, offset);
        if (!found)
            throw RequestError(-32602, "No resolved symbol at this position");
        const auto selected = *found;
        // The standard library is not workspace source, also where it lies
        // inside the workspace: none of its declarations, a local of one of
        // its files included, is renamed.
        const auto declaring = session_.documents.find(selected.file);
        if (doc.library || session_.in_library(doc.path) || session_.in_library(selected.file) ||
            (declaring != session_.documents.end() && declaring->second.library))
            throw RequestError(-32602, "'" + selected.name +
                                           "' is declared in the standard library, which a rename does not edit");
        if (selected.file.empty() || selected.name == "main" || selected.name == "init" || selected.name == "destroy")
            throw RequestError(-32602, "This language-defined symbol cannot be renamed");
        if (!valid_identifier(name))
            throw RequestError(-32602, "The new name must be a Neura identifier");
        // An import alias has no compiler symbol; it is renamed once lowering
        // has resolved the export it names.
        if (!session_.program ||
            (selected.compiler_id == no_symbol && !payload_variant(selected) && selected.imported == static_cast<std::size_t>(-1)))
            throw RequestError(-32803, "Resolve source errors before renaming this symbol");
        RenamePlan plan;
        auto references = all_references(selected, true, &plan.schema_edits, name);
        plan.edits = plan.schema_edits;
        for (const auto& span : references) plan.edits.push_back({span, name});
        // An import statement without 'as' binds its path's last segment
        // (Modules.md, Imports). Renaming what it binds writes 'as' and the
        // new name after the path; renaming the module it imports keeps the
        // binding's name with 'as'.
        for (auto& edit : std::vector<DiagnosticEdit>(plan.edits)) {
            const auto* import = implicit_import_at(edit.span);
            if (!import) continue;
            const auto& path = import->initializer->span;
            const Span after{path.file, path.line, path.column + path.length, path.offset + path.length, 0};
            if (selected.declaration == import) {
                std::erase_if(plan.edits, [&](const DiagnosticEdit& item) {
                    return item.span.file == edit.span.file && item.span.offset == edit.span.offset;
                });
                plan.edits.push_back({after, " as " + name});
            } else {
                plan.edits.push_back({after, " as " + import->name});
            }
        }
        std::sort(plan.edits.begin(), plan.edits.end(), [](const auto& a, const auto& b) {
            return std::tie(a.span.file, a.span.offset) > std::tie(b.span.file, b.span.offset);
        });
        std::map<std::string, std::string, std::less<>> overlays;
        for (const auto &[path, item] : session_.documents)
            if (item.open)
                overlays[path] = item.source;
        for (const auto& edit : plan.edits) {
            const auto at = session_.documents.find(edit.span.file);
            if (at == session_.documents.end() || at->second.library)
                throw RequestError(-32803, "Rename would modify a library declaration");
            if (!overlays.contains(edit.span.file))
                overlays[edit.span.file] = at->second.source;
            overlays[edit.span.file].replace(edit.span.offset, edit.span.length, edit.replacement);
        }
        std::set<std::string> hidden;
        if (selected.kind == 2 && selected.parent == static_cast<std::size_t>(-1) && !selected.import_item &&
            fs::path(selected.file).filename() == module_path(selected.name).filename()) {
            const auto destination =
                (fs::path(selected.file).parent_path() / module_path(name).filename()).generic_string();
            if (destination != selected.file) {
                if (fs::exists(destination) || session_.documents.contains(destination))
                    throw RequestError(-32803, "A file already exists at the renamed module path");
                overlays[destination] = overlays.at(selected.file);
                overlays.erase(selected.file);
                hidden.insert(selected.file);
                plan.moved = std::pair{selected.file, destination};
            }
        }
        const SourceOverlayScope overlay_scope(overlays, session_.trusted, &hidden);
        SourceMap validation_sources;
        const SourceMapScope source_scope(validation_sources);
        DiagnosticSink warnings;
        const DiagnosticSinkScope warning_scope(warnings);
        std::set<std::string> inputs;
        for (const auto &edit : plan.edits)
            inputs.insert(edit.span.file);
        for (const auto &input : inputs) {
            try {
                const auto source = plan.moved && input == plan.moved->first ? plan.moved->second : input;
                (void)lower_sources({source}, session_.source_roots, session_.library);
            } catch (const Diagnostic &error) {
                throw RequestError(-32803, "Rename would not preserve a valid program: " + std::string(error.what()));
            }
        }
        check_meanings(plan, selected, name, overlays, hidden);
        return plan;
    }
    // A rename must not change what any name means: with the edits applied,
    // each name the analysis resolves, in every user file that spells the
    // old or the new name, must refer to the declaration it referred to,
    // the renamed one included. A program that still lowers can have
    // changed meaning, as when the new name is captured by a declaration
    // nearer the use.
    void check_meanings(const RenamePlan &plan, const EditorSymbol &selected, const std::string &name,
                        const std::map<std::string, std::string, std::less<>> &overlays,
                        const std::set<std::string> &hidden) {
        // The edits of each file, in increasing order, to map an offset of
        // the text as it is to the edited text and back.
        std::map<std::string, std::vector<const DiagnosticEdit *>, std::less<>> by_file;
        for (const auto &edit : plan.edits) by_file[edit.span.file].push_back(&edit);
        for (auto &[file, edits] : by_file)
            std::sort(edits.begin(), edits.end(), [](const auto *a, const auto *b) {
                return std::tie(a->span.offset, a->span.length) < std::tie(b->span.offset, b->span.length);
            });
        const auto moved_file = [&](const std::string &file) {
            return plan.moved && file == plan.moved->first ? plan.moved->second : file;
        };
        // The shift that the edits of a file before each one make, so that
        // mapping a place is a binary search of the edits, not a walk of
        // those before it. The edits do not overlap, so their ends increase.
        std::map<std::string, std::vector<std::ptrdiff_t>, std::less<>> shifts;
        for (const auto &[file, edits] : by_file) {
            auto &into = shifts[file];
            into.reserve(edits.size() + 1);
            into.push_back(0);
            for (const auto *edit : edits)
                into.push_back(into.back() + static_cast<std::ptrdiff_t>(edit->replacement.size()) -
                               static_cast<std::ptrdiff_t>(edit->span.length));
        }
        using Place = std::pair<std::string, std::size_t>;
        // An offset moves by the edits that end at or before it; an edit of
        // nonzero length that starts at the offset ends after it.
        const auto forward = [&](const std::string &file, std::size_t offset) -> Place {
            work::add(work::Count::RenameMappingSteps);
            std::ptrdiff_t delta = 0;
            if (const auto found = by_file.find(file); found != by_file.end()) {
                const auto &edits = found->second;
                std::size_t low = 0, high = edits.size();
                while (low < high) {
                    work::add(work::Count::RenameMappingSteps);
                    const auto middle = low + (high - low) / 2;
                    if (edits[middle]->span.offset + edits[middle]->span.length > offset)
                        high = middle;
                    else
                        low = middle + 1;
                }
                delta = shifts.at(file)[low];
            }
            return {moved_file(file), static_cast<std::size_t>(static_cast<std::ptrdiff_t>(offset) + delta)};
        };
        // Where the edited text holds the new name, and the text that an
        // edit inserts besides it, such as the ` as M` that keeps an
        // import's binding or a derivation's mapping that keeps a wire name.
        std::set<Place> renamed;
        std::map<std::string, std::vector<std::pair<std::size_t, std::size_t>>, std::less<>> inserted;
        for (const auto &[file, edits] : by_file) {
            std::ptrdiff_t delta = 0;
            for (const auto *edit : edits) {
                const auto start = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(edit->span.offset) + delta);
                const auto &text = edit->replacement;
                if (text == name)
                    renamed.emplace(moved_file(file), start);
                else {
                    if (text.ends_with(" as " + name))
                        renamed.emplace(moved_file(file), start + text.size() - name.size());
                    inserted[moved_file(file)].emplace_back(start, start + text.size());
                }
                delta += static_cast<std::ptrdiff_t>(text.size()) - static_cast<std::ptrdiff_t>(edit->span.length);
            }
        }
        const auto declared = forward(selected.file, selected.selection.offset);
        renamed.insert(declared);
        const auto in_inserted = [&](const Place &place) {
            const auto found = inserted.find(place.first);
            return found != inserted.end() && std::ranges::any_of(found->second, [&](const auto &range) {
                return place.second >= range.first && place.second < range.second;
            });
        };
        // What each name at a place in a user file refers to: the place of
        // its declaration's name, in the text as it is.
        using Meanings = std::map<Place, std::pair<Place, std::string>>;
        const auto meanings = [&](const AnalysisSession &session, bool edited, const std::string &file) {
            Meanings result;
            const auto key = [&](const Span &span) -> Place {
                return edited ? Place{span.file, span.offset} : forward(span.file, span.offset);
            };
            // The names in `file` only: every file that can see the renamed
            // declaration is a root of its own.
            const auto user = [&](const std::string &at) { return at == file; };
            for (const auto &symbol : session.symbols)
                if (user(symbol.file) && symbol.selection.length)
                    result.try_emplace(key(symbol.selection), key(symbol.selection), symbol.name);
            for (const auto &reference : session.references)
                if (user(reference.span.file) && reference.symbol < session.symbols.size()) {
                    const auto &target = session.symbols[reference.symbol];
                    result.try_emplace(key(reference.span), key(target.selection), target.name);
                }
            return result;
        };
        // Only a file that can name the renamed declaration can change what
        // a name means: its old name stops naming it there, or its new name
        // starts to, so the files outside `rename_scope_` are left out.
        std::set<std::string> roots;
        for (const auto &[path, doc] : session_.documents)
            if (!doc.library && rename_scope_.contains(path) &&
                (doc.source.find(selected.name) != std::string::npos || doc.source.find(name) != std::string::npos))
                roots.insert(path);
        for (const auto &[file, edits] : by_file) roots.insert(file);
        AnalysisSession after;
        after.root = session_.root;
        after.library = session_.library;
        after.source_roots = session_.source_roots;
        after.trusted = session_.trusted;
        after.hidden = hidden;
        for (const auto &[path, text] : overlays) after.open(path_uri(path), text, 1);
        // A place, in the text as it is, for a message.
        const auto describe = [&](const Place &place, bool edited) {
            auto [file, offset] = place;
            if (edited) {
                if (plan.moved && file == plan.moved->second) file = plan.moved->first;
                std::ptrdiff_t delta = 0;
                if (const auto found = by_file.find(file); found != by_file.end())
                    for (const auto *edit : found->second) {
                        const auto start = static_cast<std::ptrdiff_t>(edit->span.offset) + delta;
                        if (start + static_cast<std::ptrdiff_t>(edit->replacement.size()) >
                                static_cast<std::ptrdiff_t>(offset) ||
                            (edit->span.length && start == static_cast<std::ptrdiff_t>(offset)))
                            break;
                        delta += static_cast<std::ptrdiff_t>(edit->replacement.size()) -
                                 static_cast<std::ptrdiff_t>(edit->span.length);
                    }
                offset = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(offset) - delta);
            }
            std::size_t line = 1, column = 1;
            if (const auto doc = session_.documents.find(file); doc != session_.documents.end()) {
                const auto &source = doc->second.source;
                for (std::size_t i = 0; i < offset && i < source.size(); ++i)
                    if (source[i] == '\n') {
                        ++line;
                        column = 1;
                    } else
                        ++column;
            }
            return file + ":" + std::to_string(line) + ":" + std::to_string(column);
        };
        for (const auto &root : roots) {
            session_.analyze(path_uri(root));
            const auto before = meanings(session_, false, root);
            const auto moved = moved_file(root);
            if (!after.document(path_uri(moved))) continue;
            after.analyze(path_uri(moved));
            // A file the rename does not edit can still stop compiling, as
            // when a name it imports with `import *` becomes ambiguous.
            if (session_.program && !after.program)
                throw RequestError(-32803, "Rename would not preserve a valid program: " +
                                               (after.diagnostics.empty() ? std::string("in " + root)
                                                                          : std::string(after.diagnostics.front().what())));
            const auto now = meanings(after, true, moved);
            const auto refused = [&](const Place &at, const std::pair<Place, std::string> *old_meaning,
                                     const std::pair<Place, std::string> *new_meaning) {
                const auto what = [&](const std::pair<Place, std::string> *meaning) {
                    return meaning ? "'" + meaning->second + "' declared at " + describe(meaning->first, true)
                                   : std::string("nothing");
                };
                throw RequestError(-32803, "Renaming to '" + name + "' would change what the name at " +
                                               describe(at, true) + " refers to: " + what(new_meaning) +
                                               " instead of " + what(old_meaning));
            };
            // A name that now resolves to nothing is left to the lowering
            // above, which found the program valid. The renamed declaration
            // may have moved, as to the ` as M` of an import.
            for (const auto &[at, meaning] : before) {
                const auto found = now.find(at);
                if (found == now.end() || found->second.first == meaning.first ||
                    (renamed.contains(meaning.first) && renamed.contains(found->second.first)))
                    continue;
                // The path segment that `import M;` binds names the module
                // once the binding moves to ` as N`.
                if (at == declared && meaning.first == declared) continue;
                refused(at, &meaning, &found->second);
            }
            for (const auto &[at, meaning] : now)
                if (!before.contains(at) && !in_inserted(at) && !renamed.contains(at))
                    refused(at, nullptr, &meaning);
        }
    }
    Json rename(EditorDocument &doc, const Json &params) {
        const auto name = params["newName"].string();
        const auto plan = plan_rename(doc, source_offset(doc.source, params["position"]), name);
        auto result = session_.workspace_edit(plan.edits);
        if (change_annotations_ && !plan.schema_edits.empty()) {
            result["changeAnnotations"]["neura.preserveSchema"] =
                Json{{"label", "Preserve JSON wire name"}, {"needsConfirmation", false}};
            for (auto& change : result["documentChanges"].items())
                for (auto& edit : change["edits"].items())
                    if (edit["newText"].string() != name) edit["annotationId"] = "neura.preserveSchema";
        }
        if (plan.moved)
            result["documentChanges"].push_back(
                Json{{"kind", "rename"},
                     {"oldUri", path_uri(plan.moved->first)},
                     {"newUri", path_uri(plan.moved->second)},
                     {"options", Json{{"overwrite", false}, {"ignoreIfExists", false}}}});
        return result;
    }

  public:
    // `neura rename` (docs/lang/Tooling.md): the language server's rename,
    // applied to the files on disk. It inserts the mappings that keep a
    // derived wire name and says so.
    int rename_on_disk(const fs::path &file, std::size_t line, std::size_t column, const std::string &name,
                       const std::vector<fs::path> &roots, const fs::path &library) {
        initialized_ = true;
        // The workspace whose files the rename may change: the current
        // directory, or the file's own directory when the file is outside
        // it, as an editor opens a project.
        const auto absolute = fs::weakly_canonical(fs::absolute(file));
        const auto current = fs::weakly_canonical(fs::current_path());
        const auto inside = absolute.lexically_relative(current);
        session_.root = !inside.empty() && *inside.begin() != ".." ? current : absolute.parent_path();
        for (const auto &root : roots) session_.source_roots.push_back(fs::weakly_canonical(root));
        session_.source_roots.push_back(fs::weakly_canonical(fs::absolute(file).parent_path()));
        session_.library = library;
        const auto path = fs::weakly_canonical(fs::absolute(file));
        if (!fs::is_regular_file(path)) throw std::runtime_error("cannot read " + file.string());
        // The command reads the files it is given, as `neura check` does,
        // C imports included.
        session_.trusted = true;
        auto &doc = session_.open(path_uri(path.generic_string()), file_text(path), 1);
        session_.analyze(doc.uri);
        // Lines and columns count from 1, and a column counts bytes, as a
        // diagnostic's location does.
        std::size_t offset = 0;
        for (std::size_t current = 1; current < line; ++current) {
            const auto next = doc.source.find('\n', offset);
            if (next == std::string::npos) throw std::runtime_error("line " + std::to_string(line) + " is past the end of " + file.string());
            offset = next + 1;
        }
        const auto line_end = std::min(doc.source.find('\n', offset), doc.source.size());
        if (column == 0 || offset + column - 1 > line_end)
            throw std::runtime_error("column " + std::to_string(column) + " is past the end of line " + std::to_string(line));
        offset += column - 1;
        RenamePlan plan;
        try {
            plan = plan_rename(doc, offset, name);
        } catch (const RequestError &error) {
            throw std::runtime_error(std::string("rename: ") + error.what());
        }
        // A rename that may have missed a file is not applied.
        if (session_.workspace_truncated)
            throw std::runtime_error("rename: " + session_.root.string() +
                                     " could not be searched completely (more than 5000 .nra files, or a directory "
                                     "that could not be read), so a reference could be missed; run 'neura rename' "
                                     "from the project's directory");
        // The edits apply to the files' bytes: the analysis reads them with
        // CR LF normalized to LF (W08), so the offsets are mapped back and
        // the text takes each file's line ending, leaving the rest of the
        // file as it was.
        std::map<std::string, std::string> contents;
        std::map<std::string, std::pair<std::string, EditorDocument>> files;
        for (const auto &edit : plan.edits) {
            auto [file, added] = files.try_emplace(edit.span.file);
            auto &[original, document] = file->second;
            if (added) {
                original = file_text(edit.span.file);
                document.set_text(original, false);
                if (document.source != session_.documents.at(edit.span.file).source)
                    throw std::runtime_error("rename: " + edit.span.file + " changed while the rename was planned");
                contents[edit.span.file] = original;
            }
            // The edits of a file come in decreasing order, so the offsets in
            // the file as read are the offsets in the text edited so far.
            const auto begin = unnormalized_offset(original, edit.span.offset);
            const auto end = unnormalized_offset(original, edit.span.offset + edit.span.length);
            contents[edit.span.file].replace(begin, end - begin, document.editor_text(edit.replacement));
        }
        for (const auto &[target, text] : contents) {
            const auto destination = plan.moved && plan.moved->first == target ? plan.moved->second : target;
            write_file_text(destination, text);
            if (destination != target) fs::remove(target);
        }
        if (plan.moved && !contents.contains(plan.moved->first)) fs::rename(plan.moved->first, plan.moved->second);
        for (const auto &edit : plan.schema_edits) {
            std::string text = edit.replacement;
            while (!text.empty() && (text.front() == ' ' || text.front() == '\n')) text.erase(text.begin());
            while (!text.empty() && (text.back() == ' ' || text.back() == '\n')) text.pop_back();
            std::cerr << "neura: rename inserted '" << text << "' in " << edit.span.file
                      << " so that the JSON wire name does not change\n";
        }
        if (plan.moved) std::cerr << "neura: rename moved " << plan.moved->first << " to " << plan.moved->second << '\n';
        std::cerr << "neura: rename applied " << plan.edits.size() << (plan.edits.size() == 1 ? " edit" : " edits")
                  << " to " << contents.size() << (contents.size() == 1 ? " file\n" : " files\n");
        return 0;
    }

  private:
    Json dispatch(const std::string &method, const Json &params) {
        if (method == "initialize")
            return initialize(params);
        if (method == "shutdown") {
            shutdown_ = true;
            return Json{};
        }
        if (!initialized_)
            throw RequestError(-32002, "Server not initialized");
        // For the scaling tests only (util/work_counts.hpp): the counts so
        // far, by name. Without NEURA_TEST_WORK_COUNTS the method does not
        // exist, and the server never advertises it.
        if (method == "neura/test/workCounts" && work::enabled()) {
            Json::Object counts;
            for (std::size_t i = 0; i < static_cast<std::size_t>(work::Count::Size); ++i) {
                const auto count = static_cast<work::Count>(i);
                counts.emplace(work::name(count), Json(work::value(count)));
            }
            return Json(std::move(counts));
        }
        if (method == "initialized" || method == "$/setTrace" || method == "textDocument/willSave" ||
            method == "workspace/didChangeWatchedFiles") {
            if (method == "workspace/didChangeWatchedFiles") {
                for (const auto &change : params["changes"].items()) {
                    const auto path = uri_path(change["uri"].string());
                    const auto found = session_.documents.find(path);
                    if (found != session_.documents.end() && !found->second.open)
                        session_.documents.erase(found);
                }
                session_.invalidate();
                std::vector<std::string> open;
                for (const auto &[path, doc] : session_.documents)
                    if (doc.open)
                        open.push_back(doc.uri);
                for (const auto &uri : open)
                    publish(uri);
            }
            return Json{};
        }
        if (method == "workspace/didChangeConfiguration") {
            const auto &config = params["settings"]["neura"];
            if (config["sourceRoots"].is_array()) {
                session_.source_roots.clear();
                for (const auto &value : config["sourceRoots"].items()) {
                    fs::path path(value.string());
                    session_.source_roots.push_back(path.is_absolute() ? path : session_.root / path);
                }
            }
            code_lens_enabled_ =
                config["codeLens"]["enabled"].boolean(config["codeLens.enabled"].boolean(code_lens_enabled_));
            inlay_options_.types =
                config["inlayHints"]["types"].boolean(config["inlayHints.types"].boolean(inlay_options_.types));
            inlay_options_.parameter_names = config["inlayHints"]["parameterNames"].boolean(
                config["inlayHints.parameterNames"].boolean(inlay_options_.parameter_names));
            inlay_options_.accessors = config["inlayHints"]["accessors"].boolean(
                config["inlayHints.accessors"].boolean(inlay_options_.accessors));
            inlay_options_.captures = config["inlayHints"]["captures"].boolean(
                config["inlayHints.captures"].boolean(inlay_options_.captures));
            session_.invalidate();
            return Json{};
        }
        if (method == "textDocument/didOpen") {
            const auto &item = params["textDocument"];
            language_ids_[document_key(item["uri"].string())] = item["languageId"].string();
            auto &doc = session_.open(item["uri"].string(), item["text"].string(), item["version"].integer());
            publish(doc.uri);
            return Json{};
        }
        if (method == "textDocument/didChange") {
            session_.change(params);
            publish(params["textDocument"]["uri"].string());
            return Json{};
        }
        if (method == "textDocument/didClose") {
            const auto uri = params["textDocument"]["uri"].string();
            // The programs that import the closed file read it from the disk
            // again, as the editor's text is gone.
            std::vector<std::string> importers;
            for (const auto &[root_uri, dependencies] : dependencies_)
                if (root_uri != uri && dependencies.contains(uri_path(uri)))
                    importers.push_back(root_uri);
            session_.close(uri);
            language_ids_.erase(document_key(uri));
            dependencies_.erase(uri);
            diagnostic_reports_.erase(uri);
            Json clear{{"uri", uri}, {"diagnostics", Json::Array{}}};
            write_message(std::cout,
                          Json{{"jsonrpc", "2.0"}, {"method", "textDocument/publishDiagnostics"}, {"params", clear}});
            for (const auto &importer : importers)
                if (session_.document(importer))
                    publish(importer);
            // An imported file's diagnostics that only this document reported go.
            publish_reports();
            return Json{};
        }
        if (method == "textDocument/didSave") {
            session_.invalidate();
            publish(params["textDocument"]["uri"].string());
            return Json{};
        }
        if (method == "workspace/symbol") {
            session_.index_workspace();
            if (!session_.documents.empty())
                session_.analyze(session_.documents.begin()->second.uri);
            const auto query = params["query"].string();
            Json::Array result;
            for (const auto &symbol : session_.symbols) {
                if (symbol.file.empty() || symbol.modifiers & (1u << 9) ||
                    symbol.name.find(query) == std::string::npos || symbol.token_type == 6)
                    continue;
                result.emplace_back(Json{{"name", symbol.name},
                                         {"kind", symbol.kind},
                                         {"location", session_.location(symbol.selection)},
                                         {"containerName", symbol.parent == static_cast<std::size_t>(-1)
                                                               ? ""
                                                               : session_.symbols[symbol.parent].qualified}});
            }
            return result;
        }
        auto uri = params["textDocument"]["uri"].string(params["uri"].string(params["item"]["uri"].string()));
        auto *doc = session_.document(uri);
        if (!doc)
            throw RequestError(-32602, "Document not found or unsupported URI");
        session_.analyze(uri);
        const auto offset = source_offset(doc->source, params["position"]);
        if (method == "neura/declarationDocumentation") {
            const EditorSymbol *selected = session_.symbol_at(*doc, offset);
            if (!selected || !selected->declaration) {
                for (const auto &candidate : session_.symbols)
                    if (candidate.file == doc->path && candidate.declaration && offset >= candidate.span.offset &&
                        offset <= candidate.span.offset + candidate.span.length &&
                        (!selected || candidate.span.length < selected->span.length))
                        selected = &candidate;
            }
            if (!selected || !selected->declaration)
                return Json{};
            const auto &declaration = *selected->declaration;
            Json::Array parameters, type_parameters;
            for (const auto &parameter : declaration.parameters)
                parameters.emplace_back(parameter.name);
            for (const auto &parameter : declaration.generics)
                type_parameters.emplace_back(parameter.name);
            Json result{{"name", selected->name},
                        {"signature", selected->detail},
                        {"kind", selected->kind},
                        {"range", source_range(doc->source, declaration.span)},
                        {"selectionRange", source_range(doc->source, selected->selection)},
                        {"parameters", parameters},
                        {"typeParameters", type_parameters}};
            if (declaration.type)
                result["returnType"] = declaration.type->name;
            if (declaration.documentation)
                result["documentation"] = Json{{"text", declaration.documentation->text},
                                               {"range", source_range(doc->source, declaration.documentation->span)}};
            return result;
        }
        if (method == "neura/entryPoints") {
            Json::Array entries;
            const auto discovered = session_.entries();
            for (const auto &entry : discovered.items())
                if (entry["uri"].string() == doc->uri)
                    entries.push_back(entry);
            return entries;
        }
        if (method == "textDocument/semanticTokens/full")
            return session_.semantic_tokens(*doc);
        if (method == "textDocument/documentSymbol")
            return session_.document_symbols(*doc);
        if (method == "textDocument/completion")
            return session_.completion(*doc, offset, params["context"]["triggerKind"].integer() == 2 &&
                                                     params["context"]["triggerCharacter"].string() == " ");
        if (method == "textDocument/codeLens")
            return code_lens_enabled_ ? session_.code_lenses(*doc) : Json{Json::Array{}};
        if (method == "textDocument/inlayHint")
            return session_.inlay_hints(*doc, params["range"], inlay_options_);
        if (method == "textDocument/signatureHelp")
            return session_.signature_help(*doc, offset);
        if (method == "textDocument/codeAction") {
            auto result = session_.code_actions(*doc, params);
            auto refactorings = refactor_actions(session_, *doc, params);
            for (auto &action : refactorings.items())
                result.push_back(std::move(action));
            if (!params["context"]["only"].items().empty()) {
                Json::Array filtered;
                for (const auto &action : result.items())
                    for (const auto &requested : params["context"]["only"].items()) {
                        const auto kind = action["kind"].string(), parent = requested.string();
                        if (kind == parent || kind.starts_with(parent + ".")) {
                            filtered.push_back(action);
                            break;
                        }
                    }
                return filtered;
            }
            return result;
        }
        if (method == "textDocument/prepareCallHierarchy" || method == "textDocument/prepareTypeHierarchy" ||
            method.starts_with("callHierarchy/") || method.starts_with("typeHierarchy/"))
            return hierarchy_request(session_, *doc, method, params);
        if (method == "textDocument/formatting" || method == "textDocument/rangeFormatting") {
            FormatOptions options;
            options.tab_size =
                static_cast<unsigned>(std::clamp<std::int64_t>(params["options"]["tabSize"].integer(4), 1, 16));
            options.insert_spaces = params["options"]["insertSpaces"].boolean(true);
            const auto &source = doc->source;
            std::string formatted;
            try {
                formatted = format_source(source, doc->path, options);
            } catch (const Diagnostic &) {
                // An editor snapshot can be between keystrokes. Diagnostics
                // already describe invalid source; formatting should leave it
                // untouched without turning format-on-save into a popup.
                return Json::Array{};
            }
            if (formatted == source)
                return Json::Array{};
            // Full-document edits preserve formatter context even when the
            // requested selection cuts through a declaration or comment.
            return Json::Array{Json{{"range", source_range(doc->source, Span{doc->path, 1, 1, 0, doc->source.size()})},
                                    {"newText", doc->editor_text(formatted)}}};
        }
        if (method == "textDocument/rename")
            return rename(*doc, params);
        if (method == "textDocument/prepareRename") {
            const auto *symbol = session_.symbol_at(*doc, offset);
            if (!symbol || doc->library || symbol->name == "main" || symbol->name == "init" ||
                symbol->name == "destroy" || (symbol->compiler_id == no_symbol && symbol->imported == static_cast<std::size_t>(-1)))
                return Json{};
            for (const auto &token : doc->tokens)
                if (token.text == symbol->name && offset >= token.span.offset &&
                    offset <= token.span.offset + token.span.length)
                    return Json{{"range", source_range(doc->source, token.span)}, {"placeholder", symbol->name}};
            return Json{};
        }
        if (method == "textDocument/hover") {
            const auto *symbol = session_.symbol_at(*doc, offset);
            if (!symbol) {
                for (const auto &token : doc->tokens)
                    if (offset >= token.span.offset && offset <= token.span.offset + token.span.length) {
                        if (const auto *tag = find_tag(token.text)) {
                            // A tag written with the retired '#' sigil gets no hover: its
                            // diagnostic (E0272) and fix are what the editor shows there.
                            const auto sigil = std::upper_bound(doc->tag_sigils.begin(), doc->tag_sigils.end(),
                                                                token.span.offset);
                            if (sigil != doc->tag_sigils.begin() && doc->source[*std::prev(sigil)] == '#')
                                return Json{};
                            return Json{{"contents", Json{{"kind", "markdown"},
                                                          {"value", "```neura\n." + tag_signature(*tag) + "\n```\n\n" +
                                                                        std::string(tag->meaning) + "\n\nStatus: " +
                                                                        std::string(tag_status_name(tag->status))}}},
                                        {"range", source_range(doc->source, token.span)}};
                        }
                    }
                return Json{};
            }
            std::string markdown = "```neura\n" + symbol->detail + "\n```";
            if (session_.program) {
                for (const auto& codec : session_.program->derived_codecs) {
                    if (symbol->compiler_id != codec.module) continue;
                    markdown = "```neura\n" + format_source(codec.source, codec.declaration.file) + "```";
                    break;
                }
            }
            if (symbol->declaration && symbol->declaration->record) {
                // The members lowering generates for a record.
                std::string parameters;
                const auto declared = session_.documents.find(symbol->file);
                for (const auto &member : symbol->declaration->members)
                    if (member.kind == Declaration::Kind::Function && member.name == "init" &&
                        declared != session_.documents.end())
                        for (const auto &parameter : member.parameters)
                            parameters += (parameters.empty() ? "" : ", ") + parameter.name + ": " +
                                          declared->second.source.substr(parameter.type.span.offset,
                                                                         parameter.type.span.length);
                markdown.insert(markdown.size() - 3, "// generated\nexport let init = func(" + parameters +
                                ") => set;\nexport let equals = func(other: class) -> bool;\n"
                                "export let hash_code = func() -> uint32;\nexport let to_string = func() -> string;\n");
            }
            if (!symbol->documentation.empty())
                markdown += "\n\n" + symbol->documentation;
            if (symbol->declaration && !symbol->declaration->accessors.empty())
                markdown += "\n\nAccessor-backed property. Reads and writes through external "
                            "receivers use its declared getter and setter; storage inside "
                            "the declaring class follows Neura's receiver rules.";
            markdown += hook_summary(*symbol);
            return Json{{"contents", Json{{"kind", "markdown"}, {"value", markdown}}}};
        }
        if (method == "textDocument/definition" || method == "textDocument/declaration") {
            if (const auto inherited = overridden_hook(*doc, offset))
                return session_.location(*inherited);
            const auto *symbol = session_.symbol_at(*doc, offset);
            // `let.override name` stands for the accessors it declares; its
            // definition is the overridden field (docs/design/Records030.md,
            // Language server).
            if (symbol && session_.program && symbol->compiler_id < session_.program->symbols.size()) {
                const auto &original = session_.program->symbols[symbol->compiler_id];
                if (const auto *of = find_attribute(original, AttributeId::AccessorOf);
                    of && original.kind == SymbolKind::Function && original.name.starts_with('$') &&
                    !of->value.items.empty())
                    for (const auto &candidate : session_.symbols)
                        if (candidate.compiler_id == of->value.items.front().symbol)
                            return session_.location(candidate.selection);
            }
            // On the name after `as` of `import { B as C } from M;`, the
            // definition is the export's.
            if (symbol && symbol->imported < session_.symbols.size() && symbol->selection.file == doc->path &&
                offset >= symbol->selection.offset && offset <= symbol->selection.offset + symbol->selection.length)
                return session_.location(session_.symbols[symbol->imported].selection);
            // `import A.B;` binds the last segment of its path, which also
            // names the module: there, the definition is the module's.
            if (symbol && symbol->declaration && symbol->selection.file == doc->path &&
                offset >= symbol->selection.offset && offset <= symbol->selection.offset + symbol->selection.length &&
                implicit_import_at(symbol->selection) == symbol->declaration)
                for (const auto &reference : session_.references)
                    if (reference.span.file == symbol->selection.file &&
                        reference.span.offset == symbol->selection.offset &&
                        reference.symbol < session_.symbols.size() && &session_.symbols[reference.symbol] != symbol)
                        return session_.location(session_.symbols[reference.symbol].selection);
            return symbol ? session_.location(symbol->selection) : Json{};
        }
        if (method == "textDocument/typeDefinition") {
            const auto *symbol = session_.symbol_at(*doc, offset);
            if (!symbol || !session_.program || symbol->compiler_id == no_symbol)
                return Json{};
            auto target = session_.program->symbols[symbol->compiler_id].type.symbol;
            if (target == no_symbol)
                return Json{};
            for (const auto &candidate : session_.symbols)
                if (candidate.compiler_id == target)
                    return session_.location(candidate.selection);
            return Json{};
        }
        if (method == "textDocument/implementation") {
            const auto *symbol = session_.symbol_at(*doc, offset);
            Json::Array result;
            if (!symbol || !session_.program || symbol->compiler_id == no_symbol)
                return result;
            for (const auto &candidate : session_.symbols) {
                if (candidate.compiler_id == no_symbol)
                    continue;
                const auto &original = session_.program->symbols[candidate.compiler_id];
                bool match = original.overrides == symbol->compiler_id || original.base == symbol->compiler_id;
                for (const auto &interface : original.interfaces)
                    if (interface.symbol == symbol->compiler_id)
                        match = true;
                if (match)
                    result.push_back(session_.location(candidate.selection));
            }
            return result;
        }
        if (method == "textDocument/references") {
            const auto *symbol = session_.symbol_at(*doc, offset);
            Json::Array result;
            if (!symbol)
                return result;
            const auto selected = *symbol;
            for (const auto &span : all_references(selected, params["context"]["includeDeclaration"].boolean()))
                result.push_back(session_.location(span));
            return result;
        }
        if (method == "textDocument/documentHighlight") {
            auto selected = session_.symbol_index_at(*doc, offset);
            Json::Array result;
            if (!selected)
                return result;
            const auto &symbol = session_.symbols[*selected];
            if (symbol.file == doc->path)
                result.emplace_back(Json{{"range", source_range(doc->source, symbol.selection)}, {"kind", 3}});
            for (const auto &r : session_.references)
                if (r.symbol == *selected && r.span.file == doc->path)
                    result.emplace_back(Json{{"range", source_range(doc->source, r.span)}, {"kind", r.write ? 3 : 2}});
            return result;
        }
        if (method == "textDocument/foldingRange") {
            Json::Array result;
            std::vector<Span> stack;
            for (const auto &t : doc->tokens) {
                if (t.text == "{" || t.text == "(")
                    stack.push_back(t.span);
                else if ((t.text == "}" || t.text == ")") && !stack.empty()) {
                    auto start = stack.back();
                    stack.pop_back();
                    const auto a = source_position(doc->source, start.offset),
                               b = source_position(doc->source, t.span.offset);
                    if (b["line"].integer() > a["line"].integer())
                        result.emplace_back(Json{{"startLine", a["line"]},
                                                 {"startCharacter", a["character"]},
                                                 {"endLine", b["line"]},
                                                 {"endCharacter", b["character"]},
                                                 {"kind", "region"}});
                }
            }
            return result;
        }
        if (method == "textDocument/selectionRange") {
            Json::Array result;
            for (const auto &position : params["positions"].items()) {
                const auto at = source_offset(doc->source, position);
                Json current{{"range", source_range(doc->source, Span{doc->path, 1, 1, 0, doc->source.size()})}};
                std::vector<Span> ranges;
                for (const auto &s : session_.symbols)
                    if (s.file == doc->path && at >= s.span.offset && at <= s.span.offset + s.span.length)
                        ranges.push_back(s.span);
                std::sort(ranges.begin(), ranges.end(),
                          [](const auto &a, const auto &b) { return a.length > b.length; });
                for (const auto &range : ranges)
                    current = Json{{"range", source_range(doc->source, range)}, {"parent", current}};
                for (const auto &token : doc->tokens)
                    if (at >= token.span.offset && at <= token.span.offset + token.span.length) {
                        current = Json{{"range", source_range(doc->source, token.span)}, {"parent", current}};
                        break;
                    }
                result.push_back(current);
            }
            return result;
        }
        throw RequestError(-32601, "Method not supported: " + method);
    }
};
} // namespace
int run_rename(const std::vector<std::string> &arguments, const std::filesystem::path &library) {
    std::vector<fs::path> roots;
    std::vector<std::string> positional;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        if (arguments[i] == "-I" && i + 1 < arguments.size()) roots.emplace_back(arguments[++i]);
        else if (arguments[i].starts_with("-I") && arguments[i].size() > 2) roots.emplace_back(arguments[i].substr(2));
        else if (arguments[i].starts_with("-")) throw std::runtime_error("unknown rename option " + arguments[i]);
        else positional.push_back(arguments[i]);
    }
    const auto usage = std::string("usage: neura rename [-I <dir>]... <file.nra> <line>:<column> <new-name>");
    if (positional.size() != 3) throw std::runtime_error(usage);
    const auto& place = positional[1];
    const auto colon = place.find(':');
    std::size_t line = 0, column = 0;
    try {
        if (colon == std::string::npos) throw std::invalid_argument(place);
        std::size_t used = 0;
        line = std::stoul(place.substr(0, colon), &used);
        if (used != colon) throw std::invalid_argument(place);
        column = std::stoul(place.substr(colon + 1), &used);
        if (used != place.size() - colon - 1) throw std::invalid_argument(place);
    } catch (const std::exception &) {
        throw std::runtime_error(usage);
    }
    if (line == 0 || column == 0) throw std::runtime_error(usage);
    return Server{}.rename_on_disk(positional[0], line, column, positional[2], roots, library);
}

int run_lsp(const std::vector<std::string> &arguments, const std::filesystem::path &library) {
    for (const auto &argument : arguments)
        if (argument != "--stdio")
            throw std::runtime_error("neura lsp accepts only --stdio");
#ifdef _WIN32
    require_binary_stdio({0, 1});
#endif
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    return Server{library}.run();
}
} // namespace neura::tooling
