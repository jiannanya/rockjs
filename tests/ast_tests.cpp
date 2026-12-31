#include <iostream>
#include <rockjs/ast.hpp>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace rockjs;
void require(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}
void native() {
    auto tree = ast::parse(std::string("/* 😀 */ let 变量 = ((a + 1)), b = [2, 3];\n{}{}"),
                           {.preserveParens = true});
    auto moved = std::move(tree);
    auto *statement = moved.root().child("body");
    require(statement && statement->typeName() == "VariableDeclaration" && statement->text() == "let" &&
                statement->source() == "let 变量 = ((a + 1)), b = [2, 3];",
            "declaration range");
    auto &first = *statement->child("declarations");
    auto &init = *first.child("init");
    require(first.child("id")->name() == "变量" && first.child("id")->source() == "变量" &&
                init.typeName() == "ParenthesizedExpression" && init.source() == "((a + 1))" &&
                init.child("expression")->child("expression")->source() == "a + 1",
            "nested parentheses");
    size_t count = 0;
    ast::walk(moved.root(), [&](const auto &node) {
        if (node.typeName() == "BlockStatement")
            ++count;
        require(node.source() == moved.root().source().substr(node.start(), node.end() - node.start()),
                "range");
    });
    require(count == 2, "empty blocks preserved");
    const std::string source = "中文😀{  ({k: /}/.test(é), value: `x${x}`}).k  }<b>";
    auto start = source.find('{') + 1;
    const std::string block = "字段😀 { return /[}]/.test(x) ? `a${{b:1}.b}` : '}' /* } */ } Next {}";
    require(ast::blockEnd(block, block.find('{')) == block.find(" Next"), "block boundary");
    const std::string list = "词: (x,y) => [x, y, (a,b)], tail";
    require(ast::assignmentEnd(list, list.find('(')) == list.find(", tail"), "assignment range");
    require(ast::expressionEnd(list, list.find('(')) == list.size(), "comma expression range");
    for (const auto bad : {"a", "{", "{/* open", "{ return (x }"}) {
        try {
            (void)ast::blockEnd(bad, 0);
            throw std::runtime_error("invalid block accepted");
        } catch (const ast::ParseError &) {
        }
    }
    auto expression = ast::parseExpressionAt(source, start);
    require(expression.root().typeName() == "MemberExpression" &&
                expression.root().child("property")->source() == "k" &&
                expression.root().end() == source.find("  }<b>") &&
                ast::expressionEnd(source, start) == expression.root().end(),
            "expression range");
    std::string dense = "[";
    for (int i = 0; i < 200; ++i)
        dense += "1,";
    dense += "2]";
    auto array = ast::parseExpressionAt(dense, 0);
    count = 0;
    for (auto &child : array.root().children("elements")) {
        ++count;
        require(child.source() == (count == 201 ? "2" : "1"), "dense array element");
    }
    require(count == 201, "numeric literal compression disabled for source AST");
    auto owned = ast::parse("let \\u0061 = y; function f(参数, x=2, ...rest) {return 参数+x}");
    auto *binding = owned.root().child("body")->child("declarations")->child("id");
    require(binding->source() == "\\u0061" && binding->name() == "a", "escaped identifier");
    try {
        (void)ast::parseExpressionAt("前缀\r\n😀{ 1 + )}", std::string("前缀\r\n😀{").size());
        require(false, "invalid expression accepted");
    } catch (const ast::ParseError &error) {
        require(error.line == 2 && error.column == 8 &&
                    error.pos == std::string("前缀\r\n😀{ 1 + ").size(),
                "absolute error location");
    }
    for (const char *bad : {"const a;", "let = ;", "x +", "return 12", "let x = (1", "let x; let x",
                            "x?.a++", "break;", "const z = {x=1}", "const re = /(/"}) {
        try {
            (void)ast::parse(bad);
            require(false, "malformed script accepted");
        } catch (const ast::ParseError &) {
        }
    }
    try {
        std::atomic<bool> stop{true};
        (void)ast::parse("x", {.interrupt = &stop});
        require(false, "interruption ignored");
    } catch (const HostInterrupt &) {
    }
}

