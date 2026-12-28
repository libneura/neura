#include "scalar_text.hpp"

#include <algorithm>
#include <stdexcept>
#include <vector>

namespace neura::nvm {
namespace {

struct Decimal {
    std::string digits;
    // The power of ten at the first digit.
    int exponent;
};

Decimal binary_decimal(std::uint64_t significand, int exponent) {
    constexpr std::uint64_t base = 1'000'000'000;
    std::vector<std::uint32_t> groups;
    do {
        groups.push_back(static_cast<std::uint32_t>(significand % base));
        significand /= base;
    } while (significand != 0);

    // m * 2^-n = (m * 5^n) * 10^-n. Multiply by several
    // powers at once while keeping each limb product within uint64.
    const auto multiply = [&](std::uint32_t factor) {
        std::uint64_t carry = 0;
        for (auto& group : groups) {
            const auto value = group * std::uint64_t{factor} + carry;
            group = static_cast<std::uint32_t>(value % base);
            carry = value / base;
        }
        if (carry != 0) groups.push_back(static_cast<std::uint32_t>(carry));
    };
    const auto scale = std::min(exponent, 0);
    if (exponent >= 0) {
        for (; exponent >= 29; exponent -= 29) multiply(1U << 29);
        multiply(1U << exponent);
    } else {
        for (; exponent <= -12; exponent += 12) multiply(244'140'625U); // 5^12
        std::uint32_t remaining = 1;
        for (; exponent < 0; ++exponent) remaining *= 5;
        multiply(remaining);
    }
    auto digits = std::to_string(groups.back());
    for (std::size_t i = groups.size() - 1; i > 0; --i) {
        const auto group = std::to_string(groups[i - 1]);
        digits.append(9 - group.size(), '0');
        digits += group;
    }
    const auto leading = static_cast<int>(digits.size()) - 1 + scale;
    return {std::move(digits), leading};
}

int compare(const Decimal& a, const Decimal& b) {
    if (a.exponent != b.exponent) return a.exponent < b.exponent ? -1 : 1;
    for (std::size_t i = 0; i < std::max(a.digits.size(), b.digits.size()); ++i) {
        const auto left = i < a.digits.size() ? a.digits[i] : '0';
        const auto right = i < b.digits.size() ? b.digits[i] : '0';
        if (left != right) return left < right ? -1 : 1;
    }
    return 0;
}

Decimal shortest(std::uint64_t significand, int binary_exponent, bool close_lower) {
    const auto exact = binary_decimal(significand, binary_exponent);
    const auto lower = binary_decimal(4 * significand - (close_lower ? 1 : 2), binary_exponent - 2);
    const auto upper = binary_decimal(4 * significand + 2, binary_exponent - 2);
    const bool even = (significand & 1U) == 0;
    const auto inside = [&](const Decimal& candidate) {
        const auto low = compare(candidate, lower);
        const auto high = compare(candidate, upper);
        return (low > 0 || (even && low == 0)) && (high < 0 || (even && high == 0));
    };

    std::uint64_t prefix = 0;
    for (std::size_t count = 1; count < exact.digits.size() && count <= 17; ++count) {
        prefix = 10 * prefix + static_cast<unsigned>(exact.digits[count - 1] - '0');
        Decimal down{exact.digits.substr(0, count), exact.exponent};
        const auto rounded = std::to_string(prefix + 1);
        Decimal up{rounded, exact.exponent + (rounded.size() > count ? 1 : 0)};
        const auto next = exact.digits[count];
        const bool round_up = next > '5' || (next == '5' &&
            ((prefix & 1U) != 0 || exact.digits.find_first_not_of('0', count + 1) != std::string::npos));
        if (round_up) {
            if (inside(up)) return up;
            if (inside(down)) return down;
        } else {
            if (inside(down)) return down;
            if (inside(up)) return up;
        }
    }
    return exact;
}

// An unsigned number of 128 bits with the operations digit generation needs.
struct Wide {
    std::uint64_t high = 0;
    std::uint64_t low = 0;

