#include "reference_storage.hpp"

#include "aggregate.hpp"
#include "pointer_safety.hpp"
#include "value_record.hpp"
#include "inline_limit.hpp"

#include <iterator>
#include <map>
#include <string_view>
#include <utility>

namespace neura {
namespace {

const IrType void_type{TypeKind::Void, "void", no_symbol, {}};
const IrType bool_type{TypeKind::Bool, "bool", no_symbol, {}};
const IrType int32_type{TypeKind::Integer, "int32", no_symbol, {}};
const IrType uint64_type{TypeKind::Integer, "uint64", no_symbol, {}};
constexpr std::string_view parameter_preparation = "$reference_parameter";
constexpr std::string_view field_preparation = "$reference_field";
constexpr std::string_view global_preparation = "$reference_global";
constexpr std::string_view global_value = "$reference_global_value";

IrNode operation(IrOp op, const Span& span, const IrType& type = void_type, SymbolId symbol = no_symbol) {
    return {op, type, span, symbol, {}, {}, {}, {}, {}};
}

IrNode initialize(SymbolId symbol, IrNode value, std::string_view marker = {}) {
    auto result = operation(IrOp::Initialize, value.span, void_type, symbol);
    result.text = marker;
    result.operands.push_back(std::move(value));
    return result;
}

bool literal_primitive(const IrNode& node) {
    return node.op == IrOp::Integer || node.op == IrOp::Float ||
        node.op == IrOp::Boolean || node.op == IrOp::String;
}

struct Box {
    IrType type;
    SymbolId value = no_symbol;
    SymbolId empty = no_symbol;
    SymbolId initialized = no_symbol;
};

struct Storage {
    const Box* box;
    SymbolId slot;
};

// A record borrow that is a view (Types.md, Records): of an element of a
// list or an array, or of a component of the record that another borrow
// holds. A box whose record some view borrows has a mode word: 0 when the
// box holds the record itself, 1 + n when it is its view n.
struct View {
    enum class Kind { List, Array, Parent } kind;
    IrType container;                 // the collection, or the parent's box
    std::vector<std::size_t> path;    // components from the parent's record
    IrType index{};                   // an element view's index type
    SymbolId field = no_symbol;       // the box's field holding the container
    SymbolId index_field = no_symbol; // and the one holding the index
};

struct Views {
    std::vector<View> views;
    SymbolId mode = no_symbol;
    SymbolId version = no_symbol;
};

class Materialization {
public:
    explicit Materialization(IrProgram& program) : program_(program) {}
    void run();

private:
    IrProgram& program_;
    std::map<SymbolId, Box> boxes_;
    std::map<SymbolId, Storage> storage_;
    std::map<SymbolId, std::vector<IrNode>> preparations_;
    std::map<SymbolId, Views> views_;

