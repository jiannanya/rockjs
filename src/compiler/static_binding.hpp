#pragma once
#include "frontend/syntax.hpp"
#include <optional>
#include <string_view>

namespace rockjs {
struct StaticBindingElement {
    enum class Kind { Indexed, Named, Hole, Rest };
    Kind kind;
    const Node *target;
    std::string_view key;
};

inline std::optional<StaticBindingElement> staticBindingElement(const Node &pattern, size_t index) {
    using Element = StaticBindingElement;
    const auto *node = pattern.children[index].get();
    if (pattern.kind == Kind::Array) {
        if (node->kind == Kind::Hole)
            return Element{Element::Kind::Hole, nullptr, {}};
        if (node->kind == Kind::Name)
            return Element{Element::Kind::Indexed, node, {}};
        if (node->kind == Kind::Spread && index + 1 == pattern.children.size() &&
            node->children[0]->kind == Kind::Name)
            return Element{Element::Kind::Rest, node->children[0].get(), {}};
        return {};
    }
    if (pattern.kind == Kind::Object && node->kind == Kind::Property &&
        (node->text.empty() || node->text == "proto") && node->children[0]->kind == Kind::String &&
        node->children[1]->kind == Kind::Name)
        return Element{Element::Kind::Named, node->children[1].get(), node->children[0]->text};
    return {};
}
} // namespace rockjs
