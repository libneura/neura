#include "decompile.hpp"

#include "nvr/names.hpp"
#include "nvr/records.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace neura::decompiler {
namespace {

using nvr::absent;

using ScopeLocation = std::pair<std::uint32_t, std::size_t>;
using ScopePairs = std::map<const nvr::Exit*, ScopeLocation>;

// The name of a type. An aggregate element may hold a collection of its own
// aggregate (an enum with a payload such as List<Node>); inside its own name
// that aggregate is named by its layout, as "agg L12".
std::string type_name(const nvr::Image& image, std::uint32_t index, std::vector<std::uint32_t>& naming) {
    if (index >= image.types.size()) {
        return "t" + std::to_string(index);
    }
    const auto& t = image.types[index];
    switch (t.kind) {
    case nvr::TypeKind::Void: return "void";
    case nvr::TypeKind::Bool: return "bool";
    case nvr::TypeKind::Unsigned: return "uint" + std::to_string(t.width);
    case nvr::TypeKind::Signed: return "int" + std::to_string(t.width);
    case nvr::TypeKind::Text: return "text";
    case nvr::TypeKind::Bytes: return "bytes";
    case nvr::TypeKind::Object: return "L" + std::to_string(t.reference);
    case nvr::TypeKind::Array: return type_name(image, t.reference, naming) + "[]";
    case nvr::TypeKind::List: return "List<" + type_name(image, t.reference, naming) + ">";
    case nvr::TypeKind::Float: return "float" + std::to_string(t.width);
    case nvr::TypeKind::BFloat: return "bfloat16";
    case nvr::TypeKind::Aggregate: {
        if (std::ranges::find(naming, index) != naming.end()) return "agg L" + std::to_string(t.reference);
        // One array or list element's words, each by its type.
        naming.push_back(index);
        std::string text = "(";
        const auto& fields = image.layouts.at(t.reference).fields;
        for (std::size_t i = 0; i < fields.size(); ++i)
            text += (i == 0 ? "" : ", ") + type_name(image, fields[i], naming);
        naming.pop_back();
        return text + ")";
    }
    }
    return "t" + std::to_string(index);
}

std::string type_name(const nvr::Image& image, std::uint32_t index) {
    std::vector<std::uint32_t> naming;
    return type_name(image, index, naming);
}

std::string quoted(const std::string& text) {
    std::string result = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') {
            result += '\\';
            result += c;
        } else if (c == '\n') {
            result += "\\n";
        } else if (c == '\t') {
            result += "\\t";
        } else if (c == '\r') {
            result += "\\r";
        } else {
            result += c;
        }
    }
    return result + "\"";
}

std::string constant_text(const nvr::Image& image, std::uint32_t index) {
    const auto& constant = image.constants.at(index);
    const auto& t = image.types.at(constant.type);
    std::uint64_t bits = 0;
    for (std::size_t i = 0; i < constant.payload.size() && i < 8; ++i) {
        bits |= std::uint64_t{constant.payload[i]} << (8 * i);
    }
    if (t.kind == nvr::TypeKind::Text) {
        return quoted(std::string(constant.payload.begin(), constant.payload.end()));
    }
    if (t.kind == nvr::TypeKind::Object && constant.payload.empty()) return "nil";
    if (nvr::is_static_object_constant(t, constant)) return "static L" + std::to_string(t.reference);
    Expression e;
    e.kind = Expression::Kind::Immediate;
    e.type = constant.type;
    e.bits = bits;
    return render(image, e, {});
}

const char* reason_name(std::uint32_t reason) {
    switch (reason) {
    case 1: return "arithmetic failure";
    case 2: return "bounds failure";
    case 3: return "program failure";
    case 4: return "invalid dispatch";
    case 5: return "collection modified during iteration";
    case 6: return "stale ListPointer view";
    case 7: return "nil class reference";
    case 8: return "absent optional value";
    default: return "undefined reason";
    }
}

class Printer {
public:
    Printer(const nvr::Image& image, const std::optional<nvr::Names>& names, bool provenance)
        : image_(image), names_(names) {
        if (provenance && image.source_map) {
            for (const auto& location : *image.source_map) {
                locations_[{location.function, location.block}] = location.path + ":" +
                                                                    std::to_string(location.line) + ":" +
                                                                    std::to_string(location.column);
            }
        }
    }

    std::string slot(std::uint32_t, std::uint32_t slot) const {
        return "s" + std::to_string(slot);
    }

    std::string slot_comment(std::uint32_t function, std::uint32_t slot) const {
        if (names_ && function < names_->slots.size() && slot < names_->slots[function].size() &&
            !names_->slots[function][slot].empty()) {
            return std::string(nvr::unmarked_name(names_->slots[function][slot]));
        }
        return {};
    }

    // A slot that holds a `char`: a uint32 word whose name the NAME section
    // marks (NVR 1.18). Provenance, not the circuit, says so.
    bool character_slot(std::uint32_t function, std::uint32_t slot) const {
        if (!names_ || function >= names_->slots.size() || slot >= names_->slots[function].size()) return false;
        return code_point_type(image_.functions.at(function).frame_types.at(slot)) &&
               nvr::marks_character(image_, names_->slots[function][slot]);
    }

    bool character_global(std::uint32_t index) const {
        return names_ && index < names_->globals.size() && code_point_type(image_.globals.at(index).type) &&
               nvr::marks_character(image_, names_->globals[index]);
    }

