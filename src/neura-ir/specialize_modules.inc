// Module handles have no storage of their own. A handle is the selector
// for a provider in the linked image. Keep it nominal through verification,
// then turn calls into ordinary NeuraIR branches over those selectors.
// Nothing depends on discovery order at run time or on a source name.
class ModuleInstances {
    IrProgram& program_;
    const SpecializationLimits& limits_;
    const IrType selector_{TypeKind::Integer, "uint64", no_symbol, {}};
    const IrType boolean_{TypeKind::Bool, "bool", no_symbol, {}};
    std::set<SymbolId> providers_;
    std::set<SymbolId> families_;
    std::map<std::tuple<SymbolId, SymbolId, SymbolId>, SymbolId> dispatchers_;
    std::size_t copies_ = 0;
    bool handles_ = false;
    bool parameter_handles_ = false;
    using Remap = std::map<SymbolId, SymbolId>;

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols.at(id); }

    SymbolId add(IrSymbol item) {
        program_.symbols.push_back(std::move(item));
        return program_.symbols.size() - 1;
    }

    void count_copy(const Span& span) {
        if (++copies_ > limits_.max_instances)
            throw Diagnostic(span, "module specialization exceeds the instance limit").with_code("E0808");
    }

    void collect(const IrType& type) {
        if (type.kind == TypeKind::TypeParameter && type.symbol < program_.symbols.size() &&
            symbol(type.symbol).type.kind == TypeKind::ModuleHandle) families_.insert(type.symbol);
        for (const auto& part : type.arguments) collect(part);
    }

    void collect(const std::vector<IrNode>& nodes) {
        for (const auto& n : nodes) {
            if (n.op == IrOp::Reference && n.type.kind == TypeKind::ModuleHandle) {
                if (module_parameter(program_, n.symbol)) parameter_handles_ = true;
                else providers_.insert(n.symbol);
            }
            collect(n.type);
            for (const auto& t : n.type_arguments) collect(t);
            for (const auto* region : {&n.operands, &n.body, &n.alternative}) collect(*region);
        }
    }

    IrNode tag(SymbolId id, const Span& span) const {
        auto literal = node_at(IrOp::Integer, selector_, span);
        literal.text = std::to_string(id + 1);
        return literal;
    }

    IrNode test(SymbolId binding, SymbolId provider, const Span& span) const {
        auto test = node_at(IrOp::Binary, boolean_, span);
        test.text = "==";
        auto load = node_at(IrOp::Load, symbol(binding).type, span);
        load.symbol = binding;
        test.operands = {std::move(load), tag(provider, span)};
        return test;
    }

    static IrNode trap(const Span& span) {
        auto error = node_at(IrOp::TrapMessage, {}, span);
        auto message = node_at(IrOp::String, {TypeKind::String, "string", no_symbol, {}}, span);
        message.text = "invalid module handle";
        error.operands.push_back(std::move(message));
        return error;
    }

    IrNode qualified(SymbolId provider, const Span& span) const {
        auto reference = node_at(IrOp::Reference, symbol(provider).type, span);
        reference.symbol = provider;
        return reference;
    }

    // Rewrite a copy of the region after a family binding. A local in
    // another branch must be a fresh symbol, including the binding of a
    // second family inside the region.
    void project(IrType& type, SymbolId binding, SymbolId provider, const Remap& remap) const {
        if (type.kind == TypeKind::TypeParameter && type.arguments.empty() && type.symbol != no_symbol &&
            symbol(type.symbol).type.kind == TypeKind::ModuleHandle) {
            if (type.symbol == binding) type = symbol(provider).type;
            else if (const auto found = remap.find(type.symbol); found != remap.end()) type.symbol = found->second;
            return;
        }
        if (family_projection(program_, type)) {
            if (type.symbol == binding) type = provider_type(program_, type.arguments.front(), provider);
            else if (const auto found = remap.find(type.symbol); found != remap.end()) type.symbol = found->second;
            return;
        }
        if (binding == no_symbol && module_alias(program_, type)) {
            type = provider_type(program_, std::move(type), provider);
            return;
        }
        for (auto& part : type.arguments) project(part, binding, provider, remap);
    }

    void clone(std::vector<IrNode>& nodes, SymbolId binding, SymbolId provider, SymbolId owner, Remap& remap) {
        for (auto& n : nodes) {
            if ((n.op == IrOp::Initialize || n.op == IrOp::TaskScope) && n.symbol != no_symbol &&
                symbol(n.symbol).kind == SymbolKind::Local) {
                IrSymbol local = symbol(n.symbol);
                local.owner = owner;
                project(local.type, binding, provider, remap);
                const auto copy = add(std::move(local));
                if (families_.contains(n.symbol)) families_.insert(copy);
                remap.emplace(n.symbol, copy);
            }
            if ((n.op == IrOp::Load || n.op == IrOp::VirtualCall) && !n.operands.empty() &&
                n.operands.front().op == IrOp::Load && n.operands.front().symbol == binding &&
                n.operands.front().type.kind == TypeKind::ModuleHandle)
                n.operands.front() = qualified(provider, n.operands.front().span);
            if (binding == no_symbol && n.op == IrOp::Receiver && n.type.kind == TypeKind::Module) {
                n.type = symbol(provider).type;
                n.symbol = provider;
            }
            if (const auto found = remap.find(n.symbol); found != remap.end()) n.symbol = found->second;
            project(n.type, binding, provider, remap);
            for (auto& t : n.type_arguments) project(t, binding, provider, remap);
            for (auto* region : {&n.operands, &n.body, &n.alternative}) clone(*region, binding, provider, owner, remap);
        }
    }

    SymbolId needed_family(const IrType& type) const {
        if (type.kind == TypeKind::TypeParameter && families_.contains(type.symbol)) return type.symbol;
        for (const auto& part : type.arguments)
            if (const auto binding = needed_family(part); binding != no_symbol) return binding;
        return no_symbol;
    }

    SymbolId needed_family(const IrNode& n) const {
        if (const auto binding = needed_family(n.type); binding != no_symbol) return binding;
        if (n.op == IrOp::Initialize)
            if (const auto binding = needed_family(symbol(n.symbol).type); binding != no_symbol) return binding;
        for (const auto& type : n.type_arguments)
            if (const auto binding = needed_family(type); binding != no_symbol) return binding;
        for (const auto& operand : n.operands)
            if (const auto binding = needed_family(operand); binding != no_symbol) return binding;
        // Statement regions have their own linear scopes. A deferred last
        // can be assigned inside a branch before that branch's first use.
        if (n.op == IrOp::ScopedValue || n.op == IrOp::SelectValue || n.op == IrOp::ShortCircuit)
            for (const auto* region : {&n.body, &n.alternative})
                for (const auto& item : *region)
                    if (const auto binding = needed_family(item); binding != no_symbol) return binding;
        return no_symbol;
    }

    void expand(std::vector<IrNode>& nodes, SymbolId owner) {
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            auto& n = nodes[i];
            const auto binding = needed_family(n);
            if (binding == no_symbol) {
                expand(n.body, owner);
                expand(n.alternative, owner);
                continue;
            }
            const auto base = symbol(binding).type.symbol;
            const auto span = n.span;
            // Split at the first dependent statement. The handle has been
            // assigned (including a deferred last) and preceding effects
            // still run exactly once.
            auto remaining = trap(span);
            for (auto it = providers_.rbegin(); it != providers_.rend(); ++it) {
                if (!module_derives(program_, *it, base)) continue;
                count_copy(span);
                auto arm = node_at(IrOp::Branch, {}, span);
                arm.operands.push_back(test(binding, *it, span));
                arm.body.assign(nodes.begin() + i, nodes.end());
                Remap remap;
                clone(arm.body, binding, *it, owner, remap);
                expand(arm.body, owner);
                arm.alternative.push_back(std::move(remaining));
                remaining = std::move(arm);
            }
            nodes.resize(i);
            nodes.push_back(std::move(remaining));
            return;
        }
    }

    // A default whose signature or body mentions an abstract type is a
    // template too. Copy it once at the first provider fixing its types.
    void inherited_defaults() {
        std::map<std::pair<SymbolId, std::string>, SymbolId> methods;
        std::vector<SymbolId> modules;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (item.kind == SymbolKind::Function && item.exported) methods.emplace(std::pair{item.owner, item.name}, id);
            if (item.kind == SymbolKind::Module && item.base != no_symbol) modules.push_back(id);
        }
        std::set<SymbolId> removed;
        const auto original = program_.bodies.size();
        for (std::size_t i = 0; i < original; ++i) {
            const auto function = program_.bodies[i].owner;
            auto method = symbol(function);
            if (method.kind != SymbolKind::Function || method.owner == no_symbol ||
                symbol(method.owner).kind != SymbolKind::Module) continue;
            std::set<SymbolId> aliases;
            const auto inspect = [&](const auto& self, const IrType& type) -> void {
                if (family_projection(program_, type)) return;
                if (module_alias(program_, type)) aliases.insert(type.symbol);
                for (const auto& part : type.arguments) self(self, part);
            };
            const auto visit = [&](const auto& self, const std::vector<IrNode>& nodes) -> void {
                for (const auto& n : nodes) {
                    inspect(inspect, n.type);
                    for (const auto& type : n.type_arguments) inspect(inspect, type);
                    for (const auto* region : {&n.operands, &n.body, &n.alternative}) self(self, *region);
                }
            };
            inspect(inspect, method.type);
            for (const auto p : method.parameters) inspect(inspect, symbol(p).type);
            visit(visit, program_.bodies[i].instructions);
            if (aliases.empty()) continue;
            // Ordinary private calls always select their own declaration.
            // The per-provider copies need dispatch among themselves, but
            // must never select a same-named member in another module.
            if (!method.exported && !method.name.starts_with('$')) {
                method.name = "$module." + std::to_string(function) + "." + method.name;
                program_.symbols[function].name = method.name;
            }
            for (const auto provider : modules) {
                if (!module_derives(program_, provider, method.owner)) continue;
                bool replaced = false;
                for (auto scope = provider; scope != method.owner; scope = symbol(scope).base)
                    if (methods.contains({scope, method.name})) replaced = true;
                if (replaced || std::ranges::any_of(aliases, [&](SymbolId alias) {
                        return module_alias(program_, provider_type(program_, symbol(alias).type, provider));
                    })) continue;
                count_copy(method.span);
                auto member = method;
                member.owner = provider;
                member.overrides = function;
                member.parameters.clear();
                member.type = provider_type(program_, member.type, provider);
                const auto copy = add(std::move(member));
                methods.emplace(std::pair{provider, method.name}, copy);
                Remap remap;
                for (const auto p : method.parameters) {
                    auto parameter = symbol(p);
                    parameter.owner = copy;
                    parameter.type = provider_type(program_, parameter.type, provider);
                    const auto cloned = add(std::move(parameter));
                    program_.symbols[copy].parameters.push_back(cloned);
                    remap.emplace(p, cloned);
                }
                auto body = program_.bodies[i].instructions;
                clone(body, no_symbol, provider, copy, remap);
                program_.bodies.push_back({copy, std::move(body)});
            }
            removed.insert(function);
            program_.symbols[function].has_body = false;
        }
        std::erase_if(program_.bodies, [&](const IrBody& body) { return removed.contains(body.owner); });
    }

