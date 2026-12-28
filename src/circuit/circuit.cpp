#include "circuit.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace neura::backend {

namespace {

// fa * a + fb * b, for nonzero factors.
Signal combine(const Signal& a, std::int64_t fa, const Signal& b, std::int64_t fb) {
    Signal result;
    result.constant = fa * a.constant + fb * b.constant;
    result.terms.reserve(a.terms.size() + b.terms.size());
    const auto* i = a.terms.begin();
    const auto* j = b.terms.begin();
    const auto* const a_end = a.terms.end();
    const auto* const b_end = b.terms.end();
    while (i != a_end && j != b_end) {
        if (i->first < j->first) {
            result.terms.push_back({i->first, fa * i->second});
            ++i;
        } else if (j->first < i->first) {
            result.terms.push_back({j->first, fb * j->second});
            ++j;
        } else {
            const auto weight = fa * i->second + fb * j->second;
            if (weight != 0) result.terms.push_back({i->first, weight});
            ++i;
            ++j;
        }
    }
    for (; i != a_end; ++i) result.terms.push_back({i->first, fa * i->second});
    for (; j != b_end; ++j) result.terms.push_back({j->first, fb * j->second});
    return result;
}

// The sum of the signals `at(0)` to `at(count - 1)`, as adding them one by
// one gives it, without copying the terms so far for each.
template <typename At>
Signal sum_of(std::size_t count, const At& at) {
    Signal result;
    std::size_t terms = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const Signal& signal = at(i);
        result.constant += signal.constant;
        terms += signal.terms.size();
    }
    std::vector<Terms::value_type> all;
    all.reserve(terms);
    for (std::size_t i = 0; i < count; ++i) {
        const Signal& signal = at(i);
        all.insert(all.end(), signal.terms.begin(), signal.terms.end());
    }
    const auto by_wire = [](const auto& x, const auto& y) { return x.first < y.first; };
    if (!std::is_sorted(all.begin(), all.end(), by_wire)) std::sort(all.begin(), all.end(), by_wire);
    result.terms.reserve(terms);
    for (std::size_t i = 0; i < all.size();) {
        auto term = all[i];
        for (++i; i < all.size() && all[i].first == term.first; ++i) term.second += all[i].second;
        if (term.second != 0) result.terms.push_back(term);
    }
    return result;
}

} // namespace

Signal operator+(const Signal& left, const Signal& right) { return combine(left, 1, right, 1); }
Signal operator-(const Signal& left, const Signal& right) { return combine(left, 1, right, -1); }
Signal operator*(std::int64_t factor, const Signal& signal) {
    if (factor == 0) return Signal::of(0);
    return combine(signal, factor, Signal{}, 1);
}
Signal operator+(const Signal& left, std::int64_t right) {
    auto result = left;
    result.constant += right;
    return result;
}
Signal operator-(std::int64_t left, const Signal& right) { return combine(Signal::of(left), 1, right, -1); }

Circuit::Gadget::Gadget(Circuit& circuit, std::initializer_list<const Signal*> inputs, bool opaque)
    : circuit_(&circuit) {
    if (!circuit.record_instance()) return;
    open(opaque);
    for (const auto* input : inputs) circuit.record_input(*input);
}

Circuit::Gadget::Gadget(Circuit& circuit, const std::vector<Signal>& inputs, bool opaque) : circuit_(&circuit) {
    if (!circuit.record_instance()) return;
    open(opaque);
    for (const auto& input : inputs) circuit.record_input(input);
}

void Circuit::Gadget::open(bool opaque) {
    auto& c = *circuit_;
    c.open_.emplace_back(static_cast<std::uint32_t>(c.recorded_.instances()), opaque);
    c.recorded_.add_instance();
    open_ = true;
}

Circuit::Gadget::~Gadget() {
    if (open_) circuit_->open_.pop_back();
}

WireId Circuit::add_neuron(nvr::Activation activation, const Signal& input) {
    neurons_.push_back({activation, terms_.size(), input.constant});
    terms_.insert(terms_.end(), input.terms.begin(), input.terms.end());
    if (recording_) neuron_instance_.push_back(open_.empty() ? nvr::absent : open_.back().first);
    return neuron_wire | static_cast<WireId>(neurons_.size() - 1);
}

