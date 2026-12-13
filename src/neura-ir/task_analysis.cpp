#include "task_analysis.hpp"

#include "frozen.hpp"
#include "pointer_safety.hpp"

#include "attributes.hpp"
#include "host_binding.hpp"
#include "kernel_signature.hpp"
#include "monitors.hpp"
#include "purity.hpp"
#include "tags.hpp"
#include "value_record.hpp"
#include "optional_layout.hpp"
#include "reference_storage.hpp"

#include <algorithm>
#include <functional>

namespace neura {
namespace {

template <typename Visit>
void each_node(const std::vector<IrNode>& nodes, const Visit& visit) {
    for (const auto& node : nodes) {
        visit(node);
        each_node(node.operands, visit);
        each_node(node.body, visit);
        each_node(node.alternative, visit);
    }
}

template <typename Visit>
void each_node(std::vector<IrNode>& nodes, const Visit& visit) {
    for (auto& node : nodes) {
        visit(node);
        each_node(node.operands, visit);
        each_node(node.body, visit);
        each_node(node.alternative, visit);
    }
}

bool polled(IrOp op) {
    return op == IrOp::Loop || op == IrOp::Call || op == IrOp::VirtualCall || op == IrOp::CallClosure;
}

std::string display(const IrType& type) {
    if (type.kind == TypeKind::Array || type.kind == TypeKind::List) {
        const auto element = type.arguments.empty() ? std::string("?") : display(type.arguments.front());
        return type.kind == TypeKind::Array ? element + "[]" : "List<" + element + ">";
    }
    if (type.kind == TypeKind::Tuple) {
        std::string text = "(";
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
            text += (i == 0 ? "" : ", ") + display(type.arguments[i]);
        }
        return text + (type.arguments.size() == 1 ? ",)" : ")");
    }
    return type.name.empty() ? std::string("value") : type.name;
}

} // namespace

bool has_spawn(const IrProgram& program) {
    bool found = false;
    for (const auto& body : program.bodies) {
        each_node(body.instructions, [&](const IrNode& node) { found = found || node.op == IrOp::Spawn; });
        if (found) return true;
    }
    return false;
}

bool uses_tasks(const IrProgram& program) {
    bool found = false;
    for (const auto& body : program.bodies) {
        each_node(body.instructions, [&](const IrNode& node) {
            found = found || node.op == IrOp::Spawn || node.op == IrOp::TaskScope || node.op == IrOp::SchedulerCall;
        });
        if (found) return true;
    }
    return false;
}

void insert_polls(IrProgram& program) {
    // The flag is a function of the whole program: a module compiled alone
    // carries none, and gains them when it is linked into a program that
    // uses tasks (Concurrency.md section 10.2). A program that never spawns
    // still needs them when it uses a scheduler operation: a poll is where a
    // lone task that computes lets the driver deliver a completion or a
    // deadline it is waiting for.
    const bool concurrent = uses_tasks(program);
    for (auto& body : program.bodies) {
        each_node(body.instructions, [&](IrNode& node) { node.poll = concurrent && polled(node.op); });
    }
}

TaskAnalysis::TaskAnalysis(const IrProgram& program) : program_(program), dispatch_(program) {
    for (const auto& body : program.bodies) bodies_.emplace(body.owner, &body);
    for (SymbolId id = 0; id < program.symbols.size(); ++id) {
        const auto& item = program.symbols[id];
        if (item.kind == SymbolKind::Field && valid(item.owner)) fields_[item.owner].push_back(id);
        if (item.kind == SymbolKind::Variant && valid(item.owner)) variants_[item.owner].push_back(id);
        if (item.kind == SymbolKind::Class && valid(item.base)) derived_[item.base].push_back(id);
        if (item.kind == SymbolKind::Function && item.name == "$invoke" && valid(item.owner)) {
            invokes_.emplace(item.owner, id);
        }
        if (item.kind == SymbolKind::Function && item.name == "deinit" && valid(item.owner)) {
            destructors_[item.owner].push_back(id);
        }
        if (item.kind == SymbolKind::Function) {
            // Every function this one overrides, directly or through a chain.
            std::set<SymbolId> seen;
            for (auto base = item.overrides; valid(base) && seen.insert(base).second; base = symbol(base).overrides) {
                overriders_[base].push_back(id);
            }
        }
    }
    find_created_closures();
    find_stray_accesses();
    find_borrowed_fields();
    summarize();
}

// The fields that reference materialization will keep in a primitive
// reference box: the referent of every '&' in every body, reachable or not,
// as materialize_reference_storage collects them. A borrow of a record's
// component (a reference_place without a symbol, value_record.hpp) keeps
// the field at the root of its path in the record's box, as
// Materialization::collect_view does, unless the root is a component of a
// record that an '&R' parameter or a 'mut' receiver already borrows, or an
// element of an array or a list, whose container keeps the view.
void TaskAnalysis::find_borrowed_fields() {
    const auto unscoped = [](const IrNode& node) -> const IrNode& {
        const auto* place = &node;
        while (place->op == IrOp::ScopedValue && !place->body.empty()) place = &place->body.back();
        return *place;
    };
    for (const auto& body : program_.bodies) {
        each_node(body.instructions, [&](const IrNode& node) {
            if (node.op != IrOp::ReferencePlace) return;
            if (valid(node.symbol)) {
                if (symbol(node.symbol).kind == SymbolKind::Field) borrowed_fields_.try_emplace(node.symbol, node.span);
                return;
            }
            if (node.operands.empty()) return;
            const auto* root = &unscoped(node.operands.front());
            while ((root->op == IrOp::Field || root->op == IrOp::Project) && root->operands.size() == 1 &&
                   (root->operands.front().type.kind == TypeKind::Record ||
                    root->operands.front().type.kind == TypeKind::Tuple))
                root = &unscoped(root->operands.front());
            if (root->op == IrOp::Field && root->operands.size() == 1 && valid(root->symbol) &&
                symbol(root->symbol).kind == SymbolKind::Field && !is_primitive_reference(root->operands.front().type))
                borrowed_fields_.try_emplace(root->symbol, node.span);
        });
    }
}

bool TaskAnalysis::field_transferable(SymbolId field, bool item) const {
    return !borrowed_fields_.contains(field) && transferable_in(symbol(field).type, item);
}

SymbolId TaskAnalysis::closure_of(SymbolId function) const {
    if (!valid(function) || symbol(function).kind != SymbolKind::Function) return no_symbol;
    const auto owner = symbol(function).owner;
    return capture_layout(owner) ? owner : no_symbol;
}

// Execution starts in the program's own code and in initializers. From
// there, a body can run what it calls, and a closure's body can run once code
// that can run has allocated the closure. Library functions that nothing
// reaches allocate nothing.
void TaskAnalysis::find_created_closures() {
    std::set<SymbolId> reached;
    std::vector<SymbolId> pending;
    const auto reach = [&](SymbolId owner) {
        if (valid(owner) && reached.insert(owner).second) pending.push_back(owner);
    };
    for (const auto& body : program_.bodies) {
        if (!valid(body.owner)) continue;
        // Any of the program's own functions may be an entry, and an
        // initializer runs without being called.
        if (!library_code(body.owner) || symbol(body.owner).kind != SymbolKind::Function) reach(body.owner);
    }
    while (!pending.empty()) {
        const auto owner = pending.back();
        pending.pop_back();
        const auto body = bodies_.find(owner);
        if (body == bodies_.end()) continue;
        each_node(body->second->instructions, [&](const IrNode& node) {
            if (node.op == IrOp::Allocate && valid(node.symbol) && capture_layout(symbol(node.symbol).owner)) {
                // The closure exists from here on; any call through its type
                // may run its body.
                const auto layout = symbol(node.symbol).owner;
                if (created_.insert(layout).second) {
                    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
                        if (closure_of(id) == layout) reach(id);
                    }
                }
            }
            std::vector<std::pair<SymbolId, Span>> out;
            callees(node, out);
            for (const auto& [callee, span] : out) {
                // A closure's body is reached through its creation above.
                if (closure_of(callee) == no_symbol) reach(callee);
            }
        });
    }
}

