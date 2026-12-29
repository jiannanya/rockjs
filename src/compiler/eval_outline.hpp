#pragma once
#include "frontend/parser.hpp"

namespace rockjs {
// A long sequence of statements does not need to remain live while compiling
// eval code. Keep just the declarations needed to instantiate its environment.
// More complicated binding scopes still use the complete syntax tree.
class EvalOutline {
    using K = Kind;
    SyntaxTree tree;
    bool directives = true;
    bool supported = true;
    bool strict = false;
    size_t expressions = 0;

    void inspect(const Node &statement) {
        if (!supported)
            return;
        auto &root = *tree;
        root.containsDirectEval |= statement.containsDirectEval;
        if (!statement.details().labels.empty() || statement.resource != ResourceKind::None) {
            supported = false;
            return;
        }
        if (directives && statement.kind == K::Expr && statement.children[0]->directive)
            strict |= statement.children[0]->rawStrict;
        else
            directives = false;
        switch (statement.kind) {
        case K::Empty:
            return;
        case K::Expr:
            ++expressions;
            return;
        case K::Var:
        case K::Let:
        case K::Const: {
            auto &memory = tree.memory();
            auto list = makeNode(statement.kind, statement.line, {}, &memory);
            list->sourceOffset = statement.sourceOffset;
            for (const auto &item : statement.children) {
                if (item->kind != K::Binding || item->details().pattern || item->text.empty()) {
                    supported = false;
                    return;
                }
                auto name = makeNode(K::Binding, item->line, memory.copyText(item->text), &memory);
                name->sourceOffset = item->sourceOffset;
                list->add(std::move(name));
            }
            root.add(std::move(list));
            return;
        }
        default:
            supported = false;
        }
    }

  public:
    bool scan(std::string_view input, ParseOptions options) {
        tree.root = makeNode(K::Script, 1, {}, &tree.memory());
        parseStatements(input, "<eval>", StatementPass::Declarations, options,
                        [&](const Node &node) { inspect(node); });
        return supported;
    }
    const Node &declarations() const { return *tree; }
    bool strictDirective() const { return strict; }
    // Every expression contributes a value and a completion update. Avoid
    // retaining the old instruction vector during repeated geometric growth.
    size_t instructionHint() const { return 2 * expressions + 16; }
};
} // namespace rockjs
