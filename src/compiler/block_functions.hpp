#pragma once
#include "frontend/syntax.hpp"

namespace rockjs {
// Annex B.3.2 tests the early errors of replacing one block function with a var.
// Only enclosing statements can affect this test. Nested function bodies have
// their own declaration instantiation.
template <class BoundNames>
void collectBlockFunctions(const Node &n, std::vector<const Node *> &out, bool root, BoundNames &names,
                           bool ordered) {
    using K = Kind;
    const auto start = out.size();
    auto exclude = [&](std::string_view name, size_t first, uint32_t offset = 0) {
        out.erase(std::remove_if(out.begin() + first, out.end(),
                                 [&](const Node *fn) { return fn->text == name && fn->sourceOffset >= offset; }),
                  out.end());
    };
    auto excludeLexicals = [&](const Node &statement) {
        // In the QuickJS dialect a later lexical in a non-root block
        // cannot suppress a previously visited nested block alias.
        const auto offset = ordered && !root ? statement.sourceOffset : 0;
        if (statement.kind == K::Function && !root)
            exclude(statement.text, start, offset);
        if (statement.kind == K::Let || statement.kind == K::Const)
            for (auto &binding : statement.children)
                names(*binding, [&](const auto &name) { exclude(name, start, offset); });
    };
    auto visit = [&](const Node &child) { collectBlockFunctions(child, out, false, names, ordered); };
    switch (n.kind) {
    case K::Block:
    case K::Script:
    case K::Switch: {
        auto eachStatement = [&](auto action) {
            if (n.kind == K::Switch) {
                for (size_t i = 1; i < n.children.size(); ++i) {
                    auto &clause = n.children[i]->children;
                    for (size_t j = 1; j < clause.size(); ++j)
                        action(*clause[j]);
                }
            } else {
                for (auto &s : n.children)
                    action(*s);
            }
        };
        eachStatement(visit);
        if (out.size() > start)
            eachStatement(excludeLexicals);
        // Direct declarations cannot conflict with their own lexical name.
        if (!root)
            eachStatement([&](const Node &s) {
                if (s.kind == K::Function && !s.async && !s.generator)
                    out.push_back(&s);
            });
        break;
    }
    case K::For:
    case K::ForEach:
        visit(*n.children.back());
        if (out.size() > start)
            excludeLexicals(*n.children.front());
        break;
    case K::Try:
        for (size_t i = 0; i < n.children.size(); ++i) {
            auto first = out.size();
            visit(*n.children[i]);
            if (i == 1 && n.details().pattern && out.size() > first)
                names(*n.details().pattern, [&](const auto &name) { exclude(name, first); });
        }
        break;
    case K::If:
    case K::While:
    case K::With:
        for (size_t i = 1; i < n.children.size(); ++i)
            visit(*n.children[i]);
        break;
    case K::Do:
        visit(*n.children.front());
        break;
    default:
        break;
    }
}
} // namespace rockjs