bool TaskAnalysis::signature_layout(SymbolId cls) const {
    return valid(cls) && symbol(cls).kind == SymbolKind::Class && symbol(cls).name.starts_with("$signature");
}

bool TaskAnalysis::capture_layout(SymbolId cls) const {
    return valid(cls) && symbol(cls).kind == SymbolKind::Class && symbol(cls).name.starts_with("$closure");
}

// The handles of Std.Concurrent are identities of scheduler state. Task and
// Scope are scope-bound instead (section 4.3).
bool TaskAnalysis::concurrent_handle(SymbolId cls) const {
    if (!valid(cls) || symbol(cls).kind != SymbolKind::Class) return false;
    const auto file = source_file(program_, cls);
    if (file == no_symbol) return false;
    const auto& path = symbol(file).library_path;
    return path.starts_with("std/concurrent/") && path != "std/concurrent/task.nra" &&
           path != "std/concurrent/scope.nra";
}

// A specialization of Std.Concurrent.Guarded, and code in its own file.
bool TaskAnalysis::guarded_class(SymbolId cls) const {
    if (!valid(cls) || symbol(cls).kind != SymbolKind::Class) return false;
    const auto& name = symbol(cls).name;
    if (name != "Guarded" && !name.starts_with("Guarded<")) return false;
    const auto file = source_file(program_, cls);
    return file != no_symbol && symbol(file).library_path == "std/concurrent/guarded.nra";
}

bool TaskAnalysis::in_guarded_library(SymbolId owner) const {
    const auto file = source_file(program_, owner);
    return file != no_symbol && symbol(file).library_path == "std/concurrent/guarded.nra";
}

std::vector<SymbolId> TaskAnalysis::all_fields(SymbolId cls) const {
    std::vector<SymbolId> result;
    std::set<SymbolId> seen;
    for (auto scope = cls; valid(scope) && seen.insert(scope).second; scope = symbol(scope).base) {
        if (const auto found = fields_.find(scope); found != fields_.end()) {
            result.insert(result.end(), found->second.begin(), found->second.end());
        }
    }
    return result;
}

bool TaskAnalysis::fields_transferable(SymbolId cls) const {
    const auto fields = all_fields(cls);
    return std::ranges::all_of(fields, [&](SymbolId field) { return field_transferable(field, false); });
}

// Section 8.1: the state of a monitor is reached only by its own methods,
// through their receiver, so holding the receiver's guard covers it. A field
// read or written through any other object, and a call of a hidden method on
// one, is a stray access.
void TaskAnalysis::find_stray_accesses() {
    const auto declared_monitor = [&](SymbolId cls) {
        return valid(cls) && symbol(cls).kind == SymbolKind::Class &&
               has_attribute(symbol(cls), AttributeId::ClassShareable);
    };
    const auto describe = [&](SymbolId owner) {
        if (!valid(owner)) return std::string("code");
        if (symbol(owner).name == "$invoke") return std::string("a function value");
        // The body of a synchronized method runs as its locked copy.
        auto name = symbol(owner).name;
        if (name.starts_with("$locked.")) name = name.substr(8);
        // The copy of a private method also names its original's symbol.
        if (!name.empty() && name.front() >= '0' && name.front() <= '9') name = name.substr(name.find('.') + 1);
        return "'" + name + "'";
    };
    for (const auto& body : program_.bodies) {
        const auto owner = body.owner;
        // A method or a field initializer, whose receiver is the instance.
        const bool method = valid(owner) && (symbol(owner).kind == SymbolKind::Class ||
                                             (symbol(owner).kind == SymbolKind::Function && valid(symbol(owner).owner) &&
                                              symbol(symbol(owner).owner).kind == SymbolKind::Class &&
                                              !capture_layout(symbol(owner).owner)));
        // A compound assignment to a field (count += 1) keeps its place's
        // object in a constant local of the compiler's own: where that
        // object is the receiver, the local is the receiver. A local the
        // program names stays another reference.
        std::set<SymbolId> receivers;
        if (method) {
            std::set<SymbolId> stored;
            each_node(body.instructions, [&](const IrNode& node) {
                if (!valid(node.symbol) || symbol(node.symbol).kind != SymbolKind::Local) return;
                if (node.op == IrOp::Store) stored.insert(node.symbol);
                if (node.op != IrOp::Initialize) return;
                const bool first = !stored.contains(node.symbol) && !receivers.contains(node.symbol);
                stored.insert(node.symbol);
                if (first && symbol(node.symbol).constant && symbol(node.symbol).name.starts_with('$') &&
                    node.operands.size() == 1 && node.operands.front().op == IrOp::Receiver) {
                    receivers.insert(node.symbol);
                } else {
                    receivers.erase(node.symbol);
                }
            });
        }
        each_node(body.instructions, [&](const IrNode& node) {
            const bool through_receiver =
                method && !node.operands.empty() &&
                (node.operands.front().op == IrOp::Receiver ||
                 (node.operands.front().op == IrOp::Load && receivers.contains(node.operands.front().symbol)));
            if (node.op == IrOp::Field && valid(node.symbol) && symbol(node.symbol).kind == SymbolKind::Field) {
                const auto cls = symbol(node.symbol).owner;
                if (!declared_monitor(cls) || through_receiver || stray_access_.contains(cls)) return;
                stray_access_.emplace(cls, Problem{describe(owner) + " uses the field '" + symbol(node.symbol).name +
                                                       "' of an instance other than its receiver, without that "
                                                       "instance's guard",
                                                   node.span});
            }
            if ((node.op == IrOp::Call || node.op == IrOp::VirtualCall) && valid(node.symbol)) {
                const auto& target = symbol(node.symbol);
                const auto cls = target.owner;
                if (target.kind != SymbolKind::Function || !declared_monitor(cls) || target.exported ||
                    synchronized_method(target) || target.name == "init" || target.name == "deinit" ||
                    through_receiver || stray_access_.contains(cls))
                    return;
                stray_access_.emplace(cls, Problem{describe(owner) + " calls the hidden method '" + target.name +
                                                       "' of an instance other than its receiver, without that "
                                                       "instance's guard",
                                                   node.span});
            }
        });
    }
}

std::optional<TaskAnalysis::Problem> TaskAnalysis::shareable_problem(SymbolId cls) const {
    if (!valid(cls) || symbol(cls).kind != SymbolKind::Class) return Problem{"it is not a class", {}};
    const auto& item = symbol(cls);
    if (const auto marked = not_thread_safe_class(cls); marked != no_symbol) {
        return Problem{marked == cls ? "it is marked .NotThreadSafe"
                                     : "it extends '" + symbol(marked).name + "', which is marked .NotThreadSafe",
                       tag_span(symbol(marked), TagId::NotThreadSafe).value_or(symbol(marked).span)};
    }
    if (!has_attribute(item, AttributeId::ClassShareable)) {
        if (const auto problem = monitor_problem(program_, cls)) return Problem{problem->text, problem->span};
        return Problem{"it is not a monitor", item.span};
    }
    for (const auto field : all_fields(cls)) {
        // A borrowed field is kept in the program's reference box for its
        // type, which is not transferable (section 8.1), even where the
        // borrow lasts only for a call under the guard.
        if (const auto borrowed = borrowed_fields_.find(field); borrowed != borrowed_fields_.end()) {
            return Problem{"its field '" + symbol(field).name + "' is borrowed with '&' here, and tasks cannot share "
                                                               "a borrowed field",
                           borrowed->second,
                           "copy the field to a local, pass '&' of the local, and assign the local back to the field "
                           "in the same method: let value = " + symbol(field).name + "; f(&value); " +
                               symbol(field).name + " = value;"};
        }
        if (transferable(symbol(field).type)) continue;
        return Problem{"its field '" + symbol(field).name + "' has the type " + display(symbol(field).type) +
                           ", which is not transferable",
                       symbol(field).span};
    }
    std::set<SymbolId> seen;
    for (auto scope = cls; valid(scope) && seen.insert(scope).second; scope = symbol(scope).base) {
        if (const auto found = stray_access_.find(scope); found != stray_access_.end()) return found->second;
    }
    if (const auto found = derived_.find(cls); found != derived_.end()) {
        for (const auto derived : found->second) {
            if (const auto problem = shareable_problem(derived)) {
                return Problem{"its subclass '" + symbol(derived).name + "' is not shareable: " + problem->text,
                               problem->span};
            }
        }
    }
    return std::nullopt;
}

