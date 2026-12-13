#include "endpoints.hpp"

#include "attributes.hpp"
#include "dispatch.hpp"
#include "host_binding.hpp"
#include "linker.hpp"
#include "project/service_group.hpp"
#include "tags.hpp"
#include "tooling/json.hpp"

#include <algorithm>
#include <sstream>

namespace neura {

// Projection replaces bodies and can change signatures. Its result is a
// target artifact, no longer the input to another adapter generator.
std::string_view endpoint_projection(const IrProgram& program) {
    for (const auto& symbol : program.symbols) {
        if (symbol.kind != SymbolKind::Module || symbol.name != "$endpoint_adapter") continue;
        const auto* attr = find_attribute(symbol, AttributeId::Generated);
        if (!attr || attr->value.items.empty()) return "unknown";
        const std::string_view generator = attr->value.items.front().text;
        if (generator.starts_with("endpoint.")) return generator.substr(9);
        return "unknown";
    }
    return {};
}

namespace {

// Two function-value types can describe the same value. A type parameter
// stands for any type: a generic body can call a closure it was handed.
bool compatible(const IrType& a, const IrType& b) {
    if (a.kind == TypeKind::TypeParameter || b.kind == TypeKind::TypeParameter) return true;
    if (a.kind != b.kind || a.symbol != b.symbol || a.arguments.size() != b.arguments.size()) return false;
    if (a.symbol == no_symbol && a.kind != TypeKind::Callable && a.name != b.name) return false;
    for (std::size_t i = 0; i < a.arguments.size(); ++i)
        if (!compatible(a.arguments[i], b.arguments[i])) return false;
    return true;
}

// The raw statement entry points of Std.Data.Sql. A statement's text is not
// checked, so running any statement through them counts as a write. The
// query entry points (query_one, query_page, open_cursor) do not.
bool raw_write(const IrProgram& program, SymbolId id) {
    const auto& fn = program.symbols[id];
    if (fn.kind != SymbolKind::Function || (fn.name != "execute" && fn.name != "execute_values")) return false;
    if (fn.owner == no_symbol) return false;
    const auto& owner = program.symbols[fn.owner];
    if (owner.name != "Pool" && owner.name != "Connection" && owner.name != "Transaction") return false;
    const auto file = source_file(program, id);
    return file != no_symbol && program.symbols[file].library_path == "std/data/sql.nra";
}

struct WriteEdge {
    SymbolId target;
    Span at;
    bool through_value = false;
};

} // namespace

// E1043 is an early, conservative check. The host also runs every GET and
// HEAD request on read-only SQL leases (docs/runtime/ServerHost.md).
void check_query_writes(const IrProgram& program, const std::vector<Endpoint>& endpoints) {
    // Follow references as well as calls: taking the address of a writer
    // and passing it to another function must not defeat the check.
    DispatchTargets dispatch(program);
    std::vector<std::vector<WriteEdge>> edges(program.symbols.size());
    // A function value can be called wherever it can be read: from a global,
    // a field, a collection element, a captured variable, or a caller it was
    // returned or passed to. So a call through a function value can run every
    // function value of the same type, wherever it was made. One that is
    // assigned to a place or a binding also matches a call whose type has a
    // type parameter, as in a generic container of callbacks.
    struct Stored {
        IrType type;
        SymbolId invoke;
        bool kept;
    };
    std::vector<Stored> stored;
    std::set<const IrNode*> direct, assigned;
    std::vector<std::pair<SymbolId, const IrNode*>> value_calls;
    // A local that a closure captures lives on in that closure.
    std::set<SymbolId> captured;
    const auto captures = [&](const auto& self, const auto& region) -> void {
        for (const auto& node : region) {
            if (node.op == IrOp::MakeClosure)
                for (const auto& input : node.operands)
                    if (input.op == IrOp::Load && input.symbol != no_symbol &&
                        program.symbols[input.symbol].kind == SymbolKind::Local) captured.insert(input.symbol);
            self(self, node.operands);
            self(self, node.body);
            self(self, node.alternative);
        }
    };
    for (const auto& body : program.bodies) captures(captures, body.instructions);
    for (const auto& body : program.bodies) {
        const auto visit = [&](const auto& self, const auto& region, SymbolId from) -> void {
            auto& outgoing = edges[from];
            for (const auto& node : region) {
                if (node.symbol != no_symbol) outgoing.push_back({node.symbol, node.span});
                if (node.op == IrOp::VirtualCall)
                    for (auto callee : dispatch.of(node)) outgoing.push_back({callee, node.span});
                // A member of a module can be reached through a module
                // parameter (module<R: Rule>), a module handle (module<Base>)
                // or an injected provider, whose receivers name the contract
                // or a type parameter, not the module that runs. Count every
                // module in the program that derives from the member's module
                // as a possible target: its fulfilment or override of the
                // same name (ModuleInterfaces.md).
                if ((node.op == IrOp::VirtualCall || node.op == IrOp::Call || node.op == IrOp::Load ||
                     node.op == IrOp::Reference) &&
                    node.symbol < program.symbols.size()) {
                    const auto& member = program.symbols[node.symbol];
                    if (member.owner < program.symbols.size() &&
                        program.symbols[member.owner].kind == SymbolKind::Module)
                        for (auto callee : dispatch.members(member.owner, member.name))
                            if (callee != node.symbol) outgoing.push_back({callee, node.span});
                }
                // A function value names the constructor of its layout.
                // Its executable body is the layout's $invoke method.
                if (node.op == IrOp::MakeClosure && node.symbol != no_symbol)
                    for (auto invoke : dispatch.declared(program.symbols[node.symbol].owner, "$invoke"))
                        outgoing.push_back({invoke, node.span});
                if ((node.op == IrOp::CallClosure || node.op == IrOp::Spawn) && !node.operands.empty())
                    value_calls.emplace_back(from, &node);
                // A lambda called where it is written runs only there.
                if (node.op == IrOp::CallClosure && !node.operands.empty()) direct.insert(&node.operands.front());
                if (node.op == IrOp::Store ||
                    (node.op == IrOp::Initialize && node.symbol != no_symbol &&
                     (program.symbols[node.symbol].kind != SymbolKind::Local || captured.contains(node.symbol))))
                    for (const auto& value : node.operands) assigned.insert(&value);
                if (node.op == IrOp::MakeClosure && node.symbol != no_symbol && !direct.contains(&node))
                    for (auto invoke : dispatch.declared(program.symbols[node.symbol].owner, "$invoke"))
                        stored.push_back({node.type, invoke, assigned.contains(&node)});
                if (node.op == IrOp::Allocate) {
                    // Construction also executes field initializers and
                    // implicit base constructors, including inherited ones.
                    std::set<SymbolId> seen;
                    for (auto cls = node.type.symbol; cls != no_symbol && seen.insert(cls).second;
                         cls = program.symbols[cls].base) {
                        outgoing.push_back({cls, node.span});
                        if (cls != node.type.symbol)
                            for (auto ctor : dispatch.declared(cls, "init"))
                                if (program.symbols[ctor].parameters.empty()) outgoing.push_back({ctor, node.span});
                    }
                }
                if (!node.operands.empty() && (node.op == IrOp::ValueEquals || node.op == IrOp::ValueText ||
                                               node.op == IrOp::ValueHash)) {
                    bool deferred = false;
                    for (auto callee : dispatch.value_members(node.operands.front().type, node.op, deferred))
                        outgoing.push_back({callee, node.span});
                }
                // Keep a global callback's initializer reachable through a
                // load of that binding, without importing every sibling.
                const bool binding = node.op == IrOp::Initialize && node.symbol != no_symbol &&
                                     (program.symbols[node.symbol].kind == SymbolKind::Global ||
                                      program.symbols[node.symbol].kind == SymbolKind::Field);
                self(self, node.operands, binding ? node.symbol : from);
                self(self, node.body, from);
                self(self, node.alternative, from);
            }
        };
        visit(visit, body.instructions, body.owner);
    }
    for (const auto& [from, call] : value_calls)
        for (const auto& value : stored)
            if (value.kept ? compatible(call->operands.front().type, value.type)
                           : call->operands.front().type == value.type)
                edges[from].push_back({value.invoke, call->span, true});
    // Each query is searched on its own, so the path that reaches a write
    // can name the call through a function value that led there.
    for (const auto& ep : endpoints) {
        if (!ep.query()) continue;
        std::map<SymbolId, std::pair<SymbolId, const WriteEdge*>> parent;
        std::vector<SymbolId> pending{ep.function};
        parent.emplace(ep.function, std::pair{no_symbol, nullptr});
        if (ep.validator != no_symbol && parent.emplace(ep.validator, std::pair{no_symbol, nullptr}).second)
            pending.push_back(ep.validator);
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            const auto* write = find_attribute(program.symbols[id], AttributeId::SqlWrite);
            const auto* via = parent.at(id).second;
            if (write || (raw_write(program, id) && via)) {
                const auto& fn = program.symbols[ep.function];
                auto problem = Diagnostic(*tag_span(fn, TagId::Endpoint), write
                    ? ep.method + " query '" + fn.name + "' can write through a SQL island"
                    : ep.method + " query '" + fn.name + "' can write through " + program.symbols[program.symbols[id].owner].name +
                      "." + program.symbols[id].name).with_code("E1043");
                if (write) problem.label(write->value.span, "the reachable statement writes here");
                else problem.label(via->at, "this runs a statement, which can write");
                // Name the call through a function value nearest the query.
                const WriteEdge* value_call = nullptr;
                for (auto at = id; at != no_symbol; at = parent.at(at).first)
                    if (const auto* edge = parent.at(at).second; edge && edge->through_value) value_call = edge;
                if (value_call)
                    problem.label(value_call->at, "a call through a function value can run a stored function that writes");
                throw problem;
            }
            for (const auto& edge : edges[id])
                if (parent.emplace(edge.target, std::pair{id, &edge}).second) pending.push_back(edge.target);
        }
    }
}