    bool code_point_type(std::uint32_t type) const {
        const auto& t = image_.types.at(type);
        return t.kind == nvr::TypeKind::Unsigned && t.width == 32;
    }

    // A word's type: `char` where provenance marks it, else the image's.
    std::string slot_type(std::uint32_t function, std::uint32_t slot) const {
        return character_slot(function, slot) ? std::string("char")
                                              : type_name(image_, image_.functions.at(function).frame_types.at(slot));
    }

    // A constant stored in a char word, as a character literal.
    std::string character_value(const nvr::Value& value, std::string text) const {
        if (value.kind != nvr::ValueKind::Constant) return text;
        const auto& constant = image_.constants.at(value.index);
        std::uint32_t code = 0;
        for (std::size_t i = 0; i < constant.payload.size() && i < 4; ++i)
            code |= std::uint32_t{constant.payload[i]} << (8 * i);
        const auto literal = nvr::character_literal(code);
        return literal ? *literal : text;
    }

    std::string function_name(std::uint32_t function) const {
        return "f" + std::to_string(function);
    }

    std::string value(std::uint32_t function, const nvr::Value& value, const LiftedBlock& lifted,
                      const std::vector<std::string>& inputs) const {
        switch (value.kind) {
        case nvr::ValueKind::Slot: return slot(function, value.index);
        case nvr::ValueKind::Constant: return constant_text(image_, value.index);
        case nvr::ValueKind::Lanes:
            if (const auto found = lifted.values.find(value.index); found != lifted.values.end()) {
                return render(image_, *found->second, inputs);
            }
            return "lanes[" + std::to_string(value.index) + ".." +
                   std::to_string(value.index + nvr::lane_count(image_.types.at(value.type)) - 1) + "]:" +
                   type_name(image_, value.type);
        }
        return "?";
    }

    std::string values(std::uint32_t function, const std::vector<nvr::Value>& items, const LiftedBlock& lifted,
                       const std::vector<std::string>& inputs) const {
        std::string result;
        for (std::size_t i = 0; i < items.size(); ++i) {
            result += (i == 0 ? "" : ", ") + value(function, items[i], lifted, inputs);
        }
        return result;
    }