// Records a class's or enum's answer. While it was computed, it was assumed
// transferable, so that a type that reaches itself is transferable when its
// other parts are (section 5.1). Answers settled as true since then may rest on
// that assumption: when the answer is false they are dropped, to be computed
// again, so no answer depends on which type was asked about first. An answer
// of false needs no such care, because assuming more types transferable can
// only make more of them so.
void TaskAnalysis::settle(std::map<SymbolId, bool>& cache, SymbolId id, bool result, std::size_t settled) const {
    if (!result) {
        for (std::size_t i = settled; i < settled_.size(); ++i) settled_[i].first->erase(settled_[i].second);
        settled_.resize(settled);
    }
    cache[id] = result;
    if (result) settled_.emplace_back(&cache, id);
}

bool TaskAnalysis::class_transferable(SymbolId cls, bool item) const {
    if (!valid(cls) || symbol(cls).kind != SymbolKind::Class) return false;
    auto& cache = class_cache_[item ? 1 : 0];
    if (const auto known = cache.find(cls); known != cache.end()) return known->second;
    // A type that reaches itself is transferable when its other parts are.
    cache[cls] = true;
    const auto settled = settled_.size();
    const auto parts = [&](SymbolId layout) {
        return std::ranges::all_of(all_fields(layout), [&](SymbolId field) { return field_transferable(field, item); });
    };
    bool result = false;
    if (const auto pointer = pointer_class(program_, cls);
        pointer == PointerKind::Shared || pointer == PointerKind::Weak || pointer == PointerKind::Soft ||
        pointer == PointerKind::SharedGroup || pointer == PointerKind::SoftCell) {
        // Tasks may share a pointer to a target that never changes. A parallel
        // item runs in a heap of its own and cannot share it.
        const auto* target = pointer_value_type(program_, cls);
        result = !item && target && target->kind != TypeKind::TypeParameter && !mutable_part(program_, *target) &&
                 transferable_in(*target, false);
    } else if (pointer == PointerKind::Atomic || pointer == PointerKind::Locked) {
        // Their targets are deeply immutable, or reached only under a guard;
        // their identity is what tasks share, so an item cannot receive one.
        result = !item;
    } else if (signature_layout(cls)) {
        // Section 5.2's union rule, applied to values: a function value is
        // transferable when every closure of its type that the program can
        // create is.
        result = true;
        if (const auto found = derived_.find(cls); found != derived_.end()) {
            result = std::ranges::all_of(found->second, [&](SymbolId layout) {
                return !created_.contains(layout) || parts(layout);
            });
        }
    } else if (capture_layout(cls)) {
        result = parts(cls);
    } else if (concurrent_handle(cls) && not_thread_safe_class(cls) == no_symbol) {
        // A #NotThreadSafe class in std/concurrent (Pending<T>, Started<T>)
        // is not a shared handle: the tag is checked first, below.
        // A handle is an identity of this run's scheduler state, shared by
        // reference. A parallel item runs in a heap of its own and would
        // receive a copy whose updates are lost, so a handle cannot enter one.
        result = !item && parts(cls);
    } else if (not_thread_safe_class(cls) != no_symbol) {
        result = false;
    } else if (has_tag(symbol(cls), TagId::Immutable)) {
        // No field changes after construction, so a task that receives the
        // instance shares nothing that can change, and an item receives a
        // copy. A specialization of a generic class is transferable when its
        // fields are. Every subclass is #Immutable too.
        result = parts(cls);
        if (const auto found = derived_.find(cls); result && found != derived_.end()) {
            result = std::ranges::all_of(found->second, [&](SymbolId derived) {
                return class_transferable(derived, item);
            });
        }
    } else if (!item && has_attribute(symbol(cls), AttributeId::ClassShareable)) {
        // A monitor is shared, not copied: an isolated item, which has its
        // own heap and no scheduler, cannot receive one.
        result = !shareable_problem(cls);
    }
    settle(cache, cls, result, settled);
    return result;
}

bool TaskAnalysis::transferable_in(const IrType& type, bool item) const {
    switch (type.kind) {
    case TypeKind::Bool:
    case TypeKind::Integer:
    case TypeKind::Char:
    case TypeKind::Float:
    case TypeKind::String:
        return true;
    case TypeKind::Table:
        return transferable_in(type.arguments.back(), item);
    case TypeKind::Tuple:
        return std::ranges::all_of(type.arguments, [&](const IrType& part) { return transferable_in(part, item); });
    case TypeKind::Enum: {
        if (!valid(type.symbol)) return false;
        auto& cache = enum_cache_[item ? 1 : 0];
        if (const auto known = cache.find(type.symbol); known != cache.end()) return known->second;
        cache[type.symbol] = true;
        const auto settled = settled_.size();
        bool result = true;
        if (const auto found = variants_.find(type.symbol); found != variants_.end()) {
            for (const auto variant : found->second) {
                result = result && std::ranges::all_of(symbol(variant).payload_types, [&](const IrType& payload) {
                    return transferable_in(payload, item);
                });
            }
        }
        settle(cache, type.symbol, result, settled);
        return result;
    }
    case TypeKind::Object:
        return class_transferable(type.symbol, item);
    case TypeKind::Record:
        // A record is its components' words, copied as a tuple's are, so it
        // is transferable when its components are. It cannot hold itself
        // inline (E0448), so a cycle passes through an enum or a class, whose
        // answers are cached.
        return valid(type.symbol) && std::ranges::all_of(record_component_types(program_, type), [&](const IrType& part) {
                   return transferable_in(part, item);
               });
    default:
        // Arrays and lists can be assigned through; a module, a type
        // parameter, and an unspecialized callable are not values here.
        return false;
    }
}

void TaskAnalysis::explain_class(Diagnostic& error, const IrType& type) const {
    std::set<std::string> seen;
    explain_part(error, type, seen);
}