std::vector<std::uint32_t> Circuit::final_wires(std::uint32_t& kept) const {
    // First 0 for a neuron some output depends on, then its wire.
    std::vector<std::uint32_t> wires(neurons_.size(), nvr::absent);
    for (auto wire : outputs_) {
        if ((wire & neuron_wire) != 0) wires[wire & ~neuron_wire] = 0;
    }
    for (std::size_t i = neurons_.size(); i-- > 0;) {
        if (wires[i] == nvr::absent) continue;
        for (const auto& [wire, weight] : terms_of(i)) {
            if ((wire & neuron_wire) != 0) wires[wire & ~neuron_wire] = 0;
        }
    }
    kept = 0;
    for (auto& wire : wires) {
        if (wire != nvr::absent) wire = inputs_ + kept++;
    }
    return wires;
}

GadgetLists::GadgetLists(const std::vector<std::vector<std::vector<std::uint32_t>>>& inputs) {
    for (const auto& instance : inputs) {
        add_instance();
        for (const auto& signal : instance) {
            add_signal();
            for (const auto wire : signal) add_wire(wire);
        }
    }
}

GadgetAdvice Circuit::gadget_lists() const {
    GadgetAdvice advice;
    if (!recording_ || neuron_instance_.size() != neurons_.size()) return advice;
    // The neurons and wires of finish().
    std::uint32_t kept = 0;
    const auto position = final_wires(kept);
    advice.instance.reserve(kept);
    for (std::size_t i = 0; i < neurons_.size(); ++i) {
        if (position[i] != nvr::absent) advice.instance.push_back(neuron_instance_[i]);
    }
    // The recorded lists with each wire renumbered.
    advice.lists.assign_mapped(recorded_, [&](std::uint32_t wire) {
        return (wire & neuron_wire) == 0 ? wire : position[wire & ~neuron_wire];
    });
    return advice;
}

GadgetAdvice Circuit::gadget_advice() const {
    auto advice = gadget_lists();
    const auto& lists = advice.lists;
    advice.inputs.resize(lists.instances());
    for (std::size_t i = 0; i < lists.instances(); ++i) {
        for (auto s = lists.first_signal(i); s < lists.first_signal(i + 1); ++s) {
            const auto signal = lists.signal(s);
            advice.inputs[i].emplace_back(signal.begin(), signal.end());
        }
    }
    advice.lists = {};
    return advice;
}

Signal Circuit::input() {
    return Signal::wire(inputs_++);
}

Signal Circuit::relu(const Signal& value) {
    if (value.is_constant()) {
        return Signal::of(std::max<std::int64_t>(0, value.constant));
    }
    return Signal::wire(add_neuron(nvr::Activation::Relu, value));
}

WireId Circuit::materialize(const Signal& value) {
    if (value.constant == 0 && value.terms.size() == 1 && value.terms.front().second == 1) {
        return value.terms.front().first;
    }
    return add_neuron(nvr::Activation::Identity, value);
}

Signal Circuit::compact(const Signal& value) {
    constexpr std::size_t limit = 4;
    return value.terms.size() > limit ? Signal::wire(materialize(value)) : value;
}

Signal Circuit::logical_and(const Signal& a, const Signal& b) {
    const Gadget gadget(*this, {&a, &b});
    if (a.is_constant()) {
        return a.constant == 0 ? Signal::of(0) : b;
    }
    if (b.is_constant()) {
        return b.constant == 0 ? Signal::of(0) : a;
    }
    if (a == b) {
        return a;
    }
    return relu(a + b - Signal::of(1));
}

Signal Circuit::logical_or(const Signal& a, const Signal& b) {
    const Gadget gadget(*this, {&a, &b});
    if (a.is_constant()) {
        return a.constant != 0 ? Signal::of(1) : b;
    }
    if (b.is_constant()) {
        return b.constant != 0 ? Signal::of(1) : a;
    }
    if (a == b) {
        return a;
    }
    return 1 - relu(1 - a - b);
}

Signal Circuit::logical_xor(const Signal& a, const Signal& b) {
    const Gadget gadget(*this, {&a, &b});
    if (a.is_constant()) {
        return a.constant == 0 ? b : logical_not(b);
    }
    if (b.is_constant()) {
        return b.constant == 0 ? a : logical_not(a);
    }
    if (a == b) {
        return Signal::of(0);
    }
    return compact(a + b - 2 * logical_and(a, b));
}

