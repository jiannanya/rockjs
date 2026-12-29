#pragma once
#include "compiler/numeric_loop.hpp"

namespace rockjs {
struct CollectionLoop {
    enum class Action { Set, Add, Delete, CheckPresent, SumInserted };
    enum class Key { Index, Element, String, BigInt };
    enum class Insert { Literal, Key, Callback };
    Action action;
    Key key = Key::Index;
    Insert insert = Insert::Literal;
    Location index, receiver, bound{-1, -1}, source{-1, -1};
    Location total{-1, -1}, resetConstructor{-1, -1}, callback{-1, -1};
    Location valueOffset{-1, -1};
    uint32_t indexMask = UINT32_MAX;
    double literalBound = 0;
    double insertValue = 0;
    double literalValueOffset = 0;
    bool inclusive;
    bool arrayLengthBound = false;
};
std::optional<CollectionLoop> compileCollectionLoop(const Node &, const ResolveLocal &);
} // namespace rockjs
