#pragma once

#include "neura-ir/ir.hpp"

#include <unordered_set>

namespace neura::optimization {

// Non-nil handle proofs for the final executable IR. They are local to
// these exact node instances and expire when the program is mutated.
class NilProof {
public:
    explicit NilProof(const IrProgram& program);

    bool proves_non_nil(const IrNode& node) const { return proved_.contains(&node); }

    // A trap test `if (L == nil) fail`, with L a local or parameter of the
    // function, whose nil edge no execution takes: an earlier test or
    // store of the same value, which nothing has written since, shows L
    // present. Conversion leaves such a test out.
    bool proves_check_redundant(const IrNode& branch) const { return redundant_.contains(&branch); }

private:
    std::unordered_set<const IrNode*> proved_;
    std::unordered_set<const IrNode*> redundant_;
};

} // namespace neura::optimization