namespace {

std::string quote(std::string_view text) { return tooling::Json(text).dump(); }
std::string number(std::size_t n) { return std::to_string(n); }

std::string codec(SymbolId id, std::size_t n) { return "Wire" + number(id) + "_" + number(n); }

std::string client(const IrProgram& program, const Endpoint& ep, bool hooks) {
    const auto id = ep.function;
    const auto& fn = program.symbols[id];
    const auto count = fn.parameters.size() - ep.context;
    std::ostringstream signature, fields;
    std::string arguments;
    std::map<std::string, std::string> path_values;
    std::string query;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& arg = program.symbols[fn.parameters[i + ep.context]];
        const auto local = "arg" + number(i);
        arguments += (i ? ", " : "") + local;
        signature << (i ? ", " : "") << local << ": " << ep.schemas[i].front().spelling;
        const auto value = codec(id, i) + ".to_json(" + local + ")?";
        const auto placement = ep.bridge.empty() ? ep.binding(arg.name) : "body";
        if (placement == "path") path_values[arg.name] = "Client.component(" + value + ", true)";
        else if (placement == "query") {
            query += " + " + quote((query.empty() ? "?" : "&") + arg.name + "=") +
                     " + Client.component(" + value + ", false)";
        } else fields << "fields.append((" << quote(arg.name) << ", " << value << "));\n";
    }
    std::string path;
    std::size_t start = 0;
    while (ep.bridge.empty()) {
        const auto open = ep.path.find('{', start);
        path += quote(ep.path.substr(start, open - start));
        if (open == std::string::npos) break;
        const auto close = ep.path.find('}', open);
        path += " + " + path_values.at(ep.path.substr(open + 1, close - open - 1)) + " + ";
        start = close + 1;
    }
    const auto endpoint_name = [&](SymbolId symbol) {
        const auto& member = program.symbols[symbol];
        return quote(program.symbols[member.owner].name + "." + member.name);
    };
    std::ostringstream out;
    const auto value_type = ep.schemas.back().front().spelling;
    const auto result_type = ep.stream ? "Channel.Receiver<" + value_type + ">" : value_type;
    const bool prepared = hooks && !ep.stream;
    const auto request_type = prepared ? "UiApi.Prepared<" + value_type + ">" : result_type;
    out << "let " << (ep.stream ? "open" : prepared ? "prepare" : "invoke") << id << " = func(" << signature.str()
        << ") -> CodecResult<" << request_type << "> {\nlast fields: List<(string, CodecJson)> = new;\n"
        << fields.str();
    if (ep.query()) out << "Client.observe(" << endpoint_name(id) << ");\n";
    if (ep.stream) {
        // A live hook opens an incremental reader in its component. Its
        // failures reach the hook's state through the stream observer.
        out << "last url = " << path << query << ";\n"
            << "return CodecResult<" << result_type << ">.Ok(Streams.stream<" << value_type << ">("
            << quote(ep.method) << ", url, " << quote(ep.version) << ", CodecJson.Object(fields), "
            << endpoint_name(id) << ", " << codec(id, count) << ".decode";
        std::string invalidate;
        if (!ep.invalidates.empty()) {
            invalidate = ", new func() {\n";
            for (const auto target : ep.invalidates) invalidate += "Client.invalidate(" + endpoint_name(target) + ");\n";
            invalidate += "}";
        }
        out << invalidate << ")); };\n";
        // A standalone call reads the whole response. Its failures widen
        // into the result: a request, transport or decoding failure is an
        // Err, never a stream that looks complete.
        out << "let invoke" << id << " = func(" << signature.str() << ") -> CodecResult<" << result_type
            << "> {\nlast fields: List<(string, CodecJson)> = new;\n" << fields.str();
        if (ep.query()) out << "Client.observe(" << endpoint_name(id) << ");\n";
        out << "last url = " << path << query << ";\n"
            << "return Streams.fetch_all<" << value_type << ">(" << quote(ep.method) << ", url, " << quote(ep.version)
            << ", CodecJson.Object(fields), " << endpoint_name(id) << ", " << codec(id, count) << ".decode"
            << invalidate << "); };\n";
        if (hooks)
            out << "let live" << id << " = func(" << signature.str() << ") -> UiApi.Live<" << value_type
                << "> => UiApi.use_live<" << value_type << ">(new func() -> " << result_type << " => match (open"
                << id << "(" << arguments << ")) { CodecResult.Ok(stream) => stream, "
                << "CodecResult.Err(problem) => Streams.failed<" << value_type << ">(problem), });\n";
        return out.str();
    }
    if (prepared) {
        const auto pending = "CodecResult<" + request_type + ">";
        if (ep.bridge.empty()) {
            out << "last url = " << path << query << ";\nreturn " << pending << ".Ok(Tasks.prepare<" << value_type
                << ">(" << quote(ep.method) << ", url, " << quote(ep.version) << ", CodecJson.Object(fields), "
                << endpoint_name(id);
        } else {
            out << "last data = CodecJsonModule.write(CodecJson.Object(fields));\n"
                << "return " << pending << ".Ok(Tasks.prepare_exchange<" << value_type
                << ">(new func() -> Client.Reply => BridgeWire.exchange("
                << quote(ep.bridge + "." + fn.name) << ", data)";
        }
        out << ", " << codec(id, count) << ".decode, new func() {\n";
        for (const auto target : ep.invalidates) out << "Client.invalidate(" << endpoint_name(target) << ");\n";
        out << "})); };\nlet invoke" << id << " = func(" << signature.str() << ") -> CodecResult<" << value_type
            << "> => Tasks.send<" << value_type << ">(prepare" << id << "(" << arguments << ")?);\n";

        // Only the argument binding depends on arity. Cancellation and result ordering live in
        // Ui.RemoteJob for every endpoint. Keep the existing two-argument Action type.
        if (ep.query() && count)
            out << "let query" << id << " = func(" << signature.str() << ") -> UiApi.Query<" << value_type
                << "> => UiApi.use_prepared_query<" << value_type << ">(new func() -> " << pending << " => prepare"
                << id << "(" << arguments << "));\n";
        if (!ep.query() && count != 2) {
            out << ".NotThreadSafe const Action" << id << " = class (\n"
                << "last job: UiApi.RemoteJob<" << value_type << "> = new;\n"
                << "export last state: UiApi.Signal<UiApi.RemoteState<" << value_type << ">>;\n"
                << "export const init = func { state = job.state; };\n"
                << "export const cancel = func => job.cancel();\n"
                << "export const close = func => job.close();\n"
                << "export const run = func(" << signature.str() << ") { job.run(func() -> " << pending
                << " => prepare" << id << "(" << arguments << ")); };\n"
                << "export const handler = func(" << signature.str() << ") -> func(UiApi.ClickEvent) -> void { "
                << "last action = instance; return new func(event: UiApi.ClickEvent) { action.run(" << arguments
                << "); }; };\nexport override const to_string = func -> string => \"Action\"; );\n"
                << "let action" << id << " = func -> Action" << id << " => new;\n";
        }
        return out.str();
    }
    if (!ep.bridge.empty())
        out << "last response = BridgeWire.call(" << quote(ep.bridge + "." + fn.name) << ", CodecJson.Object(fields))?;\n";
    else out << "last url = " << path << query << ";\n"
             << "last response = Client.call(" << quote(ep.method) << ", url, " << quote(ep.version)
             << ", CodecJson.Object(fields), " << endpoint_name(id) << ")?;\n";
    out << "last answer = " << codec(id, count) << ".decode(response)?;\n";
    for (const auto target : ep.invalidates) out << "Client.invalidate(" << endpoint_name(target) << ");\n";
    out << "return CodecResult<" << ep.schemas.back().front().spelling << ">.Ok(answer);\n};\n";
    return out.str();
}

