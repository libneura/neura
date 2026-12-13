// Resolve contracts after declarations and imports, before a web call can
// observe the server-only context parameter. All nominal checks below use
// the linked definition, never a source alias or an unqualified spelling.
static bool endpoint_library_type(const IrProgram& program, const IrType& type,
                                  std::string_view path, std::string_view name) {
    const auto file = source_file(program, type.symbol);
    return file != no_symbol && program.symbols[file].library_path == path &&
        program.symbols[type.symbol].name == name;
}

static bool url_parameter(const IrType& type) {
    return type.kind == TypeKind::Bool || type.kind == TypeKind::String || specified_integer_format(type).has_value();
}

static std::string endpoint_path(const std::string& path, const Span& at, std::set<std::string>* holes) {
    const auto invalid = [&] {
        return Diagnostic(at, "expected an absolute path with literal segments" +
            std::string(holes ? " or {parameter} holes" : "") + ", got '" + path + "'").with_code("E1040");
    };
    if (path == "/") return path;
    if (!path.starts_with('/') || path.size() > 8192) throw invalid();
    std::string shape;
    for (std::size_t i = 1; i <= path.size();) {
        const auto end = path.find('/', i);
        const auto part = path.substr(i, end - i);
        if (part.empty() || part == "." || part == "..") throw invalid();
        if (holes && part.starts_with('{') && part.ends_with('}')) {
            const auto name = part.substr(1, part.size() - 2);
            if (name.empty() || std::isdigit(static_cast<unsigned char>(name.front())) ||
                !std::ranges::all_of(name, [](unsigned char c) { return std::isalnum(c) || c == '_'; }))
                throw invalid();
            if (!holes->insert(name).second)
                throw Diagnostic(at, "duplicate path parameter '" + name + "'").with_code("E1040");
            shape += "/{}";
        } else {
            if (!std::ranges::all_of(part, [](unsigned char c) {
                    return std::isalnum(c) || c == '_' || c == '-' || c == '.' || c == '~';
                })) throw invalid();
            shape += "/" + part;
        }
        if (end == std::string::npos) break;
        i = end + 1;
    }
    return shape;
}

std::vector<CodecShape> Lowering::wire_schema(const IrType& type, const Span& at, const std::string& endpoint) {
    std::vector<IrType> active;
    std::vector<CodecShape> shapes;
    try {
        codec_shape(type, at, endpoint, active, shapes, true);
    } catch (const Diagnostic& error) {
        if (error.code() != "E0590") throw;
        throw Diagnostic(at, "endpoint '" + endpoint + "' has no wire schema: " + error.what()).with_code("E1041");
    }
    // A reused shape may have been built on a shallower path. Recheck the
    // longest path in the acyclic graph without expanding repeated members.
    std::vector<unsigned> depths(shapes.size());
    const auto depth = [&](const auto& self, std::size_t index) -> unsigned {
        if (depths[index]) return depths[index];
        unsigned child = 0;
        const auto visit = [&](const auto& slots) {
            for (const auto& slot : slots) child = std::max(child, self(self, slot.shape));
        };
        visit(shapes[index].slots);
        for (const auto& variant : shapes[index].variants) visit(variant.slots);
        if (child >= 32)
            throw Diagnostic(at, "endpoint schema exceeds 32 nested types").with_code("E1041");
        return depths[index] = child + 1;
    };
    depth(depth, 0);
    for (const auto& shape : shapes) {
        const auto& t = shape.type;
        if (url_parameter(t) || (t.kind == TypeKind::Float && t.name == "float64")) continue;
        if (t.kind != TypeKind::Record && t.kind != TypeKind::Enum && t.kind != TypeKind::Object)
            throw Diagnostic(at, "endpoint '" + endpoint + "' cannot transfer " + describe(t)).with_code("E1041");
        if (endpoint_library_type(program_, t, "std/core/error.nra", "Error"))
            throw Diagnostic(at, "Error cannot cross endpoint '" + endpoint + "'").with_code("E1041");
        const auto file = source_file(program_, t.symbol);
        if (application_.target == ApplicationTarget::Web && !application_.package_roots.empty() &&
            file != no_symbol && symbol(file).library_path.empty()) {
            const auto& name = symbol(file).name;
            if (std::ranges::none_of(application_.package_roots, [&](const auto& root) {
                    return name.starts_with(root + "/") || name.starts_with(root + "\\");
                }))
                throw Diagnostic(at, "type '" + describe(t) + "' of endpoint '" + endpoint +
                    "' is outside the web package's dependency closure").with_code("E1046");
        }
    }
    return shapes;
}

