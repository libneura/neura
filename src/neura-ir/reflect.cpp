#include "reflect.hpp"
#include "specialize.hpp"
#include "ownership.hpp"

#include "frozen.hpp"
#include "pointer_safety.hpp"

#include "aggregate.hpp"
#include "nominal.hpp"
#include "any.hpp"
#include "attributes.hpp"
#include "optional_layout.hpp"
#include "dispatch.hpp"
#include "float.hpp"
#include "host_binding.hpp"
#include "reference_storage.hpp"
#include "value_layout.hpp"
#include "value_record.hpp"
#include "tags.hpp"
#include "visibility.hpp"

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

// docs/design/Reflect030.md. The reflection universe, its descriptors and the
// dynamic access functions, built on the linked, specialized program from
// existing operations only.

namespace neura {
namespace {

constexpr std::string_view intrinsics_path = "std/reflect/internal/intrinsics.nra";
constexpr std::string_view policy_path = "std/reflect/core/reflect-policy.nra";

const IrType int_type{TypeKind::Integer, "int32", no_symbol, {}};
const IrType uint32_type{TypeKind::Integer, "uint32", no_symbol, {}};
const IrType uint64_type{TypeKind::Integer, "uint64", no_symbol, {}};
const IrType text_type{TypeKind::String, "string", no_symbol, {}};
const IrType bool_type{TypeKind::Bool, "bool", no_symbol, {}};
const IrType void_type{TypeKind::Void, "void", no_symbol, {}};
const IrType any_array_type{TypeKind::List, {}, no_symbol, {any_type}};
const IrType text_array_type{TypeKind::List, {}, no_symbol, {text_type}};

IrNode make(IrOp op, const Span& span, IrType type = void_type) {
    IrNode result{};
    result.op = op;
    result.span = span;
    result.type = std::move(type);
    result.symbol = no_symbol;
    return result;
}

IrNode with(IrNode node, std::vector<IrNode> operands) {
    node.operands = std::move(operands);
    return node;
}

bool concrete(const IrType& type) {
    return type.kind != TypeKind::TypeParameter && std::ranges::all_of(type.arguments, concrete);
}

// The ordinals of Std.Reflect.Type.TypeKind, in declaration order.
enum class Kind : int {
    Nil, Bool, Integer, Float, String, Class, Interface, Record, Enum, Tuple, Array, List, Function, Any,
    TypeParameter, Other, Char
};

enum class Policy { Strip, Layout, Full };

std::string escape(const std::string& text) {
    std::string result;
    for (const char c : text) {
        if (c == '\\') result += "\\\\";
        else if (c == '\t') result += "\\t";
        else if (c == '\n') result += "\\n";
        else result += c;
    }
    return result;
}

class Reflection {
public:
    explicit Reflection(IrProgram& program, const InstantiationOrigins* origins = nullptr)
        : program_(program), origins_(origins) {}

    StaticDescriptor static_view(const IrType& type) {
        find_intrinsics();
        visibility_.emplace(program_);
        const auto parts = describe(type);
        StaticDescriptor view{parts.name, parts.qualified, identity(type), static_cast<int>(parts.kind),
                              static_cast<int>(policy_of(type)), {}, {}};
        if (type.kind == TypeKind::Enum) view.variants = variants(type.symbol);
        if ((type.kind == TypeKind::Record || type.kind == TypeKind::Object) && policy_of(type) != Policy::Strip)
            for (const auto& field : fields(type.symbol)) view.fields.push_back(field.symbol);
        return view;
    }

    int describe_static(DescriptorTable& table, const IrType& type, const Span& at) {
        find_intrinsics();
        visibility_.emplace(program_);
        chains_.emplace(program_);
        span_ = at;
        static_ = true;
        if (table.types.empty()) {
            setup_scalars();
        } else {
            types_ = table.types;
            index_ = table.ordinals;
        }
        const auto index = ordinal(type);
        if (index < 0) throw Diagnostic(at, "this type has no compile-time descriptor").with_code("E1505");
        close();
        ValueLayouts layouts(program_);
        for (int i = 0; i < static_cast<int>(types_.size()); ++i) {
            if (table.descriptions.contains(i)) continue;
            if (i && layouts.value_words(types_[i]) > 65536)
                throw Diagnostic(at, "layout is too large").with_code("E1503");
            table.descriptions.emplace(i, descriptor(i, layouts));
        }
        table.types = std::move(types_);
        table.ordinals = std::move(index_);
        return index;
    }

    static DescriptorLayout layout_of(const IrType& type, ValueLayouts& layouts, const Span& at) {
        DescriptorLayout result;
        auto& [words, form, plain, bits] = result;
        words = layouts.value_words(type);
        const auto& layout = layouts.layout(type, at);
        switch (layout.form) {
        case ValueLayout::Form::Word: form = "word"; break;
        case ValueLayout::Form::Tuple: form = "tuple"; break;
        case ValueLayout::Form::Enum: form = "enum"; break;
        case ValueLayout::Form::Any: form = "any"; break;
        }
        for (const auto& word : layout.words)
            if (word.kind == TypeKind::String || word.kind == TypeKind::Object || word.kind == TypeKind::Any ||
                word.kind == TypeKind::Array || word.kind == TypeKind::List)
                plain = false;
        if (type.kind == TypeKind::Object) {
            form = "reference";
            plain = false;
        }
        if (type.kind == TypeKind::Bool) bits = "1";
        if (type.kind == TypeKind::Char) bits = "32";
        if (type.kind == TypeKind::Integer || type.kind == TypeKind::Float) {
            std::string digits;
            for (const char c : type.name)
                if (c >= '0' && c <= '9') digits += c;
            bits = digits.empty() ? "0" : digits;
        }
        return result;
    }

    std::string argument(const IrAttributeValue& value) const { return attribute_text_of(value); }

    bool prepare() {
        find_intrinsics();
        if (intrinsics_.empty()) return false;
        bool found = false;
        for (auto& body : program_.bodies) found |= rewrite(body.instructions);
        for (auto& constant : program_.static_constants) found |= rewrite_one(constant.value);
        return found;
    }

    // An error at a site in a generic's instance is labelled at the
    // program's call that instantiated it.
    void expand() {
        try {
            expand_sites();
        } catch (Diagnostic& error) {
            if (origins_ && current_)
                if (const auto found = site_owners_.find(current_); found != site_owners_.end())
                    origins_->label(error, program_, found->second);
            throw;
        }
    }

    void expand_sites() {
        std::vector<IrNode*> sites;
        for (auto& body : program_.bodies) {
            const auto first = sites.size();
            collect_sites(body.instructions, sites);
            for (auto i = first; i < sites.size(); ++i) site_owners_.emplace(sites[i], body.owner);
        }
        for (auto& constant : program_.static_constants) collect_sites_one(constant.value, sites);
        if (sites.empty()) return;
        find_intrinsics();
        if (module_ == no_symbol) throw Diagnostic(sites.front()->span, "reflection needs Std.Reflect.Internal.Intrinsics")
            .with_code("E0899");
        span_ = symbol(module_).span;
        visibility_.emplace(program_);
        chains_.emplace(program_);
        for (const auto& instance : program_.instances) instance_of_.emplace(instance.instance, &instance);
        setup();
        for (auto* site : sites) {
            current_ = site;
            const bool holds = site->text == "pack" || site->text == "unpack";
            for (const auto& operand : site->operands)
                if (holds && !optional_any(operand.type)) check_holdable(operand.type, site->span);
            for (const auto& argument : site->type_arguments) {
                if (optional_any(argument)) continue;
                if (!concrete(argument))
                    throw Diagnostic(site->span, "a reflection operation needs a concrete type").with_code("E1301");
                if (holds) check_holdable(argument, site->span);
                ordinal(argument);
            }
            for (const auto& operand : site->operands) {
                if (concrete(operand.type) && operand.type.kind != TypeKind::Any && !optional_any(operand.type) &&
                    !any_list(operand.type))
                    ordinal(operand.type);
            }
        }
        current_ = nullptr;
        close();
        make_boxes();
        // Every expansion refers to the functions by symbol; they are made once.
        for (auto* site : sites) {
            const auto& name = site->text;
            if (name == "get") need_get_ = true;
            if (name == "set") need_set_ = true;
            if (name == "length") need_length_ = true;
            if (name == "element") need_element_ = true;
            if (name == "variant") need_variant_ = true;
            if (name == "construct") need_construct_ = true;
            if (name == "invoke") need_invoke_ = true;
            if (name == "default_argument") need_default_ = true;
        }
        for (auto* site : sites) {
            if (site->text != "proxy") continue;
            current_ = site;
            const auto& face = site->type_arguments.empty() ? site->type : site->type_arguments.front();
            const auto k = ord_or_any(face);
            if (k < 0) throw Diagnostic(site->span, "this interface cannot be proxied").with_code("E1300");
            make_proxy(k, site->span);
        }
        current_ = nullptr;
        build_functions();
        for (auto* site : sites) {
            current_ = site;
            *site = expand_site(*site);
        }
        current_ = nullptr;
        // The unpack functions are made while sites expand; their bodies hold no
        // Reflect node.
        flush_bodies();
    }

private:
    struct Member {
        SymbolId symbol = no_symbol;
        std::string name;
        IrType type;
        bool exported = false;
        bool constant = false;
        bool last = false;
        SymbolId getter = no_symbol;
        SymbolId setter = no_symbol;
    };

    IrProgram& program_;
    const InstantiationOrigins* origins_ = nullptr;
    // The function whose body holds each site, and the site being expanded.
    std::map<const IrNode*, SymbolId> site_owners_;
    const IrNode* current_ = nullptr;
    std::optional<LibraryVisibility> visibility_;
    std::optional<ConstructorChains> chains_;
    std::map<SymbolId, const IrInstance*> instance_of_;
    std::set<SymbolId> intrinsics_;
    SymbolId module_ = no_symbol;
    SymbolId root_ = no_symbol;
    SymbolId strip_ = no_symbol;
    SymbolId layout_ = no_symbol;
    Span span_{};
    bool static_ = false;
    std::vector<IrType> types_;
    std::map<std::string, int> index_;
    std::deque<int> pending_;
    std::set<SymbolId> allocated_;
    std::map<int, SymbolId> boxes_;
    std::map<SymbolId, int> box_ordinal_;
    std::map<int, SymbolId> box_field_;
    std::vector<IrBody> new_bodies_;
    std::map<int, SymbolId> unpackers_;
    SymbolId ordinal_function_ = no_symbol;
    SymbolId table_function_ = no_symbol;
    SymbolId get_ = no_symbol, set_ = no_symbol, length_ = no_symbol, element_ = no_symbol, variant_ = no_symbol,
             construct_ = no_symbol, invoke_ = no_symbol, default_ = no_symbol;
    bool need_get_ = false, need_set_ = false, need_length_ = false, need_element_ = false, need_variant_ = false,
         need_construct_ = false, need_invoke_ = false, need_default_ = false;

    IrSymbol& symbol(SymbolId id) { return program_.symbols[id]; }
    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }
    bool valid(SymbolId id) const { return id < program_.symbols.size(); }

    // ---- intrinsic calls -------------------------------------------------

