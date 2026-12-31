#include "rockjs/ast.hpp"
#include "compiler/bytecode.hpp"
#include "frontend/parser_impl.hpp"
#include "frontend/diagnostics.hpp"
#include "frontend/lexer.hpp"
#include <utility>

namespace rockjs::ast {
void Children::skip() {
    while (current && !filter.empty() && current->field() != filter)
        current = current->next_;
}
Children &Children::operator++() {
    current = current->next_;
    skip();
    return *this;
}
Children NodeView::children(std::string_view field) const {
    return {first_, field};
}
const NodeView *NodeView::child(std::string_view field) const {
    for (auto &child : children(field))
        return &child;
    return nullptr;
}
void walk(const NodeView &root, const std::function<void(const NodeView &)> &visit) {
    visit(root);
    for (auto &child : root.children())
        walk(child, visit);
}
ParseError::ParseError(std::string_view message, size_t offset, size_t row, size_t col)
    : Error(std::string(message) + " (" + std::to_string(row) + ":" + std::to_string(col) + ")"),
      pos(offset), line(row), column(col) {}

namespace detail {
// Convert RockJS's code-point diagnostic column back to a byte position only
// on failure. In particular, do not scan the prefix on every embedded parse.
struct Cursor {
    size_t byte = 0, line = 1, column = 0;
    void advance(std::string_view s) {
        unsigned char c = s[byte++];
        if (c == '\r' || c == '\n' ||
            (c == 0xe2 && (s.substr(byte, 2) == "\x80\xa8" || s.substr(byte, 2) == "\x80\xa9"))) {
            if (c == '\r' && byte < s.size() && s[byte] == '\n')
                ++byte;
            if (c == 0xe2)
                byte += 2;
            ++line;
            column = 0;
        } else {
            column += c >= 0xf0 ? 2 : 1;
            while (byte < s.size() && (s[byte] & 0xc0) == 0x80)
                ++byte;
        }
    }
};
[[noreturn]] void fail(std::string_view source, size_t pos, std::string_view message) {
    Cursor c;
    while (c.byte < pos)
        c.advance(source);
    throw ParseError(message, pos, c.line, c.column);
}
struct Parsed {
    rockjs::SyntaxTree tree;
    Records info;
    Parsed(std::string_view source, size_t offset, Goal goal, Options opts, bool boundaryOnly = false)
        : info(tree.memory(), opts.interrupt) {
        if (offset > source.size() || (offset < source.size() && (source[offset] & 0xc0) == 0x80))
            throw std::out_of_range("invalid UTF-8 expression offset");
        auto fragment = source.substr(offset);
        bool wrapped = false;
        try {
            tree.root = Parser<true>(fragment, "<ast>", tree.memory()).recorded(info, goal);
            // The grammar alone accepts cover patterns, invalid jumps and
            // duplicate bindings. Use the same early-error checks as --check
            // before exposing a script to a source transformer. No VM runs.
            if (goal == Goal::Script) {
                checkScript(fragment, "<ast>", true);
            } else if (!boundaryOnly) {
                wrapped = true;
                std::string expression("(");
                expression.append(fragment.substr(0, info[*tree].end));
                expression.push_back(')');
                checkScript(expression, "<ast>", true);
            }
        } catch (const SyntaxError &e) {
            Cursor c;
            while (c.byte < fragment.size() && c.line < size_t(e.location.line))
                c.advance(fragment);
            auto column = e.location.column;
            if (wrapped && c.line == 1 && column)
                --column;
            for (size_t i = 1; i < column && c.byte < fragment.size(); ++i)
                c.advance(fragment);
            fail(source, offset + c.byte, e.detail);
        } catch (const std::length_error &e) {
            fail(source, offset, e.what());
        }
    }
};

using K = Kind;
struct Builder {
    std::string_view source;
    size_t offset;
    SyntaxArena &arena;
    Records &records;
    Options options;
    unsigned functionDepth = 0;
    size_t created = 0;