Signal Circuit::choose(const Signal& select, const Signal& when_true, const Signal& when_false) {
    const Gadget gadget(*this, {&select, &when_true, &when_false}, true);
    if (select.is_constant()) {
        return select.constant != 0 ? when_true : when_false;
    }
    if (when_true == when_false) {
        return when_true;
    }
    if (when_true.is_constant() && when_false.is_constant()) {
        if (when_true.constant == 1 && when_false.constant == 0) {
            return select;
        }
        if (when_true.constant == 0 && when_false.constant == 1) {
            return logical_not(select);
        }
    }
    // Each gadget below adds neurons, so the two are built in a fixed order:
    // the operands of `+` are unsequenced, and a compiler that evaluated them
    // in the other order would build a different graph from the same source.
    const auto otherwise = logical_and(logical_not(select), when_false);
    const auto chosen = logical_and(select, when_true);
    return chosen + otherwise;
}

Signal Circuit::all(const std::vector<Signal>& bits) {
    const Gadget gadget(*this, bits);
    std::vector<const Signal*> open;
    for (const auto& bit : bits) {
        if (bit.is_constant(0)) {
            return Signal::of(0);
        }
        if (!bit.is_constant()) {
            open.push_back(&bit);
        }
    }
    if (open.empty()) {
        return Signal::of(1);
    }
    if (open.size() == 1) {
        return *open.front();
    }
    const auto sum = sum_of(open.size(), [&](std::size_t i) -> const Signal& { return *open[i]; });
    return relu(sum - Signal::of(static_cast<std::int64_t>(open.size()) - 1));
}

Signal Circuit::any(const std::vector<Signal>& bits) {
    const Gadget gadget(*this, bits);
    std::vector<const Signal*> open;
    for (const auto& bit : bits) {
        if (bit.is_constant()) {
            if (bit.constant != 0) {
                return Signal::of(1);
            }
            continue;
        }
        open.push_back(&bit);
    }
    if (open.empty()) {
        return Signal::of(0);
    }
    if (open.size() == 1) {
        return *open.front();
    }
    const auto sum = sum_of(open.size(), [&](std::size_t i) -> const Signal& { return *open[i]; });
    return 1 - relu(1 - sum);
}

Signal Circuit::at_least(const Signal& value, std::int64_t threshold) {
    const Gadget gadget(*this, {&value});
    if (value.is_constant()) {
        return Signal::of(value.constant >= threshold ? 1 : 0);
    }
    // Built in a fixed order, as in choose().
    const auto above = relu(value - Signal::of(threshold));
    const auto reached = relu(value - Signal::of(threshold - 1));
    return reached - above;
}

std::uint32_t Circuit::output(const Signal& value) {
    outputs_.push_back(materialize(value));
    return static_cast<std::uint32_t>(outputs_.size() - 1);
}

nvr::Graph Circuit::finish() const {
    std::uint32_t kept = 0;
    const auto position = final_wires(kept);
    const auto final_wire = [&](WireId wire) {
        return (wire & neuron_wire) == 0 ? wire : position[wire & ~neuron_wire];
    };

    nvr::Graph graph;
    graph.input_lanes = inputs_;
    graph.nodes.reserve(kept);
    for (std::size_t i = 0; i < neurons_.size(); ++i) {
        if (position[i] == nvr::absent) {
            continue;
        }
        nvr::Node node;
        node.activation = neurons_[i].activation;
        node.bias = neurons_[i].constant;
        const auto terms = terms_of(i);
        node.edges.reserve(terms.size());
        // Renumbering preserves order, so edges stay sorted by source.
        for (const auto& [wire, weight] : terms) {
            node.edges.push_back({final_wire(wire), weight});
        }
        graph.nodes.push_back(std::move(node));
    }
    graph.outputs.reserve(outputs_.size());
    for (auto wire : outputs_) {
        graph.outputs.push_back(final_wire(wire));
    }
    return graph;
}