    void find_intrinsics() {
        intrinsics_.clear();
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (item.kind == SymbolKind::Module && item.name == "Intrinsics") {
                const auto file = source_file(program_, id);
                if (file != no_symbol && symbol(file).library_path == intrinsics_path) module_ = id;
            }
            if (item.kind == SymbolKind::Class && item.name == "$class") root_ = id;
            if (item.kind == SymbolKind::Interface && (item.name == "Strip" || item.name == "Layout")) {
                const auto file = source_file(program_, id);
                if (file != no_symbol && symbol(file).library_path == policy_path)
                    (item.name == "Strip" ? strip_ : layout_) = id;
            }
        }
        if (module_ == no_symbol) return;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (item.kind == SymbolKind::Function && item.owner == module_ && !item.has_body) intrinsics_.insert(id);
        }
    }

    bool rewrite_one(IrNode& node) {
        // Every part is rewritten: no short circuit.
        bool found = rewrite(node.operands);
        found = rewrite(node.body) || found;
        found = rewrite(node.alternative) || found;
        if ((node.op != IrOp::Call && node.op != IrOp::VirtualCall) || !intrinsics_.contains(node.symbol))
            return found;
        const auto& callee = symbol(node.symbol);
        auto operands = std::move(node.operands);
        if (operands.size() == callee.parameters.size() + 1) operands.erase(operands.begin());
        node.op = IrOp::Reflect;
        node.text = callee.name;
        node.symbol = no_symbol;
        node.operands = std::move(operands);
        return true;
    }

    bool rewrite(std::vector<IrNode>& nodes) {
        bool found = false;
        for (auto& node : nodes) found |= rewrite_one(node);
        return found;
    }

    void collect_sites_one(IrNode& node, std::vector<IrNode*>& sites) {
        collect_sites(node.operands, sites);
        collect_sites(node.body, sites);
        collect_sites(node.alternative, sites);
        if (node.op == IrOp::Reflect) sites.push_back(&node);
    }

    void collect_sites(std::vector<IrNode>& nodes, std::vector<IrNode*>& sites) {
        for (auto& node : nodes) collect_sites_one(node, sites);
    }

    void collect_allocations(const std::vector<IrNode>& nodes) {
        for (const auto& node : nodes) {
            if (node.op == IrOp::Allocate && valid(node.type.symbol)) allocated_.insert(node.type.symbol);
            collect_allocations(node.operands);
            collect_allocations(node.body);
            collect_allocations(node.alternative);
        }
    }

    // ---- the universe ----------------------------------------------------

    bool program_class(SymbolId id) const {
        const auto& item = symbol(id);
        return (item.kind == SymbolKind::Class || item.kind == SymbolKind::Interface) && item.generics.empty() &&
               !item.name.starts_with('$') && !item.name.starts_with('&');
    }

    bool scope_bound(const IrType& type) const {
        if (type.kind == TypeKind::Object && valid(type.symbol)) {
            const auto file = source_file(program_, type.symbol);
            if (file == no_symbol) return false;
            const auto& path = symbol(file).library_path;
            const auto& name = symbol(type.symbol).name;
            return (name.starts_with("Task") && path == "std/concurrent/task.nra") ||
                   (name == "Scope" && path == "std/concurrent/scope.nra");
        }
        return std::ranges::any_of(type.arguments, [&](const IrType& part) { return scope_bound(part); });
    }

    void check_holdable(const IrType& type, const Span& span) const {
        if (type.kind == TypeKind::Object && is_primitive_reference(type))
            throw Diagnostic(span, "a primitive reference cannot be held dynamically").with_code("E1301")
                .help("reflect the value it refers to");
        if (scope_bound(type))
            throw Diagnostic(span, "a scope-bound value cannot be held dynamically").with_code("E1301")
                .help("reflect a value that can be copied out of its scope");
        if (region_value(type))
            throw Diagnostic(span, "an array lives in its region and cannot be held dynamically").with_code("E1301")
                .help("copy the elements into a list and reflect the list");
    }

    // A library-internal type (visibility.hpp) is never in the universe: a
    // program could not name it, so reflection must not construct it, list
    // its members or call them. A generic instance with such a type argument
    // (ArrayList<Seal>) is left out the same way, since its members could
    // hand out or take the argument's values.
    bool hidden(const IrType& type) const {
        return (visibility_ && visibility_->internal(type)) || tagged_type(type);
    }

    // A standard library declaration tagged `.Internal` cannot be named from
    // a program (E0911), so reflection treats it as the program sees it: a
    // tagged type, or one inside a tagged scope, is not in the universe, and a
    // tagged field, constructor or method is not exported. A project's
    // `.Internal` limit depends on where a use is written, which reflection
    // does not know, so it is not applied here.
    bool library_internal(SymbolId id) const {
        if (!valid(id)) return false;
        const auto file = source_file(program_, generic_of(id));
        if (file == no_symbol || symbol(file).library_path.empty()) return false;
        // Each step of the walk can be an instance (a member's owner can be
        // the instance of a generic class), so each step goes to the generic
        // it copies, whose tags and enclosing scopes are the declaration's.
        for (auto scope = generic_of(id); valid(scope) && scope != file; scope = generic_of(symbol(scope).owner)) {
            if (has_tag(symbol(scope), TagId::Internal)) return true;
            if (symbol(scope).owner == scope) break;
        }
        return false;
    }

    // The generic declaration an instance copies, or the symbol itself.
    SymbolId generic_of(SymbolId id) const {
        if (const auto found = instance_of_.find(id); found != instance_of_.end() && found->second->generic != no_symbol)
            return found->second->generic;
        return id;
    }

    // A type that mentions a tagged declaration, in itself, in a type
    // argument, or in the signature of a function value's class.
    // Past the depth limit the answer is "hidden": the rule hides, so a type
    // it cannot decide is left out of the universe.
    bool tagged_type(const IrType& type, int depth = 0) const {
        if (depth > 64) return true;
        if (type.kind == TypeKind::Object || type.kind == TypeKind::Enum || type.kind == TypeKind::Record) {
            if (library_internal(type.symbol)) return true;
            if (const auto found = instance_of_.find(type.symbol); found != instance_of_.end() &&
                std::ranges::any_of(found->second->arguments,
                                    [&](const IrType& part) { return tagged_type(part, depth + 1); }))
                return true;
        }
        return std::ranges::any_of(type.arguments, [&](const IrType& part) { return tagged_type(part, depth + 1); });
    }

    // Whether a class reflection lists no constructor for can be allocated
    // without one, as source's `new D()` can (ConstructorChains): not when a
    // class up its chain has only constructors that take arguments.
    bool constructorless(SymbolId cls) const { return !chains_ || chains_->blocking(cls) == no_symbol; }

    // Whether reflection may reach a field, constructor or method.
    bool exported(SymbolId id) const { return symbol(id).exported && !library_internal(id); }


    IrType member_type(const IrType& owner, const IrType& member) const {
        if (!static_ || !valid(owner.symbol)) return member;
        return substitute_type(member, symbol(owner.symbol).generics, owner.arguments);
    }

    bool reflectable(const IrType& type) const {
        if (!concrete(type) || scope_bound(type) || hidden(type)) return false;
        switch (type.kind) {
        case TypeKind::Bool: case TypeKind::Integer: case TypeKind::Char: case TypeKind::Float:
        case TypeKind::String: case TypeKind::Array: case TypeKind::List: case TypeKind::Tuple:
            return std::ranges::all_of(type.arguments, [&](const IrType& part) { return reflectable(part); });
        case TypeKind::Enum: return valid(type.symbol) && (symbol(type.symbol).generics.empty() || static_);
        // A value record: an instance of a generic record is its own symbol.
        case TypeKind::Record: return valid(type.symbol) && (symbol(type.symbol).generics.empty() || static_);
        case TypeKind::Object:
            return valid(type.symbol) && !is_primitive_reference(type) && (symbol(type.symbol).generics.empty() || static_) &&
                   !symbol(type.symbol).name.starts_with('&');
        default: return false;
        }
    }

    int ordinal(const IrType& type) {
        if (static_) {
            const SpecializationLimits limits;
            std::size_t count = 0;
            const auto check = [&](auto&& self, const IrType& part, std::size_t depth) -> void {
                if (depth > limits.max_depth || ++count > limits.max_type_size)
                    throw Diagnostic(span_, "compile-time descriptor type limit exceeded").with_code("E1503");
                for (const auto& arg : part.arguments) self(self, arg, depth + 1);
            };
            check(check, type, 0);
        }
        if (type.kind == TypeKind::Any) return -1;
        if (!reflectable(type)) return -1;
        // A character's ordinal is not its tag: the table holds it, after
        // the fixed scalar ordinals, only when the program describes it.
        if (const auto tag = any_tag(type); tag && type.kind != TypeKind::Object && type.kind != TypeKind::Char)
            return static_cast<int>(*tag);
        if (type.kind == TypeKind::Object && valid(root_) && type.symbol == root_) return add(symbol(root_).type);
        return add(type);
    }

    int add(const IrType& type) {
        const auto key = type_identity(type);
        if (const auto found = index_.find(key); found != index_.end()) return found->second;
        const int result = static_cast<int>(types_.size());
        types_.push_back(type);
        index_.emplace(key, result);
        pending_.push_back(result);
        return result;
    }

    void setup_scalars() {
        types_.clear();
        index_.clear();
        // 0 is nil; 1 to 14 are the scalar and string tags of any.hpp.
        types_.push_back(void_type);
        constexpr const char* scalars[]{"bool", "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32",
                                        "uint64", "float16", "bfloat16", "float32", "float64", "string"};
        for (int tag = 1; tag <= 14; ++tag) {
            const std::string name = scalars[tag - 1];
            const auto kind = tag == 1 ? TypeKind::Bool : tag <= 9 ? TypeKind::Integer
                              : tag <= 13 ? TypeKind::Float : TypeKind::String;
            types_.push_back(IrType{kind, name, no_symbol, {}});
        }
    }

    void setup() {
        setup_scalars();
        // `class` is always described: a live object of a class outside the
        // universe answers as it, never as nil.
        if (valid(root_)) ordinal(symbol(root_).type);
        for (auto& body : program_.bodies) collect_allocations(body.instructions);
        for (const auto& constant : program_.static_constants) collect_allocations({constant.value});
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            if (symbol(id).kind == SymbolKind::Class && program_class(id) && allocated_.contains(id))
                ordinal(symbol(id).type);
        }
    }

    std::vector<SymbolId> children(SymbolId owner, SymbolKind kind) const {
        std::vector<SymbolId> result;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id)
            if (symbol(id).owner == owner && symbol(id).kind == kind) result.push_back(id);
        return result;
    }

    std::vector<SymbolId> variants(SymbolId enumeration) const { return children(enumeration, SymbolKind::Variant); }

    // A UniquePointer has one owner; a field or method that reflection could
    // read, set, pass or return it through would copy it where the ownership
    // check cannot see (docs/lang/Neura0.3.1.md, UniquePointer).
    // An optional of one is hidden as the owner itself is, at any depth.
    bool holds_owner(const IrType& type) const { return holds_unique_owner(program_, type); }

    std::vector<Member> fields(SymbolId cls) const {
        // Pointer backing references and view coordinates are implementation
        // details and never enter descriptor-driven field or codec walkers.
        if (pointer_class(program_, cls) != PointerKind::None) return {};
        std::vector<SymbolId> chain;
        for (auto scope = cls; valid(scope) && scope != root_ && chain.size() < 256; scope = symbol(scope).base)
            chain.push_back(scope);
        std::vector<Member> result;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            for (const auto id : children(*it, SymbolKind::Field)) {
                const auto& item = symbol(id);
                if (item.name.starts_with('$') || holds_owner(item.type)) continue;
                Member member;
                member.symbol = id;
                member.name = item.name;
                member.type = item.type;
                member.exported = exported(id);
                member.constant = item.constant;
                if (const auto* last = find_attribute(item, AttributeId::BindingLast)) {
                    (void)last;
                    member.last = true;
                }
                if (const auto* get = find_attribute(item, AttributeId::AccessorGet)) member.getter = get->value.symbol;
                if (const auto* set = find_attribute(item, AttributeId::AccessorSet)) member.setter = set->value.symbol;
                result.push_back(std::move(member));
            }
        }
        return result;
    }

    bool record(SymbolId cls) const { return has_attribute(symbol(cls), AttributeId::ClassRecord); }

    // A value record type (docs/lang/Types.md, Records). Before records are
    // erased, reflection reaches one as a class is reached: its components
    // are its fields, its generated constructor builds it and its methods
    // take it as their receiver. Its values are copies held in a compiler
    // box, so nothing reflection does can change the program's record.
    bool value_record(const IrType& type) const { return type.kind == TypeKind::Record && valid(type.symbol); }

    // A class or a value record: a type with fields, constructors and methods.
    bool composite(const IrType& type) const {
        if (value_record(type)) return true;
        return type.kind == TypeKind::Object && valid(type.symbol) && symbol(type.symbol).kind == SymbolKind::Class &&
               type.symbol != root_ && !symbol(type.symbol).name.starts_with("$signature");
    }

    std::vector<SymbolId> constructors(SymbolId cls) const {
        std::vector<SymbolId> result;
        // Reflection neither makes an owner nor passes one to a constructor.
        if (pointer_class(program_, cls) == PointerKind::Unique) return result;
        for (const auto id : children(cls, SymbolKind::Function))
            if (symbol(id).name == "init" && symbol(id).generics.empty() &&
                std::ranges::none_of(symbol(id).parameters, [&](SymbolId parameter) {
                    return valid(parameter) && holds_owner(symbol(parameter).type);
                }))
                result.push_back(id);
        return result;
    }

    bool abstract(SymbolId cls) const {
        for (auto scope = cls; valid(scope) && scope != root_; scope = symbol(scope).base)
            for (const auto id : children(scope, SymbolKind::Function))
                if (!symbol(id).has_body && symbol(id).name != "init" && symbol(id).name != "deinit") {
                    // An override further down supplies the body.
                    bool supplied = false;
                    for (auto lower = cls; valid(lower) && lower != scope; lower = symbol(lower).base)
                        for (const auto other : children(lower, SymbolKind::Function))
                            if (symbol(other).name == symbol(id).name && symbol(other).has_body &&
                                may_select(program_, id, other))
                                supplied = true;
                    if (!supplied) return true;
                }
        return false;
    }

    // A method as its source names it: an overload alternative by the name of
    // its group, not the numbered name lowering gives it. No `$` name leaves
    // the compiler toward reflection data.
    std::string written(SymbolId method) const {
        const auto& item = symbol(method);
        return valid(item.overload_group) ? symbol(item.overload_group).name : item.name;
    }

    // Whether two methods take the same parameter types and give the same result type.
    bool same_signature(SymbolId first, SymbolId second) const {
        const auto& a = symbol(first);
        const auto& b = symbol(second);
        if (a.parameters.size() != b.parameters.size() || !(a.type == b.type)) return false;
        for (std::size_t i = 0; i < a.parameters.size(); ++i)
            if (!(symbol(a.parameters[i]).type == symbol(b.parameters[i]).type)) return false;
        return true;
    }

    // Instance methods visible on a class or interface: the most-derived
    // declaration of each name, base methods after the type's own.
    std::vector<SymbolId> methods(SymbolId type) const {
        std::vector<SymbolId> result;
        std::map<std::string, std::vector<SymbolId>> seen;
        const auto take = [&](SymbolId scope) {
            for (const auto id : children(scope, SymbolKind::Function)) {
                const auto& item = symbol(id);
                if (item.name == "init" || item.name == "deinit" || item.name.starts_with('$') ||
                    item.name.find('<') != std::string::npos || !item.generics.empty())
                    continue;
                if (holds_owner(item.type) ||
                    std::ranges::any_of(item.parameters, [&](SymbolId parameter) {
                        return valid(parameter) && holds_owner(symbol(parameter).type);
                    }))
                    continue;
                const auto pointer = pointer_class(program_, scope);
                // A UniquePointer's move and borrows are checked by the
                // compiler, which cannot see a reflective call: reflection
                // shows only its to_string. (A Variant cannot hold an owner
                // either, E0466, so none of them could be invoked.)
                if (pointer == PointerKind::Unique && item.name != "to_string") continue;
                if ((pointer == PointerKind::Const && item.name == "read") ||
                    (pointer == PointerKind::Mutable && item.name == "as_const") ||
                    (pointer == PointerKind::Locked && item.name == "read")) {
                    const auto* value = pointer_value_type(program_, scope);
                    if (!value || mutable_part(program_, *value)) continue;
                }
                // A member further down the chain hides one of a base only
                // when a call of the base's could run it (dispatch.hpp): a
                // private member and its namesakes are listed apart.
                auto& taken = seen[written(id)];
                // The alternatives of a group share a written name and are told apart by their signatures, so a
                // member hides only one of its own written name and signature (an override, or a conversion
                // that a subclass redeclares for the same result).
                if (std::ranges::none_of(taken, [&](SymbolId other) {
                        return may_select(program_, id, other) && same_signature(id, other);
                    })) {
                    taken.push_back(id);
                    result.push_back(id);
                }
            }
        };
        if (valid(type) && symbol(type).kind == SymbolKind::Interface) {
            // An interface's own methods, then those of the interfaces it extends.
            std::vector<SymbolId> pending{type};
            std::set<SymbolId> visited;
            while (!pending.empty()) {
                const auto scope = pending.front();
                pending.erase(pending.begin());
                if (!valid(scope) || !visited.insert(scope).second) continue;
                take(scope);
                for (const auto& face : symbol(scope).interfaces) pending.push_back(face.symbol);
            }
            return result;
        }
        for (auto scope = type; valid(scope) && scope != root_ && seen.size() < 4096; scope = symbol(scope).base)
            take(scope);
        return result;
    }

    // ---- proxies ---------------------------------------------------------

    std::map<int, SymbolId> proxies_;
    std::map<int, SymbolId> proxy_makers_;
    SymbolId dispatcher_ = no_symbol;
    SymbolId dispatcher_module_ = no_symbol;

    void find_dispatcher(const Span& span) {
        if (dispatcher_ != no_symbol) return;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
            const auto& item = symbol(id);
            if (item.kind != SymbolKind::Function || item.name != "proxy_dispatch" || !valid(item.owner)) continue;
            const auto file = source_file(program_, id);
            if (file != no_symbol && symbol(file).library_path == "std/reflect/internal/model.nra") {
                dispatcher_ = id;
                dispatcher_module_ = item.owner;
            }
        }
        if (dispatcher_ == no_symbol)
            throw Diagnostic(span, "proxies need Std.Reflect.Internal.Model.proxy_dispatch").with_code("E0899");
    }

    void make_proxy(int k, const Span& site) {
        if (proxies_.contains(k)) return;
        const auto& face = types_[k];
        if (const auto problem = reflection_proxy_problem(program_, face))
            throw Diagnostic(site, "this interface cannot be proxied").with_code("E1300")
                .label(*problem).help("proxy an interface whose requirements are non-generic instance methods");
        find_dispatcher(site);
        IrSymbol proxy{};
        proxy.kind = SymbolKind::Class;
        proxy.name = "$reflect_proxy" + std::to_string(k);
        proxy.span = span_;
        proxy.owner = module_;
        proxy.base = root_;
        proxy.interfaces.push_back(face);
        const auto id = add_symbol(std::move(proxy));
        symbol(id).type = {TypeKind::Object, symbol(id).name, id, {}};
        IrSymbol handler{};
        handler.kind = SymbolKind::Field;
        handler.name = "handler";
        handler.span = span_;
        handler.owner = id;
        handler.type = symbol(root_).type;
        const auto handler_field = add_symbol(std::move(handler));
        proxies_[k] = id;
        const auto all = methods(face.symbol);
        for (std::size_t m = 0; m < all.size(); ++m) {
            const auto required = all[m];
            std::vector<std::pair<std::string, IrType>> parameters;
            for (const auto parameter : symbol(required).parameters)
                parameters.emplace_back(symbol(parameter).name, symbol(parameter).type);
            auto method = function(written(required), symbol(required).type, parameters);
            symbol(method.id).owner = id;
            symbol(method.id).exported = true;
            symbol(method.id).overrides = required;
            bool usable_all = true;
            for (const auto& [name, type] : parameters) usable_all = usable_all && usable(type);
            const auto result = symbol(required).type;
            usable_all = usable_all && (result.kind == TypeKind::Void || usable(result));
            if (!usable_all) {
                method.body.push_back(trap("reflection: " + describe(face).name + "." + written(required) +
                                           " cannot be called through a proxy"));
                finish(method);
                continue;
            }
            const auto arguments = local(method.id, "$arguments", any_array_type);
            method.body.push_back(initialize(arguments, make(IrOp::Collection, span_, any_array_type)));
            for (std::size_t i = 0; i < parameters.size(); ++i) {
                auto append = with(make(IrOp::Append, span_),
                                   {load(arguments), pack(load(method.parameters[i]), parameters[i].second, method.id)});
                method.body.push_back(with(make(IrOp::Discard, span_), {std::move(append)}));
            }
            auto receiver = make(IrOp::Receiver, span_, symbol(id).type);
            receiver.symbol = id;
            // proxy_dispatch gives an any?, absent for nil.
            const auto given = symbol(dispatcher_).type;
            auto call = make(IrOp::VirtualCall, span_, given);
            call.symbol = dispatcher_;
            auto qualifier = make(IrOp::Reference, span_, symbol(dispatcher_module_).type);
            qualifier.symbol = dispatcher_module_;
            call.operands.push_back(std::move(qualifier));
            call.operands.push_back(field(std::move(receiver), handler_field));
            call.operands.push_back(integer(k));
            call.operands.push_back(integer(static_cast<std::int64_t>(m)));
            call.operands.push_back(load(arguments));
            if (result.kind == TypeKind::Void) {
                method.body.push_back(with(make(IrOp::Discard, span_), {std::move(call)}));
                method.body.push_back(make(IrOp::Return, span_));
            } else if (result.kind == TypeKind::Any) {
                method.body.push_back(ret(optional_any(given) ? call_function(present_any(given), {std::move(call)})
                                                              : std::move(call)));
            } else if (optional_any(result) && optional_any(given)) {
                method.body.push_back(ret(std::move(call)));
            } else {
                if (optional_any(given)) call = lower_any(std::move(call));
                method.body.push_back(ret(call_function(unpacker(ord_or_any(result)), {std::move(call)})));
            }
            finish(method);
        }
        // The function that makes one proxy around a handler.
        auto maker = function("$reflect_proxy_new" + std::to_string(k), face, {{"handler", symbol(root_).type}});
        const auto made = local(maker.id, "$proxy", symbol(id).type);
        maker.body.push_back(initialize(made, make(IrOp::Allocate, span_, symbol(id).type)));
        maker.body.push_back(store(field(load(made), handler_field), load(maker.parameters[0])));
        maker.body.push_back(ret(load(made)));
        proxy_makers_[k] = maker.id;
        finish(maker);
    }

    Policy policy(SymbolId cls) const {
        if (!valid(cls) || symbol(cls).kind != SymbolKind::Class) return Policy::Full;
        const auto marked = [&](SymbolId marker) {
            if (!valid(marker)) return false;
            for (auto scope = cls; valid(scope); scope = symbol(scope).base)
                for (const auto& face : symbol(scope).interfaces)
                    if (face.symbol == marker) return true;
            return false;
        };
        const bool strip = marked(strip_);
        const bool layout = marked(layout_);
        if (strip && layout)
            throw Diagnostic(symbol(cls).span, "a class keeps one reflection policy").with_code("E1302")
                .label("implements both ReflectPolicy.Strip and ReflectPolicy.Layout").help("keep one marker");
        return strip ? Policy::Strip : layout ? Policy::Layout : Policy::Full;
    }

    std::map<SymbolId, Policy> policies_;
    Policy policy_of(const IrType& type) {
        if ((type.kind != TypeKind::Object && !value_record(type)) || !valid(type.symbol)) return Policy::Full;
        const auto found = policies_.find(type.symbol);
        if (found != policies_.end()) return found->second;
        return policies_[type.symbol] = policy(type.symbol);
    }

    bool invocable(SymbolId method) {
        const auto& item = symbol(method);
        if (!item.generics.empty() || item.variadic != VariadicKind::None) return false;
        // A `mut` method borrows its receiver's place, and a reflected record
        // is a copy with no place of the program's.
        if (has_attribute(item, AttributeId::FunctionMut)) return false;
        for (const auto parameter : item.parameters)
            if (!usable(symbol(parameter).type)) return false;
        return item.type.kind == TypeKind::Void || usable(item.type);
    }

    void close() {
        while (!pending_.empty()) {
            const int at = pending_.front();
            pending_.pop_front();
            const auto type = types_[at];
            if (static_ && types_.size() > 4096)
                throw Diagnostic(span_, "compile-time descriptor limit exceeded").with_code("E1503");
            for (const auto& argument : type.arguments) ordinal(argument);
            if (type.kind == TypeKind::Enum && valid(type.symbol)) {
                for (const auto variant : variants(type.symbol))
                    for (const auto& payload : symbol(variant).payload_types) ordinal(member_type(type, payload));
            }
            if ((type.kind == TypeKind::Object || value_record(type)) && valid(type.symbol)) {
                const auto id = type.symbol;
                if (symbol(id).name.starts_with("$signature")) continue;
                // Up to the first base in the universe, past library-internal
                // ones, which the descriptor skips.
                for (auto above = symbol(id).base; valid(above) && above != root_; above = symbol(above).base)
                    if (ordinal(symbol(above).type) >= 0) break;
                for (const auto& face : symbol(id).interfaces) ordinal(member_type(type, face));
                if (policy_of(type) == Policy::Strip) continue;
                for (const auto& field : fields(id)) ordinal(member_type(type, field.type));
                for (const auto init : constructors(id))
                    for (const auto parameter : symbol(init).parameters) ordinal(member_type(type, symbol(parameter).type));
                if (policy_of(type) == Policy::Full)
                    for (const auto method : methods(id)) {
                        for (const auto parameter : symbol(method).parameters) ordinal(member_type(type, symbol(parameter).type));
                        ordinal(member_type(type, symbol(method).type));
                    }
            }
        }
    }

    // Arrays live in their region (Storage030.md), so a box on the heap cannot
    // hold one, nor anything that contains one.
    static bool region_value(const IrType& type) {
        return type.kind == TypeKind::Array || std::ranges::any_of(type.arguments, region_value);
    }

    // Whether dynamic code can hold a value of `type`: an any, or a type of the
    // universe that is held directly or has a box.
    bool usable(const IrType& type) const {
        // A function value is never held (E0492): its fields read as
        // "not dynamic", and calls that take or give one are not invocable.
        if (function_type(type)) return false;
        const auto k = ord_or_any(type);
        if (k == -2) return true;
        if (k < 0) return false;
        return !boxed(type) || boxes_.contains(k) || (static_ && !region_value(type));
    }

    // A function type: an object of a `$signature` class (Kind::Function).
    // Specialization makes one such layout class per callable type and names
    // it `$signature<n>`; the set it checks with (`function_layout`) is its
    // own and is not in the IR, so this pass, like the converter, type_of and
    // purity, tests the name, which no source declaration can have (`$` is
    // not an identifier character). A hand-edited `.nir` that gives an
    // ordinary class such a name makes only reflection treat it as a
    // function: its fields of that type are not dynamic and a dynamic read
    // of one traps, while direct use, `equals` included, is unchanged.
    bool function_type(const IrType& type) const {
        return type.kind == TypeKind::Object && valid(type.symbol) &&
               symbol(type.symbol).name.starts_with("$signature");
    }

    // Whether a dynamic read of a field or element of `type` has an arm: a
    // usable type, or a function type, whose read traps naming it (pack).
    bool readable(const IrType& type) const { return usable(type) || function_type(type); }

    bool boxed(const IrType& type) const {
        if (type.kind == TypeKind::Object) return false;
        return !any_tag(type).has_value();
    }

    void make_boxes() {
        for (int k = 15; k < static_cast<int>(types_.size()); ++k) {
            if (!boxed(types_[k]) || region_value(types_[k])) continue;
            IrSymbol box{};
            box.kind = SymbolKind::Class;
            box.name = "$reflect_box" + std::to_string(k);
            box.span = span_;
            box.owner = module_;
            box.base = root_;
            const auto id = add_symbol(std::move(box));
            symbol(id).type = {TypeKind::Object, symbol(id).name, id, {}};
            IrSymbol field{};
            field.kind = SymbolKind::Field;
            field.name = "value";
            field.span = span_;
            field.owner = id;
            field.type = types_[k];
            field.exported = true;
            const auto field_id = add_symbol(std::move(field));
            boxes_[k] = id;
            box_ordinal_[id] = k;
            box_field_[k] = field_id;
        }
    }

    SymbolId add_symbol(IrSymbol item) {
        program_.symbols.push_back(std::move(item));
        return program_.symbols.size() - 1;
    }

    // ---- names, as typeof spells them -----------------------------------

    struct Parts {
        Kind kind = Kind::Other;
        std::string name;
        std::string qualified;
    };

    std::string qualified(SymbolId id) const {
        std::string name = symbol(id).name;
        for (auto owner = symbol(id).owner; valid(owner) && symbol(owner).kind != SymbolKind::File;
             owner = symbol(owner).owner) {
            if (!is_static_scope(symbol(owner))) name = symbol(owner).name + "." + name;
        }
        return name;
    }

    // The instance record of a generic instance symbol, if it is one.
    const IrInstance* instance_of(SymbolId id) const {
        for (const auto& instance : program_.instances)
            if (instance.instance == id) return &instance;
        return nullptr;
    }

    Parts describe(const IrType& type) const {
        if (static_ && valid(type.symbol) && !type.arguments.empty() &&
            !symbol(type.symbol).generics.empty()) {
            if (type.kind == TypeKind::Enum && library_optional_payload(program_, type.symbol)) {
                const auto inner = describe(type.arguments.front());
                return {Kind::Enum, inner.name + "?", inner.qualified + "?"};
            }
            auto bare = type;
            bare.arguments.clear();
            auto result = describe(bare);
            std::string suffix = "<";
            for (std::size_t i = 0; i < type.arguments.size(); ++i)
                suffix += (i ? ", " : "") + describe(type.arguments[i]).name;
            result.name += suffix + ">";
            result.qualified += suffix + ">";
            return result;
        }
        switch (type.kind) {
        case TypeKind::Bool: return {Kind::Bool, "bool", "bool"};
        case TypeKind::Integer: return {Kind::Integer, type.name, type.name};
        case TypeKind::Char: return {Kind::Char, "char", "char"};
        case TypeKind::Float: return {Kind::Float, type.name, type.name};
        case TypeKind::String: return {Kind::String, "string", "string"};
        case TypeKind::Any: return {Kind::Any, "any", "any"};
        case TypeKind::Void: return {Kind::Nil, "nil", "nil"};
        case TypeKind::Array:
        case TypeKind::List: {
            // `T[]` and `List<T>`, as the source writes them.
            const auto element = type.arguments.empty() ? Parts{} : describe(type.arguments.front());
            if (type.kind == TypeKind::Array) {
                const auto suffix = "[" + type.name + "]";
                return {Kind::Array, element.name + suffix, element.qualified + suffix};
            }
            return {Kind::List, "List<" + element.name + ">", "List<" + element.qualified + ">"};
        }
        case TypeKind::Table: {
            // As type_of.cpp names it: `table<K, V>`.
            const auto key = describe(type.arguments.front());
            const auto value = describe(type.arguments.back());
            return {Kind::Other, "table<" + key.name + ", " + value.name + ">",
                    "table<" + key.qualified + ", " + value.qualified + ">"};
        }
        case TypeKind::Tuple: {
            // As the source spells it: `(A, B)`, and `(A,)` for one element.
            Parts parts{Kind::Tuple, "(", "("};
            for (std::size_t i = 0; i < type.arguments.size(); ++i) {
                const auto element = describe(type.arguments[i]);
                parts.name += (i ? ", " : "") + element.name;
                parts.qualified += (i ? ", " : "") + element.qualified;
            }
            const auto close = type.arguments.size() == 1 ? ",)" : ")";
            parts.name += close;
            parts.qualified += close;
            return parts;
        }
        case TypeKind::Enum:
            if (!valid(type.symbol)) return {Kind::Enum, type.name, type.name};
            // The library optional is named as it is written, `T?`, and keeps
            // the enum kind it has always had.
            if (const auto payload = library_optional_payload(program_, type.symbol)) {
                const auto inner = describe(*payload);
                return {Kind::Enum, inner.name + "?", inner.qualified + "?"};
            }
            return {Kind::Enum, symbol(type.symbol).name, qualified(type.symbol)};
        case TypeKind::Object: {
            if (!valid(type.symbol)) return {Kind::Other, type.name, type.name};
            const auto& item = symbol(type.symbol);
            if (type.symbol == root_) return {Kind::Class, "class", "class"};
            if (item.name.starts_with("$signature")) return {Kind::Function, type.name, type.name};
            if (item.kind == SymbolKind::Interface) return {Kind::Interface, item.name, qualified(type.symbol)};
            return {record(type.symbol) ? Kind::Record : Kind::Class, item.name, qualified(type.symbol)};
        }
        case TypeKind::Record:
            if (!valid(type.symbol)) return {Kind::Record, type.name, type.name};
            return {Kind::Record, symbol(type.symbol).name, qualified(type.symbol)};
        default: return {Kind::Other, type.name, type.name};
        }
    }

    std::string identity(const IrType& type) const {
        const auto parts = describe(type);
        std::string result = std::to_string(static_cast<int>(parts.kind)) + ":" + parts.qualified;
        SymbolId declared = type.kind == TypeKind::Object || type.kind == TypeKind::Enum || type.kind == TypeKind::Record
                                ? type.symbol : no_symbol;
        if (valid(declared)) {
            const auto file = source_file(program_, declared);
            if (file != no_symbol) {
                const auto& item = symbol(file);
                std::string name = item.library_path.empty() ? item.name : "std/" + item.library_path;
                if (item.library_path.empty()) {
                    // Only the file's own name: the directory is not part of
                    // the program's identity.
                    const auto slash = name.find_last_of("/\\");
                    if (slash != std::string::npos) name = name.substr(slash + 1);
                }
                result += "@" + name;
            }
        }
        return result;
    }

    // ---- descriptors -----------------------------------------------------

    std::string tags(const IrSymbol& item) const {
        std::string result;
        for (const auto* tag : find_attributes(item, AttributeId::Tag)) {
            const auto& value = tag->value;
            if (value.kind != AttributeValueKind::List || value.items.size() < 3) continue;
            result += "@\t" + escape(value.items[1].text);
            if (value.items[2].kind == AttributeValueKind::List) {
                for (const auto& argument : value.items[2].items) {
                    if (argument.kind != AttributeValueKind::List || argument.items.size() < 2) continue;
                    result += "\t" + escape(argument.items[0].text) + "=" + escape(attribute_text_of(argument.items[1]));
                }
            }
            result += "\n";
        }
        return result;
    }

    std::string attribute_text_of(const IrAttributeValue& value) const {
        switch (value.kind) {
        case AttributeValueKind::Bool: return value.integer ? "true" : "false";
        case AttributeValueKind::Signed: return std::to_string(static_cast<std::int64_t>(value.integer));
        case AttributeValueKind::Unsigned: return std::to_string(value.integer);
        case AttributeValueKind::Text: return value.text;
        case AttributeValueKind::Symbol: return valid(value.symbol) ? qualified(value.symbol) : "";
        case AttributeValueKind::Type: return describe(value.type).name;
        case AttributeValueKind::Span: return "";
        case AttributeValueKind::List: {
            std::string result = "[";
            for (std::size_t i = 0; i < value.items.size(); ++i)
                result += (i ? ", " : "") + attribute_text_of(value.items[i]);
            return result + "]";
        }
        }
        return "";
    }

    int ord_or_any(const IrType& type) const {
        if (type.kind == TypeKind::Any) return -2;
        if (type.kind == TypeKind::Void) return 0;
        if (const auto tag = any_tag(type); tag && type.kind != TypeKind::Object && type.kind != TypeKind::Char)
            return static_cast<int>(*tag);
        const auto found = index_.find(type_identity(type));
        return found == index_.end() ? -1 : found->second;
    }

    // The constant that a call leaving `parameter` out passes (docs/design/
    // Calls030.md, Constant defaults), as Lowering::default_value makes it, or
    // nothing when it has none: a nil default is no default, and the default
    // of an optional parameter other than its `nil` is lifted.
    std::optional<IrNode> parameter_default(SymbolId parameter) const {
        const auto& item = symbol(parameter);
        const IrType type = item.type;
        const auto payload = type.kind == TypeKind::Enum && valid(type.symbol)
                                 ? library_optional_payload(program_, type.symbol) : std::nullopt;
        const auto lift = [&](IrNode value) {
            const auto some = variants(type.symbol).at(1);
            auto result = variant_value(type, some);
            result.op = IrOp::EnumConstruct;
            result.operands.push_back(std::move(value));
            return result;
        };
        if (const auto* variant = find_attribute(item, AttributeId::ParameterDefaultVariant)) {
            const auto id = variant->value.symbol;
            if (!valid(id)) return std::nullopt;
            const bool lifted = payload && symbol(id).owner != type.symbol;
            auto result = variant_value(lifted ? *payload : type, id);
            if (has_enum_payload(program_, symbol(id).owner)) result.op = IrOp::EnumConstruct;
            return lifted ? lift(std::move(result)) : result;
        }
        const auto* recorded = literal_parameter_default(program_, parameter);
        if (!recorded || has_nil_parameter_default(program_, parameter) || recorded->items.size() != 2 ||
            recorded->items[0].integer > 4)
            return std::nullopt;
        const auto& at = payload ? *payload : type;
        const auto& literal = recorded->items[1];
        IrNode result;
        switch (recorded->items[0].integer) {
        case 0:
            result = make(IrOp::Boolean, span_, at);
            result.text = literal.integer != 0 ? "true" : "false";
            break;
        case 1:
        case 2:
            result = make(IrOp::Integer, span_, at);
            result.text = recorded->items[0].integer == 1 ? std::to_string(attribute_signed_value(literal))
                                                          : std::to_string(literal.integer);
            break;
        case 3: {
            const auto format = float_format(at);
            if (!format) return std::nullopt;
            result = make(IrOp::Float, span_, at);
            result.text = float_literal_text(literal.integer, *format);
            break;
        }
        default:
            result = make(IrOp::String, span_, at);
            result.text = literal.text;
            break;
        }
        return payload ? lift(std::move(result)) : result;
    }

    std::string params(SymbolId function, const IrType& type) const {
        std::string result;
        for (const auto parameter : symbol(function).parameters) {
            // Flag d: a call may leave it out, and gets its constant default (default_argument).
            result += "P\t" + escape(symbol(parameter).name) + "\t" + std::to_string(ord_or_any(member_type(type, symbol(parameter).type))) +
                      "\t" + (parameter_default(parameter) ? "d" : "") + "\n" + tags(symbol(parameter));
        }
        return result;
    }

    std::string descriptor(int k, ValueLayouts& layouts) {
        const auto& type = types_[k];
        const auto parts = describe(type);
        const auto [words, form, plain, bits] = k == 0 ? DescriptorLayout{} : layout_of(type, layouts, span_);
        const auto pol = policy_of(type);
        std::string result = "T\t" + std::to_string(static_cast<int>(parts.kind)) + "\t" + escape(parts.name) + "\t" +
                             escape(parts.qualified) + "\t" + escape(identity(type)) + "\t" + std::to_string(words) +
                             "\t" + form + "\t" + (plain ? "1" : "0") + "\t" + bits + "\t" +
                             (pol == Policy::Strip ? "strip" : pol == Policy::Layout ? "layout" : "full");
        int base = 0;
        std::string origin;
        if ((type.kind == TypeKind::Object || value_record(type)) && valid(type.symbol)) {
            const auto& item = symbol(type.symbol);
            // The nearest base in the universe: a library-internal base is
            // skipped, as if the class derived from the next one up.
            for (auto above = item.base; valid(above) && above != root_ && base <= 0; above = symbol(above).base)
                base = std::max(0, ord_or_any(symbol(above).type));
            // An anonymous record is no generic instance to the program
            // (Types.md, Anonymous records): its text names its fields.
            const auto open = item.name.starts_with(anonymous_record_prefix) ? std::string::npos : item.name.find('<');
            if (open != std::string::npos) origin = item.name.substr(0, open);
        }
        if (type.kind == TypeKind::Enum && valid(type.symbol)) {
            const auto open = symbol(type.symbol).name.find('<');
            if (open != std::string::npos) origin = symbol(type.symbol).name.substr(0, open);
        }
        // Whether the type is `T?`, the standard library's optional: the
        // compiler's own fact (describe names it `T?` on the same test), so a
        // program's enum of the same name and shape is never taken for it.
        const bool optional =
            type.kind == TypeKind::Enum && valid(type.symbol) && library_optional_payload(program_, type.symbol);
        const bool generic = static_ && valid(type.symbol) && !symbol(type.symbol).generics.empty();
        if (generic) origin = symbol(type.symbol).name;
        result += "\t" + std::to_string(base) + "\t" + escape(origin) + "\t" + (optional ? "o" : "-") + "\n";
        if (type.kind == TypeKind::Object || type.kind == TypeKind::Enum || value_record(type)) {
            // A type's own tags are kept under every policy: the codec reads #Sensitive
            // and #SerialName from them.
            if (valid(type.symbol)) result += tags(symbol(type.symbol));
        }
        const auto* instance = origin.empty() ? nullptr : instance_of(type.symbol);
        if (generic) {
            for (const auto& arg : type.arguments) result += "G\t" + escape(describe(arg).name) + "\n";
        } else if (instance) {
            // The written type arguments of a generic instance, each named
            // as a descriptor names it, so that an optional is `T?`.
            for (const auto& argument : instance->arguments)
                result += "G\t" + escape(describe(argument).name) + "\n";
        } else if (!origin.empty()) {
            // The written type arguments of a generic instance.
            const auto& name = symbol(type.symbol).name;
            const auto inner = name.substr(origin.size() + 1, name.size() - origin.size() - 2);
            int depth = 0;
            std::string current;
            for (const char c : inner) {
                if (c == '<' || c == '[' || c == '(') ++depth;
                if (c == '>' || c == ']' || c == ')') --depth;
                if (c == ',' && depth == 0) {
                    result += "G\t" + escape(current) + "\n";
                    current.clear();
                    continue;
                }
                if (!(c == ' ' && current.empty())) current += c;
            }
            if (!current.empty()) result += "G\t" + escape(current) + "\n";
        }
        if (type.kind == TypeKind::Array || type.kind == TypeKind::List || type.kind == TypeKind::Tuple)
            for (const auto& argument : type.arguments) result += "E\t" + std::to_string(ord_or_any(argument)) + "\n";
        if (type.kind == TypeKind::Enum && valid(type.symbol)) {
            for (const auto variant : variants(type.symbol)) {
                const auto& item = symbol(variant);
                result += "V\t" + escape(item.name) + "\n" + tags(item);
                for (std::size_t i = 0; i < item.payload_types.size(); ++i) {
                    const auto name = i < item.payload_names.size() ? item.payload_names[i] : std::to_string(i);
                    result += "P\t" + escape(name) + "\t" + std::to_string(ord_or_any(member_type(type, item.payload_types[i]))) + "\n";
                }
            }
        }
        if ((type.kind == TypeKind::Object || value_record(type)) && valid(type.symbol)) {
            const auto id = type.symbol;
            for (const auto& face : symbol(id).interfaces)
                if (const auto at = ord_or_any(member_type(type, face)); at >= 0) result += "I\t" + std::to_string(at) + "\n";
            if (pol != Policy::Strip && !symbol(id).name.starts_with("$signature")) {
                for (const auto& field : fields(id)) {
                    std::string flags;
                    if (field.exported) flags += 'e';
                    if (field.constant) flags += 'c';
                    if (field.last) flags += 'l';
                    if (field.getter != no_symbol) flags += 'g';
                    if (field.setter != no_symbol) flags += 's';
                    // The dynamic layer can read and write it (an any, or a type it can hold).
                    if (usable(member_type(type, field.type))) flags += 'd';
                    // It has a value at its declaration: a field initializer or a header component's default.
                    if (const auto* declared = find_attribute(symbol(field.symbol), AttributeId::FieldDefault)) {
                        flags += 'i';
                        // That value is not nil (field.default's bool; true in a file before 0.3.1).
                        if (declared->value.integer != 0) flags += 'n';
                    }
                    result += "F\t" + escape(field.name) + "\t" + std::to_string(ord_or_any(member_type(type, field.type))) + "\t" + flags +
                              "\n" + tags(symbol(field.symbol));
                }
                if (symbol(id).kind == SymbolKind::Class && !abstract(id)) {
                    const auto inits = constructors(id);
                    for (std::size_t j = 0; j < inits.size(); ++j)
                        result += "C\t" + std::to_string(j) + "\t" + (exported(inits[j]) ? "e" : "") + "\n" +
                                  params(inits[j], type);
                    if (inits.empty()) result += std::string("C\t0\t") + (constructorless(id) ? "e" : "") + "\n";
                }
                if (pol == Policy::Full) {
                    for (const auto method : methods(id)) {
                        const auto& item = symbol(method);
                        std::string flags;
                        if (exported(method)) flags += 'e';
                        if (exported(method) && invocable(method)) flags += 'v';
                        result += "M\t" + escape(written(method)) + "\t" + std::to_string(ord_or_any(member_type(type, item.type))) + "\t" +
                                  flags + "\n" + tags(item) + params(method, type);
                    }
                }
            }
        }
        return result;
    }

    // ---- building blocks -------------------------------------------------

    IrNode integer(std::int64_t value, const IrType& type = int_type) const {
        auto result = make(IrOp::Integer, span_, type);
        result.text = std::to_string(value);
        return result;
    }

    IrNode text(const std::string& value) const {
        auto result = make(IrOp::String, span_, text_type);
        result.text = value;
        return result;
    }

    IrNode load(SymbolId id) const {
        auto result = make(IrOp::Load, span_, symbol(id).type);
        result.symbol = id;
        return result;
    }

    IrNode binary(const std::string& op, IrNode a, IrNode b, const IrType& type = bool_type) const {
        auto result = make(IrOp::Binary, span_, type);
        result.text = op;
        result.operands.push_back(std::move(a));
        result.operands.push_back(std::move(b));
        return result;
    }

    IrNode trap(const std::string& message) const { return with(make(IrOp::TrapMessage, span_), {text(message)}); }

    IrNode ret(IrNode value) const { return with(make(IrOp::Return, span_), {std::move(value)}); }

    IrNode branch(IrNode condition, std::vector<IrNode> body, std::vector<IrNode> otherwise = {}) const {
        auto result = with(make(IrOp::Branch, span_), {std::move(condition)});
        result.body = std::move(body);
        result.alternative = std::move(otherwise);
        return result;
    }

    IrNode store(IrNode destination, IrNode value) const {
        return with(make(IrOp::Store, span_), {std::move(destination), std::move(value)});
    }

    IrNode field(IrNode object, SymbolId id) const {
        auto result = make(IrOp::Field, span_, symbol(id).type);
        result.symbol = id;
        result.operands.push_back(std::move(object));
        return result;
    }

    IrNode module_reference() const {
        auto result = make(IrOp::Reference, span_, symbol(module_).type);
        result.symbol = module_;
        return result;
    }

    IrNode call_function(SymbolId function, std::vector<IrNode> arguments) const {
        auto result = make(IrOp::VirtualCall, span_, symbol(function).type);
        result.symbol = function;
        result.operands.push_back(module_reference());
        for (auto& argument : arguments) result.operands.push_back(std::move(argument));
        return result;
    }

    IrNode class_is(IrNode value, const IrType& type) const {
        auto result = with(make(IrOp::ClassIs, span_, bool_type), {std::move(value)});
        result.type_arguments.push_back(type);
        return result;
    }

    IrNode class_cast(IrNode value, const IrType& type) const {
        return with(make(IrOp::ClassCast, span_, type), {std::move(value)});
    }

    IrNode any_tag_is(SymbolId local, std::uint32_t tag) const {
        auto read = with(make(IrOp::AnyTag, span_, uint32_type), {load(local)});
        return binary("==", std::move(read), integer(tag, uint32_type));
    }

    IrNode root_nil() const { return make(IrOp::Nil, span_, symbol(root_).type); }

    // A function being built: its symbol, its parameters and its statements.
    struct Builder {
        SymbolId id;
        std::vector<SymbolId> parameters;
        std::vector<IrNode> body;
    };

    Builder function(const std::string& name, const IrType& result,
                     const std::vector<std::pair<std::string, IrType>>& parameters) {
        IrSymbol item{};
        item.kind = SymbolKind::Function;
        item.name = name;
        item.span = span_;
        item.owner = module_;
        item.type = result;
        item.has_body = true;
        const auto id = add_symbol(std::move(item));
        Builder builder{id, {}, {}};
        for (const auto& [parameter_name, type] : parameters) {
            IrSymbol parameter{};
            parameter.kind = SymbolKind::Parameter;
            parameter.name = parameter_name;
            parameter.span = span_;
            parameter.owner = id;
            parameter.type = type;
            const auto parameter_id = add_symbol(std::move(parameter));
            symbol(id).parameters.push_back(parameter_id);
            builder.parameters.push_back(parameter_id);
        }
        return builder;
    }

    void finish(Builder& builder) { new_bodies_.push_back(IrBody{builder.id, std::move(builder.body)}); }

    void flush_bodies() {
        for (auto& body : new_bodies_) program_.bodies.push_back(std::move(body));
        new_bodies_.clear();
    }

    SymbolId local(SymbolId owner, const std::string& name, const IrType& type) {
        IrSymbol item{};
        item.kind = SymbolKind::Local;
        item.name = name;
        item.span = span_;
        item.owner = owner;
        item.type = type;
        item.constant = true;
        return add_symbol(std::move(item));
    }

    IrNode initialize(SymbolId local_id, IrNode value) const {
        auto result = with(make(IrOp::Initialize, span_), {std::move(value)});
        result.symbol = local_id;
        return result;
    }

    // The value `node` of `type` as an any: packed, or in a new box.
    IrNode pack(IrNode node, const IrType& type, SymbolId owner) {
        if (type.kind == TypeKind::Any) return node;
        if (function_type(type)) {
            // An any never holds a function value (E0492). A dynamic read of
            // a field, an element or a result of function type traps; the
            // program's own packing of one is refused when it is compiled.
            auto scoped = make(IrOp::ScopedValue, span_, any_type);
            scoped.body.push_back(with(make(IrOp::Discard, span_), {std::move(node)}));
            scoped.body.push_back(trap("reflection: a value of type " + describe(type).name +
                                       " cannot be held dynamically"));
            scoped.body.push_back(with(make(IrOp::AnyPack, span_, any_type), {root_nil()}));
            return scoped;
        }
        if (!boxed(type)) return with(make(IrOp::AnyPack, span_, any_type), {std::move(node)});
        const auto k = ord_or_any(type);
        if (k < 0 || !boxes_.contains(k))
            throw Diagnostic(node.span, "this type is not in the reflection universe").with_code("E1301");
        const auto box = boxes_.at(k);
        const auto held = local(owner, "$box", symbol(box).type);
        auto allocation = make(IrOp::Allocate, span_, symbol(box).type);
        auto scoped = make(IrOp::ScopedValue, span_, any_type);
        scoped.body.push_back(initialize(held, std::move(allocation)));
        scoped.body.push_back(store(field(load(held), box_field_.at(k)), std::move(node)));
        scoped.body.push_back(with(make(IrOp::AnyPack, span_, any_type), {load(held)}));
        return scoped;
    }

    // Statements that read the any in the constant local `source` as a value of
    // ordinal `k` and continue with `next` on it; a value of another type
    // runs `otherwise`. Nil passes as a class reference of any class type
    // only where `allow_nil` says so: a field or an argument of a class type
    // is never absent (Types.md, Optional types), so a write or a call by
    // reflection refuses nil there with the mismatch, and an optional
    // destination is an enum, which arrives boxed.
    std::vector<IrNode> unpack_then(SymbolId source, int k, SymbolId owner,
                                    const std::function<std::vector<IrNode>(IrNode)>& next,
                                    const std::vector<IrNode>& otherwise, bool allow_nil) {
        const auto& type = k < 0 ? any_type : types_[k];
        std::vector<IrNode> result;
        if (k == -2 || type.kind == TypeKind::Any) {
            auto body = next(load(source));
            for (auto& item : body) result.push_back(std::move(item));
            return result;
        }
        if (const auto none = absent_variant(type); none && boxed(type) && boxes_.contains(k)) {
            // An optional destination (Types.md, Optional types): its own
            // value in a box, its payload, which is lifted, or nil, an
            // absent any?, as its absence. Each case stores the value, and
            // `next` runs once, on whichever was admitted.
            const auto payload = *library_optional_payload(program_, type.symbol);
            const int p = ord_or_any(payload);
            const auto value = local(owner, "$value", type);
            symbol(value).constant = false;
            const auto admitted = local(owner, "$admitted", bool_type);
            symbol(admitted).constant = false;
            const auto truth = [&](bool flag) {
                auto made = make(IrOp::Boolean, span_, bool_type);
                made.text = flag ? "true" : "false";
                return made;
            };
            const auto take = [&](IrNode chosen) {
                return std::vector<IrNode>{store(load(value), std::move(chosen)), store(load(admitted), truth(true))};
            };
            result.push_back(initialize(value, enum_value(type, *none, {})));
            result.push_back(initialize(admitted, truth(false)));
            const auto object = local(owner, "$object", symbol(root_).type);
            const auto box = boxes_.at(k);
            const auto is_nil = [&] {
                auto test = with(make(IrOp::Unary, span_, bool_type), {class_is(load(object), symbol(root_).type)});
                test.text = "!";
                return test;
            };
            std::vector<IrNode> unboxed{branch(is_nil(), {store(load(admitted), truth(true))})};
            if (payload.kind == TypeKind::Object)
                unboxed = {branch(class_is(load(object), payload),
                                  take(enum_value(type, present_variant(type), {class_cast(load(object), payload)})),
                                  std::move(unboxed))};
            // A boxed payload, such as a record, arrives in its own box and
            // is lifted from it.
            if (p >= 0 && boxed(payload) && boxes_.contains(p)) {
                const auto inner = boxes_.at(p);
                unboxed = {branch(class_is(load(object), symbol(inner).type),
                                  take(enum_value(type, present_variant(type),
                                                  {field(class_cast(load(object), symbol(inner).type), box_field_.at(p))})),
                                  std::move(unboxed))};
            }
            std::vector<IrNode> reference;
            reference.push_back(initialize(object, with(make(IrOp::AnyUnpack, span_, symbol(root_).type), {load(source)})));
            reference.push_back(branch(class_is(load(object), symbol(box).type),
                                       take(field(class_cast(load(object), symbol(box).type), box_field_.at(k))),
                                       std::move(unboxed)));
            IrNode cases = branch(any_tag_is(source, 0), std::move(reference));
            // A `char?` takes a char from tag 15 (any.hpp), not from its
            // descriptor's ordinal.
            if ((p >= 1 && p <= 14) || payload.kind == TypeKind::Char)
                cases = branch(any_tag_is(source, payload.kind == TypeKind::Char ? any_char_tag
                                                                                  : static_cast<std::uint32_t>(p)),
                               take(enum_value(type, present_variant(type),
                                               {with(make(IrOp::AnyUnpack, span_, payload), {load(source)})})),
                               {std::move(cases)});
            result.push_back(std::move(cases));
            result.push_back(branch(load(admitted), next(load(value)), otherwise));
            return result;
        }
        if ((k >= 1 && k <= 14) || type.kind == TypeKind::Char) {
            const auto value = local(owner, "$value", type);
            std::vector<IrNode> body;
            body.push_back(initialize(value, with(make(IrOp::AnyUnpack, span_, type), {load(source)})));
            for (auto& item : next(load(value))) body.push_back(std::move(item));
            const auto tag = type.kind == TypeKind::Char ? any_char_tag : static_cast<std::uint32_t>(k);
            result.push_back(branch(any_tag_is(source, tag), std::move(body), otherwise));
            return result;
        }
        const auto object = local(owner, "$object", symbol(root_).type);
        std::vector<IrNode> inner;
        inner.push_back(initialize(object, with(make(IrOp::AnyUnpack, span_, symbol(root_).type), {load(source)})));
        if (boxed(type)) {
            const auto box = boxes_.at(k);
            std::vector<IrNode> found;
            auto content = field(class_cast(load(object), symbol(box).type), box_field_.at(k));
            const auto value = local(owner, "$value", type);
            IrNode admitted = class_is(load(object), symbol(box).type);
            found.push_back(initialize(value, std::move(content)));
            for (auto& item : next(load(value))) found.push_back(std::move(item));
            inner.push_back(branch(std::move(admitted), std::move(found), otherwise));
        } else {
            // A class or interface reference; nil is accepted where allowed.
            const auto value = local(owner, "$value", type);
            auto chosen = make(IrOp::SelectValue, span_, type);
            chosen.operands.push_back(class_is(load(object), type));
            chosen.body.push_back(class_cast(load(object), type));
            chosen.alternative.push_back(make(IrOp::Nil, span_, type));
            std::vector<IrNode> found;
            found.push_back(initialize(value, std::move(chosen)));
            for (auto& item : next(load(value))) found.push_back(std::move(item));
            IrNode admitted = class_is(load(object), type);
            if (allow_nil) {
                auto either = make(IrOp::ShortCircuit, span_, bool_type);
                either.text = "||";
                either.operands.push_back(std::move(admitted));
                either.body.push_back(with(make(IrOp::Unary, span_, bool_type), {class_is(load(object), symbol(root_).type)}));
                either.body.back().text = "!";
                admitted = std::move(either);
            }
            inner.push_back(branch(std::move(admitted), std::move(found), otherwise));
        }
        result.push_back(branch(any_tag_is(source, 0), std::move(inner), otherwise));
        return result;
    }

    std::string type_name(int k) const { return k == -2 ? "any" : k < 0 ? "?" : describe(types_[k]).name; }

    // Dispatch on an int32 parameter over sorted keys, as a balanced tree of
    // tests, each leaf running its own statements.
    std::vector<IrNode> dispatch(SymbolId selector, const std::vector<std::pair<int, std::vector<IrNode>>>& arms,
                                 std::size_t from, std::size_t to) const {
        std::vector<IrNode> result;
        if (from >= to) return result;
        if (to - from <= 3) {
            for (std::size_t i = from; i < to; ++i)
                result.push_back(branch(binary("==", load(selector), integer(arms[i].first)), arms[i].second));
            return result;
        }
        const auto middle = from + (to - from) / 2;
        result.push_back(branch(binary("<", load(selector), integer(arms[middle].first)),
                                dispatch(selector, arms, from, middle), dispatch(selector, arms, middle, to)));
        return result;
    }

    // Each argument of `arguments` (an any[] parameter), checked against
    // the ordinals in `kinds`, then `action` with the unpacked values.
    std::vector<IrNode> with_arguments(SymbolId arguments, const std::vector<int>& kinds, SymbolId owner,
                                       const std::string& what,
                                       const std::function<std::vector<IrNode>(std::vector<IrNode>)>& action) {
        std::vector<IrNode> result;
        auto count = with(make(IrOp::Length, span_, int_type), {load(arguments)});
        result.push_back(branch(binary("!=", std::move(count), integer(static_cast<std::int64_t>(kinds.size()))),
                                {trap("reflection: " + what + " takes " + std::to_string(kinds.size()) +
                                      " argument(s)")}));
        std::function<std::vector<IrNode>(std::size_t, std::vector<IrNode>)> step =
            [&](std::size_t i, std::vector<IrNode> values) -> std::vector<IrNode> {
            if (i == kinds.size()) return action(std::move(values));
            const auto held = local(owner, "$argument", any_type);
            auto element = with(make(IrOp::Index, span_, any_type), {load(arguments), integer(static_cast<std::int64_t>(i))});
            std::vector<IrNode> statements;
            statements.push_back(initialize(held, std::move(element)));
            const std::vector<IrNode> mismatch{trap("reflection: argument " + std::to_string(i + 1) + " of " + what +
                                                    " must be " + type_name(kinds[i]))};
            auto rest = unpack_then(held, kinds[i], owner, [&](IrNode value) {
                auto next = values;
                next.push_back(std::move(value));
                return step(i + 1, std::move(next));
            }, mismatch, false);
            for (auto& item : rest) statements.push_back(std::move(item));
            return statements;
        };
        for (auto& item : step(0, {})) result.push_back(std::move(item));
        return result;
    }

    std::vector<int> ordinals() const {
        std::vector<int> result;
        for (int k = 15; k < static_cast<int>(types_.size()); ++k) result.push_back(k);
        return result;
    }

    // ---- the functions ---------------------------------------------------

    void build_functions() {
        // The descriptor table. The layouts are read before any symbol is added.
        std::vector<std::string> descriptors;
        {
            ValueLayouts layouts(program_);
            for (int k = 0; k < static_cast<int>(types_.size()); ++k) descriptors.push_back(descriptor(k, layouts));
        }
        {
            auto builder = function("$reflect_table", text_array_type, {});
            auto table = make(IrOp::Collection, span_, text_array_type);
            for (const auto& item : descriptors) table.operands.push_back(text(item));
            builder.body.push_back(ret(std::move(table)));
            table_function_ = builder.id;
            finish(builder);
        }
        // The dynamic ordinal of an any: its tag, or its class, a box giving
        // its content's ordinal; nil is 0.
        {
            auto builder = function("$reflect_ordinal", int_type, {{"value", any_type}, {"fallback", int_type}});
            const auto source = local(builder.id, "$source", any_type);
            builder.body.push_back(initialize(source, load(builder.parameters[0])));
            for (std::uint32_t tag = 1; tag <= 14; ++tag)
                builder.body.push_back(branch(any_tag_is(source, tag), {ret(integer(tag))}));
            if (const auto found = index_.find(type_identity(IrType{TypeKind::Char, "char", no_symbol, {}}));
                found != index_.end())
                builder.body.push_back(branch(any_tag_is(source, any_char_tag), {ret(integer(found->second))}));
            const auto object = local(builder.id, "$object", symbol(root_).type);
            std::vector<IrNode> classes;
            classes.push_back(initialize(object, with(make(IrOp::AnyUnpack, span_, symbol(root_).type), {load(source)})));
            std::vector<std::pair<std::size_t, int>> candidates;
            for (int k = 15; k < static_cast<int>(types_.size()); ++k) {
                const auto& type = types_[k];
                SymbolId cls = no_symbol;
                if (boxed(type) && !boxes_.contains(k)) continue;
                if (boxed(type)) cls = boxes_.at(k);
                else if (type.kind == TypeKind::Object && valid(type.symbol) && symbol(type.symbol).kind == SymbolKind::Class &&
                         type.symbol != root_)
                    cls = type.symbol;
                if (cls == no_symbol) continue;
                std::size_t depth = 0;
                for (auto base = symbol(cls).base; valid(base) && depth < program_.symbols.size(); base = symbol(base).base) ++depth;
                candidates.emplace_back(depth, k);
            }
            std::ranges::stable_sort(candidates, [](const auto& a, const auto& b) { return a.first > b.first; });
            // A proxy answers as its interface.
            for (const auto& [k, proxy] : proxies_) candidates.emplace_back(1, k);
            std::ranges::stable_sort(candidates, [](const auto& a, const auto& b) { return a.first > b.first; });
            for (const auto& [depth, k] : candidates) {
                (void)depth;
                const auto cls = proxies_.contains(k) ? proxies_.at(k) : boxed(types_[k]) ? boxes_.at(k) : types_[k].symbol;
                classes.push_back(branch(class_is(load(object), symbol(cls).type), {ret(integer(k))}));
            }
            // A live object of a class the universe left out answers as the
            // caller's static type, as typeof does (`class` for an any).
            classes.push_back(branch(class_is(load(object), symbol(root_).type), {ret(load(builder.parameters[1]))}));
            builder.body.push_back(branch(any_tag_is(source, 0), std::move(classes)));
            builder.body.push_back(ret(integer(0)));
            ordinal_function_ = builder.id;
            finish(builder);
        }
        if (need_get_ || need_set_) build_members();
        if (need_length_ || need_element_ || need_variant_) build_values();
        if (need_construct_) build_construct();
        if (need_invoke_) build_invoke();
        if (need_default_) build_default();
    }

    IrNode read_member(IrNode object, const Member& member) const {
        if (member.getter != no_symbol) {
            auto call = make(IrOp::VirtualCall, span_, symbol(member.getter).type);
            call.symbol = member.getter;
            call.operands.push_back(std::move(object));
            return call;
        }
        return field(std::move(object), member.symbol);
    }

    void build_members() {
        auto get = function("$reflect_get", any_type, {{"target", any_type}, {"type", int_type}, {"member", int_type}});
        auto set = function("$reflect_set", void_type,
                            {{"target", any_type}, {"type", int_type}, {"member", int_type}, {"value", any_type}});
        std::vector<std::pair<int, std::vector<IrNode>>> get_arms, set_arms;
        const auto get_source = local(get.id, "$target", any_type);
        const auto set_source = local(set.id, "$target", any_type);
        const auto set_value = local(set.id, "$value", any_type);
        for (const int k : ordinals()) {
            const auto& type = types_[k];
            if (!composite(type)) continue;
            const auto members = fields(type.symbol);
            const auto pol = policy_of(type);
            const bool copy = value_record(type);
            const std::vector<IrNode> nil_target{trap(std::string("reflection: the target is ") +
                                                      (copy ? "not a " : "nil or not a ") + describe(type).name)};
            if (pol == Policy::Strip) {
                const std::vector<IrNode> stripped{trap("reflection: " + describe(type).name +
                                                        " keeps no members (ReflectPolicy.Strip)")};
                get_arms.emplace_back(k, stripped);
                set_arms.emplace_back(k, stripped);
                continue;
            }
            get_arms.emplace_back(k, unpack_then(get_source, k, get.id, [&](IrNode object) {
                const auto held = local(get.id, "$self", type);
                std::vector<IrNode> statements;
                statements.push_back(initialize(held, std::move(object)));
                for (std::size_t i = 0; i < members.size(); ++i) {
                    if (!readable(members[i].type)) continue;
                    const auto selected = binary("==", load(get.parameters[2]), integer(static_cast<std::int64_t>(i)));
                    if (!members[i].exported) {
                        statements.push_back(branch(selected, {trap("reflection: field " + members[i].name + " of " +
                                                                    describe(type).name + " is not exported")}));
                        continue;
                    }
                    statements.push_back(branch(selected, {ret(pack(read_member(load(held), members[i]), members[i].type, get.id))}));
                }
                return statements;
            }, nil_target, false));
            set_arms.emplace_back(k, unpack_then(set_source, k, set.id, [&](IrNode object) {
                const auto held = local(set.id, "$self", type);
                std::vector<IrNode> statements;
                statements.push_back(initialize(held, std::move(object)));
                for (std::size_t i = 0; i < members.size(); ++i) {
                    const auto& member = members[i];
                    const auto selected = binary("==", load(set.parameters[2]), integer(static_cast<std::int64_t>(i)));
                    // A record is held as a copy: writing a component of it
                    // would change nothing the program can see.
                    const bool writable = !copy && (pol == Policy::Full || pol == Policy::Layout);
                    if (!member.exported) {
                        statements.push_back(branch(selected, {trap("reflection: field " + member.name + " of " +
                                                                    describe(type).name + " is not exported")}));
                        continue;
                    }
                    if (!writable || member.constant || member.last || (member.getter != no_symbol && member.setter == no_symbol) ||
                        !usable(member.type)) {
                        statements.push_back(branch(selected, {trap("reflection: field " + member.name + " of " +
                                                                    describe(type).name + " is not writable")}));
                        continue;
                    }
                    const std::vector<IrNode> mismatch{trap("reflection: field " + member.name + " of " +
                                                            describe(type).name + " takes " + describe(member.type).name)};
                    auto write = unpack_then(set_value, ord_or_any(member.type), set.id, [&](IrNode value) {
                        std::vector<IrNode> done;
                        if (member.setter != no_symbol) {
                            auto call = make(IrOp::VirtualCall, span_, symbol(member.setter).type);
                            call.symbol = member.setter;
                            call.operands.push_back(load(held));
                            call.operands.push_back(std::move(value));
                            done.push_back(with(make(IrOp::Discard, span_), {std::move(call)}));
                        } else {
                            done.push_back(store(field(load(held), member.symbol), std::move(value)));
                        }
                        done.push_back(make(IrOp::Return, span_));
                        return done;
                    }, mismatch, false);
                    statements.push_back(branch(selected, std::move(write)));
                }
                return statements;
            }, nil_target, false));
        }
        get.body.push_back(initialize(get_source, load(get.parameters[0])));
        for (auto& item : dispatch(get.parameters[1], get_arms, 0, get_arms.size())) get.body.push_back(std::move(item));
        get.body.push_back(trap("reflection: no such field"));
        set.body.push_back(initialize(set_source, load(set.parameters[0])));
        set.body.push_back(initialize(set_value, load(set.parameters[3])));
        for (auto& item : dispatch(set.parameters[1], set_arms, 0, set_arms.size())) set.body.push_back(std::move(item));
        set.body.push_back(trap("reflection: no such field"));
        get_ = get.id;
        set_ = set.id;
        finish(get);
        finish(set);
    }

    IrNode enum_tag(IrNode value, const IrType& type) const {
        return with(make(IrOp::EnumTag, span_, has_enum_payload(program_, type.symbol) ? uint32_type : type),
                    {std::move(value)});
    }

    IrNode variant_value(const IrType& type, SymbolId variant) const {
        auto result = make(IrOp::Reference, span_, type);
        result.symbol = variant;
        return result;
    }

    // The statements that run `per_variant(i, variant)` for the active variant of
    // the enum value `value`.
    std::vector<IrNode> on_variant(IrNode value, const IrType& type, SymbolId owner,
                                   const std::function<std::vector<IrNode>(std::size_t, SymbolId)>& per_variant) {
        std::vector<IrNode> result;
        const auto all = variants(type.symbol);
        const bool payload = has_enum_payload(program_, type.symbol);
        const auto held = local(owner, "$enum", type);
        result.push_back(initialize(held, std::move(value)));
        const auto tag = local(owner, "$tag", uint32_type);
        if (payload) result.push_back(initialize(tag, enum_tag(load(held), type)));
        for (std::size_t i = 0; i < all.size(); ++i) {
            // A fieldless enum compares its value with the variant.
            auto test = payload ? binary("==", load(tag), integer(static_cast<std::int64_t>(i), uint32_type))
                                : binary("==", load(held), variant_value(type, all[i]));
            result.push_back(branch(std::move(test), per_variant(i, all[i])));
        }
        return result;
    }

    void build_values() {
        auto length = function("$reflect_length", int_type, {{"target", any_type}, {"type", int_type}});
        auto element = function("$reflect_element", any_type, {{"target", any_type}, {"type", int_type}, {"index", int_type}});
        auto variant = function("$reflect_variant", int_type, {{"target", any_type}, {"type", int_type}});
        const auto length_source = local(length.id, "$target", any_type);
        const auto element_source = local(element.id, "$target", any_type);
        const auto variant_source = local(variant.id, "$target", any_type);
        std::vector<std::pair<int, std::vector<IrNode>>> length_arms, element_arms, variant_arms;
        const std::vector<IrNode> mismatch{trap("reflection: the value does not have the type given")};
        for (const int k : ordinals()) {
            const auto type = types_[k];
            if (!usable(type)) continue;
            if (type.kind == TypeKind::Array || type.kind == TypeKind::List) {
                const auto element_type = type.arguments.front();
                length_arms.emplace_back(k, unpack_then(length_source, k, length.id, [&](IrNode value) {
                    return std::vector<IrNode>{ret(with(make(IrOp::Length, span_, int_type), {std::move(value)}))};
                }, mismatch, false));
                if (readable(element_type))
                    element_arms.emplace_back(k, unpack_then(element_source, k, element.id, [&](IrNode value) {
                        auto index = with(make(IrOp::Index, span_, element_type), {std::move(value), load(element.parameters[2])});
                        return std::vector<IrNode>{ret(pack(std::move(index), element_type, element.id))};
                    }, mismatch, false));
            } else if (type.kind == TypeKind::Tuple) {
                length_arms.emplace_back(k, std::vector<IrNode>{ret(integer(static_cast<std::int64_t>(type.arguments.size())))});
                element_arms.emplace_back(k, unpack_then(element_source, k, element.id, [&](IrNode value) {
                    const auto held = local(element.id, "$tuple", type);
                    std::vector<IrNode> statements;
                    statements.push_back(initialize(held, std::move(value)));
                    for (std::size_t i = 0; i < type.arguments.size(); ++i) {
                        if (!readable(type.arguments[i])) continue;
                        auto project = with(make(IrOp::Project, span_, type.arguments[i]), {load(held)});
                        project.text = std::to_string(i);
                        statements.push_back(branch(binary("==", load(element.parameters[2]), integer(static_cast<std::int64_t>(i))),
                                                    {ret(pack(std::move(project), type.arguments[i], element.id))}));
                    }
                    return statements;
                }, mismatch, false));
            } else if (type.kind == TypeKind::Enum && valid(type.symbol)) {
                length_arms.emplace_back(k, unpack_then(length_source, k, length.id, [&](IrNode value) {
                    return on_variant(std::move(value), type, length.id, [&](std::size_t, SymbolId v) {
                        return std::vector<IrNode>{ret(integer(static_cast<std::int64_t>(symbol(v).payload_types.size())))};
                    });
                }, mismatch, false));
                variant_arms.emplace_back(k, unpack_then(variant_source, k, variant.id, [&](IrNode value) {
                    return on_variant(std::move(value), type, variant.id, [&](std::size_t i, SymbolId) {
                        return std::vector<IrNode>{ret(integer(static_cast<std::int64_t>(i)))};
                    });
                }, mismatch, false));
                element_arms.emplace_back(k, unpack_then(element_source, k, element.id, [&](IrNode value) {
                    const auto held = local(element.id, "$payload_of", type);
                    std::vector<IrNode> statements;
                    statements.push_back(initialize(held, std::move(value)));
                    for (auto& item : on_variant(load(held), type, element.id, [&](std::size_t, SymbolId v) {
                             std::vector<IrNode> arms;
                             // Boxing a payload can add a local and move the symbol table.
                             const auto payloads = symbol(v).payload_types;
                             for (std::size_t j = 0; j < payloads.size(); ++j) {
                                 if (!readable(payloads[j])) continue;
                                 auto project = with(make(IrOp::EnumProject, span_, payloads[j]), {load(held)});
                                 project.symbol = v;
                                 project.text = std::to_string(j);
                                 arms.push_back(branch(binary("==", load(element.parameters[2]), integer(static_cast<std::int64_t>(j))),
                                                       {ret(pack(std::move(project), payloads[j], element.id))}));
                             }
                             return arms;
                         }))
                        statements.push_back(std::move(item));
                    return statements;
                }, mismatch, false));
            }
        }
        length.body.push_back(initialize(length_source, load(length.parameters[0])));
        for (auto& item : dispatch(length.parameters[1], length_arms, 0, length_arms.size())) length.body.push_back(std::move(item));
        length.body.push_back(trap("reflection: the value has no elements"));
        element.body.push_back(initialize(element_source, load(element.parameters[0])));
        for (auto& item : dispatch(element.parameters[1], element_arms, 0, element_arms.size())) element.body.push_back(std::move(item));
        element.body.push_back(trap("reflection: no such element"));
        variant.body.push_back(initialize(variant_source, load(variant.parameters[0])));
        for (auto& item : dispatch(variant.parameters[1], variant_arms, 0, variant_arms.size())) variant.body.push_back(std::move(item));
        variant.body.push_back(trap("reflection: the value is not an enum"));
        length_ = length.id;
        element_ = element.id;
        variant_ = variant.id;
        finish(length);
        finish(element);
        finish(variant);
    }

    void build_construct() {
        auto build = function("$reflect_construct", any_type,
                              {{"type", int_type}, {"selector", int_type}, {"arguments", any_array_type}});
        const auto arguments = build.parameters[2];
        std::vector<std::pair<int, std::vector<IrNode>>> arms;
        for (const int k : ordinals()) {
            const auto type = types_[k];
            const auto name = describe(type).name;
            std::vector<IrNode> statements;
            if (composite(type)) {
                if (policy_of(type) == Policy::Strip || abstract(type.symbol)) continue;
                const auto inits = constructors(type.symbol);
                if (inits.empty() && !constructorless(type.symbol)) {
                    statements.push_back(branch(binary("==", load(build.parameters[1]), integer(0)),
                                                {trap("reflection: constructor 0 of " + name + " cannot be called dynamically")}));
                } else if (inits.empty()) {
                    statements.push_back(branch(binary("==", load(build.parameters[1]), integer(0)),
                                                with_arguments(arguments, {}, build.id, "new " + name, [&](std::vector<IrNode>) {
                                                    auto allocation = make(IrOp::Allocate, span_, type);
                                                    return std::vector<IrNode>{ret(pack(std::move(allocation), type, build.id))};
                                                })));
                }
                for (std::size_t j = 0; j < inits.size(); ++j) {
                    std::vector<int> kinds;
                    bool usable = symbol(inits[j]).variadic == VariadicKind::None;
                    for (const auto parameter : symbol(inits[j]).parameters) {
                        kinds.push_back(ord_or_any(symbol(parameter).type));
                        if (!this->usable(symbol(parameter).type)) usable = false;
                    }
                    if (!usable || !exported(inits[j])) {
                        statements.push_back(branch(binary("==", load(build.parameters[1]), integer(static_cast<std::int64_t>(j))),
                                                    {trap("reflection: constructor " + std::to_string(j) + " of " + name +
                                                          (usable ? " is not exported" : " cannot be called dynamically"))}));
                        continue;
                    }
                    const auto init = inits[j];
                    statements.push_back(branch(binary("==", load(build.parameters[1]), integer(static_cast<std::int64_t>(j))),
                                                with_arguments(arguments, kinds, build.id, "new " + name, [&](std::vector<IrNode> values) {
                                                    auto allocation = make(IrOp::Allocate, span_, type);
                                                    allocation.symbol = init;
                                                    allocation.operands = std::move(values);
                                                    return std::vector<IrNode>{ret(pack(std::move(allocation), type, build.id))};
                                                })));
                }
            } else if (type.kind == TypeKind::Tuple) {
                std::vector<int> kinds;
                bool usable = true;
                for (const auto& argument : type.arguments) {
                    kinds.push_back(ord_or_any(argument));
                    if (!this->usable(argument)) usable = false;
                }
                if (!usable) continue;
                for (auto& item : with_arguments(arguments, kinds, build.id, name, [&](std::vector<IrNode> values) {
                         auto tuple = make(IrOp::Tuple, span_, type);
                         tuple.operands = std::move(values);
                         return std::vector<IrNode>{ret(pack(std::move(tuple), type, build.id))};
                     }))
                    statements.push_back(std::move(item));
            } else if (type.kind == TypeKind::Enum && valid(type.symbol)) {
                const auto all = variants(type.symbol);
                const bool payload = has_enum_payload(program_, type.symbol);
                for (std::size_t i = 0; i < all.size(); ++i) {
                    std::vector<int> kinds;
                    bool usable = true;
                    for (const auto& payload_type : symbol(all[i]).payload_types) {
                        kinds.push_back(ord_or_any(payload_type));
                        if (!this->usable(payload_type)) usable = false;
                    }
                    if (!usable) continue;
                    const auto v = all[i];
                    statements.push_back(branch(binary("==", load(build.parameters[1]), integer(static_cast<std::int64_t>(i))),
                                                with_arguments(arguments, kinds, build.id, name + "." + symbol(v).name,
                                                               [&](std::vector<IrNode> values) {
                                                                   IrNode made = variant_value(type, v);
                                                                   if (payload) {
                                                                       made.op = IrOp::EnumConstruct;
                                                                       made.operands = std::move(values);
                                                                   }
                                                                   return std::vector<IrNode>{ret(pack(std::move(made), type, build.id))};
                                                               })));
                }
            } else if (type.kind == TypeKind::Array || type.kind == TypeKind::List) {
                const auto element_type = type.arguments.front();
                const int element_kind = ord_or_any(element_type);
                if (!usable(type) || !usable(element_type)) continue;
                // An empty collection, then each element checked and added.
                const auto count = local(build.id, "$count", int_type);
                statements.push_back(initialize(count, with(make(IrOp::Length, span_, int_type), {load(arguments)})));
                const auto made = local(build.id, "$made", type);
                if (type.kind == TypeKind::List) {
                    statements.push_back(initialize(made, make(IrOp::Collection, span_, type)));
                } else {
                    // An array of `count` copies of the first element, then each
                    // element stored; an empty array when there is none.
                    const auto first = local(build.id, "$first", any_type);
                    std::vector<IrNode> nonempty;
                    nonempty.push_back(initialize(first, with(make(IrOp::Index, span_, any_type), {load(arguments), integer(0)})));
                    const std::vector<IrNode> wrong{trap("reflection: element 1 of " + name + " must be " +
                                                         type_name(element_kind))};
                    for (auto& item : unpack_then(first, element_kind, build.id, [&](IrNode value) {
                             const auto filled = local(build.id, "$filled", type);
                             auto repeat = make(IrOp::RepeatCollection, span_, type);
                             auto wide = with(make(IrOp::Convert, span_, uint64_type), {load(count)});
                             repeat.operands = {std::move(wide), std::move(value)};
                             std::vector<IrNode> body;
                             body.push_back(initialize(filled, std::move(repeat)));
                             for (auto& step : fill_array(filled, count, arguments, element_type, element_kind, build.id, name))
                                 body.push_back(std::move(step));
                             body.push_back(ret(pack(load(filled), type, build.id)));
                             return body;
                         }, wrong, false))
                        nonempty.push_back(std::move(item));
                    statements.push_back(branch(binary(">", load(count), integer(0)), std::move(nonempty)));
                    statements.push_back(ret(pack(make(IrOp::Collection, span_, type), type, build.id)));
                    arms.emplace_back(k, std::move(statements));
                    continue;
                }
                const auto index = local(build.id, "$index", int_type);
                symbol(index).constant = false;
                statements.push_back(initialize(index, integer(0)));
                auto loop = with(make(IrOp::Loop, span_), {binary("<", load(index), load(count))});
                const auto item_local = local(build.id, "$item", any_type);
                loop.body.push_back(initialize(item_local, with(make(IrOp::Index, span_, any_type), {load(arguments), load(index)})));
                const std::vector<IrNode> wrong{trap("reflection: an element of " + name + " must be " + type_name(element_kind))};
                for (auto& item : unpack_then(item_local, element_kind, build.id, [&](IrNode value) {
                         auto append = with(make(IrOp::Append, span_), {load(made), std::move(value)});
                         return std::vector<IrNode>{with(make(IrOp::Discard, span_), {std::move(append)})};
                     }, wrong, false))
                    loop.body.push_back(std::move(item));
                loop.body.push_back(store(load(index), binary("+", load(index), integer(1), int_type)));
                statements.push_back(std::move(loop));
                statements.push_back(ret(pack(load(made), type, build.id)));
            } else {
                continue;
            }
            arms.emplace_back(k, std::move(statements));
        }
        for (auto& item : dispatch(build.parameters[0], arms, 0, arms.size())) build.body.push_back(std::move(item));
        build.body.push_back(trap("reflection: the type cannot be constructed with these arguments"));
        construct_ = build.id;
        finish(build);
    }

    // The constant default of parameter `index` of constructor `selector` of
    // the class or value record `type`, packed: what a construction passes
    // when the call leaves the parameter out (a record's header constructor
    // takes its components' defaults). A parameter without one, and a
    // constructor reflection cannot call, trap.
    void build_default() {
        auto build = function("$reflect_default", any_type,
                              {{"type", int_type}, {"selector", int_type}, {"index", int_type}});
        std::vector<std::pair<int, std::vector<IrNode>>> arms;
        for (const int k : ordinals()) {
            const auto type = types_[k];
            if (!composite(type)) continue;
            if (policy_of(type) == Policy::Strip || abstract(type.symbol)) continue;
            std::vector<IrNode> statements;
            const auto inits = constructors(type.symbol);
            for (std::size_t j = 0; j < inits.size(); ++j) {
                if (!exported(inits[j])) continue;
                std::vector<IrNode> cases;
                // A copy: packing a default adds symbols.
                const auto parameters = symbol(inits[j]).parameters;
                for (std::size_t i = 0; i < parameters.size(); ++i) {
                    const auto parameter = parameters[i];
                    if (!usable(symbol(parameter).type)) continue;
                    auto value = parameter_default(parameter);
                    if (!value) continue;
                    const IrType parameter_type = symbol(parameter).type;
                    cases.push_back(branch(binary("==", load(build.parameters[2]), integer(static_cast<std::int64_t>(i))),
                                           {ret(pack(std::move(*value), parameter_type, build.id))}));
                }
                if (!cases.empty())
                    statements.push_back(branch(binary("==", load(build.parameters[1]),
                                                       integer(static_cast<std::int64_t>(j))),
                                                std::move(cases)));
            }
            if (!statements.empty()) arms.emplace_back(k, std::move(statements));
        }
        for (auto& item : dispatch(build.parameters[0], arms, 0, arms.size())) build.body.push_back(std::move(item));
        build.body.push_back(trap("reflection: the parameter has no default"));
        default_ = build.id;
        finish(build);
    }

    std::vector<IrNode> fill_array(SymbolId filled, SymbolId count, SymbolId arguments, const IrType& element_type,
                                   int element_kind, SymbolId owner, const std::string& name) {
        std::vector<IrNode> result;
        const auto index = local(owner, "$index", int_type);
        symbol(index).constant = false;
        result.push_back(initialize(index, integer(1)));
        auto loop = with(make(IrOp::Loop, span_), {binary("<", load(index), load(count))});
        const auto item_local = local(owner, "$item", any_type);
        loop.body.push_back(initialize(item_local, with(make(IrOp::Index, span_, any_type), {load(arguments), load(index)})));
        const std::vector<IrNode> wrong{trap("reflection: an element of " + name + " must be " + type_name(element_kind))};
        for (auto& item : unpack_then(item_local, element_kind, owner, [&](IrNode value) {
                 auto target = with(make(IrOp::Index, span_, element_type), {load(filled), load(index)});
                 return std::vector<IrNode>{store(std::move(target), std::move(value))};
             }, wrong, false))
            loop.body.push_back(std::move(item));
        loop.body.push_back(store(load(index), binary("+", load(index), integer(1), int_type)));
        result.push_back(std::move(loop));
        return result;
    }

    void build_invoke() {
        auto build = function("$reflect_invoke", any_type,
                              {{"target", any_type}, {"type", int_type}, {"method", int_type}, {"arguments", any_array_type}});
        const auto source = local(build.id, "$target", any_type);
        std::vector<std::pair<int, std::vector<IrNode>>> arms;
        for (const int k : ordinals()) {
            const auto type = types_[k];
            if ((type.kind != TypeKind::Object && !value_record(type)) || !valid(type.symbol) || type.symbol == root_ ||
                symbol(type.symbol).name.starts_with("$signature") || policy_of(type) != Policy::Full)
                continue;
            const auto all = methods(type.symbol);
            if (all.empty()) continue;
            const auto name = describe(type).name;
            const std::vector<IrNode> nil_target{trap(std::string("reflection: the receiver is ") +
                                                      (value_record(type) ? "not a " : "nil or not a ") + name)};
            arms.emplace_back(k, unpack_then(source, k, build.id, [&](IrNode object) {
                const auto held = local(build.id, "$self", type);
                std::vector<IrNode> statements;
                statements.push_back(initialize(held, std::move(object)));
                for (std::size_t m = 0; m < all.size(); ++m) {
                    const auto method = all[m];
                    const auto selected = binary("==", load(build.parameters[2]), integer(static_cast<std::int64_t>(m)));
                    if (!exported(method)) {
                        statements.push_back(branch(selected, {trap("reflection: method " + written(method) + " of " +
                                                                    name + " is not exported")}));
                        continue;
                    }
                    if (!invocable(method)) {
                        statements.push_back(branch(selected, {trap("reflection: method " + written(method) + " of " +
                                                                    name + " cannot be invoked dynamically")}));
                        continue;
                    }
                    std::vector<int> kinds;
                    for (const auto parameter : symbol(method).parameters) kinds.push_back(ord_or_any(symbol(parameter).type));
                    statements.push_back(branch(selected, with_arguments(build.parameters[3], kinds, build.id,
                                                                          name + "." + written(method),
                                                                          [&](std::vector<IrNode> values) {
                        auto call = make(IrOp::VirtualCall, span_, symbol(method).type);
                        call.symbol = method;
                        call.operands.push_back(load(held));
                        for (auto& value : values) call.operands.push_back(std::move(value));
                        std::vector<IrNode> done;
                        if (symbol(method).type.kind == TypeKind::Void) {
                            done.push_back(with(make(IrOp::Discard, span_), {std::move(call)}));
                            done.push_back(ret(with(make(IrOp::AnyPack, span_, any_type), {root_nil()})));
                        } else {
                            done.push_back(ret(pack(std::move(call), symbol(method).type, build.id)));
                        }
                        return done;
                    })));
                }
                return statements;
            }, nil_target, false));
        }
        build.body.push_back(initialize(source, load(build.parameters[0])));
        for (auto& item : dispatch(build.parameters[1], arms, 0, arms.size())) build.body.push_back(std::move(item));
        build.body.push_back(trap("reflection: no such method"));
        invoke_ = build.id;
        finish(build);
    }

    SymbolId unpacker(int k) {
        if (const auto found = unpackers_.find(k); found != unpackers_.end()) return found->second;
        const auto type = types_[k];
        auto build = function("$reflect_unpack" + std::to_string(k), type, {{"value", any_type}});
        const auto source = local(build.id, "$source", any_type);
        build.body.push_back(initialize(source, load(build.parameters[0])));
        const std::vector<IrNode> wrong{};
        for (auto& item : unpack_then(source, k, build.id, [&](IrNode value) { return std::vector<IrNode>{ret(std::move(value))}; },
                                      wrong, false))
            build.body.push_back(std::move(item));
        build.body.push_back(trap("reflection: the value is not a " + describe(type).name));
        unpackers_[k] = build.id;
        finish(build);
        return build.id;
    }

    // ---- the sites -------------------------------------------------------

    IrNode expand_site(const IrNode& node) {
        const auto& name = node.text;
        const auto span = node.span;
        auto args = node.operands;
        IrNode result = make(IrOp::Nil, span, node.type);
        if (name == "ordinal") {
            const auto& operand = args.front();
            const auto k = ord_or_any(operand.type);
            const auto root_ordinal = ord_or_any(symbol(root_).type);
            if (operand.type.kind == TypeKind::Any) {
                result = call_function(ordinal_function_, {std::move(args.front()), integer(root_ordinal)});
            } else if (optional_any(operand.type)) {
                // nil, an absent any?, is 0.
                result = call_function(ordinal_function_, {lower_any(std::move(args.front())), integer(root_ordinal)});
            } else if (operand.type.kind == TypeKind::Object) {
                const auto fallback = k < 0 ? root_ordinal : k;
                result = call_function(ordinal_function_, {with(make(IrOp::AnyPack, span, any_type), {std::move(args.front())}),
                                                            integer(fallback)});
            } else {
                // A value type: its static ordinal, the operand still evaluated.
                auto scoped = make(IrOp::ScopedValue, span, int_type);
                scoped.body.push_back(with(make(IrOp::Discard, span), {std::move(args.front())}));
                scoped.body.push_back(integer(k < 0 ? 0 : k));
                result = std::move(scoped);
            }
        } else if (name == "ordinal_of") {
            const auto k = ord_or_any(node.type_arguments.front());
            result = integer(k == -2 ? 0 : k < 0 ? 0 : k);
        } else if (name == "proxy") {
            const auto& face = node.type_arguments.empty() ? node.type : node.type_arguments.front();
            result = call_function(proxy_makers_.at(ord_or_any(face)), {std::move(args.front())});
        } else if (name == "table") {
            result = call_function(table_function_, {});
        } else if (name == "pack") {
            // An any? is held as itself, absent when it is: it needs no box
            // and no place in the universe, which would otherwise depend on
            // the library aliases the program links. Any other value is
            // packed, and is present.
            const auto type = args.front().type;
            if (optional_any(type)) {
                result = optional_any(node.type) ? std::move(args.front()) : lower_any(std::move(args.front()));
            } else {
                result = pack_at_site(std::move(args.front()), type);
                if (optional_any(node.type)) result = enum_value(node.type, present_variant(node.type), {std::move(result)});
            }
        } else if (name == "unpack") {
            const auto target = node.type_arguments.empty() ? node.type : node.type_arguments.front();
            const auto k = optional_any(target) ? -1 : ord_or_any(target);
            if (optional_any(args.front().type)) {
                if (optional_any(target)) {
                    result = std::move(args.front());
                } else if (k == -2) {
                    // An any: a present any? as itself; nil is refused.
                    result = call_function(present_any(args.front().type), {std::move(args.front())});
                } else {
                    if (k < 0 || !readable(target))
                        throw Diagnostic(span, "this type cannot be held dynamically").with_code("E1301");
                    result = unpack_optional(std::move(args.front()), k);
                }
            } else if (k == -2) {
                result = std::move(args.front());
            } else {
                // A function type is never held, so its unpacking traps as a
                // mismatch, as it did before such types became unusable.
                if (k < 0 || !readable(target))
                    throw Diagnostic(span, "this type cannot be held dynamically").with_code("E1301");
                result = call_function(unpacker(k), {std::move(args.front())});
            }
        } else {
            SymbolId target = no_symbol;
            if (name == "get") target = get_;
            if (name == "set") target = set_;
            if (name == "length") target = length_;
            if (name == "element") target = element_;
            if (name == "variant") target = variant_;
            if (name == "construct") target = construct_;
            if (name == "invoke") target = invoke_;
            if (name == "default_argument") target = default_;
            if (target == no_symbol)
                throw Diagnostic(span, "unknown reflection intrinsic '" + name + "'").with_code("E0899");
            for (auto& argument : args) argument = lowered(std::move(argument));
            result = call_function(target, std::move(args));
            if (optional_any(node.type)) result = raise_any(std::move(result), node.type);
        }
        result.span = span;
        return result;
    }

    // ---- any? at the boundary ----------------------------------------------
    //
    // The library's Variant holds an `any?` (docs/lang/Types.md, The type
    // any): absent for nil. The functions above keep the representation they
    // had, an `any` that holds a nil reference for nil, so a site lowers an
    // `any?` argument to it and raises an `any` result to an `any?`, and a
    // nil reaches a destination only where it is optional (unpack_then).

    bool optional_any(const IrType& type) const {
        if (type.kind != TypeKind::Enum || !valid(type.symbol)) return false;
        const auto payload = library_optional_payload(program_, type.symbol);
        return payload && payload->kind == TypeKind::Any;
    }

    bool any_list(const IrType& type) const {
        return (type.kind == TypeKind::List || type.kind == TypeKind::Array) && type.arguments.size() == 1 &&
               optional_any(type.arguments.front());
    }

    // The absent variant of a library optional type, or nothing.
    std::optional<SymbolId> absent_variant(const IrType& type) const {
        if (type.kind != TypeKind::Enum || !valid(type.symbol) || !library_optional_payload(program_, type.symbol))
            return std::nullopt;
        for (const auto variant : variants(type.symbol))
            if (symbol(variant).name == "None") return variant;
        return std::nullopt;
    }

    SymbolId present_variant(const IrType& type) const {
        for (const auto variant : variants(type.symbol))
            if (symbol(variant).name == "Some") return variant;
        return no_symbol;
    }

    IrNode enum_value(const IrType& type, SymbolId variant, std::vector<IrNode> payloads) const {
        IrNode made = variant_value(type, variant);
        if (has_enum_payload(program_, type.symbol)) {
            made.op = IrOp::EnumConstruct;
            made.operands = std::move(payloads);
        }
        return made;
    }

    IrNode present_test(IrNode value, const IrType& type) const {
        const auto all = variants(type.symbol);
        const auto at = static_cast<std::int64_t>(std::ranges::find(all, present_variant(type)) - all.begin());
        return binary("==", enum_tag(std::move(value), type), integer(at, uint32_type));
    }

    IrNode project_present(IrNode value, const IrType& type) const {
        auto result = with(make(IrOp::EnumProject, span_, *library_optional_payload(program_, type.symbol)),
                           {std::move(value)});
        result.symbol = present_variant(type);
        result.text = "0";
        return result;
    }

    // `$reflect_lower`: an any? as the any the functions take.
    std::map<SymbolId, SymbolId> lowerers_;
    IrNode lower_any(IrNode value) {
        const auto type = value.type;
        auto found = lowerers_.find(type.symbol);
        if (found == lowerers_.end()) {
            auto build = function("$reflect_lower", any_type, {{"value", type}});
            build.body.push_back(branch(present_test(load(build.parameters[0]), type),
                                        {ret(project_present(load(build.parameters[0]), type))}));
            build.body.push_back(ret(with(make(IrOp::AnyPack, span_, any_type), {root_nil()})));
            found = lowerers_.emplace(type.symbol, build.id).first;
            finish(build);
        }
        return call_function(found->second, {std::move(value)});
    }

    // `$reflect_raise`: an any a function gave as the any? `type`.
    std::map<SymbolId, SymbolId> raisers_;
    IrNode raise_any(IrNode value, const IrType& type) {
        auto found = raisers_.find(type.symbol);
        if (found == raisers_.end()) {
            auto build = function("$reflect_raise", type, {{"value", any_type}});
            const auto source = local(build.id, "$source", any_type);
            build.body.push_back(initialize(source, load(build.parameters[0])));
            auto object = with(make(IrOp::AnyUnpack, span_, symbol(root_).type), {load(source)});
            build.body.push_back(branch(any_tag_is(source, 0),
                                        {branch(with(make(IrOp::Unary, span_, bool_type), {class_is(std::move(object), symbol(root_).type)}),
                                                {ret(enum_value(type, *absent_variant(type), {}))})}));
            build.body.back().body.front().operands.front().text = "!";
            build.body.push_back(ret(enum_value(type, present_variant(type), {load(source)})));
            found = raisers_.emplace(type.symbol, build.id).first;
            finish(build);
        }
        return call_function(found->second, {std::move(value)});
    }

    // `$reflect_lower_list`: a list of any? as the list of any the
    // functions take, each element lowered.
    std::map<SymbolId, SymbolId> list_lowerers_;
    IrNode lower_list(IrNode value) {
        const auto type = value.type;
        const auto element = type.arguments.front();
        auto found = list_lowerers_.find(element.symbol);
        if (found == list_lowerers_.end()) {
            auto build = function("$reflect_lower_list", any_array_type, {{"values", type}});
            const auto made = local(build.id, "$made", any_array_type);
            build.body.push_back(initialize(made, make(IrOp::Collection, span_, any_array_type)));
            const auto count = local(build.id, "$count", int_type);
            build.body.push_back(initialize(count, with(make(IrOp::Length, span_, int_type), {load(build.parameters[0])})));
            const auto index = local(build.id, "$index", int_type);
            symbol(index).constant = false;
            build.body.push_back(initialize(index, integer(0)));
            auto loop = with(make(IrOp::Loop, span_), {binary("<", load(index), load(count))});
            auto item = with(make(IrOp::Index, span_, element), {load(build.parameters[0]), load(index)});
            auto append = with(make(IrOp::Append, span_), {load(made), lower_any(std::move(item))});
            loop.body.push_back(with(make(IrOp::Discard, span_), {std::move(append)}));
            loop.body.push_back(store(load(index), binary("+", load(index), integer(1), int_type)));
            build.body.push_back(std::move(loop));
            build.body.push_back(ret(load(made)));
            found = list_lowerers_.emplace(element.symbol, build.id).first;
            finish(build);
        }
        return call_function(found->second, {std::move(value)});
    }

    // An argument of a site: an any? or a list of them lowered.
    IrNode lowered(IrNode value) {
        if (optional_any(value.type)) return lower_any(std::move(value));
        if (any_list(value.type)) return lower_list(std::move(value));
        return value;
    }

    // `$reflect_present`: a present any? as its any; nil traps.
    std::map<SymbolId, SymbolId> presenters_;
    SymbolId present_any(const IrType& type) {
        auto found = presenters_.find(type.symbol);
        if (found == presenters_.end()) {
            auto build = function("$reflect_present", any_type, {{"value", type}});
            build.body.push_back(branch(present_test(load(build.parameters[0]), type),
                                        {ret(project_present(load(build.parameters[0]), type))}));
            build.body.push_back(trap("reflection: the value is nil, not an any"));
            found = presenters_.emplace(type.symbol, build.id).first;
            finish(build);
        }
        return found->second;
    }

    // `unpack<T>` of an any?: absent gives an absent `T` when `T` is
    // optional; anything else the unpacker refuses.
    std::map<int, SymbolId> optional_unpackers_;
    IrNode unpack_optional(IrNode value, int k) {
        const auto& target = types_[k];
        const auto none = absent_variant(target);
        if (!none) return call_function(unpacker(k), {lower_any(std::move(value))});
        auto found = optional_unpackers_.find(k);
        if (found == optional_unpackers_.end()) {
            const auto type = value.type;
            auto build = function("$reflect_unpack_optional" + std::to_string(k), target, {{"value", type}});
            build.body.push_back(branch(present_test(load(build.parameters[0]), type),
                                        {ret(call_function(unpacker(k), {project_present(load(build.parameters[0]), type)}))}));
            build.body.push_back(ret(enum_value(target, *none, {})));
            found = optional_unpackers_.emplace(k, build.id).first;
            finish(build);
        }
        return call_function(found->second, {std::move(value)});
    }

    // `pack` at a site: the box is filled in a ScopedValue with a hidden local of
    // the function that holds the site, made through a call of a per-type
    // packing function so that no site needs a local of its own.
    std::map<int, SymbolId> packers_;
    IrNode pack_at_site(IrNode value, const IrType& type) {
        if (type.kind == TypeKind::Any) return value;
        if (!boxed(type)) return with(make(IrOp::AnyPack, span_, any_type), {std::move(value)});
        const auto k = ord_or_any(type);
        if (k < 0 || !usable(type))
            throw Diagnostic(value.span, "this type cannot be held dynamically").with_code("E1301");
        auto found = packers_.find(k);
        if (found == packers_.end()) {
            auto build = function("$reflect_pack" + std::to_string(k), any_type, {{"value", type}});
            build.body.push_back(ret(pack(load(build.parameters[0]), type, build.id)));
            found = packers_.emplace(k, build.id).first;
            finish(build);
        }
        return call_function(found->second, {std::move(value)});
    }
};

} // namespace

