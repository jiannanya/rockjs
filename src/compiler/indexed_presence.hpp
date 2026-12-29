#pragma once

#include "compiler/numeric_loop.hpp"

namespace rockjs {
// Count successful property queries over a nonnegative integer range.
struct IndexedPresence {
    Location index, receiver, total, limit, keys;
    struct OwnQueries {
        Location factory;
        bool staticMethod = false, prototypeMethod = false;
    };
    std::optional<OwnQueries> ownQuery;
    double fixedLimit = 0;
    uint32_t period = 0, queries = 0, inheritedQueries = 0;
    bool inclusive = false;
};

std::optional<IndexedPresence> compileIndexedPresence(const Node &, const ResolveLocal &);
} // namespace rockjs
