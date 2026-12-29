#pragma once
#include "runtime/regexp.hpp"

namespace rockjs {
std::optional<std::vector<Regex::Range>> unicodeProperty(std::u16string_view);
struct UnicodeStringProperty {
    std::vector<Regex::Range> ranges;
    std::vector<std::u32string> sequences;
};
std::optional<UnicodeStringProperty> unicodeStringProperty(std::u16string_view);
} // namespace rockjs