bool Circuit::finishes_as(const nvr::Graph& graph) const {
    if (graph.input_lanes != inputs_ || graph.outputs.size() != outputs_.size()) return false;
    std::uint32_t kept = 0;
    const auto position = final_wires(kept);
    if (graph.nodes.size() != kept) return false;
    const auto final_wire = [&](WireId wire) {
        return (wire & neuron_wire) == 0 ? wire : position[wire & ~neuron_wire];
    };
    for (std::size_t i = 0; i < neurons_.size(); ++i) {
        if (position[i] == nvr::absent) continue;
        const auto& node = graph.nodes[position[i] - inputs_];
        const auto terms = terms_of(i);
        if (node.activation != neurons_[i].activation || node.bias != neurons_[i].constant ||
            !std::equal(terms.begin(), terms.end(), node.edges.begin(), node.edges.end(),
                        [&](const Term& term, const nvr::Edge& edge) {
                            return final_wire(term.first) == edge.source && term.second == edge.weight;
                        })) {
            return false;
        }
    }
    return std::equal(outputs_.begin(), outputs_.end(), graph.outputs.begin(),
                      [&](WireId wire, std::uint32_t output) { return final_wire(wire) == output; });
}

Word constant_word(std::uint64_t bits, unsigned width) {
    Word word;
    word.reserve(width);
    for (unsigned i = 0; i < width; ++i) {
        // Words can be wider than 64 lanes (the float circuits shift
        // significands in wide words); lanes past bit 63 are zero.
        word.push_back(Signal::of(i < 64 ? static_cast<std::int64_t>((bits >> i) & 1U) : 0));
    }
    return word;
}

bool constant_value(const Word& word, std::uint64_t& bits) {
    bits = 0;
    for (std::size_t i = 0; i < word.size(); ++i) {
        if (!word[i].is_constant()) {
            return false;
        }
        bits |= static_cast<std::uint64_t>(word[i].constant & 1) << i;
    }
    return true;
}