std::string bridge_handler(const IrProgram& program, const Endpoint& ep) {
    const auto id = ep.function;
    const auto& fn = program.symbols[id];
    const auto result = codec(id, fn.parameters.size());
    std::ostringstream out;
    out << "let handle" << id << " = func(call: Desktop.Call) -> CodecResult<List<uint8>> {\n"
        << "last data = BridgeWire.request(call.request(), " << fn.parameters.size() << ")?;\n";
    std::string args;
    for (std::size_t i = 0; i < fn.parameters.size(); ++i) {
        const auto local = "arg" + number(i);
        out << "last " << local << " = " << codec(id, i) << ".from_json(BridgeWire.argument(data, "
            << quote(program.symbols[fn.parameters[i]].name) << ")?)?;\n";
        args += (i ? ", " : "") + local;
    }
    if (ep.validator != no_symbol)
        out << "match (Validate" << id << "(" << args << ")) { CodecOptional.Some(refusal) => { "
            << "return BridgeWire.reply(" << result << ".encode(refusal)?); }, CodecOptional.None => {}, }\n";
    out << "return BridgeWire.reply(" << result << ".encode(Endpoint" << id << "(" << args << ")?)?); };\n";
    return out.str();
}

std::string handler(const IrProgram& program, const Endpoint& ep) {
    if (!ep.bridge.empty()) return bridge_handler(program, ep);
    const auto id = ep.function;
    const auto& fn = program.symbols[id];
    const auto count = fn.parameters.size() - ep.context;
    const auto result = codec(id, count);
    const auto reply = [&](const std::string& value) {
        return "return Server.success(request, " + result + ".encode(" + value + ")?, " +
            quote(ep.max_age) + ", " + (ep.method == "HEAD" ? "true" : "false") + ");\n";
    };
    std::ostringstream out;
    out << "let handle" << id << " = func(host: App.Context, request: App.Request) -> CodecResult<App.Response> {\n"
        << "if (!Server.accepts(request, " << quote(ep.version) << ")) { return Server.reply(409); }\n";
    if (!ep.query()) out << "if (!Server.same_origin(request)) { return Server.reply(403); }\n";
    if (!ep.policy.empty())
        out << "last principal = Server.principal(" << quote(ep.policy) << ");\n"
            << "if (principal == \"\") { return Server.reply(401); }\n";
    else if (ep.context) out << "last principal = \"\";\n";
    // Decode in a separate Result-returning function so invalid transport
    // data becomes 400, while a failure of the application remains 500.
    const auto bind = [&](std::string name, std::string type, std::string expression) {
        out << "last " << name << ": " << type << ";\nmatch (" << expression << ") { "
            << "CodecResult.Err(_) => { return Server.reply(400); }, CodecResult.Ok(decoded) => { "
            << name << " = decoded; }, }\n";
    };
    bool need_body = true;
    std::string args;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& arg = program.symbols[fn.parameters[i + ep.context]];
        const auto placement = ep.binding(arg.name);
        const auto local = "arg" + number(i);
        const auto raw = "raw" + number(i);
        if (placement == "body") {
            if (need_body) bind("body", "CodecJson", "Server.body(request)");
            need_body = false;
            bind(raw, "CodecJson", "Server.field(body, " + quote(arg.name) + ")");
        } else {
            const auto pos = ep.path.find("{" + arg.name + "}");
            const auto index = placement == "path"
                ? std::to_string(std::ranges::count(ep.path.substr(0, pos), '/')) : "-1";
            bind(raw, "CodecJson", "Server.parameter(request, " + quote(arg.name) + ", " + index + ", " +
                (arg.type.kind == TypeKind::String ? "true" : "false") + ")");
        }
        bind(local, ep.schemas[i].front().spelling, codec(id, i) + ".from_json(" + raw + ")");
        args += (i ? ", " : "") + local;
    }
    if (ep.validator != no_symbol)
        out << "match (Validate" << id << "(" << args << ")) { CodecOptional.Some(refusal) => { "
            << reply("refusal") << " }, CodecOptional.None => {}, }\n";
    if (ep.context) args = "new App.RequestContext(host, request, principal)" + (args.empty() ? "" : ", " + args);
    out << "last answer = Endpoint" << id << "(" << args << ")";
    if (!ep.stream) out << "?;\n" << reply("answer");
    else {
        out << ";\nlast headers: List<(string, string)> = new;\n"
            << "headers.append((\"Content-Type\", \"application/x-ndjson\"));\n"
            << "headers.append((\"Neura-Request-Id\", request.request_id));\n"
            << "return CodecResult<App.Response>.Ok(App.stream(200, headers, new func(writer: App.BodyWriter) "
            << "-> CodecResult<Unit> { while (true) { match (answer.receive()) { "
            << "Channel.Received.Value(item) => { let _ = writer.write_text(" << result << ".encode(item)? + \"\\n\")?; }, "
            << "_ => { break; }, } } return CodecResult<Unit>.Ok(Unit.Value); }));\n";
    }
    return out.str() + "};\n";
}
} // namespace