int describe_static_type(IrProgram& program, DescriptorTable& table, const IrType& type, const Span& at) {
    return Reflection(program).describe_static(table, type, at);
}

bool descriptor_operation(const IrProgram& program, SymbolId id) {
    if (id >= program.symbols.size()) return false;
    const auto file = source_file(program, id);
    if (file == no_symbol) return false;
    const auto& path = program.symbols[file].library_path;
    if (path == "std/reflect/type/type-descriptor.nra" || path == "std/reflect/attribute/attributes.nra" ||
        path == "std/reflect/core/type-id.nra" || path == "std/reflect/core/memory-layout.nra" ||
        path == "std/reflect/type/type-kind.nra" || path == "std/reflect/core/reflect-policy.nra" ||
        path == "std/reflect/member/members.nra") return true;
    if (path != "std/reflect/internal/model.nra") return false;
    const auto owner = program.symbols[id].owner;
    return owner < program.symbols.size() && program.symbols[owner].kind == SymbolKind::Class &&
           program.symbols[owner].name != "Variant";
}

StaticDescriptor static_descriptor(IrProgram& program, const IrType& type) {
    return Reflection(program).static_view(type);
}

DescriptorLayout descriptor_layout(IrProgram& program, const IrType& type, const Span& at) {
    ValueLayouts layouts(program);
    if (layouts.value_words(type) > 65536)
        throw Diagnostic(at, "layout is too large").with_code("E1503");
    return Reflection::layout_of(type, layouts, at);
}