    std::string exit(std::uint32_t function, const nvr::Exit& exit, const LiftedBlock& lifted,
                     const std::vector<std::string>& inputs, const ScopePairs& scopes) const {
        std::string assignments;
        for (const auto& assignment : exit.assignments) {
            auto shown = value(function, assignment.value, lifted, inputs);
            if (character_slot(function, assignment.slot)) shown = character_value(assignment.value, std::move(shown));
            assignments += (assignments.empty() ? "" : ", ") + slot(function, assignment.slot) + " := " + shown;
        }
        const auto with = [&](std::string text) {
            return assignments.empty() ? text : "{ " + assignments + " } " + text;
        };
        const auto result = [&](std::uint32_t slot_index) {
            return slot_index == absent ? std::string() : slot(function, slot_index) + " := ";
        };
        // A multi-word callee fills consecutive slots from the result slot.
        const auto call_result = [&](const nvr::Exit& call) {
            const auto& callee = image_.functions.at(call.target);
            if (callee.more_results.empty() || call.result_slot == absent) return result(call.result_slot);
            std::string text;
            for (std::size_t i = 0; i <= callee.more_results.size(); ++i) {
                text += (i == 0 ? "" : ", ") + slot(function, call.result_slot + static_cast<std::uint32_t>(i));
            }
            return text + " := ";
        };
        const auto& args = exit.arguments;
        const std::string poll = exit.poll ? "poll [decoded]; " : "";
        switch (exit.kind) {
        case nvr::ExitKind::Continue:
            return with(poll + "goto b" + std::to_string(exit.resume));
        case nvr::ExitKind::Call:
            return with(poll + call_result(exit) + "call " + function_name(exit.target) + "(" +
                        values(function, args, lifted, inputs) + "); goto b" + std::to_string(exit.resume));
        case nvr::ExitKind::Return:
            return with(args.empty() ? "return" : "return " + values(function, args, lifted, inputs));
        case nvr::ExitKind::Trap:
            return with("trap " + std::to_string(exit.reason) + " (" + reason_name(exit.reason) + ")");
        case nvr::ExitKind::MessageTrap:
            return with(std::string("trap 3 (") + reason_name(3) + ") " + value(function, args.at(0), lifted, inputs));
        case nvr::ExitKind::Scheduler: {
            std::string operation;
            switch (exit.scheduler) {
            case nvr::SchedulerOp::ScopeEnter: operation = "scope-enter"; break;
            case nvr::SchedulerOp::ScopeExit: operation = "scope-exit"; break;
            case nvr::SchedulerOp::Spawn:
                operation = "spawn " + function_name(exit.target) + "(" + values(function, args, lifted, inputs) + ")";
                break;
            case nvr::SchedulerOp::Join: operation = "join(" + values(function, args, lifted, inputs) + ")"; break;
            default:
                operation = std::string(nvr::scheduler_op_names[static_cast<std::size_t>(exit.scheduler)]) + "(" +
                            values(function, args, lifted, inputs) + ")";
                break;
            }
            operation += " [decoded]";
            if (exit.scheduler == nvr::SchedulerOp::ScopeEnter || exit.scheduler == nvr::SchedulerOp::ScopeExit) {
                if (const auto pair = scopes.find(&exit); pair != scopes.end()) {
                    const auto [block, position] = pair->second;
                    operation += " [reconstructed: scope b" + std::to_string(block) + ".e" +
                                 std::to_string(position) + "]";
                } else {
                    operation += " [scope pair unresolved]";
                }
            }
            return with(result(exit.result_slot) + operation + "; goto b" + std::to_string(exit.resume));
        }
        case nvr::ExitKind::Host: {
            const auto& import = image_.imports.at(exit.target);
            return with(result(exit.result_slot) + "host " + quoted(import.name) + " v" +
                        std::to_string(import.interface_version) + "(" + values(function, args, lifted, inputs) +
                        "); goto b" + std::to_string(exit.resume) + " | on error " +
                        (exit.error_slot == absent ? std::string() : slot(function, exit.error_slot) + " := code; ") +
                        "goto b" + std::to_string(exit.error_resume));
        }
        case nvr::ExitKind::State: {
            const auto a = [&](std::size_t i) { return value(function, args.at(i), lifted, inputs); };
            // The arguments from `first` on, comma separated: the words of
            // one element, one for a single-word element.
            const auto words = [&](std::size_t first) {
                std::string text;
                for (std::size_t i = first; i < args.size(); ++i) text += (i == first ? "" : ", ") + a(i);
                return text;
            };
            std::string operation;
            switch (exit.operation) {
            case nvr::StateOp::AllocateObject: operation = "new L" + std::to_string(exit.immediate); break;
            case nvr::StateOp::RetainCellStorage: operation = "retain_cell_storage(" + a(0) + ")"; break;
            case nvr::StateOp::RetainObjectStorage: operation = "retain_object_storage(" + a(0) + ")"; break;
            case nvr::StateOp::RegisterSoftCell: operation = "register_soft_cell(" + a(0) + ")"; break;
            case nvr::StateOp::ReadTag: operation = "tag(" + a(0) + ")"; break;
            case nvr::StateOp::ReadField:
                operation = a(0) + "." + field(exit, args);
                if (args.size() == 2) operation = "read_or(" + operation + ", " + a(1) + ")";
                break;
            case nvr::StateOp::WriteField:
                operation = a(0) + "." + field(exit, args) + " = " + a(1);
                if (args.size() > 2) operation = "write_words(" + a(0) + "." + field(exit, args) + ", " + words(1) + ")";
                break;
            case nvr::StateOp::FreeObject: operation = "free " + a(0); break;
            case nvr::StateOp::ReadGlobal:
                operation = global(exit.immediate);
                if (!args.empty()) operation = "read_or(" + operation + ", " + a(0) + ")";
                break;
            case nvr::StateOp::WriteGlobal:
                operation = global(exit.immediate) + " = " + a(0);
                if (args.size() > 1) operation = "write_words(" + global(exit.immediate) + ", " + words(0) + ")";
                break;
            case nvr::StateOp::AllocateCollection:
                operation = type_name(image_, exit.immediate) + " [" + values(function, args, lifted, inputs) + "]";
                break;
            case nvr::StateOp::RepeatCollection:
                operation = type_name(image_, exit.immediate) + " repeat(" + a(0) + ", " + words(1) + ")";
                break;
            case nvr::StateOp::ReadLength: operation = "length(" + a(0) + ")"; break;
            case nvr::StateOp::ReadElement: operation = a(0) + "[" + a(1) + "]"; break;
            case nvr::StateOp::WriteElement: operation = a(0) + "[" + a(1) + "] = " + a(2); break;
            case nvr::StateOp::AppendElement: operation = "append(" + a(0) + ", " + words(1) + ")"; break;
            case nvr::StateOp::AppendRun: {
                constexpr std::array names{"append_repeat", "append_byte_range", "append_text_range",
                                           "append_text_field_range", "append_text_quad_range"};
                operation = std::string(names.at(exit.immediate)) + "(" + values(function, args, lifted, inputs) + ")";
                break;
            }
            case nvr::StateOp::ReadComponent:
                operation = a(0) + "[" + a(1) + "].c" + std::to_string(exit.immediate);
                break;
            case nvr::StateOp::WriteComponent:
                operation = a(0) + "[" + a(1) + "].c" + std::to_string(exit.immediate);
                operation = args.size() == 3 ? operation + " = " + a(2)
                                             : "write_words(" + operation + ", " + words(2) + ")";
                break;
            case nvr::StateOp::RemoveElement: operation = "remove_at(" + a(0) + ", " + a(1) + ")"; break;
            case nvr::StateOp::ConstructText:
                operation = type_name(image_, exit.immediate) + "(" + a(0) + ")";
                break;
            case nvr::StateOp::ReadVersion: operation = "version(" + a(0) + ")"; break;
            case nvr::StateOp::TextSlice: operation = "text_slice(" + a(0) + ", " + a(1) + ", " + a(2) + ")"; break;
            case nvr::StateOp::TextFromUtf8: operation = "text_from_utf8(" + a(0) + ")"; break;
            case nvr::StateOp::TextEqual: operation = "text_equal(" + a(0) + ", " + a(1) + ")"; break;
            case nvr::StateOp::ClassHash: operation = "class_hash(" + a(0) + ")"; break;
            case nvr::StateOp::ClassText: operation = "class_text(" + a(0) + ", " + a(1) + ")"; break;
            case nvr::StateOp::ClassIs: operation = a(0) + " is L" + std::to_string(exit.immediate); break;
            case nvr::StateOp::ClassCast:
                operation = a(0) + " as L" + std::to_string(exit.immediate);
                if (args.size() == 2) operation += " with nil policy " + a(1);
                break;
            case nvr::StateOp::ScalarText:
                operation = "scalar_text(" + values(function, args, lifted, inputs) + ")";
                break;
            // Storage regions (NVR 1.7): the region is the token operand.
            case nvr::StateOp::EnterRegion: operation = "enter_region()"; break;
            case nvr::StateOp::ReleaseRegion: operation = "release_region(" + a(0) + ")"; break;
            case nvr::StateOp::RegionObject: operation = "new L" + std::to_string(exit.immediate) + " in " + a(0); break;
            case nvr::StateOp::RegionCollection:
                operation = type_name(image_, exit.immediate) + " [" + words(1) + "] in " + a(0);
                break;
            case nvr::StateOp::RegionRepeat:
                operation = type_name(image_, exit.immediate) + " repeat(" + a(1) + ", " + words(2) + ") in " + a(0);
                break;
            case nvr::StateOp::MoveToRegion: operation = "move " + a(0) + " to " + a(1); break;
            // Class hooks: the event's kind, its policy word, shown as the
            // class when the image has names, and the reference.
            case nvr::StateOp::HookEnter:
                operation = std::string("hook_enter(") + (exit.immediate == 0 ? "get" : "set") + ", " + a(0) +
                            policy_comment(args.at(0)) + ", " + a(1) + (args.size() == 3 ? ", " + a(2) : "") + ")";
                break;
            case nvr::StateOp::HookLeave: operation = "hook_leave()"; break;
            // A string chain: its operands in order, one allocation.
            case nvr::StateOp::ConcatText:
                operation = "concat_text(" + values(function, args, lifted, inputs) + ")";
                break;
            case nvr::StateOp::Kernel: {
                // A built-in C kernel: named by its KERN entry and opaque, as
                // its behaviour is not in the circuit (Decompiler.md).
                const auto& kernel = image_.kernels.at(exit.immediate);
                operation = "kernel " + quoted(kernel.name) + " v" + std::to_string(kernel.abi_version) + "(" +
                            values(function, args, lifted, inputs) + ") [opaque kernel]";
                break;
            }
            }
            return with(result(exit.result_slot) + operation + "; goto b" + std::to_string(exit.resume));
        }
        }
        return "?";
    }