#include "specialize_injection.inc"

    // Ordinary handle calls share a typed dispatch function. Its parameters
    // preserve left-to-right evaluation of the receiver and each argument.
    SymbolId dispatcher(const IrNode& call) {
        const auto& input = call.operands.front();
        const auto base = input.type.symbol;
        const auto key = std::tuple{base, call.symbol, call.operands.size()};
        if (const auto found = dispatchers_.find(key); found != dispatchers_.end()) return found->second;
        IrSymbol function{};
        function.kind = SymbolKind::Function;
        function.name = "$dispatch_" + symbol(base).name + "_" + symbol(call.symbol).name;
        function.span = call.span;
        function.owner = symbol(base).owner;
        function.type = call.type;
        function.has_body = true;
        const auto helper = add(std::move(function));
        dispatchers_.emplace(key, helper);
        for (std::size_t i = 0; i < call.operands.size(); ++i) {
            IrSymbol parameter{};
            parameter.kind = SymbolKind::Parameter;
            parameter.name = "$arg" + std::to_string(i);
            parameter.owner = helper;
            parameter.type = i == 0 ? selector_ : symbol(symbol(call.symbol).parameters.at(i - 1)).type;
            parameter.span = call.span;
            const auto id = add(std::move(parameter));
            program_.symbols[helper].parameters.push_back(id);
        }
        auto remaining = certified_call(helper, base, call);
        for (auto it = providers_.rbegin(); it != providers_.rend(); ++it) {
            if (!module_derives(program_, *it, base)) continue;
            auto arm = node_at(IrOp::Branch, {}, call.span);
            arm.operands.push_back(test(symbol(helper).parameters.front(), *it, call.span));
            auto invoke = node_at(call.op, call.type, call.span);
            invoke.symbol = call.symbol;
            invoke.operands.push_back(qualified(*it, input.span));
            for (std::size_t i = 1; i < call.operands.size(); ++i) {
                const auto parameter = symbol(helper).parameters[i];
                auto argument = node_at(IrOp::Load, symbol(parameter).type, call.span);
                argument.symbol = parameter;
                invoke.operands.push_back(std::move(argument));
            }
            const bool is_void = call.type.kind == TypeKind::Void;
            auto result = node_at(is_void ? IrOp::Discard : IrOp::Return, {}, call.span);
            result.operands.push_back(std::move(invoke));
            arm.body.push_back(std::move(result));
            arm.alternative.push_back(std::move(remaining));
            remaining = std::move(arm);
        }
        program_.bodies.push_back({helper, {std::move(remaining)}});
        return helper;
    }

    void erase(IrType& type) const {
        if (type.kind == TypeKind::ModuleHandle) type = selector_;
        for (auto& part : type.arguments) erase(part);
    }

    void lower(std::vector<IrNode>& nodes) {
        for (auto& n : nodes) {
            if ((n.op == IrOp::VirtualCall || n.op == IrOp::Load) && !n.operands.empty() &&
                n.operands.front().type.kind == TypeKind::ModuleHandle) {
                n.symbol = dispatcher(n);
                n.op = IrOp::Call;
            }
            if (n.op == IrOp::Reference && n.type.kind == TypeKind::ModuleHandle)
                n = tag(n.symbol, n.span);
            erase(n.type);
            for (auto& type : n.type_arguments) erase(type);
            for (auto* region : {&n.operands, &n.body, &n.alternative}) lower(*region);
        }
    }