    const IrSymbol& symbol(SymbolId id) const { return program_.symbols[id]; }
    void collect(const IrNode& node);
    const Box* box_holding(const IrType& value) const;
    const Box& new_box(const IrType& value);
    std::size_t add_view(const IrType& box, View view);
    void collect_view(const IrNode& reference);
    void add_view_fields();
    IrNode field(IrNode object, SymbolId member) const;
    IrNode local(SymbolId id, const Span& span) const;
    IrNode bind(SymbolId owner, std::string name, IrNode value, std::vector<IrNode>& body);
    IrNode view_box(IrNode reference, SymbolId owner);
    IrNode read_view(IrNode box, SymbolId owner);
    IrNode write_view(IrNode box, IrNode value, SymbolId owner);
    IrNode checked_container(const View& view, const Views& views, IrNode box, SymbolId owner,
                             std::vector<IrNode>& body);
    IrNode rebuilt(IrNode old, const IrType& type, const std::vector<std::size_t>& path, std::size_t at,
                   IrNode value, SymbolId owner);
    void expand_view_accesses(IrNode& node, SymbolId owner);
    void include_global_overrides();
    void plan();
    IrNode allocate(const Box& box, const Span& span, std::vector<IrNode> arguments = {}) const;
    IrNode value_field(IrNode box) const;
    IrNode storage_load(SymbolId referent, const Span& span) const;
    SymbolId temporary(SymbolId owner, std::string name, const IrNode& initializer);
    void rewrite(IrNode& node, SymbolId owner);
    void address(IrNode& place, const Storage& storage, SymbolId owner);
    void select_box(IrNode& place, const Storage& storage) const;
    void rewrite_initializer(IrNode& node, const Storage& storage, SymbolId owner);
    void preserve_field_store_order(IrNode& node, SymbolId owner);
};

const IrNode& unscoped(const IrNode& node) {
    const auto* place = &node;
    while (place->op == IrOp::ScopedValue && !place->body.empty()) place = &place->body.back();
    return *place;
}

bool view_place(const IrNode& place) {
    return place.op == IrOp::Index || place.op == IrOp::Project;
}

void Materialization::collect(const IrNode& node) {
    if (node.op == IrOp::ReferencePlace && node.operands.size() == 1 && view_place(unscoped(node.operands.front()))) {
        collect_view(node);
    } else if (node.op == IrOp::ReferencePlace) {
        const auto found = boxes_.find(node.type.symbol);
        if (found == boxes_.end() || found->second.value == no_symbol ||
            found->second.empty == no_symbol || found->second.initialized == no_symbol) {
            throw Diagnostic(node.span, "invalid primitive reference layout").with_code("E0899");
        }
        storage_.try_emplace(node.symbol, Storage{&found->second, node.symbol});
    }
    for (const auto* region : {&node.operands, &node.body, &node.alternative})
        for (const auto& child : *region) collect(child);
}

const Box* Materialization::box_holding(const IrType& value) const {
    for (const auto& [layout, box] : boxes_)
        if (box.value != no_symbol && symbol(box.value).type == value) return &box;
    return nullptr;
}

// The box of a record whose component is borrowed when nothing borrowed the
// record itself, as in generic code whose instance names it only here.
const Box& Materialization::new_box(const IrType& value) {
    const auto type = make_reference_box(program_, value, describe_shape(program_, value));
    Box box{type};
    for (SymbolId id = type.symbol + 1; id < program_.symbols.size(); ++id) {
        const auto& entry = symbol(id);
        if (entry.owner == type.symbol && entry.kind == SymbolKind::Field) box.value = id;
        if (entry.owner == type.symbol && entry.kind == SymbolKind::Function)
            (entry.parameters.empty() ? box.empty : box.initialized) = id;
    }
    return boxes_.emplace(type.symbol, box).first->second;
}

std::size_t Materialization::add_view(const IrType& box, View view) {
    auto& views = views_[box.symbol].views;
    for (std::size_t i = 0; i < views.size(); ++i)
        if (views[i].kind == view.kind && views[i].container == view.container && views[i].path == view.path &&
            views[i].index == view.index)
            return i;
    views.push_back(std::move(view));
    return views.size() - 1;
}

// The view `reference` takes, and the borrow of the place under its
// components that the view goes through.
void Materialization::collect_view(const IrNode& reference) {
    const auto& place = unscoped(reference.operands.front());
    if (!boxes_.contains(reference.type.symbol))
        throw Diagnostic(reference.span, "invalid record borrow layout").with_code("E0899");
    if (place.op == IrOp::Index) {
        const auto kind = place.operands.front().type.kind == TypeKind::List ? View::Kind::List : View::Kind::Array;
        add_view(reference.type, View{kind, place.operands.front().type, {}, place.operands[1].type});
        return;
    }
    std::vector<std::size_t> path;
    const auto* root = &place;
    while (root->op == IrOp::Project && root->operands.size() == 1) {
        // The index by value, as the verifier reads it (aggregate_index).
        const auto index = aggregate_index(root->text);
        if (!index) throw Diagnostic(root->span, "invalid record borrow layout").with_code("E0899");
        path.insert(path.begin(), *index);
        root = &root->operands.front();
    }
    root = &unscoped(*root);
    IrType parent;
    if (root->op == IrOp::Field && root->operands.size() == 1 && is_primitive_reference(root->operands.front().type) &&
        boxes_.contains(root->operands.front().type.symbol) &&
        boxes_.at(root->operands.front().type.symbol).value == root->symbol) {
        // A component of the record that an `&R` parameter or a `mut`
        // receiver borrows.
        parent = root->operands.front().type;
    } else {
        const auto* box = box_holding(root->type);
        if (box == nullptr) box = &new_box(root->type);
        parent = box->type;
        if (root->op == IrOp::Index) {
            const auto kind = root->operands.front().type.kind == TypeKind::List ? View::Kind::List : View::Kind::Array;
            add_view(parent, View{kind, root->operands.front().type, {}, root->operands[1].type});
        } else if ((root->op == IrOp::Load || root->op == IrOp::Field) && root->symbol != no_symbol) {
            storage_.try_emplace(root->symbol, Storage{box, root->symbol});
        } else {
            throw Diagnostic(reference.span, "invalid record borrow place").with_code("E0899");
        }
    }
    add_view(reference.type, View{View::Kind::Parent, parent, std::move(path)});
}

IrNode integer(std::size_t value, const Span& span);

// The mode word, the index and version of an element view, and a field for
// each view's container.
void Materialization::add_view_fields() {
    const auto add_field = [&](SymbolId layout, std::string name, IrType type) {
        IrSymbol field{};
        field.kind = SymbolKind::Field;
        field.name = std::move(name);
        field.owner = layout;
        field.span = symbol(layout).span;
        field.type = std::move(type);
        program_.symbols.push_back(std::move(field));
        return static_cast<SymbolId>(program_.symbols.size() - 1);
    };
    for (auto& [layout, views] : views_) {
        views.mode = add_field(layout, "$mode", int32_type);
        // A box that holds its record has mode 0 from its construction.
        for (auto& body : program_.bodies) {
            if (body.owner >= program_.symbols.size() || symbol(body.owner).owner != layout ||
                symbol(body.owner).kind != SymbolKind::Function || symbol(body.owner).name != "init")
                continue;
            auto receiver = operation(IrOp::Receiver, symbol(layout).span, symbol(layout).type, layout);
            auto store = operation(IrOp::Store, symbol(layout).span);
            store.operands.push_back(field(std::move(receiver), views.mode));
            store.operands.push_back(integer(0, symbol(layout).span));
            body.instructions.insert(body.instructions.begin(), std::move(store));
        }
        views.version = add_field(layout, "$version", uint64_type);
        for (std::size_t i = 0; i < views.views.size(); ++i) {
            auto& view = views.views[i];
            view.field = add_field(layout, "$view" + std::to_string(i), view.container);
            if (view.kind != View::Kind::Parent)
                view.index_field = add_field(layout, "$view" + std::to_string(i) + ".index", view.index);
        }
    }
}

IrNode Materialization::field(IrNode object, SymbolId member) const {
    auto result = operation(IrOp::Field, object.span, symbol(member).type, member);
    result.operands.push_back(std::move(object));
    return result;
}

IrNode Materialization::local(SymbolId id, const Span& span) const {
    return operation(IrOp::Load, span, symbol(id).type, id);
}

// `value` saved in a new local of `owner`, initialized at the end of `body`.
IrNode Materialization::bind(SymbolId owner, std::string name, IrNode value, std::vector<IrNode>& body) {
    const auto span = value.span;
    const auto id = temporary(owner, std::move(name), value);
    body.push_back(initialize(id, std::move(value)));
    return local(id, span);
}

IrNode integer(std::size_t value, const Span& span) {
    auto result = operation(IrOp::Integer, span, int32_type);
    result.text = std::to_string(value);
    return result;
}

IrNode binary(std::string op, IrNode left, IrNode right) {
    auto result = operation(IrOp::Binary, left.span, bool_type);
    result.text = std::move(op);
    result.operands.push_back(std::move(left));
    result.operands.push_back(std::move(right));
    return result;
}

IrNode scoped(IrType type, std::vector<IrNode> body, const Span& span) {
    auto result = operation(IrOp::ScopedValue, span, std::move(type));
    result.body = std::move(body);
    return result;
}

// A borrow of an element or a component: a box in the caller's region that
// records the container and the index (and a list's version, so that a
// later access traps after an append or a removal, as a for-each loop
// does), or the borrow of the record that holds the component. The
// container and the index are evaluated once, and the index is checked
// against the bounds here.
IrNode Materialization::view_box(IrNode reference, SymbolId owner) {
    const auto span = reference.span;
    const auto type = reference.type;
    auto place = std::move(reference.operands.front());
    std::vector<IrNode> body;
    while (place.op == IrOp::ScopedValue && !place.body.empty()) {
        for (auto it = place.body.begin(); it != place.body.end() - 1; ++it) {
            rewrite(*it, owner);
            body.push_back(std::move(*it));
        }
        auto last = std::move(place.body.back());
        place = std::move(last);
    }
    auto& views = views_.at(type.symbol);
    const auto& box = boxes_.at(type.symbol);
    std::size_t mode = 0;
    IrNode container, index;
    if (place.op == IrOp::Index) {
        const auto kind = place.operands.front().type.kind == TypeKind::List ? View::Kind::List : View::Kind::Array;
        mode = add_view(type, View{kind, place.operands.front().type, {}, place.operands[1].type});
        rewrite(place.operands[0], owner);
        rewrite(place.operands[1], owner);
        container = bind(owner, "$view.container", std::move(place.operands[0]), body);
        index = bind(owner, "$view.index", std::move(place.operands[1]), body);
        auto element = operation(IrOp::Index, span, place.type);
        element.operands = {container, index};
        auto discard = operation(IrOp::Discard, span);
        discard.operands.push_back(std::move(element));
        body.push_back(std::move(discard));
    } else {
        std::vector<std::size_t> path;
        auto* root = &place;
        while (root->op == IrOp::Project && root->operands.size() == 1) {
            const auto index = aggregate_index(root->text);
            if (!index) throw Diagnostic(root->span, "invalid record borrow layout").with_code("E0899");
            path.insert(path.begin(), *index);
            root = &root->operands.front();
        }
        // A static's read runs its initialization first.
        while (root->op == IrOp::ScopedValue && !root->body.empty()) {
            for (auto it = root->body.begin(); it != root->body.end() - 1; ++it) {
                rewrite(*it, owner);
                body.push_back(std::move(*it));
            }
            auto last = std::move(root->body.back());
            *root = std::move(last);
        }
        IrNode parent;
        if (root->op == IrOp::Field && root->operands.size() == 1 && is_primitive_reference(root->operands.front().type) &&
            boxes_.contains(root->operands.front().type.symbol) &&
            boxes_.at(root->operands.front().type.symbol).value == root->symbol) {
            parent = std::move(root->operands.front());
            rewrite(parent, owner);
        } else {
            const auto* holder = box_holding(root->type);
            auto borrow = operation(IrOp::ReferencePlace, root->span, holder->type,
                                    root->op == IrOp::Index ? no_symbol : root->symbol);
            borrow.operands.push_back(std::move(*root));
            parent = std::move(borrow);
            rewrite(parent, owner);
        }
        mode = add_view(type, View{View::Kind::Parent, parent.type, std::move(path)});
        container = bind(owner, "$view.parent", std::move(parent), body);
    }
    auto allocation = allocate(box, span);
    allocation.text = region_reference;
    auto handle = bind(owner, "$view.box", std::move(allocation), body);
    const auto store = [&](SymbolId member, IrNode value) {
        auto result = operation(IrOp::Store, span);
        result.operands.push_back(field(handle, member));
        result.operands.push_back(std::move(value));
        body.push_back(std::move(result));
    };
    const auto& view = views.views.at(mode);
    if (view.field == no_symbol) throw Diagnostic(span, "invalid record borrow layout").with_code("E0899");
    store(views.mode, integer(mode + 1, span));
    store(view.field, container);
    if (view.kind != View::Kind::Parent) store(view.index_field, index);
    if (view.kind == View::Kind::List) {
        auto version = operation(IrOp::CollectionVersion, span, uint64_type);
        version.operands.push_back(container);
        store(views.version, std::move(version));
    }
    body.push_back(handle);
    return scoped(type, std::move(body), span);
}

// The container of an element view, after the check that a list has not
// changed its length since the borrow: an append or a removal through any
// path makes the access trap with the reason of a for-each loop.
IrNode Materialization::checked_container(const View& view, const Views& views, IrNode box, SymbolId owner,
                                          std::vector<IrNode>& body) {
    auto container = bind(owner, "$view.container", field(box, view.field), body);
    if (view.kind == View::Kind::List) {
        auto now = operation(IrOp::CollectionVersion, box.span, uint64_type);
        now.operands.push_back(container);
        auto check = operation(IrOp::Branch, box.span);
        check.operands.push_back(binary("!=", std::move(now), field(box, views.version)));
        auto failure = operation(IrOp::Fail, box.span);
        failure.text = "iteration";
        check.body.push_back(std::move(failure));
        body.push_back(std::move(check));
    }
    return container;
}

// The record that `box` borrows, read through its view when it has one.
IrNode Materialization::read_view(IrNode box, SymbolId owner) {
    const auto span = box.span;
    const auto found = views_.find(box.type.symbol);
    const auto value = boxes_.at(box.type.symbol).value;
    if (found == views_.end()) return field(std::move(box), value);
    const auto& views = found->second;
    const auto type = symbol(value).type;
    std::vector<IrNode> body;
    auto handle = bind(owner, "$view.box", std::move(box), body);
    IrNode result = field(handle, value);
    for (std::size_t i = views.views.size(); i-- > 0;) {
        const auto& view = views.views[i];
        std::vector<IrNode> arm;
        if (view.kind == View::Kind::Parent) {
            auto parent = read_view(field(handle, view.field), owner);
            for (const auto component : view.path) {
                auto project = operation(IrOp::Project, span, aggregate_parts(program_, parent.type).at(component));
                project.text = std::to_string(component);
                project.operands.push_back(std::move(parent));
                parent = std::move(project);
            }
            arm.push_back(std::move(parent));
        } else {
            auto container = checked_container(view, views, handle, owner, arm);
            auto element = operation(IrOp::Index, span, type);
            element.operands = {std::move(container), field(handle, view.index_field)};
            arm.push_back(std::move(element));
        }
        auto select = operation(IrOp::SelectValue, span, type);
        select.operands.push_back(binary("==", field(handle, views.mode), integer(i + 1, span)));
        select.body.push_back(scoped(type, std::move(arm), span));
        select.alternative.push_back(std::move(result));
        result = std::move(select);
    }
    body.push_back(std::move(result));
    return scoped(type, std::move(body), span);
}

// `old` with the component at `path` (from `at`) replaced by `value`.
IrNode Materialization::rebuilt(IrNode old, const IrType& type, const std::vector<std::size_t>& path, std::size_t at,
                                IrNode value, SymbolId owner) {
    if (at == path.size()) return value;
    const auto span = old.span;
    std::vector<IrNode> body;
    auto saved = bind(owner, "$view.old", std::move(old), body);
    auto tuple = operation(IrOp::Tuple, span, type);
    const auto parts = aggregate_parts(program_, type);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        auto project = operation(IrOp::Project, span, parts[i]);
        project.text = std::to_string(i);
        project.operands.push_back(saved);
        tuple.operands.push_back(i == path[at] ? rebuilt(std::move(project), parts[i], path, at + 1,
                                                         std::move(value), owner)
                                               : std::move(project));
    }
    body.push_back(std::move(tuple));
    return scoped(type, std::move(body), span);
}

// The store of `value` into the record that `box` borrows: the box, then
// the value, then the store through the box's view. A component view reads
// the record that holds it and stores it rebuilt, with nothing between.
IrNode Materialization::write_view(IrNode box, IrNode value, SymbolId owner) {
    const auto span = box.span;
    const auto boxed = boxes_.at(box.type.symbol).value;
    const auto found = views_.find(box.type.symbol);
    auto block = operation(IrOp::Block, span);
    auto handle = bind(owner, "$view.box", std::move(box), block.body);
    auto saved = bind(owner, "$view.value", std::move(value), block.body);
    auto direct = operation(IrOp::Store, span);
    direct.operands.push_back(field(handle, boxed));
    direct.operands.push_back(saved);
    if (found == views_.end()) {
        block.body.push_back(std::move(direct));
        return block;
    }
    const auto& views = found->second;
    std::vector<IrNode> otherwise{std::move(direct)};
    for (std::size_t i = views.views.size(); i-- > 0;) {
        const auto& view = views.views[i];
        std::vector<IrNode> arm;
        if (view.kind == View::Kind::Parent) {
            auto parent = bind(owner, "$view.parent", field(handle, view.field), arm);
            const auto record = symbol(boxes_.at(view.container.symbol).value).type;
            auto changed = rebuilt(read_view(parent, owner), record, view.path, 0, saved, owner);
            arm.push_back(write_view(parent, std::move(changed), owner));
        } else {
            auto container = checked_container(view, views, handle, owner, arm);
            auto element = operation(IrOp::Index, span, symbol(boxed).type);
            element.operands = {std::move(container), field(handle, view.index_field)};
            auto store = operation(IrOp::Store, span);
            store.operands.push_back(std::move(element));
            store.operands.push_back(saved);
            arm.push_back(std::move(store));
        }
        auto branch = operation(IrOp::Branch, span);
        branch.operands.push_back(binary("==", field(handle, views.mode), integer(i + 1, span)));
        branch.body = std::move(arm);
        branch.alternative = std::move(otherwise);
        otherwise.clear();
        otherwise.push_back(std::move(branch));
    }
    for (auto& statement : otherwise) block.body.push_back(std::move(statement));
    return block;
}

// Reads and stores through a record borrow whose box can be a view: the
// `&R` parameters and `mut` receivers that the program's code reads.
void Materialization::expand_view_accesses(IrNode& node, SymbolId owner) {
    const auto borrowed = [&](const IrNode& place) {
        return place.op == IrOp::Field && place.operands.size() == 1 &&
               views_.contains(place.operands.front().type.symbol) &&
               boxes_.at(place.operands.front().type.symbol).value == place.symbol;
    };
    if (node.op == IrOp::Store && node.operands.size() == 2 && borrowed(node.operands.front())) {
        expand_view_accesses(node.operands.front().operands.front(), owner);
        expand_view_accesses(node.operands.back(), owner);
        node = write_view(std::move(node.operands.front().operands.front()), std::move(node.operands.back()), owner);
        return;
    }
    // A component view of what a borrow holds names that borrow's box, which
    // view_box takes as the view's parent; it is not read.
    if (node.op == IrOp::ReferencePlace && node.operands.size() == 1) {
        auto* root = &node.operands.front();
        while (root->op == IrOp::ScopedValue && !root->body.empty()) {
            for (auto it = root->body.begin(); it != root->body.end() - 1; ++it) expand_view_accesses(*it, owner);
            root = &root->body.back();
        }
        if (root->op == IrOp::Project) {
            while (root->op == IrOp::Project && root->operands.size() == 1) root = &root->operands.front();
            if (borrowed(*root)) {
                expand_view_accesses(root->operands.front(), owner);
                return;
            }
        }
    }
    for (auto* region : {&node.operands, &node.body, &node.alternative})
        for (auto& child : *region) expand_view_accesses(child, owner);
    if (borrowed(node)) node = read_view(std::move(node.operands.front()), owner);
}

void Materialization::include_global_overrides() {
    std::map<SymbolId, std::vector<SymbolId>> related;
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& entry = symbol(id);
        if (entry.kind == SymbolKind::Global && entry.overrides != no_symbol &&
            symbol(entry.overrides).kind == SymbolKind::Global) {
            related[id].push_back(entry.overrides);
            related[entry.overrides].push_back(id);
        }
    }
    std::vector<SymbolId> pending;
    for (const auto& [referent, storage] : storage_)
        if (related.contains(referent)) pending.push_back(referent);
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        for (const auto id : related.at(current)) {
            if (storage_.try_emplace(id, Storage{storage_.at(current).box, id}).second)
                pending.push_back(id);
        }
    }
}