    std::string field(const nvr::Exit& exit, const std::vector<nvr::Value>& args) const {
        const auto& type = image_.types.at(args.at(0).type);
        const auto layout = type.kind == nvr::TypeKind::Object ? type.reference : absent;
        std::string text = "field" + std::to_string(exit.immediate);
        if (names_ && layout < names_->fields.size() && exit.immediate < names_->fields[layout].size() &&
            !names_->fields[layout][exit.immediate].empty()) {
            text += " /* " + std::string(nvr::unmarked_name(names_->fields[layout][exit.immediate])) + " */";
        }
        return text;
    }

    std::string global(std::uint32_t index) const {
        std::string text = "g" + std::to_string(index);
        if (names_ && index < names_->globals.size() && !names_->globals[index].empty()) {
            text += " /* " + std::string(nvr::unmarked_name(names_->globals[index])) + " */";
        }
        return text;
    }

    std::string location(std::uint32_t function, std::uint32_t block) const {
        const auto found = locations_.find({function, block});
        return found == locations_.end() ? std::string() : found->second;
    }

private:
    const nvr::Image& image_;
    const std::optional<nvr::Names>& names_;

    // A constant policy word names a layout plus 1; with names, its class.
    std::string policy_comment(const nvr::Value& word) const {
        if (word.kind != nvr::ValueKind::Constant || word.index >= image_.constants.size()) return {};
        std::uint64_t policy = 0;
        const auto& payload = image_.constants[word.index].payload;
        for (std::size_t i = 0; i < payload.size() && i < 8; ++i) policy |= std::uint64_t{payload[i]} << (8 * i);
        if (policy == 0) return " /* no policy */";
        const auto layout = policy - 1;
        if (names_ && layout < names_->layouts.size() && !names_->layouts[layout].empty())
            return " /* policy " + names_->layouts[layout] + " */";
        return " /* policy L" + std::to_string(layout) + " */";
    }
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::string> locations_;
};

std::array<std::uint32_t, 2> successors(const nvr::Exit& exit) {
    switch (exit.kind) {
    case nvr::ExitKind::Continue:
    case nvr::ExitKind::Call:
    case nvr::ExitKind::State:
    case nvr::ExitKind::Scheduler: return {exit.resume, absent};
    case nvr::ExitKind::Host: return {exit.resume, exit.error_resume};
    default: return {absent, absent};
    }
}

std::vector<std::uint32_t> successors(const nvr::Block& block) {
    std::vector<std::uint32_t> result;
    for (const auto& exit : block.exits) {
        for (const auto next : successors(exit)) {
            if (next != absent) result.push_back(next);
        }
    }
    return result;
}

