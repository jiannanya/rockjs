#include "platform/transient_memory.hpp"
#include "rockjs/ast.hpp"
#include <unordered_set>

namespace rockjs::ast {
namespace {
using View = NodeView;
bool function(std::string_view type) {
    return type == "FunctionDeclaration" || type == "FunctionExpression" ||
           type == "ArrowFunctionExpression";
}

struct Scope {
    const Scope *parent;
    std::pmr::unordered_set<std::string_view> names{transientMemory()};

    bool bound(std::string_view name) const {
        for (auto *scope = this; scope; scope = scope->parent)
            if (scope->names.contains(name))
                return true;
        return false;
    }
    void declare(const View *pattern) {
        if (!pattern)
            return;
        auto type = pattern->typeName();
        if (type == "Identifier")
            names.insert(pattern->name());
        else if (type == "AssignmentPattern")
            declare(pattern->child("left"));
        else if (type == "RestElement")
            declare(pattern->child("argument"));
        else if (type == "Property")
            declare(pattern->child("value"));
        else if (type == "ArrayPattern" || type == "ObjectPattern")
            for (auto &element : pattern->children())
                declare(&element);
    }
    void declarations(const View &stmt) {
        if (stmt.typeName() == "VariableDeclaration")
            for (auto &d : stmt.children("declarations"))
                declare(d.child("id"));
        if (stmt.typeName() == "FunctionDeclaration" || stmt.typeName() == "ClassDeclaration")
            declare(stmt.child("id"));
    }
    void hoist(const View &node) {
        auto type = node.typeName();
        if (function(type) || type == "ClassBody")
            return;
        if (type == "VariableDeclaration") {
            if (node.text() == "var")
                declarations(node);
            return;
        }
        for (auto &child : node.children())
            hoist(child);
    }
};

struct References {
    const std::function<void(const View &, bool)> &callback;
    void visit(const View &node, const Scope &outer, bool shorthand = false) const {
        auto type = node.typeName();
        if (type == "Identifier") {
            if (!outer.bound(node.name()))
                callback(node, shorthand);
            return;
        }
        if (function(type)) {
            Scope params{&outer};
            params.declare(node.child("id"));
            if (type != "ArrowFunctionExpression")
                params.names.insert("arguments");
            for (auto &p : node.children("params"))
                params.declare(&p);
            for (auto &p : node.children("params"))
                visit(p, params);
            const auto &body = *node.child("body");
            Scope vars{&params};
            vars.hoist(body);
            visit(body, vars);
            return;
        }
        if (type == "Program" || type == "BlockStatement" || type == "StaticBlock") {
            Scope scope{&outer};
            if (type != "BlockStatement")
                scope.hoist(node);
            for (auto &stmt : node.children("body"))
                scope.declarations(stmt);
            for (auto &stmt : node.children("body"))
                visit(stmt, scope);
            return;
        }
        if (type == "SwitchStatement") {
            visit(*node.child("discriminant"), outer);
            Scope scope{&outer};
            for (auto &arm : node.children("cases"))
                for (auto &stmt : arm.children("consequent"))
                    scope.declarations(stmt);
            for (auto &arm : node.children("cases"))
                visit(arm, scope);
            return;
        }
        if (type == "ForStatement" || type == "ForInStatement" || type == "ForOfStatement" ||
            type == "CatchClause" || type == "ClassDeclaration" || type == "ClassExpression") {
            Scope inner{&outer};
            inner.declare(node.child("param"));
            inner.declare(node.child("id"));
            if (auto head = node.child(type == "ForStatement" ? "init" : "left"))
                inner.declarations(*head);
            children(node, inner, false);
            return;
        }
        children(node, outer, shorthand);
    }
    void children(const View &node, const Scope &scope, bool shorthand) const {
        for (auto &child : node.children()) {
            auto field = child.field();
            if (field == "label" || (field == "id" && child.typeName() == "Identifier"))
                continue;
            if ((field == "key" || field == "property") && !node.computed)
                continue;
            visit(child, scope, (node.shorthand && field == "value") || (shorthand && field == "left"));
        }
    }
};
} // namespace
void freeReferences(const NodeView &root, const std::function<void(const NodeView &, bool)> &visit) {
    References{visit}.visit(root, Scope{nullptr});
}
} // namespace rockjs::ast