IrNode Materialization::allocate(const Box& box, const Span& span, std::vector<IrNode> arguments) const {
    auto result = operation(IrOp::Allocate, span, box.type, arguments.empty() ? box.empty : box.initialized);
    result.operands = std::move(arguments);
    return result;
}

IrNode Materialization::value_field(IrNode box) const {
    const auto value = boxes_.at(box.type.symbol).value;
    auto result = operation(IrOp::Field, box.span, symbol(value).type, value);
    result.operands.push_back(std::move(box));
    return result;
}

IrNode Materialization::storage_load(SymbolId referent, const Span& span) const {
    const auto& target = symbol(referent);
    const auto& storage = storage_.at(referent);
    if (target.kind != SymbolKind::Field)
        return operation(IrOp::Load, span, storage.box->type, storage.slot);
    auto result = operation(IrOp::Field, span, storage.box->type, storage.slot);
    result.operands.push_back(operation(IrOp::Receiver, span, symbol(target.owner).type, target.owner));
    return result;
}

SymbolId Materialization::temporary(SymbolId owner, std::string name, const IrNode& initializer) {
    IrSymbol local{};
    local.kind = SymbolKind::Local;
    local.name = std::move(name);
    local.owner = owner;
    local.span = initializer.span;
    local.type = initializer.type;
    const auto id = program_.symbols.size();
    program_.symbols.push_back(std::move(local));
    return id;
}