// The part of a tuple, an optional, a payload enum or a record that keeps it
// from crossing, followed to the class that is the reason, each type once.
void TaskAnalysis::explain_part(Diagnostic& error, const IrType& type, std::set<std::string>& seen) const {
    if (!seen.insert(display(type)).second) return;
    if (type.kind == TypeKind::Tuple) {
        for (const auto& element : type.arguments) {
            if (transferable(element) || seen.contains(display(element))) continue;
            error.note("a value of type " + display(type) + " holds a value of type " + display(element));
            explain_part(error, element, seen);
            return;
        }
        return;
    }
    if (type.kind == TypeKind::Enum && valid(type.symbol)) {
        if (const auto payload = library_optional_payload(program_, type.symbol)) {
            if (!transferable(*payload)) {
                error.note("an optional crosses between tasks when its payload, " + display(*payload) + ", can");
                explain_part(error, *payload, seen);
            }
            return;
        }
        if (const auto found = variants_.find(type.symbol); found != variants_.end()) {
            for (const auto variant : found->second) {
                for (const auto& payload : symbol(variant).payload_types) {
                    // A part already explained closes a cycle: the reason is elsewhere.
                    if (transferable(payload) || seen.contains(display(payload))) continue;
                    error.label(symbol(variant).span, "the variant '" + symbol(variant).name +
                                                          "' holds a value of type " + display(payload) + " here");
                    explain_part(error, payload, seen);
                    return;
                }
            }
        }
        return;
    }
    if (type.kind == TypeKind::Record && valid(type.symbol)) {
        // The first component that keeps the record from crossing, then why.
        const auto fields = all_fields(type.symbol);
        const auto parts = record_component_types(program_, type);
        for (std::size_t i = 0; i < fields.size() && i < parts.size(); ++i) {
            if (transferable(parts[i]) || seen.contains(display(parts[i]))) continue;
            error.label(symbol(fields[i]).span, "'" + symbol(type.symbol).name + "' holds a value of type " +
                                                    display(parts[i]) + " here");
            if (seen.insert("$record-note").second)
                error.note("a record crosses between tasks when each of its components can");
            explain_part(error, parts[i], seen);
            return;
        }
        return;
    }
    if (type.kind != TypeKind::Object || !valid(type.symbol)) return;
    const auto cls = type.symbol;
    const auto& item = symbol(cls);
    if (item.kind != SymbolKind::Class) return;
    const auto pointer = pointer_class(program_, cls);
    if (pointer == PointerKind::Const) {
        error.note("a ConstPointer reads storage that a Pointer in its task can still change, so it stays in that "
                   "task; give the other task the value it reads instead");
    } else if (pointer == PointerKind::Unique) {
        error.note("a UniquePointer is the only owner of its target, so it stays in its task; a join result moves "
                   "it to the joining task");
    } else if (pointer == PointerKind::Shared || pointer == PointerKind::Weak || pointer == PointerKind::Soft) {
        if (const auto* target = pointer_value_type(program_, cls)) {
            error.note("a " + std::string(pointer_kind_name(pointer)) + " crosses tasks only when its target type is "
                       "deeply immutable and transferable, and '" + display(*target) + "' is not; share mutable "
                       "state through a LockedPointer");
        }
        return;
    }
    if (const auto marked = not_thread_safe_class(cls); marked != no_symbol) {
        error.label(tag_span(symbol(marked), TagId::NotThreadSafe).value_or(symbol(marked).span),
                    "'" + symbol(marked).name + "' is marked .NotThreadSafe here");
        error.note("the instances of a .NotThreadSafe class, and of a class that extends one, stay in the task that "
                   "holds them");
        return;
    }
    if (has_tag(item, TagId::Immutable)) {
        for (const auto field : all_fields(cls)) {
            if (transferable(symbol(field).type)) continue;
            error.label(symbol(field).span, "'" + item.name + "' holds a value of type " +
                                                display(symbol(field).type) + " here");
            return;
        }
        return;
    }
    if (!has_synchronized_methods(program_, cls)) {
        // A class of the program's own, which its author could make shareable.
        if (!library_code(cls) && !signature_layout(cls) && !capture_layout(cls) && !concurrent_handle(cls)) {
            error.note("tasks may share an instance of a class marked .Immutable, or of a monitor, whose exported "
                       "methods are 'synchronized'");
        }
        return;
    }
    if (const auto problem = shareable_problem(cls)) {
        error.label(problem->span, "'" + item.name + "' is not shareable: " + problem->text);
        error.note("tasks may share an instance of a monitor: a class whose exported methods are all 'synchronized', "
                   "whose fields are transferable, and whose state only its own methods reach through their "
                   "receiver");
        if (!problem->help.empty()) error.help(problem->help);
    }
}

// For a value that tasks may share but a parallel item may not: the part
// that keeps it out, named when it is nested in a tuple, an enum payload or a
// field, then the reason for that part.
void TaskAnalysis::item_cause(Diagnostic& error, const IrType& type) const {
    std::set<std::string> seen;
    auto part = type;
    for (;;) {
        if (!seen.insert(display(part)).second) break;
        std::optional<IrType> inner;
        const auto blocking = [&](const IrType& candidate) {
            if (inner || transferable_in(candidate, true)) return;
            inner = candidate;
        };
        if (part.kind == TypeKind::Table) {
            blocking(part.arguments.back());
        } else if (part.kind == TypeKind::Tuple) {
            for (const auto& element : part.arguments) blocking(element);
        } else if (part.kind == TypeKind::Record && valid(part.symbol)) {
            const auto fields = all_fields(part.symbol);
            const auto parts = record_component_types(program_, part);
            for (std::size_t i = 0; i < fields.size() && i < parts.size(); ++i) {
                if (transferable_in(parts[i], true)) continue;
                error.label(symbol(fields[i]).span, "'" + symbol(part.symbol).name + "' holds a value of type " +
                                                        display(parts[i]) + " here");
                inner = parts[i];
                break;
            }
        } else if (part.kind == TypeKind::Enum && valid(part.symbol)) {
            if (const auto found = variants_.find(part.symbol); found != variants_.end())
                for (const auto variant : found->second)
                    for (const auto& payload : symbol(variant).payload_types) blocking(payload);
        } else if (part.kind == TypeKind::Object && valid(part.symbol) && !concurrent_handle(part.symbol) &&
                   pointer_class(program_, part.symbol) == PointerKind::None &&
                   !has_attribute(symbol(part.symbol), AttributeId::ClassShareable)) {
            for (const auto field : all_fields(part.symbol)) {
                if (transferable_in(symbol(field).type, true)) continue;
                error.label(symbol(field).span, "'" + symbol(part.symbol).name + "' holds a value of type " +
                                                    display(symbol(field).type) + " here");
                inner = symbol(field).type;
                break;
            }
        }
        if (!inner) break;
        if (part.kind != TypeKind::Object && part.kind != TypeKind::Record)
            error.note("a value of type " + display(part) + " holds a value of type " + display(*inner));
        part = *inner;
    }
    item_note(error, part);
}

// Why a value that tasks may share cannot enter a parallel item, which runs
// in a heap of its own and receives copies.
void TaskAnalysis::item_note(Diagnostic& error, const IrType& type) const {
    const auto cls = type.kind == TypeKind::Object && valid(type.symbol) ? type.symbol : no_symbol;
    if (cls != no_symbol && pointer_class(program_, cls) != PointerKind::None) {
        error.note("a managed pointer refers to storage in the run's heap, but a parallel item runs in a heap of its "
                   "own and receives copies, so a pointer cannot enter one");
    } else if (cls != no_symbol && concurrent_handle(cls) && not_thread_safe_class(cls) == no_symbol) {
        error.note("tasks share a Std.Concurrent handle, but a parallel item runs in a heap of its own and receives "
                   "copies, so a handle cannot enter one");
    } else if (cls != no_symbol && has_attribute(symbol(cls), AttributeId::ClassShareable)) {
        error.note("tasks share an instance of a monitor, but a parallel item runs in a heap of its own and receives "
                   "copies, so a monitor cannot enter one");
    } else {
        error.note("tasks share this value, but a parallel item runs in a heap of its own and receives copies, so it "
                   "cannot enter one");
    }
}

std::optional<TaskAnalysis::Reason> TaskAnalysis::direct(const IrNode& node) const {
    if (node.op == IrOp::Load && valid(node.symbol) && symbol(node.symbol).kind == SymbolKind::Global) {
        const auto& global = symbol(node.symbol);
        if (!global.constant) {
            return Reason{"uses the reassignable binding '" + global.name + "'", node.span, no_symbol};
        }
        if (!transferable(global.type)) {
            return Reason{"uses the binding '" + global.name + "', whose type " + display(global.type) +
                              " is not transferable", node.span, no_symbol};
        }
    }
    if (node.op == IrOp::ExternalCall && valid(node.symbol) && symbol(node.symbol).host_binding &&
        symbol(node.symbol).host_binding->name.starts_with("neura.ffi.")) {
        return Reason{"issues the native request " + symbol(node.symbol).host_binding->name, node.span, no_symbol};
    }
    return std::nullopt;
}