std::string endpoint_module(const IrProgram& program, const std::vector<Endpoint>& endpoints, bool web, bool hooks) {
    std::ostringstream out;
    out << "let EndpointAdapter = module" << (web ? "" : ":Program.Entry") << " (\n";
    std::vector<const Endpoint*> order;
    for (const auto& ep : endpoints) {
        for (std::size_t i = 0; i < ep.schemas.size(); ++i)
            out << json_codec_declaration(codec(ep.function, i), ep.schemas[i]);
        out << (web ? client(program, ep, hooks) : handler(program, ep));
        order.push_back(&ep);
    }
    if (!web && !endpoints.front().bridge.empty()) {
        std::map<std::string, SymbolId> ops;
        for (const auto& ep : endpoints)
            ops.emplace(ep.bridge + "." + program.symbols[ep.function].name, ep.function);
        out << "let registry = func -> Desktop.Registry { last ids: List<string> = new;\n";
        for (const auto& op : ops) out << "ids.append(" << quote(op.first) << ");\n";
        out << "return new Desktop.Registry(ids); };\n"
            << "let start = func(ctx: Desktop.Context) -> CodecResult<Unit> {\n"
            << "let _ = ctx.open_window(" << quote(endpoints.front().bridge) << ", 960, 640)?;\n"
            << "last dispatcher = new Desktop.Dispatcher(registry());\n";
        for (const auto& [name, id] : ops)
            out << "let _ = dispatcher.add(" << quote(name) << ", handle" << id << ");\n";
        out << "return ctx.run(dispatcher); };\n"
            << "export let main = func(args: string[]) -> Program.ExitCode => Desktop.run_application(registry(), start);\n";
    } else if (!web) {
        std::stable_sort(order.begin(), order.end(), [](const auto* a, const auto* b) {
            return a->holes.size() < b->holes.size();
        });
        out << "let route = func(host: App.Context, request: App.Request) -> CodecResult<App.Response> {\n";
        for (const auto* ep : order)
            out << "if (request.method == " << quote(ep->method) << " && Server.matches(" << quote(ep->path)
                << ", request.path)) { return handle" << ep->function << "(host, request); }\n";
        out << "return Server.reply(404); };\n"
            << "let serve = func(host: App.Context) -> CodecResult<Unit> => host.serve(App.handler_of("
            << "new func(request: App.Request) -> CodecResult<App.Response> => route(host, request)));\n"
            << "export let main = func(args: string[]) -> Program.ExitCode => App.run(serve);\n";
    }
    return out.str() + ");\n";
}