public:
    ModuleInstances(IrProgram& program, const SpecializationLimits& limits) : program_(program), limits_(limits) {}

    void prepare() {
        bool associated = false;
        const auto has_handle = [](const auto& self, const IrType& type) -> bool {
            if (type.kind == TypeKind::ModuleHandle) return true;
            return std::ranges::any_of(type.arguments, [&](const IrType& part) { return self(self, part); });
        };
        for (const auto& item : program_.symbols) {
            associated |= module_alias(program_, item.type);
            handles_ |= has_handle(has_handle, item.type);
            for (const auto& payload : item.payload_types) handles_ |= has_handle(has_handle, payload);
        }
        if (associated) inherited_defaults();
        if (!handles_) return;
        for (const auto& item : program_.symbols) collect(item.type);
        for (const auto& body : program_.bodies) collect(body.instructions);
        if (parameter_handles_) {
            // A module parameter can also be converted to a handle. Its
            // providers are the concrete arguments in the linked program.
            const auto visit = [&](const auto& self, const std::vector<IrNode>& nodes) -> void {
                for (const auto& n : nodes) {
                    for (const auto* args : {&n.type_arguments, &n.type.arguments})
                        for (const auto& arg : *args)
                            if (arg.kind == TypeKind::Module) providers_.insert(arg.symbol);
                    for (const auto* region : {&n.operands, &n.body, &n.alternative}) self(self, *region);
                }
            };
            for (const auto& body : program_.bodies) visit(visit, body.instructions);
        }
        if (!families_.empty())
            for (auto& body : program_.bodies) expand(body.instructions, body.owner);
    }

    void finish(const std::map<SymbolId, SymbolId>& injections) {
        if (!handles_ && injections.empty()) return;
        for (const auto& [function, contract] : injections) inject(function, contract);
        // A dispatcher appends a body, so move the one being rewritten
        // out of the vector for the duration.
        for (std::size_t i = 0; i < program_.bodies.size(); ++i) {
            auto body = std::move(program_.bodies[i].instructions);
            lower(body);
            program_.bodies[i].instructions = std::move(body);
        }
        for (auto& item : program_.symbols) {
            erase(item.type);
            for (auto& payload : item.payload_types) erase(payload);
        }
    }
};
