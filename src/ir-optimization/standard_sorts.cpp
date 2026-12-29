// Sorting numbers with the standard library's own order
// (docs/IrOptimization.md, sort-with-kernels).
#include "passes.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace neura::optimization {
namespace {

// Sorting.sort<element> with this comparator gives the list that this function
// of Sorting gives. The replacement is an overload of one name, for a list of
// the element. It must take no more steps, cells or frames than `sort` at any
// length: sort_ascending widens an int32 or uint32 list into a new one, which
// a short list has no buffer to pay for, so these two have sort_natural.
struct Sort {
    std::string_view element;
    std::string_view file; // of the comparator
    std::string_view comparator;
    std::string_view replacement;
};
constexpr std::array sorts{
    Sort{"int64", "std/core/int64.nra", "compare", "sort_ascending"},
    Sort{"uint64", "std/core/u-int64.nra", "compare", "sort_ascending"},
    Sort{"float64", "std/core/float64.nra", "total_compare", "sort_ascending"},
    Sort{"int32", "std/core/int32.nra", "compare", "sort_natural"},
    Sort{"uint32", "std/core/u-int32.nra", "compare", "sort_natural"},
};

class StandardSorts {
public:
    explicit StandardSorts(IrProgram& program) : program_(program), found_(sorts.size()) {}

    std::size_t run() {
        // Another task may run between two comparisons, and a kernel is one
        // operation: a program with tasks keeps its schedule.
        if (uses_tasks(program_)) return 0;
        for (SymbolId id = 0; id < program_.symbols.size(); ++id) find(id);
        if (std::ranges::none_of(found_, &Functions::complete)) return 0;
        for (auto& body : program_.bodies) rewrite(body.instructions);
        return count_;
    }

private:
    struct Functions {
        SymbolId sort = no_symbol;
        SymbolId comparator = no_symbol;
        SymbolId replacement = no_symbol;
        bool complete() const { return sort != no_symbol && comparator != no_symbol && replacement != no_symbol; }
    };

    IrProgram& program_;
    std::vector<Functions> found_;
    std::size_t count_ = 0;

    // The library file whose module declares `function` directly. The loader
    // has compared the file with the installed library's own (E0706, E0707),
    // and a file of the program has no such path.
    std::string_view library(const IrSymbol& function) const {
        if (function.owner >= program_.symbols.size()) return {};
        const auto& module = program_.symbols[function.owner];
        if (module.kind != SymbolKind::Module || module.owner >= program_.symbols.size()) return {};
        const auto& file = program_.symbols[module.owner];
        return file.kind == SymbolKind::File ? std::string_view(file.library_path) : std::string_view();
    }

    const IrType& parameter(const IrSymbol& function, std::size_t index) const {
        return program_.symbols[function.parameters[index]].type;
    }

    static bool list_of(const IrType& type, std::string_view element) {
        return type.kind == TypeKind::List && type.arguments.size() == 1 && type.arguments[0].name == element;
    }

    void find(SymbolId id) {
        const auto& symbol = program_.symbols[id];
        if (symbol.kind != SymbolKind::Function || !symbol.has_body) return;
        const auto file = library(symbol);
        if (file.empty()) return;
        for (std::size_t i = 0; i < sorts.size(); ++i) {
            const auto& sort = sorts[i];
            if (file == sort.file && symbol.name == sort.comparator && symbol.parameters.size() == 2 &&
                parameter(symbol, 0).name == sort.element && parameter(symbol, 1).name == sort.element) {
                found_[i].comparator = id;
            }
            if (file != "std/collections/sorting.nra" || symbol.type.kind != TypeKind::Void) continue;
            if (symbol.name == "sort<" + std::string(sort.element) + ">" && symbol.parameters.size() == 2 &&
                list_of(parameter(symbol, 0), sort.element)) {
                found_[i].sort = id;
            }
            // An overload's name is the first one's, "$" and its number.
            const auto name = std::string_view(symbol.name);
            if (name.substr(0, name.find('$')) == sort.replacement && symbol.parameters.size() == 1 &&
                list_of(parameter(symbol, 0), sort.element)) {
                found_[i].replacement = id;
            }
        }
    }

    const IrBody* body_of(SymbolId function) const {
        const auto found = std::ranges::find(program_.bodies, function, &IrBody::owner);
        return found == program_.bodies.end() ? nullptr : &*found;
    }

    // Whether `value` makes a function value that captures nothing and only
    // calls `comparator` with its two parameters in their order: what a use of
    // a module's function as a value is lowered to.
    bool only_calls(const IrNode& value, SymbolId comparator) const {
        if (value.op != IrOp::Allocate || !value.operands.empty() || !value.text.empty() ||
            value.symbol >= program_.symbols.size())
            return false;
        const auto owner = program_.symbols[value.symbol].owner;
        if (owner >= program_.symbols.size() || !program_.symbols[owner].name.starts_with("$closure")) return false;
        for (SymbolId id = owner; id < program_.symbols.size(); ++id) {
            const auto& invoke = program_.symbols[id];
            if (invoke.owner != owner || invoke.name != "$invoke") continue;
            const auto* body = body_of(id);
            if (body == nullptr || body->instructions.size() != 1 || invoke.parameters.size() != 2) return false;
            const auto& result = body->instructions.front();
            if (result.op != IrOp::Return || result.operands.size() != 1) return false;
            const auto& call = result.operands.front();
            if (call.op != IrOp::VirtualCall || call.symbol != comparator || call.operands.size() != 3 ||
                call.operands[0].op != IrOp::Reference)
                return false;
            for (std::size_t i = 0; i < 2; ++i) {
                const auto& argument = call.operands[i + 1];
                if (argument.op != IrOp::Load || argument.symbol != invoke.parameters[i]) return false;
            }
            return true;
        }
        return false;
    }

    void rewrite(std::vector<IrNode>& nodes) {
        for (auto& node : nodes) {
            rewrite(node.operands);
            rewrite(node.body);
            rewrite(node.alternative);
            if (node.op != IrOp::VirtualCall || node.poll || node.operands.size() != 3) continue;
            for (const auto& functions : found_) {
                if (!functions.complete() || node.symbol != functions.sort) continue;
                if (only_calls(node.operands[2], functions.comparator)) {
                    node.symbol = functions.replacement;
                    node.operands.pop_back();
                    ++count_;
                }
                break;
            }
        }
    }
};

} // namespace

std::size_t sort_with_kernels(IrProgram& program) { return StandardSorts(program).run(); }

} // namespace neura::optimization