void Materialization::plan() {
    for (auto& [id, storage] : storage_) {
        const auto kind = symbol(id).kind;
        const auto owner = symbol(id).owner;
        const auto span = symbol(id).span;
        const auto& box = *storage.box;
        if (symbol(id).type != symbol(box.value).type || symbol(id).constant ||
            (kind != SymbolKind::Local && kind != SymbolKind::Parameter &&
             kind != SymbolKind::Field && kind != SymbolKind::Global)) {
            throw Diagnostic(span, "invalid primitive reference storage").with_code("E0899");
        }
        if (kind == SymbolKind::Parameter) {
            const auto initial = operation(IrOp::Load, span, symbol(id).type, id);
            auto value = allocate(box, span, {initial});
            value.text = region_reference;
            storage.slot = temporary(owner, "$reference_" + symbol(id).name, value);
            preparations_[owner].push_back(initialize(storage.slot, std::move(value), parameter_preparation));
        } else {
            program_.symbols[id].type = box.type;
            if (kind == SymbolKind::Field || kind == SymbolKind::Global) {
                const auto marker = kind == SymbolKind::Field ? field_preparation : global_preparation;
                auto allocation = allocate(box, span);
                if (kind == SymbolKind::Global) allocation.text = static_reference;
                preparations_[owner].push_back(initialize(id, std::move(allocation), marker));
            }
        }
    }
}

