#pragma once
#include "runtime/regexp.hpp"
#include "runtime/utf16.hpp"
#include <span>

namespace rockjs {
char32_t simpleCaseFold(char32_t);
bool rangesContain(std::span<const Regex::Range>, char32_t);
bool foldedRangesContain(std::span<const Regex::Range>, char32_t);
void normalizeRanges(std::vector<Regex::Range> &);
void foldRanges(std::vector<Regex::Range> &);
} // namespace rockjs
