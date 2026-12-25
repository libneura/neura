#pragma once

#include "ir.hpp"

#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace neura {

struct VerificationIssue {
    Span span;
    std::string message;
};

// Checks the invariants that lowering establishes and that later stages rely
// on: symbol references and kinds, operation and region shape, operand types
// of typed operations, local scoping, loop control placement, and returns.
// Issues are listed in a deterministic order: symbols first, then bodies in
// program order, depth first.
std::vector<VerificationIssue> verify_ir(const IrProgram& program);

// Whether `body` is the wrapper lowering puts around an endpoint's
// application call (FullStack.md, .MaxSteps): an .Endpoint function whose
// whole body is one budgeted task scope, without a handle, whose uint64
// budget equals the function's .MaxSteps steps. This is the only budgeted
// task scope the verifier accepts, and IRtoNeuronConversion lets it replace
// the function's per-call step limit.
bool endpoint_budget_wrapper(const IrProgram& program, const IrBody& body);

// The rules of started host requests (Concurrency.md section 6.1) on lowered
// NeuraIR: the request scheduler operations appear only in the library files
// of started requests, a request select arm (kind 4) waits on the
// select_handle() of a Std.Concurrent.Pending, and a timer arm (kind 3) on
// that of a Std.Concurrent.Timer. A .nir file and lowering's
// output are checked; specialized and optimized IR is not, because inlining
// moves library code into program functions.
std::vector<VerificationIssue> verify_started_requests(const IrProgram& program);

// Throws a Diagnostic at the first issue. `stage` names the boundary being
// checked, for example "before optimization".
void require_valid_ir(const IrProgram& program, std::string_view stage);
// The same while the bodies of `aside`, verified before, are kept elsewhere.
void require_valid_ir(const IrProgram& program, std::string_view stage, const std::set<SymbolId>& aside);

// require_valid_ir for lowered NeuraIR (lowering's output or a .nir file,
// before specialization), with the started-request rules and the visibility
// rule of library-internal declarations (visibility.hpp) as well. The caller
// states the boundary by calling this function; no label decides it.
void require_valid_lowered_ir(const IrProgram& program, std::string_view stage);

} // namespace neura