namespace {

struct BitSum {
    Signal sum;
    Signal carry;
};

// One column of an adder: the sum bit and carry of three bits.
BitSum full_add(Circuit& circuit, const Signal& a, const Signal& b, const Signal& c) {
    const Circuit::Gadget gadget(circuit, {&a, &b, &c}, true);
    std::int64_t known = 0;
    const Signal* open[3] = {};
    std::size_t unknown = 0;
    for (const auto* bit : {&a, &b, &c}) {
        if (bit->is_constant()) {
            known += bit->constant;
        } else {
            open[unknown++] = bit;
        }
    }
    const Signal total = a + b + c;
    Signal carry;
    if (unknown == 0) {
        carry = Signal::of(known >= 2 ? 1 : 0);
    } else if (unknown == 1) {
        carry = known >= 2 ? Signal::of(1) : known == 1 ? *open[0] : Signal::of(0);
    } else if (unknown == 2) {
        carry = known == 0 ? circuit.logical_and(*open[0], *open[1]) : circuit.logical_or(*open[0], *open[1]);
    } else {
        carry = circuit.at_least(total, 2);
    }
    return {circuit.compact(total - 2 * carry), carry};
}

struct Addition {
    Word sum;
    // carries[i] enters column i; carries[width] leaves the top column.
    std::vector<Signal> carries;
};

Addition ripple(Circuit& circuit, const Word& a, const Word& b, Signal carry) {
    Addition result;
    result.sum.reserve(a.size());
    result.carries.reserve(a.size() + 1);
    result.carries.push_back(carry);
    for (std::size_t i = 0; i < a.size(); ++i) {
        auto column = full_add(circuit, a[i], b[i], carry);
        result.sum.push_back(column.sum);
        carry = column.carry;
        result.carries.push_back(carry);
    }
    return result;
}

Word invert(const Word& word) {
    Word result;
    result.reserve(word.size());
    for (const auto& bit : word) {
        result.push_back(Circuit::logical_not(bit));
    }
    return result;
}

Signal signed_overflow(Circuit& circuit, const Addition& addition) {
    const auto width = addition.sum.size();
    return circuit.logical_xor(addition.carries[width - 1], addition.carries[width]);
}

// `negative ? -x : x` modulo 2^width, used for magnitudes and results.
Word conditional_negate(Circuit& circuit, const Word& x, const Signal& negative) {
    if (negative.is_constant(0)) {
        return x;
    }
    Word result;
    result.reserve(x.size());
    Signal carry = negative;
    for (const auto& bit : x) {
        const auto flipped = circuit.logical_xor(bit, negative);
        const auto next = circuit.logical_and(flipped, carry);
        result.push_back(circuit.compact(flipped + carry - 2 * next));
        carry = next;
    }
    return result;
}

struct Column {
    Signal bit;
    Signal carry;
    std::int64_t carry_max = 0;
    std::vector<Signal> carry_bits;
};

// Splits an integer-valued signal in [0, maximum] into its low bit and the
// remaining value divided by two. `parts`, when given, are the signals that
// sum to `value` (a multiplier column's carry and partial products), which
// gadget recording names as the inputs of the column's sum.
Column split(Circuit& circuit, Signal value, std::int64_t maximum, const std::vector<Signal>* parts = nullptr) {
    Column result;
    if (maximum <= 1) {
        result.bit = value;
        result.carry = Signal::of(0);
        return result;
    }
    // One identity neuron sums the column, so each threshold below reads
    // that wire instead of every partial product. The instance is opened by
    // a function returning it by value, since a conditional of two
    // noncopyable prvalues is not accepted by every compiler.
    const auto open_column = [&]() -> Circuit::Gadget {
        if (parts) return Circuit::Gadget(circuit, *parts);
        return Circuit::Gadget(circuit, {&value});
    };
    const Circuit::Gadget column = open_column();
    value = circuit.compact(value);
    const Circuit::Gadget digits(circuit, {&value}, true);
    const auto bits = static_cast<int>(std::bit_width(static_cast<std::uint64_t>(maximum)));
    for (int t = bits - 1; t >= 1; --t) {
        const auto place = std::int64_t{1} << t;
        const auto digit = circuit.at_least(value, place);
        value = value - place * digit;
        result.carry = result.carry + (place / 2) * digit;
        result.carry_bits.push_back(digit);
    }
    result.bit = circuit.compact(value);
    result.carry_max = maximum / 2;
    return result;
}

Checked unsigned_multiply(Circuit& circuit, const Word& a, const Word& b) {
    const auto width = a.size();
    Checked result;
    Signal carry;
    std::int64_t carry_max = 0;
    std::vector<Signal> carry_bits;
    std::vector<Signal> parts;
    for (std::size_t k = 0; k < width; ++k) {
        // The column's parts: the carry, then its partial products.
        std::int64_t maximum = carry_max;
        parts.assign(1, carry);
        for (std::size_t i = 0; i <= k; ++i) {
            const auto product = circuit.logical_and(a[k - i], b[i]);
            if (!product.is_constant(0)) {
                maximum += 1;
                parts.push_back(product);
            }
        }
        const auto column = sum_of(parts.size(), [&](std::size_t i) -> const Signal& { return parts[i]; });
        auto split_column = split(circuit, column, maximum, &parts);
        result.value.push_back(split_column.bit);
        carry = split_column.carry;
        carry_max = split_column.carry_max;
        carry_bits = std::move(split_column.carry_bits);
    }
    // The product reaches 2^width when a partial product lands at or above
    // that column, or when the low columns carry into it.
    std::vector<Signal> high = carry_bits;
    Signal suffix = Signal::of(0);
    std::vector<Signal> suffixes(width + 1, Signal::of(0));
    for (std::size_t m = width; m-- > 0;) {
        suffix = circuit.logical_or(a[m], suffix);
        suffixes[m] = suffix;
    }
    for (std::size_t i = 1; i < width; ++i) {
        high.push_back(circuit.logical_and(b[i], suffixes[width - i]));
    }
    result.failure = circuit.any(high);
    return result;
}

struct Division {
    Word quotient;
    Word remainder;
};

// Restoring division, one quotient bit per column from the top.
Division unsigned_divide(Circuit& circuit, const Word& a, const Word& b) {
    const auto width = a.size();
    Division result;
    result.quotient.assign(width, Signal::of(0));
    Word remainder = constant_word(0, static_cast<unsigned>(width));
    Word divisor = b;
    divisor.push_back(Signal::of(0));
    const auto inverted = invert(divisor);
    for (std::size_t i = width; i-- > 0;) {
        Word shifted;
        shifted.push_back(a[i]);
        shifted.insert(shifted.end(), remainder.begin(), remainder.end());
        const auto difference = ripple(circuit, shifted, inverted, Signal::of(1));
        const auto fits = difference.carries.back();
        result.quotient[i] = fits;
        for (std::size_t k = 0; k < width; ++k) {
            remainder[k] = circuit.choose(fits, difference.sum[k], shifted[k]);
        }
    }
    result.remainder = remainder;
    return result;
}

} // namespace