// What only a task of the run may do, and an isolated item may not.
std::optional<TaskAnalysis::Reason> TaskAnalysis::isolated_reason(const IrNode& node) const {
    switch (node.op) {
    case IrOp::Load:
        if (valid(node.symbol) && symbol(node.symbol).kind == SymbolKind::Global) {
            const auto& global = symbol(node.symbol);
            // Workers see copies in another heap, like their arguments.
            if (global.constant && !transferable_in(global.type, true)) {
                return Reason{"uses the binding '" + global.name + "', whose type " + display(global.type) +
                                  " cannot be copied into a parallel item", node.span, no_symbol};
            }
        }
        return std::nullopt;
    case IrOp::ExternalCall:
        // A kernel runs inside the NVM like a heap operation: it reads its
        // arguments and writes only the storage it is given, so a task or an
        // isolated item may call it (docs/runtime/Kernels.md).
        if (valid(node.symbol) && kernel_bound(symbol(node.symbol))) return std::nullopt;
        return Reason{"issues a host request", node.span, no_symbol};
    case IrOp::Spawn:
    case IrOp::TaskScope:
        return Reason{"starts or scopes tasks", node.span, no_symbol};
    case IrOp::SchedulerCall:
        if (node.text == "transfer.check") return std::nullopt;
        return Reason{"uses the scheduler operation '" + node.text + "'", node.span, no_symbol};
    case IrOp::ClassHash:
    case IrOp::ClassText:
        return Reason{"uses an object's identity", node.span, no_symbol};
    default:
        return std::nullopt;
    }
}

void TaskAnalysis::callees(const IrNode& node, std::vector<std::pair<SymbolId, Span>>& out) const {
    const auto add = [&](SymbolId id) {
        if (valid(id)) out.emplace_back(id, node.span);
    };
    // The class whose constructor chain and field initializers run.
    const auto construct = [&](SymbolId cls) {
        std::set<SymbolId> seen;
        for (auto scope = cls; valid(scope) && seen.insert(scope).second; scope = symbol(scope).base) add(scope);
    };
    switch (node.op) {
    case IrOp::Call:
        add(node.symbol);
        break;
    case IrOp::VirtualCall: {
        // The union over every implementation the call can reach: every
        // override, and every implementation of an interface method, which
        // needs no `.override` (dispatch.hpp).
        std::set<SymbolId> reached{node.symbol};
        if (const auto found = overriders_.find(node.symbol); found != overriders_.end()) {
            reached.insert(found->second.begin(), found->second.end());
        }
        for (const auto id : dispatch_.of(node)) reached.insert(id);
        for (const auto id : reached) {
            // Only a closure that some reachable code creates can be what
            // the call runs.
            if (const auto layout = closure_of(id); layout != no_symbol && !created_.contains(layout)) continue;
            add(id);
        }
        break;
    }
    case IrOp::ValueEquals:
    case IrOp::ValueHash:
    case IrOp::ValueText:
        // The members that equality, hashing, and text of the value run.
        // Specialization leaves none of a type parameter outside a generic
        // declaration, so none is deferred here.
        if (!node.operands.empty()) {
            bool deferred = false;
            for (const auto id : dispatch_.value_members(node.operands.front().type, node.op, deferred)) add(id);
        }
        break;
    case IrOp::BaseInitialize:
        add(node.symbol);
        if (!node.operands.empty() && node.operands.front().type.kind == TypeKind::Object) {
            construct(node.operands.front().type.symbol);
        }
        break;
    case IrOp::Allocate:
        add(node.symbol);
        construct(valid(node.symbol) ? symbol(node.symbol).owner : node.type.symbol);
        break;
    case IrOp::Destroy: {
        // Cleanup of the runtime class: the named class, its bases, and
        // every class that derives from it.
        std::vector<SymbolId> pending{node.symbol};
        std::set<SymbolId> seen;
        for (auto base = node.symbol; valid(base) && seen.insert(base).second; base = symbol(base).base) {
            pending.push_back(base);
        }
        for (std::size_t i = 0; i < pending.size(); ++i) {
            const auto cls = pending[i];
            if (!valid(cls)) continue;
            if (const auto found = destructors_.find(cls); found != destructors_.end()) {
                for (const auto id : found->second) add(id);
            }
            if (const auto found = derived_.find(cls); found != derived_.end()) {
                for (const auto id : found->second) {
                    if (seen.insert(id).second) pending.push_back(id);
                }
            }
        }
        break;
    }
    default:
        break;
    }
}

void TaskAnalysis::summarize() {
    // Edges from each body's owner to what it can run, and the direct reason
    // of each owner. A class owner stands for its field initializers.
    std::map<SymbolId, std::vector<std::pair<SymbolId, Span>>> edges;
    std::map<SymbolId, std::vector<SymbolId>> callers;
    // #NotThreadSafe on a function or method: the author declines to promise
    // task safety for it. On a class it keeps the instances in one task
    // (class_transferable), and a task may use an instance of its own.
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& item = symbol(id);
        if (item.kind != SymbolKind::Function) continue;
        if (const auto tag = tag_span(item, TagId::NotThreadSafe)) {
            unsafe_.emplace(id, Reason{"is marked .NotThreadSafe", *tag, no_symbol});
        }
    }
    for (const auto& body : program_.bodies) {
        auto& out = edges[body.owner];
        each_node(body.instructions, [&](const IrNode& node) {
            if (!unsafe_.contains(body.owner)) {
                if (auto reason = direct(node)) unsafe_.emplace(body.owner, std::move(*reason));
            }
            if (!impure_.contains(body.owner)) {
                if (auto reason = isolated_reason(node)) impure_.emplace(body.owner, std::move(*reason));
            }
            callees(node, out);
        });
        for (const auto& [callee, span] : out) {
            callers[callee].push_back(body.owner);
            callers_[callee].emplace_back(body.owner, span);
        }
    }
    // A function that calls one with a reason has that reason too.
    const auto propagate = [&](std::map<SymbolId, Reason>& reasons) {
        std::vector<SymbolId> pending;
        for (const auto& [owner, reason] : reasons) pending.push_back(owner);
        while (!pending.empty()) {
            const auto callee = pending.back();
            pending.pop_back();
            const auto found = callers.find(callee);
            if (found == callers.end()) continue;
            for (const auto caller : found->second) {
                if (reasons.contains(caller)) continue;
                const auto& out = edges[caller];
                const auto edge = std::ranges::find(out, callee, &std::pair<SymbolId, Span>::first);
                reasons.emplace(caller, Reason{{}, edge->second, callee});
                pending.push_back(caller);
            }
        }
    };
    propagate(unsafe_);
    propagate(impure_);
}

SymbolId TaskAnalysis::not_thread_safe_class(SymbolId cls) const {
    std::set<SymbolId> seen;
    for (auto scope = cls; valid(scope) && seen.insert(scope).second; scope = symbol(scope).base) {
        if (symbol(scope).kind == SymbolKind::Class && has_tag(symbol(scope), TagId::NotThreadSafe)) return scope;
    }
    return no_symbol;
}

bool TaskAnalysis::library_code(SymbolId owner) const {
    const auto file = source_file(program_, owner);
    return file != no_symbol && !symbol(file).library_path.empty();
}

