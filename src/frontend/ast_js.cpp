#include "frontend/lexer.hpp"
#include "platform/transient_memory.hpp"
#include "rockjs/ast.hpp"
#include <algorithm>

namespace rockjs::ast {
namespace {
using Value = Context::ValueHandle;
// Most sources are ASCII. Record only the discontinuities, once per input.
class Offsets {
    struct Entry {
        size_t byte, extra;
    };
    std::pmr::vector<Entry> map{transientMemory()};

  public:
    explicit Offsets(std::string_view source) {
        size_t extra = 0;
        for (size_t i = 0; i < source.size();) {
            const auto c = static_cast<unsigned char>(source[i++]);
            if (c < 128)
                continue;
            const size_t rest = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
            i += rest;
            extra += rest == 3 ? 2 : rest;
            map.push_back({i, extra});
        }
    }
    size_t units(size_t byte) const {
        auto it =
            std::upper_bound(map.begin(), map.end(), byte, [](size_t n, Entry e) { return n < e.byte; });
        return it == map.begin() ? byte : byte - std::prev(it)->extra;
    }
    size_t bytes(size_t units) const {
        auto it = std::upper_bound(map.begin(), map.end(), units,
                                   [](size_t n, Entry e) { return n < e.byte - e.extra; });
        return it == map.begin() ? units : units + std::prev(it)->extra;
    }
};

struct Export {
    Context &ctx;
    const Offsets &offsets;
    Value literal(const NodeView &n) {
        auto raw = n.source();
        if (raw == "null" || raw.starts_with('/'))
            return ctx.makeNull();
        if (raw.ends_with('n'))
            return ctx.makeBigInt(utf16(n.text()));
        if (raw == "true" || raw == "false")
            return ctx.makeBoolean(raw == "true");
        if (raw.starts_with('"') || raw.starts_with('\''))
            return ctx.makeUtf8String(n.text());
        return ctx.makeNumber(n.number);
    }
    Value node(const NodeView &n) {
        auto t = n.typeName();
        if (t == "Hole")
            return ctx.makeNull();
        auto obj = ctx.makeObject();
        auto set = [&](std::u16string_view key, const Value &value) {
            ctx.setProperty(obj, key, value);
        };
        auto text = [&](std::u16string_view key, std::string_view s) {
            set(key, ctx.makeUtf8String(s));
        };
        auto flag = [&](std::u16string_view key, bool b) { set(key, ctx.makeBoolean(b)); };
        auto empty = [&](std::string_view key) {
            if (!n.child(key))
                set(utf16(key), ctx.makeArray());
        };
        text(u"type", t);
        set(u"start", ctx.makeNumber(offsets.units(n.start())));
        set(u"end", ctx.makeNumber(offsets.units(n.end())));
        if (t == "Identifier" || t == "PrivateIdentifier")
            text(u"name", n.text());
        if (t == "Program")
            text(u"sourceType", "script");
        if (t == "Program" || t == "BlockStatement" || t == "ClassBody" || t == "StaticBlock")
            empty("body");
        if (t == "ArrayExpression" || t == "ArrayPattern")
            empty("elements");
        if (t == "ObjectExpression" || t == "ObjectPattern")
            empty("properties");
        if (t == "CallExpression" || t == "NewExpression")
            empty("arguments");
        if (t == "SwitchStatement")
            empty("cases");
        if (t == "SwitchCase")
            empty("consequent");
        if (t == "YieldExpression")
            flag(u"delegate", n.text() == "*");
        if (t == "ForOfStatement")
            flag(u"await", n.text() == "await");
        if (t == "TemplateLiteral")
            empty("expressions");
        if (t == "TemplateElement") {
            auto value = ctx.makeObject();
            ctx.setProperty(value, u"raw", ctx.makeUtf8String(n.source()));
            ctx.setProperty(value, u"cooked",
                            n.invalidEscape ? ctx.makeNull() : ctx.makeUtf8String(n.text()));
            flag(u"tail", n.tail);
            set(u"value", value);
        }
        if (t == "Literal") {
            set(u"value", literal(n));
            text(u"raw", n.source());
            if (n.source().starts_with('/')) {
                auto regex = ctx.makeObject();
                ctx.setProperty(regex, u"pattern", ctx.makeUtf8String(n.text()));
                ctx.setProperty(regex, u"flags",
                                ctx.makeUtf8String(n.source().substr(n.source().rfind('/') + 1)));
                set(u"regex", regex);
            } else if (n.source().ends_with('n')) {
                text(u"bigint", n.text());
            }
        }
        if (t == "VariableDeclaration" || t == "Property" || t == "MethodDefinition")
            text(u"kind", n.text());
        if (t == "FunctionExpression" || t == "FunctionDeclaration" || t == "ArrowFunctionExpression") {
            flag(u"async", n.async);
            flag(u"expression", n.child("body")->typeName() != "BlockStatement");
            flag(u"generator", n.generator);
            empty("params");
            if (!n.child("id"))
                set(u"id", ctx.makeNull());
        }
        if (t == "VariableDeclarator" && !n.child("init"))
            set(u"init", ctx.makeNull());
        if (t == "MemberExpression" || t == "Property" || t == "MethodDefinition" ||
            t == "PropertyDefinition")
            flag(u"computed", n.computed);
        if (t == "MethodDefinition" || t == "PropertyDefinition")
            flag(u"static", n.isStatic);
        if (t == "MemberExpression" || t == "CallExpression")
            flag(u"optional", n.optional);
        if (t == "Property") {
            flag(u"shorthand", n.shorthand);
            flag(u"method", n.method);
        }
        if (t == "BinaryExpression" || t == "LogicalExpression" || t == "AssignmentExpression" ||
            t == "UpdateExpression" || t == "UnaryExpression")
            text(u"operator", n.text());
        if (t == "UpdateExpression" || t == "UnaryExpression")
            flag(u"prefix", n.prefix);
        auto it = n.children().begin();
        while (!(it == std::default_sentinel)) {
            auto &child = *it;
            const auto key = utf16(child.field());
            if (child.listElement()) {
                std::vector<Value> values;
                do {
                    values.push_back(node(*it));
                    ++it;
                } while (!(it == std::default_sentinel) && (*it).field() == child.field());
                set(key, ctx.makeArray(values));
            } else {
                set(key, node(child));
                ++it;
            }
        }
        return obj;
    }
};
enum class Mode { Script, Expression, End, AssignmentEnd, BlockEnd, References };
} // namespace

void install(Context &ctx, const std::atomic<bool> *interrupt) {
    auto api = ctx.makeObject();
    auto add = [&](std::u16string_view name, Mode mode) {
        const int arity = mode == Mode::Script || mode == Mode::References ? 1 : 2;
        auto fn = ctx.makeFunction(
            name, arity, [&ctx, mode, arity, interrupt](const Value &, std::span<const Value> args) {
                if (args.size() < size_t(arity) || args[0].kind() != Value::Kind::String)
                    throw Error("AST parser expects a source string and an optional offset");
                const auto source = ctx.toUtf8(args[0]);
                Offsets offsets(source);
                const size_t start = arity == 1 ? 0 : offsets.bytes(ctx.toIndex(args[1]));
                Options opts{false, interrupt};
                if (args.size() > size_t(arity) && args[arity].kind() == Value::Kind::Object)
                    opts.preserveParens = ctx.toBoolean(ctx.getProperty(args[arity], u"preserveParens"));
                try {
                    if (mode == Mode::End)
                        return ctx.makeNumber(offsets.units(expressionEnd(source, start, opts)));
                    if (mode == Mode::AssignmentEnd)
                        return ctx.makeNumber(offsets.units(assignmentEnd(source, start, opts)));
                    if (mode == Mode::BlockEnd)
                        return ctx.makeNumber(offsets.units(blockEnd(source, start, opts)));
                    auto tree = arity == 1 ? parse(source, opts) : parseExpressionAt(source, start, opts);
                    if (mode == Mode::References) {
                        // Only materialize the free identifiers, not the enclosing tree.
                        auto list = ctx.makeArray();
                        std::int64_t i = 0;
                        freeReferences(tree.root(), [&](const NodeView &ref, bool shorthand) {
                            auto item = Export{ctx, offsets}.node(ref);
                            ctx.setProperty(item, u"shorthand", ctx.makeBoolean(shorthand));
                            ctx.setPropertyAtIndex(list, i++, item);
                        });
                        return list;
                    }
                    return Export{ctx, offsets}.node(tree.root());
                } catch (const ParseError &e) {
                    auto message = ctx.makeUtf8String(e.what());
                    auto error = ctx.construct(ctx.getProperty(ctx.globalObject(), u"SyntaxError"),
                                               {&message, 1});
                    auto loc = ctx.makeObject();
                    ctx.setProperty(loc, u"line", ctx.makeNumber(e.line));
                    ctx.setProperty(loc, u"column", ctx.makeNumber(e.column));
                    ctx.setProperty(error, u"loc", loc);
                    auto position = ctx.makeNumber(offsets.units(e.pos));
                    ctx.setProperty(error, u"pos", position);
                    ctx.setProperty(error, u"raisedAt", position);
                    ctx.throwValue(error);
                }
            });
        ctx.setProperty(api, name, fn);
    };
    add(u"parse", Mode::Script);
    add(u"parseExpressionAt", Mode::Expression);
    add(u"expressionEnd", Mode::End);
    add(u"assignmentEnd", Mode::AssignmentEnd);
    add(u"blockEnd", Mode::BlockEnd);
    add(u"freeReferences", Mode::References);
    auto walkFn = ctx.evaluateScript(R"JS((function walk(node, visit) {
        if (!node || typeof node.type !== 'string') return
        visit(node)
        for (const key of Object.keys(node)) {
            const child = node[key]
            if (Array.isArray(child)) { for (const item of child) walk(item, visit) }
            else if (child && typeof child === 'object') walk(child, visit)
        }
    }))JS",
                                     "<ast-walk>");
    ctx.setProperty(api, u"walk", walkFn);
    auto global = ctx.globalObject();
    auto rock = ctx.getProperty(global, u"RockJS");
    if (rock.kind() == Value::Kind::Undefined) {
        rock = ctx.makeObject();
        ctx.setProperty(global, u"RockJS", rock);
    }
    ctx.setProperty(rock, u"ast", api);
}
} // namespace rockjs::ast