void Lowering::prepare_endpoints() {
    const auto check_name = [](const std::string& name, const Span& site) {
        bool start = true;
        for (unsigned char c : name) {
            if (c == '.' && !start) start = true;
            else if (std::isalpha(c) || c == '_' || (!start && std::isdigit(c))) start = false;
            else throw Diagnostic(site, "expected a qualified function name").with_code("E1040");
        }
        if (start) throw Diagnostic(site, "expected a qualified function name").with_code("E1040");
    };
    std::map<std::string, Span> routes;
    std::set<std::string> operations;
    const auto count = program_.symbols.size();
    for (SymbolId id = 0; id < count; ++id) {
        if (symbol(id).attributes.empty()) continue;
        const auto& item = symbol(id);
        const bool service = has_tag(item, TagId::Server) || has_tag(item, TagId::Bridge);
        if (const auto at = tag_span(item, TagId::Server)) {
            endpoint_path(tag_text(item, TagId::Server, "base").value_or(""), *at, nullptr);
            const auto version = tag_text(item, TagId::Server, "version").value_or("0");
            if (version == "0" || version.starts_with('-'))
                throw Diagnostic(*at, ".Server version must be positive").with_code("E1040");
        }
        // A server or bridge module is a complete closed module (Module
        // interfaces): its endpoints are fixed at build time, so it is
        // written with `const`, takes no module parameters and declares no
        // requirement. A module handle or a module argument can name it like
        // any other module; that adds no endpoint.
        if (service && item.kind == SymbolKind::Module) {
            const auto at = *tag_span(item, has_tag(item, TagId::Server) ? TagId::Server : TagId::Bridge);
            if (!item.constant)
                throw Diagnostic(at, "a server module must be a closed module").with_code("E1040")
                    .label("an open module written with 'let' can be extended, which would change its endpoints")
                    .help("declare it with 'const'");
            const auto* declaration = entries_[id].declaration;
            if (!item.generics.empty() || (declaration && !declaration->generics.empty()))
                throw Diagnostic(at, "a server module cannot take module parameters").with_code("E1040")
                    .help("move the parameterized code into another module and call it with module arguments");
            for (SymbolId member = 0; member < count; ++member)
                if (symbol(member).owner == id && has_attribute(symbol(member), AttributeId::ModuleRequirement))
                    throw Diagnostic(symbol(member).span, "a server module cannot declare a requirement")
                        .with_code("E1040").label(at, "server module declared here");
        }
        if (const auto name = tag_text(item, TagId::Bridge, "name"); name && name->empty())
            throw Diagnostic(*tag_span(item, TagId::Bridge), ".Bridge needs a nonempty name").with_code("E1040");
        if (const auto policy = tag_text(item, TagId::Auth, "policy"); policy &&
            (!service && !has_tag(item, TagId::Endpoint)))
            throw Diagnostic(*tag_span(item, TagId::Auth), ".Auth requires a server module or endpoint").with_code("E1040");
        if (const auto policy = tag_text(item, TagId::Auth, "policy"); policy &&
            (policy->empty() || policy->size() > 1024 ||
             policy->find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != std::string::npos))
            throw Diagnostic(*tag_span(item, TagId::Auth), "invalid authentication policy name").with_code("E1040");
        if (!has_tag(item, TagId::Endpoint)) {
            for (auto tag : {TagId::Public, TagId::Cache, TagId::Invalidates, TagId::Validate})
                if (const auto at = tag_span(item, tag))
                    throw Diagnostic(*at, "." + std::string(find_tag(static_cast<std::uint16_t>(tag))->name) +
                        " requires an .Endpoint").with_code("E1040");
            continue;
        }
        const auto at = *tag_span(item, TagId::Endpoint);
        const auto module = item.owner;
        if (module == no_symbol || (!has_tag(symbol(module), TagId::Server) && !has_tag(symbol(module), TagId::Bridge)))
            throw Diagnostic(at, ".Endpoint must be a function of a .Server or .Bridge module").with_code("E1040");
        resolve(id);
        const auto fn = symbol(id);
        const auto parent = symbol(module);
        const auto name = parent.name + "." + fn.name;
        if (!fn.has_body)
            throw Diagnostic(at, "an endpoint cannot be a bodiless requirement").with_code("E1040")
                .label("a server module is complete, so its endpoints have bodies")
                .help("give the endpoint a body");
        if (templates_.contains(id))
            throw Diagnostic(at, "an endpoint cannot be a function template").with_code("E1040")
                .label("its comptime parameters would give one endpoint for each specialization")
                .help("call the template from an ordinary endpoint function");
        if (!fn.has_body || !fn.generics.empty() || fn.variadic != VariadicKind::None ||
            fn.overload_group != no_symbol || !entries_[id].overloads.empty())
            throw Diagnostic(at, "an endpoint needs one non-generic, non-variadic function body").with_code("E1040");
        Endpoint ep;
        ep.function = id;
        ep.bridge = tag_text(parent, TagId::Bridge, "name").value_or("");
        const auto base = tag_text(parent, TagId::Server, "base").value_or("/");
        ep.version = tag_text(parent, TagId::Server, "version").value_or("1");
        const auto route = tag_text(fn, TagId::Endpoint, "route").value_or("");
        const auto space = route.find(' ');
        ep.method = route.substr(0, space);
        if (space == std::string::npos || (!ep.query() && ep.method != "DELETE" &&
            ep.method != "POST" && ep.method != "PUT" && ep.method != "PATCH"))
            throw Diagnostic(at, ".Endpoint expects GET, HEAD, POST, PUT, PATCH or DELETE followed by a path")
                .with_code("E1040");
        const auto path = route.substr(space + 1);
        const auto shape = endpoint_path(path, at, &ep.holes);
        ep.path = (base == "/" ? "" : base) + path;
        const auto key = (ep.bridge.empty() ? "" : ep.bridge + " ") + ep.method + " " + (base == "/" ? "" : base) + shape;
        if (const auto [other, added] = routes.emplace(key, at); !added)
            throw Diagnostic(at, "duplicate endpoint method and path shape '" + key + "'")
                .with_code("E1040").label(other->second, "first declared here");
        if (!has_tag(fn, TagId::Public)) {
            ep.policy = tag_text(fn, TagId::Auth, "policy").value_or(tag_text(parent, TagId::Auth, "policy").value_or(""));
            if (ep.policy.empty())
                throw Diagnostic(at, "endpoint '" + name + "' needs .Public or an .Auth policy").with_code("E1040");
        }
        ep.max_age = tag_text(fn, TagId::Cache, "max_age").value_or("");
        if (!ep.max_age.empty() && (!ep.query() || ep.max_age.starts_with('-')))
            throw Diagnostic(*tag_span(fn, TagId::Cache), ".Cache requires a query and a nonnegative max_age").with_code("E1040");
        ep.max_steps = tag_text(fn, TagId::MaxSteps, "steps").value_or("");
        if (ep.max_steps == "0" || ep.max_steps.starts_with('-'))
            throw Diagnostic(*tag_span(fn, TagId::MaxSteps), ".MaxSteps requires a positive step limit").with_code("E0905");
        auto missing = ep.holes;
        for (auto arg : fn.parameters) {
            const auto parameter = symbol(arg);
            if (arg == fn.parameters.front() &&
                endpoint_library_type(program_, parameter.type, "std/app.nra", "RequestContext")) {
                ep.context = true;
                continue;
            }
            if (has_attribute(parameter, AttributeId::ParameterDefault))
                throw Diagnostic(parameter.span, "an endpoint parameter cannot have a default").with_code("E1040");
            if (has_tag(parameter, TagId::Sensitive))
                throw Diagnostic(*tag_span(parameter, TagId::Sensitive), ".Sensitive parameter in endpoint '" + name + "'")
                    .with_code("E1041");
            if (ep.binding(parameter.name) != "body" && !url_parameter(parameter.type))
                throw Diagnostic(at, "path or query parameter '" + parameter.name +
                    "' needs bool, a fixed-width integer or string").with_code("E1040");
            missing.erase(parameter.name);
            ep.schemas.push_back(wire_schema(parameter.type, parameter.span, name));
        }
        if (!missing.empty())
            throw Diagnostic(at, "path hole '{" + *missing.begin() + "}' names no endpoint parameter").with_code("E1040");
        ep.stream = endpoint_library_type(program_, fn.type, "std/concurrent/channel.nra", "Receiver");
        if (ep.stream && ep.method == "HEAD")
            throw Diagnostic(at, "a HEAD response cannot carry a stream").with_code("E1040");
        if ((!ep.stream && !library_enum_type(fn.type, "std/core/result.nra", "Result")) || fn.type.arguments.size() != 1)
            throw Diagnostic(at, "endpoint '" + name + "' must return Result<T> or Receiver<T>").with_code("E1040");
        if (!ep.bridge.empty()) {
            const auto operation = ep.bridge + "." + fn.name;
            if (operation.size() > 128 || operation.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-") != std::string::npos ||
                !operations.insert(operation).second)
                throw Diagnostic(at, "invalid or duplicate desktop operation '" + operation + "'").with_code("E1040");
            if (ep.context || ep.stream || !ep.policy.empty() || !ep.max_age.empty())
                throw Diagnostic(at, "desktop operations require a public Result endpoint without HTTP context or cache")
                    .with_code("E1040");
        }
        const auto* decl = entries_[id].declaration;
        ep.schemas.push_back(wire_schema(fn.type.arguments.front(), decl && decl->type ? decl->type->span : at, name));
        if (const auto validator = tag_text(fn, TagId::Validate, "validator")) {
            const auto site = *tag_span(fn, TagId::Validate);
            check_name(*validator, site);
            const auto target = qualified(*validator, site, context(module));
            resolve(target);
            const auto& check = symbol(target);
            bool valid = !ep.stream && check.kind == SymbolKind::Function && has_tag(check, TagId::Pure) &&
                check.generics.empty() && check.parameters.size() + ep.context == fn.parameters.size() &&
                library_enum_type(check.type, "std/core/optional.nra", "Optional") && check.type.arguments == fn.type.arguments;
            for (std::size_t i = 0; valid && i < check.parameters.size(); ++i)
                valid = symbol(check.parameters[i]).type == symbol(fn.parameters[i + ep.context]).type;
            if (!valid) throw Diagnostic(site, ".Validate needs a .Pure function of the wire parameters returning T?")
                .with_code("E1040");
            ep.validator = target;
        }
        if (const auto site = tag_span(fn, TagId::Invalidates)) {
            if (ep.query()) throw Diagnostic(*site, "only actions may use .Invalidates").with_code("E1040");
            for (const auto* tag : find_attributes(fn, AttributeId::Tag)) {
                const auto& items = tag->value.items;
                if (items.size() != 4 || items[0].integer != static_cast<unsigned>(TagId::Invalidates)) continue;
                for (const auto& arg : items[2].items) {
                    if (arg.items.size() != 2) throw Diagnostic(*site, "invalid query name").with_code("E1040");
                    check_name(arg.items[1].text, *site);
                    const auto target = qualified(arg.items[1].text, *site, context(module));
                    const auto target_route = tag_text(symbol(target), TagId::Endpoint, "route").value_or("");
                    if (!target_route.starts_with("GET ") && !target_route.starts_with("HEAD "))
                        throw Diagnostic(*site, ".Invalidates must name query endpoints").with_code("E1040");
                    if (std::ranges::find(ep.invalidates, target) != ep.invalidates.end())
                        throw Diagnostic(*site, "duplicate query in .Invalidates").with_code("E1040");
                    ep.invalidates.push_back(target);
                }
            }
        }
        endpoints_.push_back(std::move(ep));
    }
    check_endpoint_ambiguity();
}