Checked add_with_carry(Circuit& circuit, const Word& a, const Word& b, const Signal& carry) {
    auto sum = ripple(circuit, a, b, carry);
    return {std::move(sum.sum), sum.carries.back()};
}

Word multiply_full(Circuit& circuit, const Word& a, const Word& b) {
    // The column multiplier of unsigned_multiply, continued through every
    // column of the product.
    const auto width = a.size() + b.size();
    Word result;
    Signal carry;
    std::int64_t carry_max = 0;
    std::vector<Signal> parts;
    for (std::size_t k = 0; k < width; ++k) {
        // The column's parts: the carry, then its partial products.
        std::int64_t maximum = carry_max;
        parts.assign(1, carry);
        for (std::size_t i = 0; i < b.size(); ++i) {
            if (k < i || k - i >= a.size()) {
                continue;
            }
            const auto product = circuit.logical_and(a[k - i], b[i]);
            if (!product.is_constant(0)) {
                maximum += 1;
                parts.push_back(product);
            }
        }
        const auto column = sum_of(parts.size(), [&](std::size_t i) -> const Signal& { return parts[i]; });
        auto split_column = split(circuit, column, maximum, &parts);
        result.push_back(split_column.bit);
        carry = split_column.carry;
        carry_max = split_column.carry_max;
    }
    return result;
}

Checked add(Circuit& circuit, const Word& a, const Word& b, bool is_signed) {
    auto sum = ripple(circuit, a, b, Signal::of(0));
    Signal failure = is_signed ? signed_overflow(circuit, sum) : sum.carries.back();
    return {std::move(sum.sum), failure};
}

Checked subtract(Circuit& circuit, const Word& a, const Word& b, bool is_signed) {
    auto difference = ripple(circuit, a, invert(b), Signal::of(1));
    Signal failure = is_signed ? signed_overflow(circuit, difference)
                               : Circuit::logical_not(difference.carries.back());
    return {std::move(difference.sum), failure};
}

Checked negate(Circuit& circuit, const Word& a, bool is_signed) {
    return subtract(circuit, constant_word(0, static_cast<unsigned>(a.size())), a, is_signed);
}

Checked multiply(Circuit& circuit, const Word& a, const Word& b, bool is_signed) {
    if (!is_signed) {
        return unsigned_multiply(circuit, a, b);
    }
    const auto width = a.size();
    const auto& sign_a = a.back();
    const auto& sign_b = b.back();
    // The second magnitude first: both add neurons, and the arguments of
    // one call are unsequenced (see choose()).
    const auto magnitude_b = conditional_negate(circuit, b, sign_b);
    const auto product = unsigned_multiply(circuit, conditional_negate(circuit, a, sign_a), magnitude_b);
    const auto negative = circuit.logical_xor(sign_a, sign_b);
    // A negative result may reach -2^(width-1); a positive one stays below
    // 2^(width-1).
    const std::vector<Signal> low(product.value.begin(), product.value.end() - 1);
    const auto beyond_minimum = circuit.logical_or(Circuit::logical_not(negative), circuit.any(low));
    const auto overflow = circuit.logical_or(product.failure,
                                             circuit.logical_and(product.value[width - 1], beyond_minimum));
    return {conditional_negate(circuit, product.value, negative), overflow};
}

Checked divide(Circuit& circuit, const Word& a, const Word& b, bool is_signed) {
    const auto zero_divisor = circuit.all(invert(b));
    if (!is_signed) {
        auto division = unsigned_divide(circuit, a, b);
        return {std::move(division.quotient), zero_divisor};
    }
    // Dividing magnitudes truncates toward zero. The only quotient out of
    // range is 2^(width-1) with a positive sign, from MIN / -1.
    const auto width = a.size();
    const auto& sign_a = a.back();
    const auto& sign_b = b.back();
    // The divisor's magnitude first: both add neurons, and the arguments of
    // one call are unsequenced (see choose()).
    const auto magnitude_b = conditional_negate(circuit, b, sign_b);
    auto division = unsigned_divide(circuit, conditional_negate(circuit, a, sign_a), magnitude_b);
    const auto negative = circuit.logical_xor(sign_a, sign_b);
    const auto overflow = circuit.logical_and(Circuit::logical_not(negative), division.quotient[width - 1]);
    return {conditional_negate(circuit, division.quotient, negative), circuit.logical_or(zero_divisor, overflow)};
}