void Materialization::address(IrNode& place, const Storage& storage, SymbolId owner) {
    if (place.op == IrOp::ScopedValue) {
        for (auto it = place.body.begin(); it != place.body.end() - 1; ++it)
            rewrite(*it, owner);
        address(place.body.back(), storage, owner);
    } else {
        for (auto& operand : place.operands) rewrite(operand, owner);
        select_box(place, storage);
    }
    place.type = storage.box->type;
}

void Materialization::select_box(IrNode& place, const Storage& storage) const {
    const auto& slot = symbol(storage.slot);
    // A private module member belongs to its declaring module even when an
    // inherited method runs with a derived receiver. Module qualifiers have
    // no runtime evaluation to preserve.
    if (slot.kind == SymbolKind::Global && !slot.exported && !place.operands.empty() &&
        place.operands.front().type.kind == TypeKind::Module) {
        place.operands.clear();
    }
    place.symbol = storage.slot;
    place.type = storage.box->type;
}

void Materialization::rewrite_initializer(IrNode& node, const Storage& storage, SymbolId owner) {
    const auto kind = symbol(node.symbol).kind;
    if (kind == SymbolKind::Local) {
        auto allocation = allocate(*storage.box, node.span, std::move(node.operands));
        allocation.text = region_reference;
        node.operands.clear();
        node.operands.push_back(std::move(allocation));
        return;
    }
    // The storage itself has already been prepared. Evaluate the value at
    // the original initialization site and fill the existing box.
    auto source = std::move(node.operands.front());
    auto destination = value_field(storage_load(node.symbol, node.span));
    node.op = IrOp::Store;
    node.symbol = no_symbol;
    // Only an originally literal global is visible before startup.
    if (kind == SymbolKind::Global && literal_primitive(source)) node.text = global_value;
    node.operands = {std::move(destination), std::move(source)};
    if (kind == SymbolKind::Field) preserve_field_store_order(node, owner);
}

