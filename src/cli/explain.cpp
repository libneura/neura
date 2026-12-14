#include "explain.hpp"

#include "util/diagnostic_codes.hpp"
#include "util/suggest.hpp"

#include <stdexcept>
#include <string>
#include <vector>

namespace neura::cli {
namespace {

struct Page {
    std::string_view code;
    std::string_view text;
};

// Generated with sized literals to avoid scanning all page bytes in constexpr.
using namespace std::string_view_literals;
constexpr Page pages[] = {
#include "neura/diagnostic_pages.inc"
};

std::string normalized(std::string_view code) {
    // A warning may be named as -W names it.
    if (const auto* warning = find_warning(code)) return std::string(warning->code);
    std::string result;
    for (const char c : code) result += c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
    if (!result.empty() && result.front() >= '0' && result.front() <= '9') result.insert(result.begin(), 'E');
    return result;
}

} // namespace

void explain(std::string_view code, std::ostream& out) {
    const auto name = normalized(code);
    if (!diagnostic_title(name).empty()) {
        for (const auto& page : pages) {
            if (page.code == name) {
                out << page.text;
                if (!page.text.ends_with('\n')) out << '\n';
                return;
            }
        }
        throw std::runtime_error(name + " has no explain page in this build");
    }
    std::vector<std::string> codes;
    for (const auto& entry : diagnostic_codes) codes.emplace_back(entry.code);
    for (const auto& entry : warning_codes) codes.emplace_back(entry.name);
    std::string message = "'" + std::string(code) + "' is not a diagnostic code";
    if (const auto close = closest_name(name, codes)) message += "; did you mean " + *close + "?";
    else message += "; `neura explain --list` lists the codes";
    throw std::runtime_error(message);
}

void explain_list(std::ostream& out) {
    for (const auto& entry : diagnostic_codes) {
        out << entry.code << "  " << entry.title;
        for (const auto& warning : warning_codes)
            if (warning.code == entry.code) out << " (-W" << warning.name << ")";
        out << '\n';
    }
}

} // namespace neura::cli
