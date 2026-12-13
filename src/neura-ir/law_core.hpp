#pragma once

#include "ir.hpp"

#include <functional>
#include <memory>

namespace neura {

class Diagnostic;

// Rechecks proof-only records against this compilation's executable NeuraIR.
// A cached verdict is local to this session and concrete module receiver;
// stored verdicts and unfolding footprints never stand in for verification.
class LawCheckSession {
public:
    using InheritedFailure = std::function<void(const IrLawRecord&, SymbolId, const std::vector<SymbolId>&,
                                                const Diagnostic&)>;
    explicit LawCheckSession(const IrProgram& program, std::size_t fuel = default_proof_fuel,
                             InheritedFailure inherited_failure = {});
    ~LawCheckSession();

    // Check a law (also validates the type of an abstract statement) and
    // return the concrete definitions unfolded directly or through lemmas.
    // An inherited record is checked with the supplied module receiver.
    std::vector<SymbolId> check(const IrLawRecord& law, SymbolId module = no_symbol);

    // Testing has no verdict cache or certificate. A sample cannot enter
    // the dependency graph of a proof.
    void test(const IrLawRecord& law, std::size_t cases);

    // Symbolically validate a pure operation for arbitrary arguments in
    // each possible module receiver. Unknown operations fail the check;
    // `failure`, when given, receives the first reason.
    bool total_operation(SymbolId function, std::string* failure = nullptr);

private:
    struct Checker;
    std::unique_ptr<Checker> checker_;
};

} // namespace neura
