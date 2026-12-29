#pragma once
#include "frontend/syntax.hpp"
#include <optional>

namespace rockjs {
struct BigIntWidthCall {
    const Node &number, &receiver, &width, &input;
    bool signedResult;
};

inline std::optional<BigIntWidthCall> matchBigIntWidthCall(const Node &call) {
    using K = Kind;
    if (call.kind != K::Call || call.optional || call.children.size() != 2)
        return {};
    const auto &outer = *call.children[0];
    const auto &inner = *call.children[1];
    if (outer.kind != K::Name || outer.text != "Number" || inner.kind != K::Call ||
        inner.optional || inner.children.size() != 3)
        return {};
    const auto &method = *inner.children[0];
    if (method.kind != K::Member || method.optional || method.children[1]->kind != K::String)
        return {};
    const auto &name = method.children[1]->text;
    const auto &receiver = *method.children[0];
    if (receiver.kind != K::Name || receiver.text != "BigInt" ||
        (name != "asIntN" && name != "asUintN") || inner.children[1]->kind == K::Spread ||
        inner.children[2]->kind == K::Spread)
        return {};
    return BigIntWidthCall{outer, receiver, *inner.children[1], *inner.children[2], name == "asIntN"};
}
} // namespace rockjs
