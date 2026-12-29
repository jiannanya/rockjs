#pragma once

#include "frontend/syntax.hpp"

namespace rockjs::detail {
inline const Node &singleBlockStatement(const Node &statement) {
    auto *node = &statement;
    while (node->kind == Kind::Block && node->children.size() == 1)
        node = node->children.front().get();
    return *node;
}
} // namespace rockjs::detail
