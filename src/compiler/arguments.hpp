#pragma once

#include "compiler/bytecode.hpp"
#include "frontend/syntax.hpp"
#include <algorithm>

namespace rockjs::arguments {
// QuickJS keeps an addressable value for each occurrence of a repeated
// parameter. Keep the ordinary lookup slot for the last occurrence and
// allocate the earlier ones only where a simple list has duplicate names.
inline void splitRepeatedFormals(Layout &layout, BindingSlots<> &params) {
    if (layout.bindingCount() >= params.size())
        return;
    std::vector<bool> bound(layout.bindingCount());
    for (size_t i = params.size(); i-- > 0;) {
        const int slot = params[i];
        if (bound[slot])
            params.set(i, layout.add(layout.nameAt(slot), false));
        else
            bound[slot] = true;
    }
}

// Source in the function resolves the last named parameter. Direct eval
// enumerates the caller's formals from left to right instead.
inline int firstFormal(const Layout &layout, const Code &owner, int slot) {
    if (slot < 0 || size_t(slot) >= owner.parameterSlots.size() || owner.strict ||
        owner.parameterDefaults || owner.restSlot >= 0 || owner.parameterSlots[slot] == slot)
        return slot;
    const int name = layout.nameAt(slot);
    for (int param : owner.parameterSlots)
        if (layout.nameAt(param) == name)
            return param;
    return slot;
}

// An arrow inherits the enclosing function's arguments object. A normal
// nested function owns a different object, even if it contains eval.
inline bool capturesThroughEval(const Node &node) {
    if (node.kind == Kind::Function && !node.arrow)
        return false;
    if (node.containsDirectEval)
        return true;
    auto uses = [](const Tree &child) { return child && capturesThroughEval(*child); };
    const auto &metadata = node.details();
    return uses(metadata.pattern) || std::ranges::any_of(metadata.defaults, uses) ||
           std::ranges::any_of(metadata.parameterPatterns, uses) ||
           std::any_of(node.children.begin(), node.children.end(), uses);
}

// QuickJS makes direct code and eval use separate bindings in two
// situations. A formal named arguments stays accessible to eval, while
// an implicit arguments object may be hidden by a var created by eval.
inline Layout::Kind evalBinding(const Node &fn, const Node &body, bool declared, bool parameterEval) {
    const bool direct = parameterEval || body.containsDirectEval;
    if (!declared)
        return direct ? Layout::Kind::ImplicitArguments : Layout::Kind::Ordinary;
    const auto &parameters = fn.details();
    if (std::ranges::find(parameters.params, "arguments") == parameters.params.end())
        return Layout::Kind::Ordinary;
    // Scan nested arrows only for a literal formal named arguments.
    auto uses = [](const Tree &child) { return child && capturesThroughEval(*child); };
    return direct || capturesThroughEval(body) || std::ranges::any_of(parameters.defaults, uses) ||
                   std::ranges::any_of(parameters.parameterPatterns, uses)
               ? Layout::Kind::FormalArguments
               : Layout::Kind::Ordinary;
}
} // namespace rockjs::arguments