// The dispatcher tries the endpoints of a method in order of their number of
// holes and takes the first whose path matches, comparing text only: a hole
// matches any nonempty segment, whatever its parameter type, and a value its
// type refuses is a 400, not a reason to try the next endpoint. So of two
// patterns that one path can match, one must be more specific than the other
// (FullStack.md, Routing an endpoint): it has a literal wherever the other has
// a literal, and the same text there. Otherwise declaration order would decide.
void Lowering::check_endpoint_ambiguity() {
    const auto pattern = [&](const Endpoint& ep) {
        route_patterns::Pattern result{*tag_span(symbol(ep.function), TagId::Endpoint), {}, {}, {}, {}};
        if (ep.path == "/") return result;
        for (std::size_t start = 1;;) {
            const auto end = ep.path.find('/', start);
            const auto part = ep.path.substr(start, end - start);
            route_patterns::Segment segment{part};
            if (part.starts_with('{')) {
                // Typed as text, as the dispatcher compares it.
                segment.field = result.fields.size();
                result.fields.push_back({part.substr(1, part.size() - 2), string_type, false});
            }
            result.path.push_back(std::move(segment));
            if (end == std::string::npos) break;
            start = end + 1;
        }
        return result;
    };
    const auto narrower = [](const route_patterns::Pattern& a, const route_patterns::Pattern& b) {
        for (std::size_t i = 0; i < a.path.size(); ++i)
            if (b.path[i].field == no_symbol && a.path[i].field != no_symbol) return false;
        return true;
    };
    std::vector<route_patterns::Pattern> patterns;
    for (const auto& ep : endpoints_) patterns.push_back(pattern(ep));
    for (std::size_t i = 0; i < endpoints_.size(); ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            const auto& a = endpoints_[i];
            const auto& b = endpoints_[j];
            if (!a.bridge.empty() || !b.bridge.empty() || a.method != b.method) continue;
            if (!route_patterns::overlap(patterns[i], patterns[j]) || narrower(patterns[i], patterns[j]) ||
                narrower(patterns[j], patterns[i])) continue;
            std::string example;
            for (std::size_t k = 0; k < patterns[i].path.size(); ++k) {
                const auto& x = patterns[i].path[k];
                const auto& y = patterns[j].path[k];
                example += "/" + (x.field == no_symbol ? x.text : y.field == no_symbol ? y.text : std::string("x"));
            }
            const auto name = [&](const Endpoint& ep) {
                return symbol(symbol(ep.function).owner).name + "." + symbol(ep.function).name;
            };
            throw Diagnostic(patterns[i].at, "endpoint '" + name(a) + "' (" + a.method + " " + a.path +
                                                 ") and endpoint '" + name(b) + "' (" + b.method + " " + b.path +
                                                 ") both match " + a.method + " " + example)
                .with_code("E1040")
                .label("neither path is more specific, so only declaration order would choose")
                .label(patterns[j].at, "the other endpoint")
                .help("give one path a literal segment where the other has a hole, or make the literals differ");
        }
    }
}


