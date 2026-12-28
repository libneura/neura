#pragma once

#include "nvr/image.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace neura::nvm {

// Formats a validated Boolean, integer, or float from its NVR encoding.
std::string scalar_text(const nvr::Type& type, std::uint64_t bits);

// Room for the decimal text of any integer of up to 64 bits.
using IntegerDigits = std::array<char, 20>;

// The same text for an integer of `width` bits, written into `digits`.
std::string_view integer_text(bool is_signed, unsigned width, std::uint64_t bits, IntegerDigits& digits);

} // namespace neura::nvm