namespace {
using tooling::Json;

Json schema(const std::vector<CodecShape>& shapes, std::size_t index, std::size_t& remaining, const Span& site) {
    // A DAG of repeated record fields can otherwise expand exponentially.
    if (!remaining) throw Diagnostic(site, "endpoint schema is too large to describe").with_code("E1041");
    --remaining;
    const auto& shape = shapes[index];
    const auto nested = [&](std::size_t i) { return schema(shapes, i, remaining, site); };
    const auto record = [&](const auto& fields) {
        Json::Object properties;
        Json::Array required;
        for (const auto& field : fields) {
            auto member = nested(field.shape);
            if (field.twice || field.null_when_absent)
                member = Json{{"anyOf", Json::Array{member, Json{{"type", "null"}}}}};
            if (!field.optional && !field.defaulted) required.emplace_back(field.wire);
            properties.emplace(field.wire, std::move(member));
        }
        return Json{{"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)}};
    };
    switch (shape.type.kind) {
    case TypeKind::Bool: return Json{{"type", "boolean"}};
    case TypeKind::Integer: return Json{{"type", "integer"}, {"format", shape.type.name}};
    case TypeKind::Float: return Json{{"type", "number"}, {"format", "double"}};
    case TypeKind::String: return Json{{"type", "string"}};
    case TypeKind::Object: return Json{{"type", "array"}, {"items", nested(shape.slots.front().shape)}, {"maxItems", 10000}};
    case TypeKind::Record: return record(shape.slots);
    case TypeKind::Enum: {
        Json::Array choices;
        for (const auto& v : shape.variants) {
            Json::Object properties{{"variant", Json{{"const", v.wire}}}};
            Json::Array required{"variant"};
            if (!v.slots.empty()) {
                required.emplace_back("payload");
                if (v.named) properties.emplace("payload", record(v.slots));
                else {
                    Json::Array members;
                    for (const auto& slot : v.slots) members.push_back(nested(slot.shape));
                    properties.emplace("payload", Json{{"type", "array"}, {"minItems", members.size()},
                        {"maxItems", members.size()}, {"prefixItems", std::move(members)}});
                }
            }
            choices.emplace_back(Json{{"type", "object"}, {"properties", std::move(properties)},
                                      {"required", std::move(required)}});
        }
        return Json{{"oneOf", std::move(choices)}};
    }
    default: throw Diagnostic(site, "unsupported wire type").with_code("E1041");
    }
}
} // namespace

std::string endpoint_description(const IrProgram& program, const std::vector<Endpoint>& endpoints) {
    Json result(Json::Object{});
    for (const auto& ep : endpoints) {
        const auto& fn = program.symbols[ep.function];
        const auto& module = program.symbols[fn.owner];
        const auto name = module.name + "." + fn.name;
        if (result.contains(name)) throw Diagnostic(fn.span, "ambiguous endpoint name " + name).with_code("E1040");
        Json::Object parameters;
        std::size_t remaining = 65536;
        for (std::size_t i = ep.context; i < fn.parameters.size(); ++i) {
            const auto& arg = program.symbols[fn.parameters[i]];
            parameters.emplace(arg.name, Json{{"in", ep.binding(arg.name)},
                {"schema", schema(ep.schemas[i - ep.context], 0, remaining, arg.span)}});
        }
        result[name] = Json{{"method", ep.method}, {"path", ep.path}, {"version", std::stoll(ep.version)},
            {"policy", ep.policy}, {"bridge", ep.bridge}, {"stream", ep.stream},
            {"parameters", std::move(parameters)}, {"result", schema(ep.schemas.back(), 0, remaining, fn.span)}};
    }
    return result.dump();
}

// Keep the dependency closure of the browser entry and the generated
// adapters. Following a service import stops at its signatures. In
// particular, its file's startup code is not a browser initializer.
void partition_web(IrProgram& program, const std::vector<Endpoint>& endpoints, SymbolId entry_file,
                   const std::set<SymbolId>& support, const WebAssetUses& assets) {
    const auto& symbols = program.symbols;
    const auto count = symbols.size();
    std::vector<std::vector<SymbolId>> children(count);
    std::vector<const IrBody*> bodies(count);
    std::set<SymbolId> services, stubs, service_files, restricted_modules;
    for (SymbolId id = 0; id < count; ++id) {
        const auto& s = symbols[id];
        if (s.owner != no_symbol) children[s.owner].push_back(id);
        if (host_import(s)) {
            const auto group = project::service_group(s.host_binding->name);
            if (group && *group != "ui" && *group != "http_client" && *group != "bridge") {
                // A nested provider such as Program.Environment does not
                // restrict unrelated types of the outer Program module.
                auto module = s.owner;
                while (module != no_symbol && symbols[module].kind != SymbolKind::Module &&
                       symbols[module].kind != SymbolKind::File) module = symbols[module].owner;
                if (module != no_symbol) restricted_modules.insert(module);
            }
        }
        if (s.kind == SymbolKind::Module && (has_tag(s, TagId::Server) || has_tag(s, TagId::Bridge))) {
            services.insert(id);
            service_files.insert(source_file(program, id));
        }
    }
    for (const auto& ep : endpoints) {
        stubs.insert(ep.function);
        // A wire record or enum can share a file with a server helper.
        // Reaching the type through a signature must not pull in all the
        // file's imports, sibling functions and startup code. Its own
        // constructor, fields, referenced globals and methods remain live.
        for (const auto& schema : ep.schemas) {
            for (const auto& shape : schema) {
                const auto file = source_file(program, shape.type.symbol);
                if (file != no_symbol && file != entry_file && symbols[file].library_path.empty())
                    service_files.insert(file);
            }
        }
    }
    for (const auto& body : program.bodies) bodies[body.owner] = &body;
    const auto forbidden = [&](SymbolId id) {
        const auto file = source_file(program, id);
        if (file == no_symbol) return false;
        const auto& path = symbols[file].library_path;
        for (auto owner = id; owner != no_symbol; owner = symbols[owner].owner)
            if (restricted_modules.contains(owner)) return true;
        return path == "std/app.nra" || path == "std/data/sql.nra" || path == "std/desktop.nra" ||
               path.starts_with("std/fs/") || path.starts_with("std/net/socket") || path.starts_with("std/net/tls");
    };
    // Name what the web build reached. A SQL island lowers to a generated
    // closure whose parameter is the pool, at the island's span.
    const auto describe_site = [&](SymbolId id, const IrType& type) {
        auto owner = id;
        while (owner != no_symbol && symbols[owner].kind != SymbolKind::Class && symbols[owner].kind != SymbolKind::Module &&
               symbols[owner].kind != SymbolKind::File) owner = symbols[owner].owner;
        const bool generated = owner != no_symbol && symbols[owner].name.starts_with('$');
        const auto file = source_file(program, type.symbol);
        if (generated && file != no_symbol && symbols[file].library_path == "std/data/sql.nra")
            return std::string("the web build reaches a SQL island, which runs only on the server");
        const auto& s = symbols[id];
        const auto what = s.kind == SymbolKind::Parameter ? "parameter" : s.kind == SymbolKind::Field ? "field" : "function";
        return "the web build reaches " + std::string(what) + " '" + s.name + "', whose type uses server-only type '" +
               type.name + "'";
    };
    const auto check_type = [&](const auto& self, const IrType& type, SymbolId id) -> void {
        if (forbidden(type.symbol))
            throw Diagnostic(symbols[id].span, describe_site(id, type)).with_code("E1046")
                .help("keep server code behind an endpoint; browser code may call only endpoints and shared code");
        for (const auto& arg : type.arguments) self(self, arg, id);
    };
    // This also checks ordinary web targets with no server import.
    if (services.empty()) {
        for (SymbolId id = 0; id < count; ++id) {
            const auto& s = symbols[id];
            const auto file = source_file(program, id);
            if (file != no_symbol && symbols[file].library_path.empty() &&
                (s.kind == SymbolKind::Function || s.kind == SymbolKind::Parameter || s.kind == SymbolKind::Field))
                check_type(check_type, s.type, id);
        }
        return;
    }
    std::vector<bool> kept(count), expanded(count);
    std::vector<SymbolId> work;
    const auto include = [&](SymbolId id) {
        if (id == no_symbol || expanded[id]) return;
        expanded[id] = true;
        work.push_back(id);
        for (auto owner = id; owner != no_symbol && !kept[owner]; owner = symbols[owner].owner) kept[owner] = true;
    };
    const auto visit_type = [&](const auto& self, const IrType& type) -> void {
        include(type.symbol);
        for (const auto& arg : type.arguments) self(self, arg);
    };
    const auto visit = [&](const auto& self, const auto& region) -> void {
        for (const auto& node : region) {
            if (node.symbol != no_symbol && services.contains(symbols[node.symbol].owner) && !stubs.contains(node.symbol))
                throw Diagnostic(node.span, "only endpoints of a server module are available on the web")
                    .with_code("E1046");
            include(node.symbol);
            visit_type(visit_type, node.type);
            for (const auto& arg : node.type_arguments) visit_type(visit_type, arg);
            self(self, node.operands);
            self(self, node.body);
            self(self, node.alternative);
        }
    };
    // A file may declare both a browser entry and a service. Its import
    // list, globals and helper functions can then be server-only. Start at
    // the entry module instead of expanding every declaration of the file.
    const bool artifact = symbols[entry_file].name == "<application>";
    if (!service_files.contains(entry_file)) include(entry_file);
    if (artifact || service_files.contains(entry_file)) {
        for (SymbolId id = 0; id < count; ++id) {
            const auto& fn = symbols[id];
            if (fn.kind != SymbolKind::Function || fn.name != "main" || fn.overrides == no_symbol) continue;
            const auto file = source_file(program, id);
            if (artifact || file == entry_file) include(fn.owner);
        }
    }
    std::map<SymbolId, const IrNode*> initializers;
    for (auto file : service_files) {
        if (file == no_symbol || !bodies[file]) continue;
        for (const auto& op : bodies[file]->instructions)
            if (op.op == IrOp::Initialize) initializers.emplace(op.symbol, &op);
    }
    for (auto id : stubs) include(id);
    for (auto id : support) include(id);
    for (SymbolId id = 0; id < count; ++id)
        if (symbols[id].owner == no_symbol && symbols[id].kind == SymbolKind::Class) include(id);
    while (!work.empty()) {
        const auto id = work.back();
        work.pop_back();
        const auto& s = symbols[id];
        const auto file = source_file(program, id);
        if (services.contains(id)) continue;
        if (const auto links = assets.sheets.find(id); links != assets.sheets.end())
            for (auto sheet : links->second) include(sheet);
        if (file != no_symbol && !service_files.contains(file)) include(file);
        if (file != no_symbol && symbols[file].library_path.empty() &&
            (s.kind == SymbolKind::Function || s.kind == SymbolKind::Parameter || s.kind == SymbolKind::Field))
            check_type(check_type, s.type, id);
        include(s.base);
        include(s.overrides);
        include(s.overload_group);
        include(s.singleton_instance);
        visit_type(visit_type, s.type);
        if (s.bound) visit_type(visit_type, *s.bound);
        for (const auto* types : {&s.payload_types, &s.interfaces, &s.additional_bounds})
            for (const auto& type : *types) visit_type(visit_type, type);
        for_each_attribute_symbol(s.attributes, include);
        for_each_attribute_type(program.symbols[id].attributes, [&](IrType& type) { visit_type(visit_type, type); });
        if (stubs.contains(id)) {
            for (auto arg : s.parameters) include(arg);
        } else {
            for (auto child : children[id]) {
                const auto& member = symbols[child];
                if (member.kind == SymbolKind::Import && service_files.contains(file) &&
                    forbidden(member.type.symbol)) continue;
                include(child);
            }
        }
        if (bodies[id]) visit(visit, bodies[id]->instructions);
        if (const auto init = initializers.find(id); init != initializers.end())
            visit(visit, init->second->operands);
    }
    // A file or service kept only as the owner of a signature has no
    // initialization work. Clear schema provenance together with the body.
    for (auto& body : program.bodies) {
        if (!service_files.contains(body.owner) || expanded[body.owner]) continue;
        std::erase_if(body.instructions, [&](const auto& op) {
            return op.op != IrOp::Initialize || op.symbol == no_symbol || !expanded[op.symbol];
        });
        if (!body.instructions.empty()) expanded[body.owner] = true;
    }
    std::erase_if(program.bodies, [&](const auto& body) {
        return !expanded[body.owner] || services.contains(body.owner);
    });
    for (auto file : service_files) remove_attributes(program.symbols[file], AttributeId::SqlSchema);
    // A path can be shared by several templates or stylesheets. Keep it if
    // any browser declaration uses it. Global page styles in a mixed entry
    // file still link even when the program never reads the constant.
    const auto unused = [&](const std::string& path) {
        const auto owners = assets.owners.find(path);
        if (owners == assets.owners.end()) return false;
        return std::ranges::none_of(owners->second, [&](auto id) {
            return id != no_symbol && (expanded[id] ||
                (symbols[id].kind == SymbolKind::Global && symbols[id].owner == entry_file));
        });
    };
    std::erase_if(program.bundle_files, [&](const auto& file) { return unused(file.path); });
    std::erase_if(program.stylesheet_links, unused);
    std::vector<SymbolId> mapping(count, no_symbol);
    SymbolId next = 0;
    for (SymbolId id = 0; id < count; ++id) if (kept[id]) mapping[id] = next++;
    retain_symbols(program, mapping);
}

} // namespace neura
