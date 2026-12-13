#pragma once

// Lowering marks `last` bindings with the binding.last attribute.
#include "attributes.hpp"
#include "util/diagnostic.hpp"

#include <set>
#include <functional>
#include <span>
#include <string>

namespace neura {

struct Expr;
struct Parameter;
struct Statement;

// An instance field without an initializer whose type is not optional,
// which every path through a constructor must assign (Types.md, Definite
// initialization): a deferred `last` field (`last name: T;`) exactly once,
// a `let` field at least once.
struct DeferredField {
    std::string name;
    Span declaration;
    bool once = true;
};

// An instance member of a constructor's class or of one of its bases, for
// the rule on a partly constructed instance (ObjectLifecycle.md, Definite
// initialization). `method` marks a member whose use runs code of the
// class: a method, or an inherited property with a virtual accessor.
struct InstanceMember {
    std::string name;
    bool method = false;
    bool own = false;
};

struct DefiniteAssignmentOptions {
    // An unshadowed `instance` names the constructor's receiver.
    bool instance_is_receiver = true;
    // An unshadowed `trap_with_message(...)` statement ends its path.
    bool trap_is_builtin = true;
    // The constructor whose exits must assign every field in `fields`.
    const Span* constructor = nullptr;
    // In a constructor, the instance members of its class and bases: until
    // every field in `fields` is assigned, `instance` is partial, and the
    // arguments of `super.init(...)` use none of them (E0593).
    std::span<const InstanceMember> members{};
    // Taken arm or iteration count in lowering order, including nested copies.
    std::function<std::size_t(const Statement&)> selected{};
};

// The definite-assignment analysis for deferred `last` bindings
// (CoreLanguage.md, "Deferred assignment"). It runs on one function body
// before lowering, over the syntax, and checks the deferred `last` locals
// declared in it, outside nested lambdas, which lowering checks with their
// own bodies. Inside a constructor it also checks the class's deferred
// `last` fields. Each binding must be assigned exactly once, outside any loop
// that does not also contain its declaration, before it is read or captured
// by a closure; a constructor must assign every deferred field on each path
// that returns. Until every such field is assigned, `instance` is partial:
// it may only assign a field and read one already assigned, so a method
// call, a use of `instance` as a value and a closure that captures it are
// E0593, as is any member in the arguments of `super.init(...)`.
// Violations throw E0440 to E0443, E0446 and E0593.
//
// The result holds the places, the assigned expressions of assignments and
// multiple assignments, that perform the single assignment; lowering stores
// to the constant binding only through them.
std::set<const Expr*> check_definite_assignment(std::span<const Parameter> parameters,
                                                std::span<const Statement> body,
                                                std::span<const DeferredField> fields = {},
                                                DefiniteAssignmentOptions options = {});

// E0593 in a field initializer: it reads no field in `unready` (a later
// field of its class, or one only a constructor assigns), and it neither
// uses `instance` nor names a method, even inside a closure. Outside a
// closure, `instance.f` is the bare read `f`. `header` says whether its class
// is written with a header, whose constructor stores the components before
// the initializers run and has no body to move code into.
void check_field_initializer(const Expr& initializer, std::string_view field,
                             std::span<const InstanceMember> members, const std::set<std::string, std::less<>>& unready,
                             bool instance_is_receiver, bool header);

} // namespace neura