// Pair markers only if the incoming paths agree on the full stack of scope
// entries at every block from which a scope operation or a return can still
// be reached. A block that only traps, such as an error block shared by code
// inside and outside a scope, cannot affect a pairing and is not compared.
ScopePairs pair_scopes(const nvr::Function& function) {
    constexpr auto unvisited = std::numeric_limits<std::size_t>::max();
    std::vector<char> sensitive(function.blocks.size(), 0);
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t b = 0; b < function.blocks.size(); ++b) {
            if (sensitive[b]) continue;
            for (const auto& exit : function.blocks[b].exits) {
                bool matters = exit.kind == nvr::ExitKind::Return ||
                    (exit.kind == nvr::ExitKind::Scheduler && (exit.scheduler == nvr::SchedulerOp::ScopeEnter ||
                                                                exit.scheduler == nvr::SchedulerOp::ScopeExit ||
                                                                exit.scheduler == nvr::SchedulerOp::Spawn));
                for (const auto next : successors(exit)) {
                    matters = matters || (next != absent && next < sensitive.size() && sensitive[next]);
                }
                if (matters) {
                    sensitive[b] = 1;
                    changed = true;
                    break;
                }
            }
        }
    }
    struct ScopeFrame {
        std::size_t parent = 0;
        ScopeLocation entry{};
    };
    std::vector<ScopeFrame> stack(1);
    std::vector<std::size_t> incoming(function.blocks.size(), unvisited);
    incoming[0] = 0;
    std::vector<std::uint32_t> pending{0};
    ScopePairs result;
    for (std::size_t cursor = 0; cursor < pending.size(); ++cursor) {
        const auto b = pending[cursor];
        const auto& block = function.blocks[b];
        for (std::size_t e = 0; e < block.exits.size(); ++e) {
            const auto& exit = block.exits[e];
            auto scope = incoming[b];
            if (exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::ScopeEnter) {
                stack.push_back({scope, {b, e}});
                scope = stack.size() - 1;
            } else if (exit.kind == nvr::ExitKind::Scheduler && exit.scheduler == nvr::SchedulerOp::ScopeExit) {
                if (scope == 0) return {};
                const auto& frame = stack[scope];
                const auto [enter_block, enter_exit] = frame.entry;
                result[&function.blocks[enter_block].exits[enter_exit]] = frame.entry;
                result[&exit] = frame.entry;
                scope = frame.parent;
            } else if (exit.kind == nvr::ExitKind::Return && scope != 0) {
                return {};
            }
            for (const auto next : successors(exit)) {
                if (next == absent) continue;
                if (incoming[next] == unvisited) {
                    incoming[next] = scope;
                    pending.push_back(next);
                } else if (incoming[next] != scope && sensitive[next]) {
                    return {};
                }
            }
        }
    }
    return result;
}

// Loop headers: targets of edges from blocks they dominate.
std::map<std::uint32_t, std::vector<std::uint32_t>> loops(const nvr::Function& function) {
    const auto n = function.blocks.size();
    std::vector<std::set<std::uint32_t>> dominators(n);
    std::set<std::uint32_t> all;
    for (std::uint32_t b = 0; b < n; ++b) {
        all.insert(b);
    }
    for (std::uint32_t b = 0; b < n; ++b) {
        dominators[b] = b == 0 ? std::set<std::uint32_t>{0} : all;
    }
    std::vector<std::vector<std::uint32_t>> predecessors(n);
    for (std::uint32_t b = 0; b < n; ++b) {
        for (const auto next : successors(function.blocks[b])) {
            if (next < n) {
                predecessors[next].push_back(b);
            }
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (std::uint32_t b = 1; b < n; ++b) {
            std::set<std::uint32_t> meet;
            bool first = true;
            for (const auto p : predecessors[b]) {
                if (first) {
                    meet = dominators[p];
                    first = false;
                } else {
                    std::set<std::uint32_t> kept;
                    std::set_intersection(meet.begin(), meet.end(), dominators[p].begin(), dominators[p].end(),
                                          std::inserter(kept, kept.begin()));
                    meet = std::move(kept);
                }
            }
            meet.insert(b);
            if (meet != dominators[b]) {
                dominators[b] = std::move(meet);
                changed = true;
            }
        }
    }
    std::map<std::uint32_t, std::vector<std::uint32_t>> result;
    for (std::uint32_t b = 0; b < n; ++b) {
        for (const auto next : successors(function.blocks[b])) {
            if (next < n && dominators[b].contains(next)) {
                result[next].push_back(b);
            }
        }
    }
    return result;
}

const char* evidence_label(const LiftedBlock& lifted) {
    switch (lifted.evidence) {
    case Evidence::None: return "decoded";
    case Evidence::Structural: return "lifted: structural";
    case Evidence::Exhaustive: return "lifted: exhaustive";
    case Evidence::Circuit: return "circuit";
    }
    return "?";
}

// docs/design/Lifetime030.md, Lowering and artifacts: a generator is an
// ordinary class whose fields hold its state, so nothing in the circuit
// marks it. With names, a layout named `$generator<N>` that has the state's
// fields is shown as inferred generator state; without them, or with other
// fields, it stays an ordinary layout.
std::string generator_state(const nvr::Names& names, std::uint32_t layout) {
    const auto& name = names.layouts[layout];
    const auto dot = name.rfind('.');
    const auto last = std::string_view(name).substr(dot == std::string::npos ? 0 : dot + 1);
    if (!last.starts_with("$generator") || last.size() == 10 ||
        !std::ranges::all_of(last.substr(10), [](char c) { return c >= '0' && c <= '9'; }) ||
        layout >= names.fields.size())
        return {};
    const auto& fields = names.fields[layout];
    const auto field = [&](std::string_view wanted) -> std::string {
        for (std::size_t j = 0; j < fields.size(); ++j)
            if (fields[j] == wanted) return "field" + std::to_string(j);
        return {};
    };
    const auto index = field("$index"), buffer = field("$buffer"), buffered = field("$buffered"),
               finished = field("$finished"), running = field("$running");
    if (index.empty() || buffer.empty() || buffered.empty() || finished.empty() || running.empty()) return {};
    std::string locals;
    std::size_t temporaries = 0, captures = 0;
    for (std::size_t j = 0; j < fields.size(); ++j) {
        const auto& item = fields[j];
        if (item.starts_with("$local") && item.find(':') != std::string::npos)
            locals += (locals.empty() ? "" : ", ") + item.substr(item.find(':') + 1) + " field" + std::to_string(j);
        else if (item.starts_with("$temp")) ++temporaries;
        else if (!item.empty() && !item.starts_with('$')) ++captures;
    }
    return "// inferred from provenance names, not from the circuit: generator state; resume index " + index +
           ", buffered value " + buffer + ", flags buffered " + buffered + ", finished " + finished + ", running " +
           running + "; locals live across a yield: " + (locals.empty() ? std::string("none") : locals) +
           "; hidden temporaries: " + std::to_string(temporaries) + "; other fields: " + std::to_string(captures);
}

} // namespace

