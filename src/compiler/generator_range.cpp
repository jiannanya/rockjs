#include "compiler/generator_range.hpp"
#include <algorithm>
namespace rockjs {
std::optional<GeneratorRangePlan> compileGeneratorRange(const Node &body, const Node &fn,
                                                        std::span<const int> parameterSlots) {
    using K = Kind;
    if (fn.async || !fn.generator || fn.rest || !fn.details().defaults.empty() || !fn.details().parameterPatterns.empty())
        return {};
    const Node *loop = nullptr;
    for (const auto &entry : body.children) {
        if (!loop && entry->kind == K::Expr && entry->children[0]->kind == K::String)
            continue;
        if (loop || entry->kind != K::For)
            return {};
        loop = entry.get();
    }
    if (!loop)
        return {};
    const auto &init = *loop->children[0], &test = *loop->children[1], &update = *loop->children[2];
    if (init.kind != K::Let || init.children.size() != 1 || test.kind != K::Binary ||
        update.kind != K::Update)
        return {};
    auto &binding = *init.children[0];
    auto index = [&](const Node &n) { return n.kind == K::Name && n.text == binding.text; };
    if (binding.details().pattern || binding.children.size() != 1 || !index(*test.children[0]) ||
        !index(*update.children[0]))
        return {};
    int direction = update.text == "++" ? 1 : -1;
    if (direction == 1 ? test.text != "<" && test.text != "<=" : test.text != ">" && test.text != ">=")
        return {};
    auto *stmt = loop->children[3].get();
    while (stmt->kind == K::Block && stmt->children.size() == 1)
        stmt = stmt->children[0].get();
    if (stmt->kind != K::Expr || stmt->children[0]->kind != K::Yield)
        return {};
    auto &yield = *stmt->children[0];
    if (!yield.text.empty() || yield.children.size() != 1 || !index(*yield.children[0]))
        return {};
    auto input = [&](const Node &n) -> std::optional<GeneratorRangePlan::Input> {
        if (n.kind == K::Number)
            return GeneratorRangePlan::Input{-1, n.number()};
        if (n.kind != K::Name || index(n))
            return {};
        auto it = std::find(fn.details().params.begin(), fn.details().params.end(), n.text);
        if (it == fn.details().params.end())
            return {};
        return GeneratorRangePlan::Input{parameterSlots[it - fn.details().params.begin()], 0};
    };
    auto start = input(*binding.children[0]), bound = input(*test.children[1]);
    if (!start || !bound)
        return {};
    return GeneratorRangePlan{*start, *bound, direction, test.text.size() == 2};
}
} // namespace rockjs