void Materialization::preserve_field_store_order(IrNode& node, SymbolId owner) {
    // A source field write evaluates the receiver and the value before it
    // touches the field. Loading its box must not fault before value effects.
    auto& receiver = node.operands[0].operands.front().operands.front();
    auto& value = node.operands[1];
    const auto receiver_slot = temporary(owner, "$reference_receiver", receiver);
    const auto value_slot = temporary(owner, "$reference_value", value);
    auto saved_receiver = initialize(receiver_slot, std::move(receiver));
    auto saved_value = initialize(value_slot, std::move(value));
    receiver = operation(IrOp::Load, saved_receiver.span, symbol(receiver_slot).type, receiver_slot);
    value = operation(IrOp::Load, saved_value.span, symbol(value_slot).type, value_slot);
    auto block = operation(IrOp::Block, node.span);
    block.body.push_back(std::move(saved_receiver));
    block.body.push_back(std::move(saved_value));
    block.body.push_back(std::move(node));
    node = std::move(block);
}

void Materialization::rewrite(IrNode& node, SymbolId owner) {
    if (node.op == IrOp::ReferencePlace && node.operands.size() == 1 && view_place(unscoped(node.operands.front()))) {
        node = view_box(std::move(node), owner);
        return;
    }
    if (node.op == IrOp::ReferencePlace) {
        auto place = std::move(node.operands.front());
        address(place, storage_.at(node.symbol), owner);
        place.span = node.span;
        node = std::move(place);
        return;
    }
    const bool field_store = node.op == IrOp::Store && node.operands.front().op == IrOp::Field &&
        storage_.contains(node.operands.front().symbol);
    for (auto* region : {&node.operands, &node.body, &node.alternative})
        for (auto& child : *region) rewrite(child, owner);
    if (field_store) {
        preserve_field_store_order(node, owner);
    } else if (const auto found = storage_.find(node.symbol); found != storage_.end()) {
        if (node.op == IrOp::Initialize) {
            rewrite_initializer(node, found->second, owner);
        } else if (node.op == IrOp::Load || node.op == IrOp::Field) {
            const bool retained = node.op == IrOp::Field && cell_class(program_, symbol(node.symbol).owner) &&
                                  trusted_pointer_declaration(program_, owner);
            select_box(node, found->second);
            node = value_field(std::move(node));
            if (retained) node.text = retained_cell_field;
        }
    }
}

