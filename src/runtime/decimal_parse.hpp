#pragma once
#include <string_view>

namespace rockjs {
// Parse a complete signed decimal spelling without consulting the host locale.
double parseDecimalNumber(std::string_view text);
double parseDecimalNumber(std::u16string_view text);
} // namespace rockjs