void bindings() {
    const auto tree = ast::parse(R"JS(
        function f({x: local = outside}, a = init, ...args) {
            if (false) { var hoisted = 0 }
            let obj = {local, ref, [key]: data, method(x) {return x + local + ext}}
            for (let a of items) obj[a] = obj.ref
            try { throw fail } catch ({reason}) { obj.reason = reason }
            return () => hoisted + local + a + args.length + result
        }
        class Box extends Base { [key]() {return Box + value} field = nested }
        ;({y = fallback} = input)
        switch (topic) { case 1: const x = z; break; default: x }
    )JS");
    std::vector<std::string> names;
    size_t at = 0;
    ast::freeReferences(tree.root(), [&](auto &id, bool shorthand) {
        require(id.start() >= at && id.name() == id.source(), "reference range and order");
        at = id.end();
        names.push_back(std::string(id.name()) + (shorthand ? ":" : ""));
    });
    require(names == std::vector<std::string>{"outside", "init", "ref:", "key", "data", "ext", "items",
                                              "fail", "result", "Base", "key", "value", "nested",
                                              "y:", "fallback", "input", "topic", "z"},
            "lexical reference resolution");
}

void script() {
    Context ctx(std::cout);
    require(ctx.evaluateScript("typeof RockJS").asString() == u"undefined", "AST opt-in");
    ast::install(ctx);
    ctx.run(R"JS(
        const ast = RockJS.ast
        function check(value, message) { if (!value) throw new Error(message) }
        const text = "😀中文{ (a + 1) }<p>"
        const n = ast.parseExpressionAt(text, 5, {preserveParens:true})
        check(n.start === 6 && n.end === 13 && text.slice(n.start, n.end) === "(a + 1)", "UTF16")
        check(n.expression.type === "BinaryExpression" && n.expression.left.name === "a" &&
              n.expression.right.value === 1 && n.expression.operator === "+", "binary")
        check(ast.expressionEnd(text, 5) === 13, "expression end")
        const block = "字😀 { const s = /}/; return s.test('}') } Other"
        check(ast.blockEnd(block, 4) === block.indexOf(" Other"), "block UTF16")
        const list = "😀 (a,b)=>a+b, c"
        check(ast.assignmentEnd(list, 3) === list.indexOf(", c"), "assignment UTF16")
        const sample = "let 名 = '😀'; list.map(x => ({x, 名, extra, value: obj.key}))"
        const refs = ast.freeReferences(sample)
        check(refs.length === 3 && refs[0].name === "list" && !refs[0].shorthand &&
              refs[1].name === "extra" && refs[1].shorthand &&
              sample.slice(refs[2].start, refs[2].end) === "obj", "free reference ranges")
        const src = "let x = 1, y = {x, [x]: '字', f(a=3){return a}}; const z=()=>x?.a"
        const program = ast.parse(src)
        const props = program.body[0].declarations[1].init.properties
        check(props[0].shorthand && props[1].computed && props[1].value.value === "字", "properties")
        check(props[2].method && props[2].value.params[0].type === "AssignmentPattern", "parameters")
        check(program.body[1].declarations[0].init.body.expression.optional, "chain")
        let count = 0
        ast.walk(program, node => { if (node.type === "Identifier" && node.name === "x") count++ })
        check(count===5, "walk")
        const values = ast.parseExpressionAt("[/abc/gi, 10_000n, (x,y,z), , ]", 0).elements
        check(values[0].regex.pattern === "abc" && values[0].regex.flags === "gi", "regexp")
        check(values[1].value === 10000n && values[2].expressions.length === 3 && values[3] === null, "literal")
        const tmpl = ast.parseExpressionAt("`a${x}b`", 0)
        check(tmpl.quasis[1].tail && tmpl.quasis[1].value.cooked === "b", "template")
        try { ast.parseExpressionAt("x?.a++", 0); throw 0 } catch(err) {
            check(err instanceof SyntaxError, "invalid target")
        }
        let sideEffects = 0
        ast.parse("sideEffects++")
        check(sideEffects === 0, "no execution")
        try { ast.parseExpressionAt("😀{1 + )}", 3); throw 0 } catch (err) {
            check(err instanceof SyntaxError && err.pos === 7 && err.loc.column === 7, "syntax error")
        }
    )JS");
    RunOptions limited;
    limited.memoryLimit = 1 << 20;
    Context small(std::cout, limited);
    ast::install(small);
    try {
        small.run("RockJS.ast.parse('a;'.repeat(20000))");
        require(false, "AST allocations bypassed the context budget");
    } catch (const MemoryLimitExceeded &) {
    }
    Context other(std::cout);
    require(other.evaluateScript("typeof RockJS").asString() == u"undefined", "realm isolation");
}
} // namespace
int main() {
    try {
        native();
        bindings();
        script();
        std::cout << "AST source, bindings and JavaScript tests passed\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