void Materialization::run() {
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& entry = symbol(id);
        if (entry.kind == SymbolKind::Class && is_primitive_reference(entry.type))
            boxes_.emplace(id, Box{entry.type});
    }
    if (boxes_.empty()) return;
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& entry = symbol(id);
        const auto box = boxes_.find(entry.owner);
        if (box == boxes_.end()) continue;
        if (entry.kind == SymbolKind::Field && entry.name == "$value") {
            box->second.value = id;
        } else if (entry.kind == SymbolKind::Function && entry.name == "init") {
            if (entry.parameters.empty()) box->second.empty = id;
            else if (entry.parameters.size() == 1) box->second.initialized = id;
        }
    }
    for (const auto& body : program_.bodies)
        for (const auto& node : body.instructions) collect(node);
    if (storage_.empty() && views_.empty()) return;
    // Every borrow box describes its owner. A region or static box has
    // a nil owner. A field's box retains the object that owns the field.
    for (const auto& [layout, box] : boxes_) {
        if (box.value == no_symbol) continue;
        IrSymbol field{};
        field.kind = SymbolKind::Field;
        field.name = "$owner";
        field.owner = layout;
        field.span = symbol(layout).span;
        field.type = symbol(symbol(layout).base).type;
        program_.symbols.push_back(std::move(field));
    }
    include_global_overrides();
    plan();
    add_view_fields();
    const auto box_function = [&](SymbolId function) {
        return function < program_.symbols.size() && boxes_.contains(symbol(function).owner);
    };
    for (auto& body : program_.bodies) {
        if (!views_.empty() && !box_function(body.owner))
            for (auto& node : body.instructions) expand_view_accesses(node, body.owner);
        for (auto& node : body.instructions) rewrite(node, body.owner);
        if (const auto found = preparations_.find(body.owner); found != preparations_.end()) {
            auto& prefix = found->second;
            body.instructions.insert(body.instructions.begin(),
                                     std::make_move_iterator(prefix.begin()), std::make_move_iterator(prefix.end()));
            preparations_.erase(found);
        }
    }
    for (auto& [owner, instructions] : preparations_)
        program_.bodies.push_back({owner, std::move(instructions)});
}

} // namespace

