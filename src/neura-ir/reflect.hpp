#pragma once

#include "instantiation_origin.hpp"
#include "ir.hpp"

#include <map>
#include <optional>
#include <string>

namespace neura {

// docs/design/Reflect030.md. The trusted file std/reflect/internal/intrinsics.nra
// declares the bodyless functions of Std.Reflect.Internal.Intrinsics. Before
// specialization, prepare_reflection turns every call of one of them into a
// Reflect node (text: the function's name, operands: the arguments, type
// arguments: the call's), so that specialization substitutes its types like
// any other node. It returns whether the program reflects at all.
bool prepare_reflection(IrProgram& program);

// The static view uses the same field ordering, policy and type spelling as
// the image descriptors, without constructing the run-time descriptor table.
struct StaticDescriptor {
    std::string name, qualified, identity;
    int kind, policy;
    std::vector<SymbolId> fields, variants;
};
StaticDescriptor static_descriptor(IrProgram& program, const IrType& type);
// Ordinals are local to this build. Keep earlier ordinals stable as new
// descriptors become reachable during compile-time evaluation.
struct DescriptorTable {
    std::vector<IrType> types;
    std::map<std::string, int> ordinals;
    std::map<int, std::string> descriptions;
    SymbolId constructor = no_symbol;
};
int describe_static_type(IrProgram&, DescriptorTable&, const IrType&, const Span&);
bool descriptor_operation(const IrProgram&, SymbolId);

struct DescriptorLayout {
    std::size_t words = 0;
    std::string form = "word";
    bool plain = true;
    std::string bits = "0";
};
DescriptorLayout descriptor_layout(IrProgram&, const IrType&, const Span&);
std::string descriptor_argument(IrProgram&, const IrAttributeValue&);

// After specialization: computes the reflection universe of the program,
// synthesizes the box classes, the descriptor table and the dynamic access
// functions, and replaces every Reflect node with existing operations. A
// program without Reflect nodes is left exactly as it is. An error at a
// Reflect node in a generic's instance is labelled at the program's call
// that instantiated it, which `origins` gives.
void expand_reflection(IrProgram& program, const InstantiationOrigins* origins = nullptr);

// Why a value of `type` cannot be held by a Std.Reflect dynamic value (E1301):
// a primitive reference, a scope-bound value or an array, which lives in its
// region; nothing when it can. Specialization asks at each Reflect node so
// that the error names the instantiation that reached it.
std::optional<std::string> reflection_hold_problem(const IrProgram& program, const IrType& type);

// Why `type` cannot be the interface of a Std.Reflect.Proxy.DynamicProxy
// (E1300): not an interface, or one with a property, a static requirement, or
// a generic or variadic method; nothing when it can.
std::optional<std::string> reflection_proxy_problem(const IrProgram& program, const IrType& type);

} // namespace neura
