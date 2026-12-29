#pragma once

#include "compiler/numeric_loop.hpp"

namespace rockjs {
enum class Operator : uint8_t;

struct OrderedScan {
    Location index, limit, array, current, previous;
    double fixedLimit;
    Operator stop;
    bool inclusive, stopAtUndefined;
};

std::optional<OrderedScan> compileOrderedScan(const Node &, const ResolveLocal &);
} // namespace rockjs