    NodeView *create(const char *type, Range span, std::string_view text = {}) {
        if ((created++ & 255) == 0 && options.interrupt &&
            options.interrupt->load(std::memory_order_relaxed))
            throw HostInterrupt();
        auto *v = arena.create<NodeView>();
        v->type_ = type;
        v->start_ = offset + span.start;
        v->source_ = source.substr(v->start_, span.end - span.start);
        v->text_ = text;
        return v;
    }
    struct Fields {
        const NodeView **tail;
        explicit Fields(NodeView *parent) : tail(&parent->first_) {}
        void add(const char *field, NodeView *child, bool list = false) {
            child->field_ = field;
            child->list_ = list;
            *tail = child;
            tail = &child->next_;
        }
    };
    NodeView *id(std::string_view name, Range at) {
        return create("Identifier", at, name);
    }
    NodeView *function(const Node &n, Range span, bool method) {
        const auto &meta = n.details();
        auto &rec = records[n];
        if (method)
            span.start = rec.bodyStart;
        auto *fn = create(n.arrow         ? "ArrowFunctionExpression"
                          : n.declaration ? "FunctionDeclaration"
                                          : "FunctionExpression",
                          span);
        fn->async = n.async;
        fn->generator = n.generator;
        Fields fields(fn);
        if (!method && !n.text.empty())
            fields.add("id", id(n.text, rec.id));
        std::pmr::vector<const Parameter *> params(&arena);
        for (auto *p = rec.params; p; p = p->next)
            params.push_back(p);
        if (params.size() != meta.params.size())
            throw std::logic_error("AST parameter record mismatch");
        ++functionDepth;
        for (size_t i = 0; i < meta.params.size(); ++i) {
            const auto &p = *params[params.size() - i - 1];
            auto *arg = i < meta.parameterPatterns.size() && meta.parameterPatterns[i]
                            ? build(*meta.parameterPatterns[i], true)
                            : id(meta.params[i], p.name);
            if (i < meta.defaults.size() && meta.defaults[i]) {
                auto *value = build(*meta.defaults[i]);
                auto *assignment =
                    create("AssignmentPattern", {p.start, records[*meta.defaults[i]].end});
                Fields pair(assignment);
                pair.add("left", arg);
                pair.add("right", value);
                arg = assignment;
            }
            if (n.rest && i + 1 == meta.params.size()) {
                auto *rest = create("RestElement", {p.start, arg->end() - offset});
                Fields(rest).add("argument", arg);
                arg = rest;
            }
            fields.add("params", arg, true);
        }
        const auto &body = *n.children[0];
        // Expression arrows have a synthetic block and return in the VM tree.
        if (n.arrow && source[offset + records[body].start] != '{')
            fields.add("body", build(*body.children[0]->children[0]));
        else
            fields.add("body", build(body));
        --functionDepth;
        return fn;
    }
    NodeView *property(const Node &n, bool pattern, bool member) {
        auto &r = records[n];
        const auto &key = *n.children[0], &value = *n.children[1];
        if (member && n.text == "block") {
            auto *block = create("StaticBlock", r);
            Fields fields(block);
            for (auto &stmt : value.children[0]->children)
                fields.add("body", build(*stmt), true);
            return block;
        }
        bool field = member && n.text == "field";
        bool method =
            value.kind == K::Function && value.functionKind != FunctionKind::Ordinary && !field;
        const auto kind = n.text == "get" || n.text == "set" || n.text == "constructor" ? n.text
                          : member                                                      ? "method"
                                                                                        : "init";
        auto *p = create(!member ? "Property"
                         : field ? "PropertyDefinition"
                                 : "MethodDefinition",
                         r, kind);
        p->computed = r.computed;
        p->shorthand = r.shorthand;
        p->isStatic = n.isStatic;
        p->method = method && kind == "init";
        Fields fields(p);
        auto &kr = records[key];
        fields.add("key", !r.computed && kr.word ? id(key.text, kr) : build(key));
        if (field) {
            if (!value.children[0]->children.empty())
                fields.add("value", build(*value.children[0]->children[0]->children[0]));
        } else if (r.shorthand) {
            auto *ref = id(key.text, kr);
            if (value.kind == K::Assign) {
                auto *assignment = create("AssignmentPattern", {kr.start, r.end});
                Fields pair(assignment);
                pair.add("left", ref);
                pair.add("right", build(*value.children[1]));
                ref = assignment;
            }
            fields.add("value", ref);
        } else
            fields.add("value", method ? function(value, records[value], true) : build(value, pattern));
        return p;
    }
    NodeView *build(const Node &n, bool pattern = false) {
        auto &r = records[n];
        Range span = r;
        NodeView *outer = nullptr;
        const NodeView **tail = nullptr;
        const char *field = "";
        for (auto *w = r.wrappers; w; w = w->next) {
            bool label = w->label.end != 0;
            if (label || options.preserveParens) {
                auto *wrapper = create(label ? "LabeledStatement" : "ParenthesizedExpression", span);
                wrapper->field_ = field;
                if (outer)
                    *tail = wrapper;
                else
                    outer = wrapper;
                Fields fields(wrapper);
                if (label) {
                    auto name = source.substr(offset + w->label.start, w->label.end - w->label.start);
                    fields.add("label", id(name, w->label));
                }
                tail = fields.tail;
                field = label ? "body" : "expression";
            }
            span = w->inner;
        }
        auto *value = convert(n, span, pattern);
        if (!outer)
            return value;
        *tail = value;
        value->field_ = field;
        return outer;
    }
    NodeView *convert(const Node &n, Range span, bool pattern) {
        auto &r = records[n];
        const auto &c = n.children;
        if (n.kind == K::Function)
            return function(n, span, false);
        if (n.kind == K::Property)
            return property(n, pattern, false);
        auto *v = create("", span, n.text);
        Fields fields(v);
        auto add = [&](const char *field, size_t i, bool binding = false) {
            if (i < c.size())
                fields.add(field, build(*c[i], binding));
        };
        auto optional = [&](const char *field, size_t i) {
            if (i < c.size() && c[i]->kind != K::Empty)
                add(field, i);
        };
        auto list = [&](const char *field, size_t start = 0, bool binding = false) {
            for (size_t i = start; i < c.size(); ++i)
                fields.add(field, build(*c[i], binding), true);
        };
        auto type = [&](const char *name) { v->type_ = name; };
        switch (n.kind) {
        case K::Script:
            type("Program");
            list("body");
            break;
        case K::Block:
            if (n.implicitIfBlock)
                return build(*c[0]);
            type("BlockStatement");
            list("body");
            break;
        case K::Empty:
            type(v->source().starts_with("debugger") ? "DebuggerStatement" : "EmptyStatement");
            break;
        case K::Expr:
            type("ExpressionStatement");
            add("expression", 0);
            break;
        case K::Let:
        case K::Const:
        case K::Var:
            type("VariableDeclaration");
            v->text_ = n.kind == K::Let ? "let" : n.kind == K::Const ? "const" : "var";
            list("declarations");
            break;
        case K::Binding:
            type("VariableDeclarator");
            fields.add("id", n.details().pattern ? build(*n.details().pattern, true) : id(n.text, r.id));
            add("init", 0);
            break;
        case K::Function:
        case K::Property:
            break; // Handled above.
        case K::Class: {
            type(n.declaration ? "ClassDeclaration" : "ClassExpression");
            if (!n.text.empty())
                fields.add("id", id(n.text, r.id));
            optional("superClass", 0);
            auto *body = create("ClassBody", {r.bodyStart, span.end});
            Fields elements(body);
            for (size_t i = 1; i < c.size(); ++i)
                elements.add("body", property(*c[i], false, true), true);
            fields.add("body", body);
            break;
        }
        case K::Return:
            if (!functionDepth)
                fail(source, v->start(), "return outside function");
            type("ReturnStatement");
            add("argument", 0);
            break;
        case K::If:
            type("IfStatement");
            add("test", 0);
            add("consequent", 1);
            add("alternate", 2);
            break;
        case K::With:
            type("WithStatement");
            add("object", 0);
            add("body", 1);
            break;
        case K::While:
            type("WhileStatement");
            add("test", 0);
            add("body", 1);
            break;
        case K::Do:
            type("DoWhileStatement");
            add("body", 0);
            add("test", 1);
            break;
        case K::For:
            type("ForStatement");
            optional("init", 0);
            optional("test", 1);
            optional("update", 2);
            add("body", 3);
            break;
        case K::ForEach:
            type(n.text == "in" ? "ForInStatement" : "ForOfStatement");
            add("left", 0, true);
            add("right", 1);
            add("body", 2);
            break;
        case K::Continue:
        case K::Break:
            type(n.kind == K::Break ? "BreakStatement" : "ContinueStatement");
            if (!n.text.empty())
                fields.add("label", id(n.text, r.id));
            break;
        case K::Throw:
            type("ThrowStatement");
            add("argument", 0);
            break;
        case K::Try:
            type("TryStatement");
            add("block", 0);
            if (c[1]->kind != K::Empty) {
                auto *handler = create("CatchClause", {r.bodyStart, records[*c[1]].end});
                Fields handlerFields(handler);
                if (n.details().pattern)
                    handlerFields.add("param", build(*n.details().pattern, true));
                else if (!n.text.empty())
                    handlerFields.add("param", id(n.text, r.id));
                handlerFields.add("body", build(*c[1]));
                fields.add("handler", handler);
            }
            add("finalizer", 2);
            break;
        case K::Switch:
            type("SwitchStatement");
            add("discriminant", 0);
            list("cases", 1);
            break;
        case K::Case:
            type("SwitchCase");
            optional("test", 0);
            list("consequent", 1);
            break;
        case K::Name:
            type("Identifier");
            break;
        case K::PrivateName:
            type("PrivateIdentifier");
            if (v->text_.starts_with('#'))
                v->text_.remove_prefix(1);
            break;
        case K::This:
            type("ThisExpression");
            break;
        case K::Super:
            type("Super");
            break;
        case K::ImportMeta:
        case K::NewTarget:
            type("MetaProperty");
            break;
        case K::ImportCall:
            type("ImportExpression");
            add("source", 0);
            add("options", 1);
            break;
        case K::Number:
            type("Literal");
            v->number = n.number();
            break;
        case K::String:
        case K::BigInt:
        case K::Bool:
        case K::Null:
        case K::Regex:
            type("Literal");
            break;
        case K::Array:
            type(pattern ? "ArrayPattern" : "ArrayExpression");
            list("elements", 0, pattern);
            break;
        case K::Hole:
            type("Hole");
            break;
        case K::Object:
            type(pattern ? "ObjectPattern" : "ObjectExpression");
            list("properties", 0, pattern);
            break;
        case K::Unary:
        case K::Update:
            type(n.kind == K::Unary ? "UnaryExpression" : "UpdateExpression");
            v->prefix = !n.postfix;
            add("argument", 0);
            break;
        case K::Await:
            type("AwaitExpression");
            add("argument", 0);
            break;
        case K::Yield:
            type("YieldExpression");
            add("argument", 0);
            break;
        case K::Binary:
        case K::Assign:
            if (n.kind == K::Assign)
                type(pattern ? "AssignmentPattern" : "AssignmentExpression");
            else
                type(n.text == "&&" || n.text == "||" || n.text == "??" ? "LogicalExpression"
                                                                        : "BinaryExpression");
            add("left", 0, n.kind == K::Assign);
            add("right", 1);
            break;
        case K::Conditional:
            type("ConditionalExpression");
            add("test", 0);
            add("consequent", 1);
            add("alternate", 2);
            break;
        case K::Member:
            type("MemberExpression");
            v->computed = n.computedMember;
            v->optional = n.optional;
            add("object", 0);
            if (n.computedMember || c[1]->kind == K::PrivateName)
                add("property", 1);
            else
                fields.add("property", id(c[1]->text, records[*c[1]]));
            break;
        case K::Construct:
        case K::Call:
            type(n.kind == K::Call ? "CallExpression" : "NewExpression");
            v->optional = n.optional;
            add("callee", 0);
            list("arguments", 1);
            break;
        case K::OptionalChain:
            type("ChainExpression");
            add("expression", 0);
            break;
        case K::Sequence: {
            type("SequenceExpression");
            auto append = [&](auto &self, const Node &part) -> void {
                if (part.kind == K::Sequence && !part.parenthesized) {
                    for (const auto &child : part.children)
                        self(self, *child);
                } else {
                    fields.add("expressions", build(part), true);
                }
            };
            for (const auto &item : c)
                append(append, *item);
            break;
        }
        case K::Template:
            type("TemplateLiteral");
            for (size_t i = 0; i < c.size(); i += 2) {
                auto s = records[*c[i]];
                bool last = i + 1 == c.size();
                auto *quasi =
                    create("TemplateElement", {s.start + 1, s.end - (last ? 1 : 2)}, c[i]->text);
                quasi->tail = last;
                quasi->invalidEscape = c[i]->kind == K::Empty;
                fields.add("quasis", quasi, true);
            }
            for (size_t i = 1; i < c.size(); i += 2)
                fields.add("expressions", build(*c[i]), true);
            break;
        case K::TaggedTemplate:
            type("TaggedTemplateExpression");
            add("tag", 0);
            add("quasi", 1);
            break;
        case K::Spread:
            type(pattern ? "RestElement" : "SpreadElement");
            add("argument", 0, pattern);
            break;
        case K::NumericElements:
            throw std::logic_error("compressed array in source AST");
        }
        return v;
    }
};
} // namespace detail

struct Tree::Data {
    std::string source;
    detail::Parsed parsed;
    const NodeView *root;
    Data(std::string_view input, size_t start, bool expression, Options options)
        : source(input), parsed(source, start, expression ? detail::Goal::Expression : detail::Goal::Script, options),
          root(detail::Builder{source, start, parsed.tree.memory(), parsed.info, options}.build(
              *parsed.tree)) {}
};
Tree::Tree(std::string_view source, size_t start, bool expression, Options options)
    : data(std::make_unique<Data>(source, start, expression, options)) {}
Tree::Tree(Tree &&) noexcept = default;
Tree &Tree::operator=(Tree &&) noexcept = default;
Tree::~Tree() = default;
const NodeView &Tree::root() const {
    return *data->root;
}
Tree parse(std::string_view source, Options options) {
    return Tree(source, 0, false, options);
}
Tree parseExpressionAt(std::string_view source, size_t offset, Options options) {
    return Tree(source, offset, true, options);
}
size_t expressionEnd(std::string_view source, size_t offset, Options options) {
    detail::Parsed result(source, offset, detail::Goal::Expression, options, true);
    return offset + result.info[*result.tree].end;
}
size_t assignmentEnd(std::string_view source, size_t offset, Options options) {
    detail::Parsed result(source, offset, detail::Goal::Assignment, options, true);
    return offset + result.info[*result.tree].end;
}
size_t blockEnd(std::string_view source, size_t offset, Options options) {
    detail::Parsed result(source, offset, detail::Goal::Block, options, true);
    return offset + result.info[*result.tree].end;
}
} // namespace rockjs::ast
