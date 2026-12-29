#pragma once
#include "frontend/lexer.hpp"
#include "frontend/syntax.hpp"
#include "runtime/regexp.hpp"
#include <stdexcept>

namespace rockjs::deferred {
// The parser has already checked the grammar. Restrict deferred emission to
// bodies for which no binding, label, pattern or scope checks remain.
inline bool simple(const Node &node, bool quickJSCompatibility, bool inLoop = false) {
    using K = Kind;
    const auto &extra = node.details();
    if (!extra.labels.empty() || extra.pattern || node.rawStrict || node.resource != ResourceKind::None)
        return false;
    switch (node.kind) {
    case K::Regex:
        // Syntax errors in literals are observable even in uncalled bodies.
        // Leave their source-position diagnostics to ordinary emission.
        try {
            Regex::validate(utf16(node.text), extra.params.front(), quickJSCompatibility);
        } catch (const std::invalid_argument &) {
            return false;
        }
        break;
    case K::Unary:
        if (node.text == "delete" && node.children[0]->kind != K::Member)
            return false;
        break;
    case K::Assign:
    case K::Update: {
        const auto &target = *node.children[0];
        if ((target.kind != K::Name && target.kind != K::Member) || target.optional)
            return false;
        break;
    }
    case K::Break:
    case K::Continue:
        if (!inLoop || !node.text.empty())
            return false;
        break;
    case K::ForEach: {
        // Reject patterns, lexical declarations and initializers. They
        // require additional early checks before entering the loop.
        const auto &left = *node.children[0];
        const bool variable = left.kind == K::Var && left.children.size() == 1 &&
                              left.children[0]->children.empty() && !left.children[0]->details().pattern;
        if ((left.kind != K::Name && !variable) || node.text == "await")
            return false;
        [[fallthrough]];
    }
    case K::While:
    case K::Do:
    case K::For:
        inLoop = true;
        break;
    case K::Property:
        // Prototype setters and cover grammar initializers require the
        // emitter's duplicate and assignment-target diagnostics.
        if (!node.text.empty())
            return false;
        break;
    case K::Object:
    case K::Spread:
    case K::Block:
    case K::Empty:
    case K::Expr:
    case K::Var:
    case K::Binding:
    case K::Return:
    case K::If:
    case K::Throw:
    case K::Name:
    case K::This:
    case K::Number:
    case K::String:
    case K::Bool:
    case K::Null:
    case K::Array:
    case K::NumericElements:
    case K::Hole:
    case K::Binary:
    case K::Conditional:
    case K::Member:
    case K::Call:
    case K::Construct:
    case K::Sequence:
        break;
    default:
        return false;
    }
    for (auto &child : node.children)
        if (!child || !simple(*child, quickJSCompatibility, inLoop))
            return false;
    return true;
}

inline bool eligible(const Node &fn, bool allowInnerDeclarations, bool quickJSCompatibility) {
    // Parentheses do not contribute to AST height. Check actual parse
    // nesting as well because replay runs on the caller's native stack.
    const auto &info = fn.details();
    if (fn.functionKind != FunctionKind::Ordinary || fn.arrow || fn.generator ||
        fn.async || fn.rest || fn.containsDirectEval || fn.height > 32 || !info.labels.empty() ||
        !info.parameterPatterns.empty() || !info.defaults.empty() || info.sourceText.empty() ||
        info.deeplyNested)
        return false;
    // Only direct function-body declarations have var-style instantiation.
    // Treat block functions and deeper scopes as eager compilation boundaries.
    for (const auto &statement : fn.children[0]->children) {
        if (statement->kind == Kind::Function) {
            if (!allowInnerDeclarations || !eligible(*statement, false, quickJSCompatibility))
                return false;
        } else if (!simple(*statement, quickJSCompatibility))
            return false;
    }
    return true;
}

inline void rebase(Node &node, int delta) {
    node.line += delta;
    if (node.kind == Kind::Function)
        node.ensureDetails().sourceLine += delta;
    for (auto &child : node.children)
        rebase(*child, delta);
}
} // namespace rockjs::deferred