Decompilation decompile(const nvr::Image& image, const DecompileOptions& options) {
    Decompilation result;
    const auto names = options.provenance ? nvr::decode_names(image) : std::nullopt;
    const Printer printer(image, names, options.provenance);
    // Whether a reference may be nil comes only from the optional OPTN
    // section; a section that names no entity of the image is refused.
    const auto nullability = options.provenance ? nvr::decode_nullability(image) : nvr::NullabilityTable{};
    if (!nullability.problem.empty())
        throw std::runtime_error(nullability.problem + "; the nullability metadata cannot be trusted");
    std::map<std::tuple<nvr::NullableKind, std::uint32_t, std::uint32_t>, bool> nil_of;
    for (const auto& record : nullability.records) nil_of[{record.kind, record.index, record.sub}] = record.may_be_nil;
    // An object reference is shown as `L5?` when the section says it may be
    // nil and `L5` when it says it never is; without a record its nullability
    // is unknown, and nothing about it is inferred from the circuit.
    const auto declared = [&](std::uint32_t type, nvr::NullableKind kind, std::uint32_t index, std::uint32_t sub) {
        auto text = type_name(image, type);
        const auto found = nil_of.find({kind, index, sub});
        const bool object = type < image.types.size() && image.types[type].kind == nvr::TypeKind::Object;
        // A record on a word that is not a reference starts a value of
        // several words: an `any`, or an optional that is not one word.
        if (!object) {
            if (found == nil_of.end()) return text;
            return text + (found->second ? " /* starts a value that may be nil */" : " /* starts a value never nil */");
        }
        if (found == nil_of.end()) return text + " /* nullability unknown */";
        return found->second ? text + "?" : text;
    };
    // A reference word that no record describes: a local's slot, or a word
    // of a result of several words.
    const auto undeclared = [&](std::uint32_t type) {
        auto text = type_name(image, type);
        if (type < image.types.size() && image.types[type].kind == nvr::TypeKind::Object)
            text += " /* nullability unknown */";
        return text;
    };
    std::ostringstream out;
    BlockLifter lifter(image, options.lift);
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        std::vector<LiftedBlock> lifted;
        for (std::uint32_t b = 0; b < image.functions[f].blocks.size(); ++b) {
            lifted.push_back(lifter.lift(f, b));
            auto& coverage = result.coverage;
            ++coverage.blocks;
            switch (lifted.back().evidence) {
            case Evidence::None: ++coverage.decoded; break;
            case Evidence::Structural: ++coverage.structural; break;
            case Evidence::Exhaustive: ++coverage.exhaustive; break;
            case Evidence::Circuit: ++coverage.circuit; break;
            }
        }
        result.blocks.push_back(std::move(lifted));
    }

    out << "// Neura decompilation: the typed reconstruction form (docs/Decompiler.md).\n"
        << "// Recovery levels: [decoded] read from the image tables; [lifted: structural] the block's\n"
        << "// graph is identical to the graph regenerated from the shown operations; [lifted: exhaustive]\n"
        << "// the shown operations equal the graph on every input; [circuit] the graph is shown as lanes;\n"
        << "// [reconstructed] control structure recovered from the block graph. Comments marked\n"
        << "// 'provenance' come from optional metadata and do not describe behavior.\n"
        << "// Nullability: a parameter, result, field or global reference shown as `L5?` may be nil and as\n"
        << "// `L5` never is, as the optional OPTN metadata records (not checked against the circuit);\n"
        << "// one marked 'nullability unknown' has no such record, as every local's reference slot. A record\n"
        << "// on the first word of a value of several words, such as `any`, is a comment on that word.\n"
        << "// None is inferred from nil tests.\n";
    out << "image NVR 1." << nvr::written_minor_version(image)
        << ", graph profile 1, entry " << printer.function_name(image.entry) << "\n";
    const auto& c = result.coverage;
    out << "// blocks: " << c.blocks << " (" << c.decoded << " decoded, " << c.structural << " lifted structurally, "
        << c.exhaustive << " lifted exhaustively, " << c.circuit << " circuits)\n\n";

    for (std::uint32_t i = 0; i < image.imports.size(); ++i) {
        const auto& import = image.imports[i];
        out << "import i" << i << " " << quoted(import.name) << " v" << import.interface_version << " (";
        for (std::size_t p = 0; p < import.parameter_types.size(); ++p) {
            out << (p == 0 ? "" : ", ") << type_name(image, import.parameter_types[p]);
        }
        out << ") -> " << type_name(image, import.success_type) << " | error " << type_name(image, import.error_type)
            << "\n";
    }
    for (std::uint32_t i = 0; i < image.callbacks.size(); ++i) {
        const auto& callback = image.callbacks[i];
        out << "callback " << quoted(callback.name) << " v" << callback.interface_version << " -> "
            << printer.function_name(callback.function) << "  [decoded]\n";
    }
    if (image.native_library) {
        // Native code is outside the circuit: it is shown as an opaque region
        // that only the runner's native provider executes.
        const auto& library = *image.native_library;
        out << "native library " << quoted(library.triple) << ", " << library.object.size()
            << " bytes  [opaque: native code is not lifted]\n";
        for (const auto& symbol : library.symbols) out << "  native symbol " << quoted(symbol) << "\n";
    }
    if (image.transferable_layouts) {
        out << "transferable layouts [decoded]";
        for (const auto layout : *image.transferable_layouts) out << " L" << layout;
        out << "\n";
    }
    for (std::uint32_t i = 0; i < image.layouts.size(); ++i) {
        const auto& layout = image.layouts[i];
        out << "layout L" << i;
        if (layout.parent != absent) {
            out << " : L" << layout.parent;
        }
        out << " {";
        for (std::size_t j = 0; j < layout.fields.size(); ++j) {
            out << (j == 0 ? " " : ", ") << "field" << j << ": "
                << declared(layout.fields[j], nvr::NullableKind::Field, i, static_cast<std::uint32_t>(j));
        }
        out << " }";
        if (names && i < names->layouts.size() && !names->layouts[i].empty()) {
            out << "  // provenance: " << names->layouts[i];
            if (const auto state = generator_state(*names, i); !state.empty()) out << "\n  " << state;
        }
        out << "\n";
    }
    // Records come from the RECD descriptors (NVR 1.17), metadata that the
    // loader checks against the words they describe; they are not inferred
    // from the circuit. Without the section a record's words are shown as
    // the words they are.
    std::optional<nvr::RecordDescriptors> records;
    if (std::max(image.minor_version, nvr::required_minor_version(image)) >= nvr::record_descriptors_minor_version) {
        try {
            records = nvr::decode_record_descriptors(image);
        } catch (const std::invalid_argument&) {
        }
    }
    if (records) {
        static constexpr const char* places[] = {"slot of", "field of", "element of", "global"};
        for (std::uint32_t r = 0; r < records->records.size(); ++r) {
            const auto& record = records->records[r];
            out << "record R" << r << " " << record.name << " (";
            for (std::size_t c = 0; c < record.components.size(); ++c) {
                const auto& component = record.components[c];
                out << (c == 0 ? "" : ", ") << component.name << ": ";
                switch (component.kind) {
                case nvr::RecordComponentKind::Words:
                    for (std::size_t w = 0; w < component.types.size(); ++w)
                        out << (w == 0 ? "" : " ") << type_name(image, component.types[w]);
                    break;
                case nvr::RecordComponentKind::Record: out << "R" << component.record; break;
                case nvr::RecordComponentKind::OptionalRecord:
                    out << "R" << component.record << "? words";
                    for (const auto word : component.words) out << " " << word;
                    break;
                }
            }
            out << ")  [descriptors]\n";
        }
        for (const auto& placement : records->placements) {
            out << "  R" << placement.record << (placement.optional ? "? at " : " at ")
                << places[static_cast<int>(placement.place)];
            switch (placement.place) {
            case nvr::RecordPlace::Slot: out << " " << printer.function_name(placement.owner); break;
            case nvr::RecordPlace::Field: out << " L" << placement.owner; break;
            case nvr::RecordPlace::Element: out << " " << type_name(image, placement.owner); break;
            case nvr::RecordPlace::Global: break;
            }
            out << (placement.words.size() == 1 ? ", word" : ", words");
            for (const auto word : placement.words) out << " " << word;
            out << "  [descriptors]\n";
        }
    }
    for (std::uint32_t i = 0; i < image.globals.size(); ++i) {
        const auto& global = image.globals[i];
        const bool character = printer.character_global(i);
        auto initial = global.initializer == absent ? std::string("<uninitialized until start>")
                                                    : constant_text(image, global.initializer);
        if (character && global.initializer != absent)
            initial = printer.character_value({nvr::ValueKind::Constant, global.type, global.initializer}, initial);
        out << "global " << printer.global(i) << ": "
            << (character ? std::string("char") : declared(global.type, nvr::NullableKind::Global, i, 0)) << " = "
            << initial << "\n";
    }

    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        const auto& function = image.functions[f];
        out << "\nfunction " << printer.function_name(f) << "(";
        for (std::uint32_t p = 0; p < function.parameter_count; ++p) {
            out << (p == 0 ? "" : ", ") << printer.slot(f, p) << ": "
                << (printer.character_slot(f, p) ? std::string("char")
                                                 : declared(function.frame_types[p], nvr::NullableKind::Parameter, f, p));
        }
        if (function.more_results.empty()) {
            out << ") -> " << declared(function.result_type, nvr::NullableKind::Result, f, 0);
        } else {
            out << ") -> (" << declared(function.result_type, nvr::NullableKind::Result, f, 0);
            for (const auto word : function.more_results) out << ", " << undeclared(word);
            out << ")";
        }
        if (function.max_steps) out << " max-steps " << function.max_steps;
        if (names && f < names->functions.size() && !names->functions[f].empty()) {
            out << "  // provenance: " << names->functions[f];
        }
        out << "\n  frame:";
        // A parameter's slot follows its record, as in the signature; any
        // other reference slot is of unknown nullability. The mark follows
        // the slot's name.
        for (std::uint32_t s = 0; s < function.frame_types.size(); ++s) {
            auto text = printer.character_slot(f, s) ? std::string("char")
                      : s < function.parameter_count
                            ? declared(function.frame_types[s], nvr::NullableKind::Parameter, f, s)
                            : undeclared(function.frame_types[s]);
            std::string comment;
            if (const auto at = text.find(" /*"); at != std::string::npos) {
                comment = text.substr(at);
                text.resize(at);
            }
            out << " " << printer.slot(f, s) << ":" << text;
            if (const auto name = printer.slot_comment(f, s); !name.empty()) {
                out << "(" << name << ")";
            }
            out << comment;
        }
        out << "\n";
        const auto headers = loops(function);
        const auto scopes = image.transferable_layouts ? pair_scopes(function) : ScopePairs{};
        for (std::uint32_t b = 0; b < function.blocks.size(); ++b) {
            const auto& block = function.blocks[b];
            const auto& lifted = result.blocks[f][b];
            out << "  b" << b << ": [" << evidence_label(lifted) << "]";
            if (const auto found = headers.find(b); found != headers.end()) {
                ++result.coverage.loops;
                out << " [reconstructed: loop header; back edges from";
                for (const auto from : found->second) {
                    out << " b" << from;
                }
                out << "]";
            }
            if (options.provenance) {
                if (const auto where = printer.location(f, b); !where.empty()) {
                    out << "  // provenance: " << where;
                }
            }
            out << "\n";
            std::vector<std::string> inputs;
            for (const auto& value : block.inputs) {
                inputs.push_back(value.kind == nvr::ValueKind::Slot ? printer.slot(f, value.index)
                                                                    : constant_text(image, value.index));
            }
            if (lifted.evidence == Evidence::Circuit) {
                const auto& graph = image.graphs.at(block.graph);
                out << "    graph g" << block.graph << " (" << graph.nodes.size() << " neurons) reads ";
                for (std::size_t i = 0; i < inputs.size(); ++i) {
                    out << (i == 0 ? "" : ", ") << inputs[i];
                }
                if (block.exits.size() > 1) {
                    out << "; selector lanes from " << block.selector_start;
                }
                out << "\n";
            }
            for (const auto& [reason, expression] : lifted.checks) {
                out << "    check " << render(image, *expression, inputs) << " -> trap " << reason << " ("
                    << reason_name(reason) << ")\n";
            }
            if (!lifted.dispatch.empty()) {
                for (const auto& [exit, layouts] : lifted.dispatch) {
                    out << "    when tag in {";
                    for (std::size_t i = 0; i < layouts.size(); ++i) {
                        out << (i == 0 ? "" : ", ") << "L" << layouts[i];
                    }
                    out << "}: " << printer.exit(f, block.exits[exit], lifted, inputs, scopes) << "\n";
                }
                out << "    otherwise: " << printer.exit(f, block.exits.back(), lifted, inputs, scopes) << "\n";
                continue;
            }
            if (lifted.condition && lifted.exit_when_true) {
                std::vector<const nvr::Exit*> normal;
                for (const auto& exit : block.exits) {
                    if (exit.kind != nvr::ExitKind::Trap) {
                        normal.push_back(&exit);
                    }
                }
                const auto taken = *lifted.exit_when_true;
                out << "    if " << render(image, *lifted.condition, inputs) << " then "
                    << printer.exit(f, *normal[taken], lifted, inputs, scopes) << "\n    else "
                    << printer.exit(f, *normal[1 - taken], lifted, inputs, scopes) << "\n";
                continue;
            }
            for (std::size_t e = 0; e < block.exits.size(); ++e) {
                const auto& exit = block.exits[e];
                if (block.exits.size() > 1) {
                    out << "    exit " << e << ": ";
                } else {
                    out << "    ";
                }
                out << printer.exit(f, exit, lifted, inputs, scopes) << "\n";
            }
        }
    }
    result.text = out.str();
    return result;
}

nvr::Image resynthesize(const nvr::Image& image, const Decompilation& decompilation) {
    auto result = image;
    for (std::uint32_t f = 0; f < image.functions.size(); ++f) {
        for (std::uint32_t b = 0; b < image.functions[f].blocks.size(); ++b) {
            const auto& lifted = decompilation.blocks.at(f).at(b);
            nvr::Graph graph;
            const auto block = regenerate(image, f, b, lifted, graph);
            if (!block) {
                continue;
            }
            auto regenerated = *block;
            regenerated.graph = static_cast<std::uint32_t>(result.graphs.size());
            result.graphs.push_back(std::move(graph));
            result.functions[f].blocks[b] = std::move(regenerated);
        }
    }
    return result;
}

} // namespace neura::decompiler