// As for a derived JSON codec, the generator owns only control flow and
// bindings. The normal parser and lowering check every generated call.
void Lowering::lower_endpoints() {
    const bool web = application_.target == ApplicationTarget::Web;
    const bool desktop = application_.target == ApplicationTarget::Desktop;
    if (!web && !desktop && application_.target != ApplicationTarget::Server) return;
    if (!web) std::erase_if(endpoints_, [&](const auto& ep) { return desktop == ep.bridge.empty(); });
    if (endpoints_.empty()) return;
    const auto owner = file_ids_.front();
    const auto at = *tag_span(symbol(endpoints_.front().function), TagId::Endpoint);
    const auto ctx = context(owner);
    const auto library = [&](const char* path, const char* name) {
        auto id = library_module(path, name, at, ctx, std::string("endpoints require Std.") + name);
        endpoint_support_.insert(id);
        return id;
    };
    std::map<std::string, SymbolId> names;
    if (web) names["Client"] = library("std/net/endpoint-client.nra", "EndpointClient");
    else {
        if (desktop) names["Desktop"] = library("std/desktop.nra", "Desktop");
        else {
            names["Server"] = library("std/app/endpoints.nra", "Endpoints");
            names["App"] = library("std/app.nra", "App");
        }
        names["Program"] = library("std/program.nra", "Program");
        names["Unit"] = own_member(library("std/core/unit.nra", "Unit"), "Unit");
    }
    if (std::ranges::any_of(endpoints_, [](const auto& ep) { return !ep.bridge.empty(); }))
        names["BridgeWire"] = library("std/net/bridge.nra", "Bridge");
    names["CodecSupport"] = library("std/encoding/json-codec-support.nra", "JsonCodecSupport");
    names["CodecJsonModule"] = library("std/encoding/json.nra", "Json");
    names["CodecJson"] = own_member(names.at("CodecJsonModule"), "JsonValue");
    names["CodecResult"] = own_member(library("std/core/result.nra", "Result"), "Result");
    names["CodecOptional"] = own_member(library("std/core/optional.nra", "Optional"), "Optional");
    names["CodecError"] = library("std/core/error.nra", "Error");
    const auto spell = [&](const auto& self, const IrType& type) -> std::string {
        if (type.symbol == no_symbol) return type.name;
        std::string name = "Schema" + std::to_string(type.symbol);
        names[name] = type.symbol;
        if (!type.arguments.empty()) {
            name += "<";
            for (const auto& arg : type.arguments) {
                if (name.back() != '<') name += ", ";
                name += self(self, arg);
            }
            name += ">";
        }
        return name;
    };
    for (auto& ep : endpoints_) {
        if (ep.stream) {
            if (web) names["Streams"] = library("std/net/endpoint-streams.nra", "EndpointStreams");
            names["Channel"] = library("std/concurrent/channel.nra", "Channel");
        }
        if (!web) {
            names["Endpoint" + std::to_string(ep.function)] = ep.function;
            if (ep.validator != no_symbol) names["Validate" + std::to_string(ep.function)] = ep.validator;
        }
        for (auto& schema : ep.schemas)
            for (auto& shape : schema) {
                if (shape.type.kind == TypeKind::Object)
                    names["CodecFrozen"] = library("std/collections/frozen.nra", "Frozen");
                if (shape.type.kind == TypeKind::Record) {
                    const auto file = source_file(program_, shape.type.symbol);
                    if (file != no_symbol && symbol(file).library_path.empty())
                        endpoint_records_.insert(shape.type.symbol);
                }
                shape.spelling = spell(spell, shape.type);
            }
    }
    const bool hooks = web && library_files_.contains("std/ui.nra");
    if (hooks) {
        names["UiApi"] = library("std/ui.nra", "Ui");
        if (std::ranges::any_of(endpoints_, [](const auto& ep) { return !ep.stream; }))
            names["Tasks"] = library("std/net/endpoint-tasks.nra", "EndpointTasks");
    }
    const auto source = endpoint_module(program_, endpoints_, web, hooks);
    auto tokens = lex(source, at.file);
    for (const auto& [name, target] : names) entries_[owner].names.emplace("$" + name, target);
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        auto& token = tokens[i];
        if (token.kind == TokenKind::Identifier && i > 1 && tokens[i - 1].text != "." &&
            tokens[i + 1].text != ":" && names.contains(token.text)) token.text = "$" + token.text;
        token.span = at;
    }
    auto generated = parse(tokens);
    auto& module = generated_declarations_.emplace_back(std::move(*generated.statements.front().declaration));
    module.name = "$endpoint_adapter";
    const auto adapter = declare(module, owner, SymbolKind::Global);
    const auto generator = web ? "endpoint.web" : desktop ? "endpoint.desktop" : "endpoint.server";
    set_attribute(symbol(adapter), AttributeId::Generated, attribute_list({attribute_text(generator), attribute_span(at)}));
    endpoint_codec_owner_ = adapter;
    lower_declaration(adapter);
    endpoint_codec_owner_ = no_symbol;
    if (!web) return;
    endpoint_support_.insert(adapter);
    if (hooks) endpoint_adapter_ = adapter;
    // Give the original symbol a new body, so imports and first-class
    // function references see exactly the same declaration and tags.
    for (const auto& ep : endpoints_) {
        const auto id = ep.function;
        client_stubs_.insert(id);
        const auto site = *tag_span(symbol(id), TagId::Endpoint);
        auto& params = symbol(id).parameters;
        if (ep.context) params.erase(params.begin());
        const auto client = own_member(adapter, "invoke" + std::to_string(id));
        // A stream's failures widen into its result in the browser: the call
        // returns Result<Receiver<T>> (FullStack.md, Failure).
        if (ep.stream) symbol(id).type = symbol(client).type;
        auto invoke = node(IrOp::Call, site, symbol(id).type);
        invoke.symbol = client;
        for (auto param : params) {
            auto load = node(IrOp::Load, site, symbol(param).type);
            load.symbol = param;
            invoke.operands.push_back(std::move(load));
        }
        auto ret = node(IrOp::Return, site);
        ret.operands.push_back(std::move(invoke));
        std::erase_if(program_.bodies, [&](const auto& body) { return body.owner == id; });
        program_.bodies.push_back({id, {std::move(ret)}});
    }
}