Checked remainder(Circuit& circuit, const Word& a, const Word& b, bool is_signed) {
    const auto zero_divisor = circuit.all(invert(b));
    if (!is_signed) {
        auto division = unsigned_divide(circuit, a, b);
        return {std::move(division.remainder), zero_divisor};
    }
    // |a| mod |b| is below |b| <= 2^(width-1), so it fits, and it takes the
    // dividend's sign.
    const auto& sign_a = a.back();
    const auto& sign_b = b.back();
    // The divisor's magnitude first: both add neurons, and the arguments of
    // one call are unsequenced (see choose()).
    const auto magnitude_b = conditional_negate(circuit, b, sign_b);
    auto division = unsigned_divide(circuit, conditional_negate(circuit, a, sign_a), magnitude_b);
    return {conditional_negate(circuit, division.remainder, sign_a), zero_divisor};
}

Checked convert_integer(Circuit& circuit, const Word& a, bool from_signed, unsigned width, bool to_signed) {
    const auto from = a.size();
    const Signal sign = from_signed ? a.back() : Signal::of(0);
    const auto extended = [&](std::size_t i) { return i < from ? a[i] : sign; };
    Checked result;
    for (std::size_t i = 0; i < width; ++i) {
        result.value.push_back(extended(i));
    }
    // The value fits when every source bit at or above the target's top
    // magnitude bit equals the source's sign, and a negative value is only
    // converted to a signed type.
    std::vector<Signal> out_of_range;
    const std::size_t first = to_signed ? width - 1 : width;
    const std::size_t magnitude_bits = from_signed ? from - 1 : from;
    for (std::size_t i = first; i < magnitude_bits; ++i) {
        out_of_range.push_back(from_signed ? circuit.logical_xor(a[i], sign) : a[i]);
    }
    if (from_signed && !to_signed) {
        out_of_range.push_back(sign);
    }
    result.failure = circuit.any(out_of_range);
    return result;
}

Checked shift(Circuit& circuit, Word word, const Word& count, bool right, bool sign_extend) {
    const auto width = word.size();
    const auto fill = right && sign_extend ? word.back() : Signal::of(0);
    std::size_t bit = 0;
    // Each stage shifts by one power of two. Valid integer widths are powers
    // of two, so any set count lane above those stages makes the count invalid.
    for (std::size_t distance = 1; bit < count.size() && distance < width; distance *= 2, ++bit) {
        if (count[bit].is_constant(0)) {
            continue;
        }
        Word next;
        next.reserve(width);
        for (std::size_t i = 0; i < width; ++i) {
            const auto shifted = right ? (i + distance < width ? word[i + distance] : fill)
                                       : (i >= distance ? word[i - distance] : fill);
            next.push_back(circuit.choose(count[bit], shifted, word[i]));
        }
        word = std::move(next);
    }
    const Word high(count.begin() + static_cast<std::ptrdiff_t>(bit), count.end());
    return {std::move(word), circuit.any(high)};
}

Signal equal(Circuit& circuit, const Word& a, const Word& b) {
    std::vector<Signal> same;
    same.reserve(a.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        same.push_back(Circuit::logical_not(circuit.logical_xor(a[i], b[i])));
    }
    return circuit.all(same);
}

Signal less(Circuit& circuit, const Word& a, const Word& b, bool is_signed) {
    // a < b exactly when a - b borrows. Flipping the sign bits maps signed
    // order onto unsigned order.
    Word left = a;
    Word right = b;
    if (is_signed) {
        left.back() = Circuit::logical_not(left.back());
        right.back() = Circuit::logical_not(right.back());
    }
    Signal carry = Signal::of(1);
    const auto inverted = invert(right);
    for (std::size_t i = 0; i < left.size(); ++i) {
        carry = full_add(circuit, left[i], inverted[i], carry).carry;
    }
    return Circuit::logical_not(carry);
}

} // namespace neura::backend