// Where a program's own code reaches `owner`: the nearest call outside the
// standard library, so that a rule a library operation enforces is reported
// where the program used it. `fallback` when no such call exists.
Span TaskAnalysis::user_site(SymbolId owner, const Span& fallback) const {
    if (!library_code(owner)) return fallback;
    std::vector<SymbolId> pending{owner};
    std::set<SymbolId> seen{owner};
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const auto found = callers_.find(pending[i]);
        if (found == callers_.end()) continue;
        for (const auto& [caller, span] : found->second) {
            if (!library_code(caller)) return span;
            if (seen.insert(caller).second) pending.push_back(caller);
        }
    }
    return fallback;
}

std::optional<TaskAnalysis::Unsafe> TaskAnalysis::unsafe(SymbolId function) const {
    return chain(unsafe_, function);
}

std::optional<TaskAnalysis::Unsafe> TaskAnalysis::not_isolated(SymbolId function) const {
    return chain(impure_, function);
}

std::optional<TaskAnalysis::Unsafe> TaskAnalysis::chain(const std::map<SymbolId, Reason>& reasons,
                                                        SymbolId function) const {
    const auto& unsafe_ = reasons;
    auto found = unsafe_.find(function);
    if (found == unsafe_.end()) return std::nullopt;
    Unsafe result;
    std::set<SymbolId> seen{function};
    while (found->second.callee != no_symbol) {
        result.calls.emplace_back(found->second.callee, found->second.span);
        const auto next = unsafe_.find(found->second.callee);
        if (next == unsafe_.end() || !seen.insert(found->second.callee).second) break;
        found = next;
    }
    result.operation = found->second.operation;
    result.span = found->second.span;
    return result;
}