// Bind extra arguments at the hook call. The endpoint determines the parameter types and
// the generated function captures their values exactly once, in source order. A generic
// Neura function cannot be overloaded by the arity of another function passed to it.
std::optional<IrNode> Lowering::endpoint_hook(const Expr& expr, SymbolId target, Context& context) {
    if (expr.operands.size() < 2 || !expr.type_arguments.empty()) return std::nullopt;
    const auto& name = symbol(target).name;
    const bool action = name == "use_action";
    if (!action && name != "use_query" && name != "use_live") return std::nullopt;
    if (name == "use_query" && expr.operands.size() == 2) return std::nullopt;
    const auto file = source_file(program_, target);
    if (file == no_symbol || symbol(file).library_path != "std/ui.nra") return std::nullopt;
    const auto hook = name.substr(4);
    const auto& work = expr.operands[1];
    const auto* root = &work;
    while (root->kind == ExprKind::Member) root = &root->operands.front();
    if (root->kind != ExprKind::Name) return std::nullopt;
    auto binding = expression(work, context);
    if (binding.op != IrOp::Reference || !client_stubs_.contains(binding.symbol)) return std::nullopt;
    const auto factory = own_member(endpoint_adapter_, hook + std::to_string(binding.symbol));
    if (factory == no_symbol) return std::nullopt;
    reject_labels(expr, 1, "an endpoint hook");
    auto result = node(IrOp::Call, expr.span, symbol(factory).type);
    result.symbol = factory;
    arguments(result, expr, 2, factory, {}, context);
    return finish_call(std::move(result));
}