    Wide times_ten() const {
        const auto bottom = (low & 0xFFFF'FFFFU) * 10;
        const auto top = (low >> 32) * 10 + (bottom >> 32);
        return {high * 10 + (top >> 32), (top << 32) | (bottom & 0xFFFF'FFFFU)};
    }
    Wide plus(Wide other) const {
        const auto sum = low + other.low;
        return {high + other.high + (sum < low ? 1U : 0U), sum};
    }
    // The number shifted right by `count`, 1 to 127, whose value is below 2^64.
    std::uint64_t above(unsigned count) const {
        if (count >= 64) return high >> (count - 64);
        return (high << (64 - count)) | (low >> count);
    }
    // The low `count` bits, 1 to 127.
    Wide below(unsigned count) const {
        if (count > 64) return {high & ((std::uint64_t{1} << (count - 64)) - 1), low};
        if (count == 64) return {0, low};
        return {0, low & ((std::uint64_t{1} << count) - 1)};
    }
    friend int compare(Wide a, Wide b) {
        if (a.high != b.high) return a.high < b.high ? -1 : 1;
        return a.low == b.low ? 0 : a.low < b.low ? -1 : 1;
    }
};

// The largest `places` of shortest_places(). In its units a whole is
// 2^(places + 2). The remaining fraction is below that, and so are the two
// distances, since the digits end where the upper one reaches past a whole.
// The largest numbers are therefore ten times 2^122, below 2^126, and the
// sum of two, below 2^127.
constexpr int most_places = 120;

// What shortest() returns for significand * 2^-places, places 1 to
// most_places, in whole numbers of 128 bits. A digit of the integer part is
// at least 1 and half the distance to a neighbouring float at most 1/4, so
// the shortest decimal has all of them; the fraction ends at the first digit
// where cutting off or counting up stays within that half distance. The exact
// middle between two floats, which only an even significand may print, has
// more fraction digits than the value and is never met.
Decimal shortest_places(std::uint64_t significand, int places, bool close_lower) {
    const auto count = static_cast<unsigned>(places);
    const auto integer = count < 64 ? significand >> count : 0;
    auto digits = integer == 0 ? std::string() : std::to_string(integer);
    auto exponent = static_cast<int>(digits.size()) - 1;
    // Everything in units of 2^-(places + 2), a quarter of the last bit.
    const auto unit = count + 2;
    const auto one = unit >= 64 ? Wide{std::uint64_t{1} << (unit - 64), 0} : Wide{0, std::uint64_t{1} << unit};
    const auto fraction = count < 64 ? significand & ((std::uint64_t{1} << count) - 1) : significand;
    Wide rest{fraction >> 62, fraction << 2};
    if (fraction == 0) return {std::move(digits), exponent};
    Wide above{0, 2};
    Wide below{0, close_lower ? 1U : 2U};
    for (;;) {
        rest = rest.times_ten();
        above = above.times_ten();
        below = below.times_ten();
        auto digit = static_cast<unsigned>(rest.above(unit));
        rest = rest.below(unit);
        const bool down_fits = compare(rest, below) < 0;
        const bool up_fits = compare(rest.plus(above), one) > 0;
        const bool last = down_fits || up_fits;
        if (last) {
            const auto half = compare(rest.plus(rest), one);
            if (!down_fits || (up_fits && (half > 0 || (half == 0 && (digit & 1U) != 0)))) ++digit;
        }
        if (digits.empty() && digit == 0) {
            --exponent;
        } else {
            digits.push_back(static_cast<char>('0' + digit));
        }
        if (last) return {std::move(digits), exponent};
    }
}

std::string float_text(const nvr::Type& type, std::uint64_t bits) {
    const unsigned fraction = type.kind == nvr::TypeKind::BFloat ? 7 : type.width == 16 ? 10
                                                         : type.width == 32 ? 23 : 52;
    const auto exponent_width = type.width - 1U - fraction;
    const auto exponent_mask = (1U << exponent_width) - 1U;
    const auto field = static_cast<unsigned>((bits >> fraction) & exponent_mask);
    const auto hidden = std::uint64_t{1} << fraction;
    auto significand = bits & (hidden - 1);
    const bool negative = ((bits >> (type.width - 1)) & 1U) != 0;
    const std::string sign = negative ? "-" : "";
    if (field == exponent_mask) return significand == 0 ? sign + "Infinity" : "NaN";
    if (field == 0 && significand == 0) return sign + "0.0";

    const auto bias = static_cast<int>(exponent_mask / 2);
    const int binary_exponent = static_cast<int>(std::max(field, 1U)) - bias - static_cast<int>(fraction);
    const bool close_lower = significand == 0 && field > 1;
    if (field != 0) significand |= hidden;
    auto [digits, exponent] = binary_exponent < 0 && binary_exponent >= -most_places
                                  ? shortest_places(significand, -binary_exponent, close_lower)
                                  : shortest(significand, binary_exponent, close_lower);
    digits.erase(digits.find_last_not_of('0') + 1);
    if (exponent < -4 || exponent >= 16) {
        return sign + digits.front() + "." + (digits.size() == 1 ? "0" : digits.substr(1)) +
               "e" + std::to_string(exponent);
    }
    if (exponent < 0) {
        return sign + "0." + std::string(static_cast<std::size_t>(-exponent - 1), '0') + digits;
    }
    const auto split = static_cast<std::size_t>(exponent + 1);
    if (split >= digits.size()) {
        return sign + digits + std::string(split - digits.size(), '0') + ".0";
    }
    return sign + digits.substr(0, split) + "." + digits.substr(split);
}

} // namespace

std::string_view integer_text(bool is_signed, unsigned width, std::uint64_t bits, IntegerDigits& digits) {
    const auto mask = width >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << width) - 1;
    auto magnitude = bits & mask;
    const bool negative = is_signed && ((magnitude >> (width - 1)) & 1U) != 0;
    if (negative) magnitude = (std::uint64_t{0} - magnitude) & mask;
    auto* first = digits.data() + digits.size();
    do {
        *--first = static_cast<char>('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude != 0);
    if (negative) *--first = '-';
    return {first, static_cast<std::size_t>(digits.data() + digits.size() - first)};
}

std::string scalar_text(const nvr::Type& type, std::uint64_t bits) {
    switch (type.kind) {
    case nvr::TypeKind::Bool:
        return bits != 0 ? "true" : "false";
    case nvr::TypeKind::Unsigned:
        return std::to_string(bits);
    case nvr::TypeKind::Signed:
        if (((bits >> (type.width - 1)) & 1U) == 0) return std::to_string(bits);
        return "-" + std::to_string(type.width == 64 ? std::uint64_t{0} - bits
                                                     : (std::uint64_t{1} << type.width) - bits);
    case nvr::TypeKind::Float:
    case nvr::TypeKind::BFloat:
        return float_text(type, bits);
    default:
        throw std::logic_error("scalar text requires a bool, integer, or float type");
    }
}

} // namespace neura::nvm
