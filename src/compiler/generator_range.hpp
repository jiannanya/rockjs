#pragma once
#include "frontend/syntax.hpp"
#include <optional>
#include <span>

namespace rockjs {
struct GeneratorRangePlan {
    struct Input {
        int parameter;
        double literal;
    };
    Input start, bound;
    int direction;
    bool inclusive;
};
std::optional<GeneratorRangePlan> compileGeneratorRange(const Node &body, const Node &fn,
                                                        std::span<const int> parameterSlots);
} // namespace rockjs