// Direct references and fresh lambdas returning a single endpoint call have the same
// closure body. Change only that tail call to prepare the request. An ordinary call or a
// closure inspecting the result must still see a real Result, never a sentinel or a replay.
void Lowering::prepare_hook(IrNode& call) {
    const auto target = call.symbol;
    if (target == no_symbol || call.operands.empty()) return;
    const auto name = symbol(target).name;
    if (name != "use_query" && name != "use_action") return;
    const auto file = source_file(program_, target);
    if (file == no_symbol || symbol(file).library_path != "std/ui.nra") return;
    auto& closure = call.operands.back();
    if (closure.op != IrOp::MakeClosure || closure.symbol == no_symbol) return;
    const auto method = own_member(symbol(closure.symbol).owner, "$invoke");
    const auto function = own_member(symbol(target).owner, "use_prepared_" + name.substr(4));
    if (method == no_symbol || function == no_symbol) return;
    resolve(function);
    const auto body = std::ranges::find(program_.bodies, method, &IrBody::owner);
    if (body == program_.bodies.end() || body->instructions.size() != 1) return;
    auto& ret = body->instructions.front();
    if (ret.op != IrOp::Return || ret.operands.size() != 1) return;
    auto& invoke = ret.operands.front();
    if (!client_stubs_.contains(invoke.symbol)) return;
    const auto prepare = own_member(endpoint_adapter_, "prepare" + std::to_string(invoke.symbol));
    if (prepare == no_symbol) return;
    if (invoke.op == IrOp::VirtualCall) {
        if (invoke.operands.empty() || invoke.operands.front().op != IrOp::Reference ||
            invoke.operands.front().type.symbol != symbol(invoke.symbol).owner) return;
        invoke.operands.erase(invoke.operands.begin());
        invoke.op = IrOp::Call;
    } else if (invoke.op != IrOp::Call) return;
    invoke.symbol = prepare;
    invoke.type = symbol(prepare).type;
    symbol(method).type = invoke.type;
    closure.type.arguments.back() = invoke.type;
    // The closure constructor initializes the base through its callable type.
    const auto constructor = std::ranges::find(program_.bodies, closure.symbol, &IrBody::owner);
    if (constructor != program_.bodies.end()) {
        for (auto& stmt : constructor->instructions) {
            if (stmt.op != IrOp::Discard || stmt.operands.empty()) continue;
            auto& init = stmt.operands.front();
            if (init.op == IrOp::BaseInitialize && !init.operands.empty()) init.operands.front().type = closure.type;
        }
    }
    call.symbol = function;
}