bool is_primitive_reference(const IrType& type) {
    return type.kind == TypeKind::Object && type.name.starts_with('&');
}

IrType make_reference_box(IrProgram& program, const IrType& referent, const std::string& written) {
    const Span built_in{"<reference:" + written + ">"};
    const auto add = [&](IrSymbol item) {
        program.symbols.push_back(std::move(item));
        return static_cast<SymbolId>(program.symbols.size() - 1);
    };
    SymbolId base = no_symbol;
    for (const auto& item : program.symbols)
        if (item.kind == SymbolKind::Class && item.name == "$reference" && is_primitive_reference(item.type)) {
            base = item.base;
            break;
        }
    IrSymbol file{};
    file.kind = SymbolKind::File;
    file.name = built_in.file;
    file.span = built_in;
    const auto file_id = add(std::move(file));
    IrSymbol layout{};
    layout.kind = SymbolKind::Class;
    layout.name = "$reference";
    layout.span = built_in;
    layout.owner = file_id;
    layout.base = base;
    const auto layout_id = add(std::move(layout));
    const IrType type{TypeKind::Object, "&" + written, layout_id, {}};
    program.symbols[layout_id].type = type;
    IrSymbol value{};
    value.kind = SymbolKind::Field;
    value.name = "$value";
    value.span = built_in;
    value.owner = layout_id;
    value.type = referent;
    const auto value_id = add(std::move(value));
    const auto constructor = [&](bool initial) {
        IrSymbol function{};
        function.kind = SymbolKind::Function;
        function.name = "init";
        function.span = built_in;
        function.owner = layout_id;
        function.has_body = true;
        const auto id = add(std::move(function));
        std::vector<IrNode> body;
        if (initial) {
            IrSymbol parameter{};
            parameter.kind = SymbolKind::Parameter;
            parameter.name = "$initial";
            parameter.span = built_in;
            parameter.owner = id;
            parameter.type = referent;
            const auto parameter_id = add(std::move(parameter));
            program.symbols[id].parameters.push_back(parameter_id);
            auto field = operation(IrOp::Field, built_in, referent, value_id);
            field.operands.push_back(operation(IrOp::Receiver, built_in, type, layout_id));
            auto store = operation(IrOp::Store, built_in);
            store.operands.push_back(std::move(field));
            store.operands.push_back(operation(IrOp::Load, built_in, referent, parameter_id));
            body.push_back(std::move(store));
        }
        program.bodies.push_back({id, std::move(body)});
        return id;
    };
    const auto initialized = constructor(true);
    const auto empty = constructor(false);
    program.symbols[empty].overload_group = initialized;
    return type;
}

void materialize_reference_storage(IrProgram& program) {
    Materialization(program).run();
}

ReferencePreparation reference_preparation(const IrNode& node) {
    if (node.op == IrOp::Initialize && node.operands.size() == 1 &&
        node.operands.front().op == IrOp::Allocate && is_primitive_reference(node.operands.front().type)) {
        if (node.text == parameter_preparation) return ReferencePreparation::Parameter;
        if (node.text == field_preparation) return ReferencePreparation::Field;
        if (node.text == global_preparation) return ReferencePreparation::GlobalBox;
    }
    if (node.op == IrOp::Store && node.text == global_value && node.operands.size() == 2 &&
        node.operands.front().op == IrOp::Field && literal_primitive(node.operands.back()))
        return ReferencePreparation::GlobalValue;
    return ReferencePreparation::None;
}

} // namespace neura