std::string descriptor_argument(IrProgram& program, const IrAttributeValue& value) {
    return Reflection(program).argument(value);
}

bool prepare_reflection(IrProgram& program) { return Reflection(program).prepare(); }

std::optional<std::string> reflection_proxy_problem(const IrProgram& program, const IrType& type) {
    const auto valid = [&](SymbolId id) { return id < program.symbols.size(); };
    if (type.kind != TypeKind::Object || !valid(type.symbol) || program.symbols[type.symbol].kind != SymbolKind::Interface)
        return "only an interface can be proxied";
    std::vector<SymbolId> pending{type.symbol};
    std::set<SymbolId> visited;
    while (!pending.empty()) {
        const auto scope = pending.back();
        pending.pop_back();
        if (!valid(scope) || !visited.insert(scope).second) continue;
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.owner == scope && item.kind == SymbolKind::Function) {
                if (item.name.starts_with('$')) return "it requires a property, which a proxy cannot implement";
                if (!item.generics.empty()) return "its method '" + item.name + "' is generic";
                if (item.variadic != VariadicKind::None) return "its method '" + item.name + "' is variadic";
            }
            if (item.owner == scope && is_static_scope(item)) {
                for (SymbolId inner = 0; inner < program.symbols.size(); ++inner)
                    if (program.symbols[inner].owner == id && program.symbols[inner].kind == SymbolKind::Function)
                        return "it has a static requirement";
            }
        }
        for (const auto& face : program.symbols[scope].interfaces) pending.push_back(face.symbol);
    }
    return std::nullopt;
}

std::optional<std::string> reflection_hold_problem(const IrProgram& program, const IrType& type) {
    const std::function<bool(const IrType&)> scope_bound = [&](const IrType& item) {
        if (item.kind == TypeKind::Object && item.symbol < program.symbols.size()) {
            const auto file = source_file(program, item.symbol);
            if (file == no_symbol) return false;
            const auto& path = program.symbols[file].library_path;
            const auto& name = program.symbols[item.symbol].name;
            return (name.starts_with("Task") && path == "std/concurrent/task.nra") ||
                   (name == "Scope" && path == "std/concurrent/scope.nra");
        }
        return std::ranges::any_of(item.arguments, scope_bound);
    };
    const std::function<bool(const IrType&)> region = [&](const IrType& item) {
        return item.kind == TypeKind::Array || std::ranges::any_of(item.arguments, region);
    };
    if (type.kind == TypeKind::Object && is_primitive_reference(type)) return "a primitive reference";
    if (scope_bound(type)) return "a scope-bound value";
    if (region(type)) return "an array, which lives in its region,";
    return std::nullopt;
}

void expand_reflection(IrProgram& program, const InstantiationOrigins* origins) {
    Reflection(program, origins).expand();
}

} // namespace neura
