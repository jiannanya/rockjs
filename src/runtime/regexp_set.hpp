#pragma once
#include "runtime/regexp.hpp"

namespace rockjs {
struct UnicodeClassSet {
    std::vector<Regex::Range> points;
    std::vector<std::u32string> strings;
    bool mayContainStrings = false;

    void add(std::u32string);
    void include(UnicodeClassSet);
    void intersect(const UnicodeClassSet &);
    void subtract(const UnicodeClassSet &);
    void complement();
    void normalize();
};
} // namespace rockjs