void TaskAnalysis::check() const {
    // The first use of each kind, for decision C15 below.
    const IrNode* first_spawn = nullptr;
    const IrNode* first_operation = nullptr;
    SymbolId first_operation_owner = no_symbol;
    // For a function type that is not transferable, the capture that makes it
    // so: under the union rule the reason is a closure somewhere else in the
    // program, which the type alone does not show. Labelled at the capture.
    // When the captured value is itself a function value, its own capture is
    // labelled too, so that a closure a library wraps (a command's work) is
    // traced to the program's capture.
    std::function<void(Diagnostic&, const IrType&, std::set<SymbolId>&)> capture_chain;
    capture_chain = [&](Diagnostic& error, const IrType& type, std::set<SymbolId>& seen) {
        if (type.kind != TypeKind::Object || !valid(type.symbol) || !seen.insert(type.symbol).second) return;
        std::vector<SymbolId> layouts;
        if (signature_layout(type.symbol)) {
            if (const auto found = derived_.find(type.symbol); found != derived_.end()) layouts = found->second;
        } else if (capture_layout(type.symbol)) {
            layouts.push_back(type.symbol);
        }
        for (const auto layout : layouts) {
            if (!created_.contains(layout)) continue;
            for (const auto field : all_fields(layout)) {
                if (transferable(symbol(field).type)) continue;
                error.label(symbol(field).span, "a function value of this type captures a value of type " +
                                                    display(symbol(field).type) + " here");
                capture_chain(error, symbol(field).type, seen);
                return;
            }
        }
    };
    const auto capture_note = [&](Diagnostic& error, const IrType& type) {
        std::set<SymbolId> seen;
        capture_chain(error, type, seen);
    };
    // A check that fails inside a library helper is reported where the
    // user's code calls into the library, and labels where the task starts.
    const auto started_by_library = [&](Diagnostic& error, SymbolId owner, const Span& span) {
        if (library_code(owner)) error.label(span, "the library starts the task here");
    };
    // A task-safety error: the rule's first clause and, in the message, the
    // function that breaks it and what it does; each call on the way from the
    // checked call is a label, as is the operation itself.
    const auto unsafe_error = [&](const Span& at, std::string rule, const Unsafe& reason) {
        std::vector<std::pair<SymbolId, Span>> hops;
        for (const auto& [callee, span] : reason.calls) {
            if (symbol(callee).name == "$invoke" || symbol(callee).kind != SymbolKind::Function) continue;
            hops.emplace_back(callee, span);
        }
        auto text = std::move(rule) + ": ";
        text += hops.empty() ? "it " + reason.operation
                             : "it reaches '" + symbol(hops.back().first).name + "', which " + reason.operation;
        auto error = Diagnostic(at, std::move(text)).with_code("E0601").label("this call must be task-safe");
        for (const auto& [callee, span] : hops) error.label(span, "calls '" + symbol(callee).name + "'");
        error.label(reason.span, reason.operation + " here");
        if (const auto help = formatting_help(program_, reason.calls)) error.help(*help);
        error.note("`neura check --task-safety` reports for every function whether it is task-safe, and why not");
        return error;
    };
    // A LockedPointer's constructor takes the state as it is, as Guarded's
    // does, so the state must be transferable; LockedPointer.locked builds
    // any other state inside the lock. Checked first, so that this is the
    // error rather than the library's own check of its initializer.
    for (const auto& body : program_.bodies) {
        if (trusted_pointer_declaration(program_, body.owner)) continue;
        each_node(body.instructions, [&](const IrNode& node) {
            if (node.op != IrOp::Allocate || !valid(node.symbol) ||
                pointer_class(program_, node.type.symbol) != PointerKind::Locked ||
                symbol(node.symbol).parameters.size() != 1)
                return;
            const auto& state = symbol(symbol(node.symbol).parameters.front()).type;
            if (transferable(state)) return;
            auto error = Diagnostic(user_site(body.owner, node.span),
                                    "a value of type " + display(state) +
                                    " is not transferable, so it cannot be given to a LockedPointer constructor")
                .with_code("E0602").label("not transferable");
            explain_class(error, state);
            error.help("build the state inside the lock with locked<T>(initializer)");
            throw error;
        });
    }
    // A parallel map's worker of known origin, a function named or a lambda
    // written as the argument, is checked alone at the program's call of
    // Parallel.map, and the error is reported there: the library's item
    // calls its worker through a function value, which may run any closure
    // of the worker's type that the program creates. A call whose worker is
    // a function value of unknown origin, such as a parameter, keeps that
    // check by type at the library's start of an item.
    using Site = std::tuple<SymbolId, std::string, std::size_t>;
    const auto site_of = [](SymbolId caller, const Span& span) { return Site{caller, span.file, span.offset}; };
    std::set<Site> known_workers;
    const auto parallel_map = [&](SymbolId callee) {
        if (!valid(callee) || symbol(callee).kind != SymbolKind::Function) return false;
        const auto& name = symbol(callee).name;
        if (name != "map" && !name.starts_with("map<")) return false;
        const auto file = source_file(program_, callee);
        return file != no_symbol && symbol(file).library_path == "std/concurrent/parallel.nra";
    };
    for (const auto& body : program_.bodies) {
        if (!valid(body.owner) || library_code(body.owner)) continue;
        each_node(body.instructions, [&](const IrNode& node) {
            if ((node.op != IrOp::Call && node.op != IrOp::VirtualCall) || !parallel_map(node.symbol)) return;
            const auto parameters = symbol(node.symbol).parameters.size();
            if (parameters < 2 || node.operands.size() < parameters) return;
            const auto& worker = node.operands[node.operands.size() - parameters + 1];
            if (worker.op != IrOp::Allocate || !valid(worker.symbol) || !capture_layout(symbol(worker.symbol).owner))
                return;
            const auto layout = symbol(worker.symbol).owner;
            const auto invoke = invokes_.find(layout);
            if (invoke == invokes_.end()) return;
            known_workers.insert(site_of(body.owner, node.span));
            for (const auto field : all_fields(layout)) {
                const auto& type = symbol(field).type;
                if (transferable_in(type, true)) continue;
                auto error = Diagnostic(node.span, "a value of type " + display(type) +
                                                       " is not transferable, so it cannot be given to a parallel item")
                    .with_code("E0602").label("not transferable").label(worker.span, "the worker captures it");
                capture_note(error, type);
                explain_class(error, type);
                if (transferable(type)) item_cause(error, type);
                throw error;
            }
            for (const auto& [reasons, rule] :
                 {std::pair{&unsafe_, "the worker of a parallel map is not task-safe"},
                  std::pair{&impure_, "the worker of a parallel map must compute in isolation"}}) {
                if (const auto reason = chain(*reasons, invoke->second)) {
                    auto error = unsafe_error(node.span, rule, *reason);
                    // A named worker already has its call labelled.
                    if (std::ranges::none_of(reason->calls, [&](const auto& call) {
                            return call.second.file == worker.span.file && call.second.offset == worker.span.offset;
                        }))
                        error.label(worker.span, "the worker is checked alone, as it is given here");
                    throw error;
                }
            }
        });
    }
    // Every call in the program's own code that reaches `owner` through the
    // library, and whether each gives Parallel.map a worker of known origin.
    const auto program_sites = [&](SymbolId owner) {
        std::vector<std::pair<SymbolId, Span>> sites;
        std::vector<SymbolId> pending{owner};
        std::set<SymbolId> seen{owner};
        for (std::size_t i = 0; i < pending.size(); ++i) {
            const auto found = callers_.find(pending[i]);
            if (found == callers_.end()) continue;
            for (const auto& [caller, span] : found->second) {
                if (!library_code(caller)) sites.emplace_back(caller, span);
                else if (seen.insert(caller).second) pending.push_back(caller);
            }
        }
        return sites;
    };
    // Labels the closures of a worker's type that fail the check, at the
    // function value each one is: the function it names, or a lambda.
    const auto failing_workers = [&](Diagnostic& error, SymbolId item, const std::map<SymbolId, Reason>& reasons) {
        for (const auto field : all_fields(item)) {
            const auto& type = symbol(field).type;
            if (type.kind != TypeKind::Object || !signature_layout(type.symbol)) continue;
            const auto found = derived_.find(type.symbol);
            if (found == derived_.end()) continue;
            for (const auto layout : found->second) {
                const auto invoke = invokes_.find(layout);
                if (!created_.contains(layout) || invoke == invokes_.end() || !chain(reasons, invoke->second)) continue;
                std::string name = "a lambda";
                if (const auto body = bodies_.find(invoke->second); body != bodies_.end() &&
                    body->second->instructions.size() == 1 && body->second->instructions.front().op == IrOp::Return &&
                    body->second->instructions.front().operands.size() == 1) {
                    const auto& value = body->second->instructions.front().operands.front();
                    if ((value.op == IrOp::Call || value.op == IrOp::VirtualCall) && valid(value.symbol))
                        name = "'" + symbol(value.symbol).name + "'";
                }
                error.label(symbol(layout).span, name + " is a worker of this type, and it fails the check");
            }
        }
    };
    for (const auto& body : program_.bodies) {
        each_node(body.instructions, [&](const IrNode& node) {
            if ((node.op == IrOp::TaskScope || (node.op == IrOp::SchedulerCall && node.text != "transfer.check")) &&
                !first_operation) {
                first_operation = &node;
                first_operation_owner = body.owner;
            }
            if (node.op == IrOp::Allocate && valid(node.symbol) && guarded_class(node.type.symbol) &&
                !in_guarded_library(body.owner) && !symbol(node.symbol).parameters.empty()) {
                // Guarded.init takes the state as it is: a caller could keep an
                // alias to a state that is not transferable and change it
                // while a task holds the guard. Such a state is built inside
                // the guard by Guarded.create.
                const auto& state = symbol(symbol(node.symbol).parameters.front()).type;
                if (!transferable(state)) {
                    auto error = Diagnostic(user_site(body.owner, node.span),
                                            "a value of type " + display(state) +
                                            " is not transferable, so it cannot be given to a Guarded constructor")
                        .with_code("E0602").label("not transferable");
                    explain_class(error, state);
                    error.help("build the state inside the guard with Guarded.create(initializer)");
                    throw error;
                }
            }
            if (node.op == IrOp::SchedulerCall) {
                // What a channel carries is given to another task (5.1).
                const auto require = [&](const IrType& type, const char* role, bool item = false,
                                         const Span* at = nullptr) {
                    if (transferable_in(type, item)) return;
                    auto error = Diagnostic(user_site(body.owner, at ? *at : node.span),
                                            "a value of type " + display(type) + " is not transferable, so it cannot be " +
                                            role).with_code("E0602").label("not transferable");
                    capture_note(error, type);
                    explain_class(error, type);
                    if (item && transferable(type)) item_cause(error, type);
                    throw error;
                };
                if (node.text == "transfer.check" && node.operands.size() == 1) {
                    const auto& checked = node.operands.front().type;
                    require(checked, "used where a transferable value is required");
                    // A function that builds or uses guarded state runs on
                    // whichever task calls the guard, the root task included,
                    // so it must be task-safe as a spawned call is: otherwise
                    // it could keep or reach the state through a global.
                    if (checked.kind == TypeKind::Object && valid(checked.symbol) && signature_layout(checked.symbol)) {
                        if (const auto found = derived_.find(checked.symbol); found != derived_.end()) {
                            for (const auto layout : found->second) {
                                const auto invoke = invokes_.find(layout);
                                if (!created_.contains(layout) || invoke == invokes_.end()) continue;
                                if (const auto reason = unsafe(invoke->second)) {
                                    throw unsafe_error(user_site(body.owner, node.span),
                                                       "a function given to a guard is not task-safe", *reason);
                                }
                            }
                        }
                    }
                } else if (node.text == "parallel.start" && !node.operands.empty() &&
                           node.operands.front().op == IrOp::Allocate && valid(node.operands.front().symbol)) {
                    // An isolated item: its captures enter another heap, its
                    // result returns from one, and it may touch nothing else.
                    const auto layout = symbol(node.operands.front().symbol).owner;
                    // Checked by type only when some call gives a worker of
                    // unknown origin, and reported at the first such call.
                    std::optional<Span> unknown;
                    for (const auto& [caller, span] : program_sites(body.owner)) {
                        if (!known_workers.contains(site_of(caller, span))) {
                            unknown = span;
                            break;
                        }
                    }
                    if (program_sites(body.owner).empty()) unknown = user_site(body.owner, node.span);
                    for (const auto field : all_fields(layout)) {
                        // A worker of known origin had its captures checked
                        // at the call that gives it.
                        const auto& type = symbol(field).type;
                        if (!unknown && type.kind == TypeKind::Object && signature_layout(type.symbol)) continue;
                        require(type, "given to a parallel item", true);
                    }
                    SymbolId invoke = no_symbol;
                    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
                        const auto& item = symbol(id);
                        if (item.kind == SymbolKind::Function && item.owner == layout && item.name == "$invoke") invoke = id;
                    }
                    if (invoke == no_symbol) throw Diagnostic(node.span, "an isolated function value has no body")
                        .with_code("E0899");
                    require(symbol(invoke).type, "the result of a parallel item", true);
                    if (unknown) {
                        for (const auto& [reasons, rule] :
                             {std::pair{&unsafe_, "the worker of a parallel map is not task-safe"},
                              std::pair{&impure_, "the worker of a parallel map must compute in isolation"}}) {
                            if (const auto reason = chain(*reasons, invoke)) {
                                auto error = unsafe_error(*unknown, rule, *reason);
                                failing_workers(error, layout, *reasons);
                                throw error;
                            }
                        }
                    }
                } else if (node.text == "channel.open" && !node.type_arguments.empty()) {
                    require(node.type_arguments.front(), "a channel's element type");
                } else if ((node.text == "channel.send" || node.text == "channel.try_send") && node.operands.size() == 2) {
                    require(node.operands[1].type, "sent on a channel");
                } else if (node.text.starts_with("select")) {
                    for (std::size_t i = 0; i + 1 < node.operands.size();) {
                        const bool send = node.operands[i].text == "1";
                        if (send && i + 2 < node.operands.size()) {
                            // Reported at the value of the arm, not at the select.
                            require(node.operands[i + 2].type, "sent on a channel", false, &node.operands[i + 2].span);
                        }
                        i += send ? 3 : 2;
                    }
                }
                return;
            }
            if (node.op != IrOp::Spawn) return;
            if (!first_spawn) first_spawn = &node;
            if (node.operands.size() != 1 || node.operands.front().op != IrOp::Allocate ||
                !valid(node.operands.front().symbol)) {
                throw Diagnostic(node.span, "spawn must be checked after specialization").with_code("E0899");
            }
            const auto layout = symbol(node.operands.front().symbol).owner;
            // The captures are the callee value, a receiver, and the
            // arguments, each at the span of the expression it came from.
            for (const auto field : all_fields(layout)) {
                if (!transferable(symbol(field).type)) {
                    auto error = Diagnostic(user_site(body.owner, symbol(field).span),
                                            "a value of type " + display(symbol(field).type) +
                                            " is not transferable, so it cannot be given to a spawned task")
                        .with_code("E0602").label("not transferable");
                    capture_note(error, symbol(field).type);
                    explain_class(error, symbol(field).type);
                    started_by_library(error, body.owner, node.span);
                    throw error;
                }
            }
            SymbolId invoke = no_symbol;
            for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
                const auto& item = symbol(id);
                if (item.kind == SymbolKind::Function && item.owner == layout && item.name == "$invoke") invoke = id;
            }
            if (invoke == no_symbol) throw Diagnostic(node.span, "a spawned function value has no body")
                .with_code("E0899");
            if (const auto reason = unsafe(invoke)) {
                auto error = unsafe_error(user_site(body.owner, node.span), "the spawned call is not task-safe", *reason);
                started_by_library(error, body.owner, node.span);
                throw error;
            }
        });
    }
    if (!first_spawn && !first_operation) return;
    // C15: the first concurrent image profile has no native bindings. The
    // loader refuses any image with a scheduler operation beside them, so a
    // program that only opens a scope or a channel is held to the same rule
    // here, where the reason can be given.
    bool native = program_.native_library.has_value() || !program_.native_units.empty();
    for (const auto& item : program_.symbols) {
        native = native || (item.host_binding && item.host_binding->name.starts_with("neura.ffi."));
    }
    if (native && first_spawn) {
        throw Diagnostic(first_spawn->span,
                         "a program that spawns a task cannot use Std.DynamicForeign or import c(...): "
                         "tasks and native calls cannot share an image yet").with_code("E0604");
    }
    if (native) {
        throw Diagnostic(user_site(first_operation_owner, first_operation->span),
                         "a program that uses a scope, a channel, or another scheduler operation cannot use "
                         "Std.DynamicForeign or import c(...): tasks and native calls cannot share an image yet")
            .with_code("E0604");
    }
}

void TaskAnalysis::check_tags() const {
    // A generic declaration is checked in each of its specializations.
    const auto in_template = [&](SymbolId id) {
        std::set<SymbolId> seen;
        for (auto scope = id; valid(scope) && seen.insert(scope).second; scope = symbol(scope).owner) {
            if (!symbol(scope).generics.empty()) return true;
        }
        return false;
    };
    // `tag` is the #ThreadSafe tag of `function`. When the tag is in library code, the error is reported at the user's
    // call of the function, so that it points at code the user can change, and the tag is a secondary label.
    const auto not_task_safe = [&](const Span& tag, SymbolId function, std::string subject, const Unsafe& reason) {
        const auto at = user_site(function, tag);
        const bool at_call = at.file != tag.file || at.offset != tag.offset;
        std::vector<std::pair<SymbolId, Span>> hops;
        for (const auto& [callee, span] : reason.calls) {
            if (symbol(callee).name == "$invoke" || symbol(callee).kind != SymbolKind::Function) continue;
            hops.emplace_back(callee, span);
        }
        auto text = std::move(subject) + " is not task-safe: ";
        text += hops.empty() ? "it " + reason.operation
                             : "it reaches '" + symbol(hops.back().first).name + "', which " + reason.operation;
        auto error = Diagnostic(at, std::move(text)).with_code("E0608")
            .label(at_call ? "calls a .ThreadSafe function that is not task-safe" : ".ThreadSafe promises task safety");
        if (at_call) error.label(tag, ".ThreadSafe promises task safety");
        for (const auto& [callee, span] : hops) error.label(span, "calls '" + symbol(callee).name + "'");
        error.label(reason.span, reason.operation + " here");
        error.note("`neura check --task-safety` reports for every function whether it is task-safe, and why not");
        // The tag is in the library when the error is at the call: the program can only change the function it
        // labels. Function values are judged by their type (Concurrency 5.2), so that function need not be the one
        // given at this call.
        if (at_call) {
            error.help("remove the use of shared state from the function labelled above; every function value of "
                       "the same type is checked together, so it may be one that is not passed at this call");
        } else {
            error.help("remove .ThreadSafe, or remove the use of shared state");
        }
        return error;
    };
    for (SymbolId id = 0; id < program_.symbols.size(); ++id) {
        const auto& item = symbol(id);
        const auto tag = tag_span(item, TagId::ThreadSafe);
        if (!tag || in_template(id)) continue;
        if (item.kind == SymbolKind::Function) {
            if (const auto reason = unsafe(id)) {
                throw not_task_safe(*tag, id, ".ThreadSafe function '" + item.name + "'", *reason);
            }
            continue;
        }
        if (item.kind != SymbolKind::Class) continue;
        if (!transferable_class(id)) {
            auto error = Diagnostic(*tag, ".ThreadSafe class '" + item.name + "' cannot be shared between tasks")
                .with_code("E0609").label(".ThreadSafe promises that tasks may share its instances");
            if (has_tag(item, TagId::Immutable)) {
                for (const auto field : all_fields(id)) {
                    if (transferable(symbol(field).type)) continue;
                    error.label(symbol(field).span, "this field has the type " + display(symbol(field).type) +
                                                        ", which is not transferable");
                    break;
                }
            }
            const auto problem = has_tag(item, TagId::Immutable) ? std::nullopt : shareable_problem(id);
            if (problem) error.label(problem->span, problem->text);
            error.note("tasks may share an instance of an .Immutable class, or of a monitor: a class whose exported "
                       "methods are all 'synchronized', whose fields are transferable, and whose state only its own "
                       "methods reach through their receiver");
            const std::string help = "mark the class .Immutable or 'synchronized', or remove .ThreadSafe";
            error.help(problem && !problem->help.empty() ? problem->help : help);
            throw error;
        }
        // Every exported method, on a shared instance, from any task.
        for (SymbolId member = 0; member < program_.symbols.size(); ++member) {
            const auto& function = symbol(member);
            if (function.kind != SymbolKind::Function || function.owner != id || !function.exported) continue;
            if (const auto reason = unsafe(member)) {
                throw not_task_safe(*tag, member,
                                    "method '" + function.name + "' of .ThreadSafe class '" + item.name + "'", *reason);
            }
        }
    }
}

void check_task_safety(const IrProgram& program) {
    const bool tasks = uses_tasks(program);
    if (!tasks && std::ranges::none_of(program.symbols, [](const IrSymbol& item) {
            return has_tag(item, TagId::ThreadSafe);
        })) return;

    const TaskAnalysis analysis(program);
    analysis.check_tags();
    if (tasks) analysis.check();
}

} // namespace neura
