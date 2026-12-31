#pragma once
#include "frontend/parser.hpp"
#include "frontend/ast_record.hpp"
#include "rockjs/engine.hpp"
#include "frontend/diagnostics.hpp"
#include "frontend/lexer.hpp"
#include "frontend/module_syntax.hpp"
#include "platform/transient_memory.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <iterator>
#include <optional>
#include <type_traits>
#include <utility>
namespace rockjs {
namespace {
using K = Kind;
bool reserved(std::string_view word) {
    static constexpr std::string_view words[] = {
        "break",  "case",     "catch", "class",  "const",  "continue",   "debugger", "default",
        "delete", "do",       "else",  "enum",   "export", "extends",    "false",    "finally",
        "for",    "function", "if",    "import", "in",     "instanceof", "new",
        "null",   "return",   "super", "switch", "this",   "throw",      "true",     "try",
        "typeof", "var",      "void",  "while",  "with",
    };
    struct Range {
        uint8_t first = 0, end = 0;
    };
    static constexpr auto ranges = [] {
        std::array<Range, 128> table{};
        for (uint8_t i = 0; i < std::size(words); ++i) {
            auto &range = table[static_cast<unsigned char>(words[i].front())];
            if (!range.end)
                range.first = i;
            range.end = i + 1;
        }
        return table;
    }();
    if (word.size() < 2 || word.size() > 10)
        return false;
    auto lead = static_cast<unsigned char>(word.front());
    if (lead >= ranges.size())
        return false;
    const auto range = ranges[lead];
    for (auto i = range.first; i < range.end; ++i)
        if (words[i] == word)
            return true;
    return false;
}
constexpr size_t shortSpellingLimit = 7;
constexpr uint64_t spellingCode(std::string_view text) {
    uint64_t code = text.size();
    for (unsigned char byte : text)
        code = (code << 8) | byte;
    return code;
}
constexpr int precedence(std::string_view op) {
    if (op == ",")
        return 1;
    if (op == "=" || op == "+=" || op == "-=" || op == "*=" || op == "/=" || op == "%=" || op == "**=" ||
        op == "|=" || op == "^=" || op == "&=" || op == "<<=" || op == ">>=" || op == ">>>=" ||
        op == "&&=" || op == "||=" ||
        op == "?"
              "?=")
        return 2;
    if (op == "?")
        return 3;
    if (op == "||" || op == "??")
        return 4;
    if (op == "&&")
        return 5;
    if (op == "|")
        return 6;
    if (op == "^")
        return 7;
    if (op == "&")
        return 8;
    if (op == "==" || op == "===" || op == "!=" || op == "!==")
        return 9;
    if (op == "<" || op == "<=" || op == ">" || op == ">=" || op == "in" || op == "instanceof")
        return 10;
    if (op == "<<" || op == ">>" || op == ">>>")
        return 11;
    if (op == "+" || op == "-")
        return 12;
    if (op == "*" || op == "/" || op == "%")
        return 13;
    return op == "**" ? 14 : 0;
}

bool unaryPrefix(uint64_t spelling) {
    switch (spelling) {
    case spellingCode("!"):
    case spellingCode("~"):
    case spellingCode("+"):
    case spellingCode("-"):
    case spellingCode("void"):
    case spellingCode("typeof"):
    case spellingCode("delete"):
    case spellingCode("++"):
    case spellingCode("--"):
        return true;
    default:
        return false;
    }
}
void cacheShortSpelling(Token &token) {
    if (!token.escaped && (token.kind == TokenKind::Word || token.kind == TokenKind::Punct)) {
        const auto spelling = token.spelling();
        if (spelling.size() <= shortSpellingLimit)
            token.shortSpelling = spellingCode(spelling);
    }
}
// Lookahead can cross a parenthesized parameter list. Keep only the unconsumed
// interval and the two tokens the lexer needs to distinguish division from a regexp.
class TokenBuffer {
    static constexpr size_t arrowLookahead = 24;
    // The parser looks back at most two tokens. A long arrow-formals
    // probe switches to a private lexer before it can wrap this ring.
    static constexpr size_t capacity = 32;
    static_assert(arrowLookahead + 4 < capacity);

    Lexer lexer;
    std::array<std::optional<Token>, capacity> items;
    size_t end = 0;

    auto &slot(size_t index) { return items[index % capacity]; }
    Token &buffered(size_t index) {
        assert(index < end && end - index <= capacity);
        return *slot(index);
    }
    Token &extend(size_t index, Lexer::Goal goal = Lexer::Goal::Automatic) {
        do {
            auto *last = end ? &buffered(end - 1) : nullptr;
            if (last && last->kind == TokenKind::End)
                return *last;
            auto &token = slot(end).emplace(lexer.next(last, end > 1 ? &buffered(end - 2) : nullptr, goal));
            cacheShortSpelling(token);
            ++end;
        } while (index >= end);
        return buffered(index);
    }

  public:
    TokenBuffer(std::string_view source, std::string_view file, bool module, bool compatibility)
        : lexer(source, file, module, compatibility) {}
    Token &operator[](size_t index) {
        if (index < end)
            return buffered(index);
        return extend(index);
    }
    bool atBufferedEnd(size_t index) {
        return end && index >= end - 1 && buffered(end - 1).kind == TokenKind::End;
    }
    bool bufferedPunctuation(size_t index, std::string_view spelling) {
        return index < end && buffered(index).kind == TokenKind::Punct && buffered(index).spelling() == spelling;
    }
    void prepareFormal(size_t index) {
        if (index >= end)
            extend(index, Lexer::Goal::Formal);
    }
    const Token &expressionStart(size_t index) {
        auto &token = (*this)[index];
        // Lookahead ends at a potentially ambiguous brace or division, so
        // no following token has taken effect in the live lexer.
        if (token.kind == TokenKind::Punct && (token.spelling() == "/" || token.spelling() == "/=") &&
            end == index + 1)
            token = lexer.readRegexpAt(token);
        return token;
    }
    bool skipFunctionBody(size_t open) {
        auto &token = (*this)[open];
        if (open + 1 != end)
            return false;
        auto closing = lexer.skipPlainBlock(token);
        if (!closing)
            return false;
        token = std::move(*closing);
        cacheShortSpelling(token);
        return true;
    }
    bool followedByArrow(size_t open) {
        size_t nesting = 1;
        auto scan = [&](const Token &token) -> std::optional<bool> {
            if (token.kind == TokenKind::End)
                return false;
            if (!nesting)
                return token.kind == TokenKind::Punct && token.spelling() == "=>" && !token.breaksParameterListArrow;
            if (token.kind == TokenKind::Punct) {
                if (token.spelling() == "(")
                    ++nesting;
                else if (token.spelling() == ")")
                    --nesting;
            }
            return {};
        };
        size_t pos = open + 1;
        const size_t bufferedEnd = std::max(end, open + arrowLookahead);
        for (; pos < bufferedEnd; ++pos) {
            const auto &token = (*this)[pos];
            if (auto answer = scan(token))
                return *answer;
            if (pos + 1 == end && token.kind == TokenKind::Punct &&
                (token.spelling() == "}" || token.spelling() == "/" || token.spelling() == "/="))
                break;
        }
        // Probe the rest of a long list or ambiguous region without retaining
        // speculative tokens in the parser's buffer.
        auto probe = lexer;
        auto previous = buffered(end - 1);
        auto before = buffered(end - 2);
        for (;;) {
            auto token = probe.next(&previous, &before);
            if (auto answer = scan(token))
                return *answer;
            before = std::move(previous);
            previous = std::move(token);
        }
    }
};
// Compile out all location bookkeeping for execution and bytecode generation.
template <bool Capture = false> class Parser {
    [[no_unique_address]] std::conditional_t<Capture, ast::detail::Records *, ast::detail::NoRecords> records{};
    using Range = ast::detail::Range;
    static Range range(const Token &token) { return {token.begin, token.end}; }
    size_t begin() const {
        if constexpr (Capture)
            return tok().begin;
        return 0;
    }
    void finish(const Node &n) const {
        if constexpr (Capture)
            (*records)[n].end = tokens[pos - 1].end;
    }
    void locate(const Node &n, size_t start) const {
        if constexpr (Capture) {
            (*records)[n].start = start;
            finish(n);
        }
    }
    void wrap(const Node &n, size_t start, Range label = {}) {
        if constexpr (Capture) {
            auto &rec = (*records)[n];
            rec.wrappers = storage.create<ast::detail::Wrapper>(Range{rec.start, rec.end}, label, rec.wrappers);
            locate(n, start);
        }
    }
    void parameter(Node &fn, size_t start, Range name) {
        if constexpr (Capture) {
            auto &info = (*records)[fn];
            info.params = storage.create<ast::detail::Parameter>(name, start, info.params);
        }
    }
    mutable TokenBuffer tokens;
    SyntaxArena &storage;
    std::string_view source, file;
    size_t pos = 0;
    int depth = 0;
    ParseOptions grammar;
    bool moduleGoal = false;
    bool declarationPass = false;
    ScriptPlan *plan = nullptr;
    const DeclarationReader *reader = nullptr;
    bool interactive = false;
    struct FunctionContext {
        bool generator = false, async = false, parameters = false, deeplyNested = false;
        bool strict = false;
    } context;
    struct ContextScope {
        FunctionContext &current, saved;
        ContextScope(FunctionContext &context, FunctionContext next) : current(context), saved(context) {
            current = next;
            current.strict = saved.strict;
        }
        ~ContextScope() {
            saved.deeplyNested |= current.deeplyNested;
            current = saved;
        }
    };
    bool asyncFunction() const {
        return at("async") && !tokens[pos + 1].breaksArrow && !tokens[pos + 1].escaped &&
               tokens[pos + 1].kind == TokenKind::Word && tokens[pos + 1].spelling() == "function";
    }
    bool parenthesizedArrow(size_t open) const {
        const auto &first = tokens[open + 1];
        if (first.kind == TokenKind::Word) {
            if (reservedHere(first.spelling()))
                return false;
            const auto &next = tokens[open + 2];
            if (next.kind != TokenKind::Punct ||
                (next.spelling() != ")" && next.spelling() != "," && next.spelling() != "="))
                return false;
        } else if (first.kind != TokenKind::Punct || (first.spelling() != ")" && first.spelling() != "..." &&
                                                      first.spelling() != "[" && first.spelling() != "{")) {
            return false;
        }
        return tokens.followedByArrow(open);
    }
    bool asyncArrowStart() const {
        if (!at("async") || tokens[pos + 1].breaksArrow)
            return false;
        if (tokens[pos + 1].kind == TokenKind::Word)
            return !tokens[pos + 2].breaksArrow && tokens[pos + 2].spelling() == "=>";
        return tokens[pos + 1].spelling() == "(" && parenthesizedArrow(pos + 1);
    }
    bool asyncMethod() const {
        if (!at("async") || tokens[pos + 1].breaksArrow)
            return false;
        auto &t = tokens[pos + 1];
        return literalPropertyName(t.kind) || t.kind == TokenKind::PrivateName || t.spelling() == "*" ||
               t.spelling() == "[";
    }
    static bool literalPropertyName(TokenKind kind) {
        return kind == TokenKind::Word || kind == TokenKind::String || kind == TokenKind::Number ||
               kind == TokenKind::BigInt;
    }
    Tree propertyLiteral(const Token &token) {
        if (token.kind == TokenKind::Number)
            return numberLiteral(token);
        if (token.kind == TokenKind::BigInt)
            return tokenNode(tok(), K::BigInt, token);
        auto key = tokenNode(tok(), K::String, token);
        key->legacyEscape = token.legacyEscape;
        return key;
    }
    bool allowIn = true;
    struct EnableFlag {
        bool &flag;
        const bool previous;
        explicit EnableFlag(bool &flag) : flag(flag), previous(std::exchange(flag, true)) {}
        ~EnableFlag() { flag = previous; }
    };
    struct Guard {
        int &depth;
        explicit Guard(Parser &parser) : depth(parser.depth) {
            // Track actual recursion, including redundant parentheses. A
            // long sequence of shallow calls does not increase replay depth.
            if (++depth == 48)
                parser.context.deeplyNested = true;
            if (depth > 384)
                parser.fail("nesting limit exceeded");
        }
        ~Guard() {
            --depth;
        }
    };
    const Token &tok() const { return tokens[pos]; }
    bool at(std::string_view s) const {
        const auto &token = tok();
        if (token.escaped || (token.kind != TokenKind::Word && token.kind != TokenKind::Punct))
            return false;
        const auto spelling = token.spelling();
        if (spelling.size() != s.size())
            return false;
        if (s.empty())
            return true;
        if (spelling.front() != s.front())
            return false;
        if (s.size() <= 2)
            return spelling.back() == s.back();
        return spelling == s;
    }
    template <size_t N> bool at(const char (&spelling)[N]) const {
        if constexpr (N > 1 && N <= shortSpellingLimit + 1)
            return tok().shortSpelling == spellingCode(std::string_view(spelling, N - 1));
        return at(std::string_view(spelling, N - 1));
    }
    template <class Spelling> bool take(const Spelling &s) {
        if (!at(s))
            return false;
        ++pos;
        return true;
    }
    [[noreturn]] void fail(std::string_view message, const Token *anchor = nullptr) const {
        const auto &token = anchor && grammar.quickJSCompatibility ? *anchor : tok();
        const auto column = sourceColumn(source, token.begin, grammar.quickJSCompatibility);
        raiseSyntaxError(file, {token.line, column}, message, interactive && token.kind == TokenKind::End);
    }
    [[noreturn]] void failAt(const Node &where, std::string_view message) const {
        if (!grammar.quickJSCompatibility || where.sourceOffset == UINT32_MAX)
            fail(message);
        raiseSyntaxError(file, {where.line, sourceColumn(source, where.sourceOffset, true)}, message);
    }
    template <class Spelling> void expect(const Spelling &s) {
        if (!take(s))
            fail((grammar.quickJSCompatibility ? "expecting '" : "expected '") + std::string(s) + "'");
    }
    bool reservedHere(std::string_view word) const {
        return reserved(word) || (context.generator && word == "yield") ||
               ((moduleGoal || context.async) && word == "await");
    }
    std::string name(bool property = false, const char *expected = "variable name expected") {
        if (tok().kind != TokenKind::Word || (!property && reservedHere(tok().spelling())))
            fail(grammar.quickJSCompatibility ? (property ? "expecting field name" : expected) : "expected identifier");
        return tokens[pos++].copySpelling();
    }
    void semi() {
        if (!take(";") && !at("}") && !tok().newline && tok().kind != TokenKind::End)
            fail(grammar.quickJSCompatibility ? "expecting ';'" : "expected semicolon");
    }
    Tree createNode(const Token &token, K k, std::string_view text) const {
        auto result = makeNode(k, token.line, text, &storage);
        if (token.begin < UINT32_MAX)
            result->sourceOffset = uint32_t(token.begin);
        if constexpr (Capture) {
            if ((records->positions.size() & 255) == 0 && records->interrupt &&
                records->interrupt->load(std::memory_order_relaxed))
                throw HostInterrupt();
            if (records->positions.size() >= UINT32_MAX)
                throw std::length_error("AST node limit exceeded");
            result->sourceOffset = static_cast<uint32_t>(records->positions.size());
            auto &rec = records->positions.emplace_back();
            rec.start = token.begin;
            rec.end = token.end;
            rec.word = token.kind == TokenKind::Word;
        }
        return result;
    }
    Tree tokenNode(const Token &position, K k, const Token &token) const {
        const auto text = token.sourceText.data() ? token.sourceText : storage.copyText(token.decoded);
        return createNode(position, k, text);
    }
    Tree nodeAt(const Token &token, K k, std::string_view text = {}) const {
        const auto stable = !text.empty() && text == token.sourceText ? token.sourceText : storage.copyText(text);
        return createNode(token, k, stable);
    }
    Tree node(K k, std::string_view text = {}) const { return nodeAt(tok(), k, text); }
    enum class StatementSite { List, ScriptList, ModuleList, SwitchList, Nested, IfArm, ListLabel };
    void appendStatement(Node &list, StatementSite site = StatementSite::List) {
        // Adjacent empty blocks have a single empty completion and introduce no bindings.
        // Keep the first block so that a following string cannot become a directive.
        if (!Capture && !list.children.empty() && list.children.back()->kind == K::Block &&
            list.children.back()->children.empty() && at("{") &&
            tokens[pos + 1].kind == TokenKind::Punct && tokens[pos + 1].spelling() == "}") {
            pos += 2;
            return;
        }
        list.add(statement(site));
    }
    static bool legacyNumber(const Token &token) {
        const auto text = token.spelling();
        return text.size() > 1 && text[0] == '0' && text[1] >= '0' && text[1] <= '9';
    }
    // After an ordinary numeric prefix, try the rest with a private lexer
    // cursor. A hole, spread, expression or legacy number requires the full
    // grammar and leaves the original cursor unchanged.
    Tree numericArray(const Node &prefix) {
        for (const auto &item : prefix.children)
            if (item->kind != K::Number || item->legacyNumber)
                return {};
        std::vector<double> values;
        values.reserve(2 * prefix.children.size());
        for (const auto &item : prefix.children)
            values.push_back(item->number());
        auto probe = tokens;
        auto cursor = pos;
        bool trailing = false;
        for (;;) {
            const auto &element = probe[cursor];
            if (element.kind != TokenKind::Number || legacyNumber(element))
                return {};
            values.push_back(element.number);
            const auto &sep = probe[++cursor];
            if (sep.kind != TokenKind::Punct)
                return {};
            if (sep.spelling() == "]")
                break;
            if (sep.spelling() != ",")
                return {};
            const auto &next = probe[++cursor];
            if (next.kind == TokenKind::Punct && next.spelling() == "]") {
                trailing = true;
                break;
            }
        }
        auto result = makeNode(K::Array, prefix.line, {}, &storage);
        result->sourceOffset = prefix.sourceOffset;
        result->trailingComma = trailing;
        result->add(Tree(storage.create<Node>(storage, prefix.line, std::move(values))));
        tokens = std::move(probe);
        pos = cursor + 1;
        return result;
    }
    Tree numberLiteral(const Token &token) {
        auto n = node(K::Number);
        n->setNumber(token.number);
        n->legacyNumber = legacyNumber(token);
        return n;
    }
    // The binding pass validates strict code. Keep the same prologue
    // boundary here for diagnostics that precede a later syntax error.
    void observeDirective(const Node &item, bool &prologue) {
        if (!prologue)
            return;
        prologue = item.kind == K::Expr && item.children[0]->directive;
        if (prologue && item.children[0]->rawStrict)
            context.strict = true;
    }
    Tree block(bool prologue = false) {
        Guard guard(*this);
        EnableFlag in(allowIn);
        auto n = node(K::Block);
        expect("{");
        while (!take("}")) {
            appendStatement(*n);
            observeDirective(*n->children.back(), prologue);
        }
        finish(*n);
        return n;
    }
    void formals(Node &fn) {
        EnableFlag in(allowIn);
        expect("(");
        for (;;) {
            if (grammar.quickJSCompatibility)
                tokens.prepareFormal(pos);
            if (at(")"))
                break;
            const auto start = begin();
            fn.rest = take("...");
            if constexpr (Capture)
                parameter(fn, start, range(tok()));
            if (at("[") || at("{")) {
                fn.ensureDetails().params.emplace_back();
                fn.ensureDetails().parameterPatterns.resize(fn.details().params.size());
                try {
                    fn.ensureDetails().parameterPatterns.back() = primary(PrimaryGoal::Binding);
                } catch (const SyntaxError &) {
                    if (grammar.quickJSCompatibility && tokens.bufferedPunctuation(pos, ")"))
                        fail("invalid destructuring target");
                    throw;
                }
            } else
                fn.ensureDetails().params.push_back(name(false, "missing formal parameter"));
            if (!fn.rest && take("=")) {
                fn.ensureDetails().defaults.resize(fn.details().params.size());
                fn.ensureDetails().defaults.back() = expr(2);
            }
            if (fn.rest || !take(","))
                break;
        }
        if (grammar.quickJSCompatibility && !fn.rest && !at(")"))
            fail("expecting ','");
        expect(")");
    }
    struct SourceStart {
        size_t offset;
        int line;
    };
    static SourceStart sourceStart(const Token &token) { return {token.begin, token.line}; }
    Tree withSource(Tree fn, SourceStart start) {
        const auto &last = tokens[pos - 1];
        locate(*fn, start.offset);
        auto &metadata = fn->ensureDetails();
        metadata.sourceText = source.substr(start.offset, last.end - start.offset);
        metadata.sourceLine = fn->kind == K::Class ? last.line : start.line;
        return fn;
    }
    // A failed probe must leave the lexer's lookahead, parenthesis groups
    // and the outer declaration arena untouched. Use a separate statement
    // arena; only the final cursor and tokens are needed on success.
    enum class BodyPass { Stream, Names, Discard };
    bool readBody(const BodyVisitor &visit, BodyPass pass = BodyPass::Stream) {
        alignas(Node) std::byte buffer[4096];
        SyntaxArena scratch(buffer, sizeof(buffer), transientMemory());
        Parser body(source, file, scratch, grammar);
        body.tokens = tokens;
        body.pos = pos;
        body.depth = depth;
        body.context = context;
        body.declarationPass = pass != BodyPass::Stream;
        Guard guard(body);
        body.expect("{");
        bool prefix = true, prologue = grammar.quickJSCompatibility;
        while (!body.take("}")) {
            if (pass == BodyPass::Names && !body.at("function"))
                break;
            auto item = body.statement(StatementSite::List);
            body.observeDirective(*item, prologue);
            // Emitting the declarations as they arrive is equivalent to
            // hoisting only when they precede every executable statement.
            if (pass == BodyPass::Stream && !prefix && item->kind == K::Function)
                return false;
            prefix &= item->kind == K::Function;
            if (body.context.deeplyNested || !visit(*item))
                return false;
            item.reset();
            scratch.release();
        }
        if (pass != BodyPass::Names) {
            tokens = std::move(body.tokens);
            pos = body.pos;
        }
        return true;
    }
    Tree functionBlock() {
        if (declarationPass && at("{")) {
            const auto start = tok().line;
            if (tokens.skipFunctionBody(pos)) {
                ++pos;
                return makeNode(K::Block, start, {}, &storage);
            }
            // Ambiguous slashes and template substitutions need the normal
            // lexer. The declaration pass still needs no nested syntax tree.
            if (plan && source.size() - tok().begin >= ScriptPlan::minimumBodySize &&
                readBody([](Node &) { return true; }, BodyPass::Discard))
                return makeNode(K::Block, start, {}, &storage);
        }
        return block(grammar.quickJSCompatibility);
    }
    Tree function(SourceStart start, std::string_view id, bool decl, bool generator, bool async,
                  const DynamicFunctionBoundaries *boundaries = nullptr) {
        ContextScope nested(context, {generator, async, true});
        auto f = node(K::Function, id);
        if constexpr (Capture) {
            auto &rec = (*records)[*f];
            rec.bodyStart = tok().begin;
            if (!id.empty())
                rec.id = range(tokens[pos - 1]);
        }
        f->declaration = decl;
        f->generator = generator;
        f->async = async;
        formals(*f);
        if (boundaries && tokens[pos - 1].begin != boundaries->parametersClose)
            fail("invalid function parameter boundary");
        context.parameters = false;
        if (decl && reader) {
            f->add(node(K::Block));
            auto &info = f->ensureDetails();
            info.sourceText = source;
            info.sourceLine = start.line;
            BodyReader stream;
            if (const auto &first = tokens[pos + 1]; first.kind == TokenKind::Word &&
                !first.escaped && first.spelling() == "function") {
                auto collectName = [&](Node &item) {
                    stream.declarations.emplace_back(item.text);
                    return true;
                };
                if (!readBody(collectName, BodyPass::Names))
                    throw std::logic_error("invalid streamed declaration prefix");
            }
            stream.read = [&](const BodyVisitor &visit) {
                if (!readBody(visit))
                    throw std::logic_error("invalid streamed function body");
            };
            (*reader)(*f, stream);
        } else if (decl && !declarationPass && plan &&
                   std::binary_search(plan->functions.begin(), plan->functions.end(), start.offset) &&
                   readBody(plan->acceptStatement)) {
            f->add(makeNode(K::Block, start.line, {}, &storage));
            f->ensureDetails().streamedBody = true;
        } else
            f->add(functionBlock());
        f->ensureDetails().deeplyNested = context.deeplyNested;
        if (boundaries && tokens[pos - 1].begin != boundaries->bodyClose)
            fail("invalid function body boundary");
        return withSource(std::move(f), start);
    }
    Tree arrowBody(Tree f, bool async, SourceStart start) {
        ContextScope nested(context, {false, async, false});
        f->arrow = true;
        f->async = async;
        if (at("{"))
            f->add(functionBlock());
        else {
            auto b = node(K::Block);
            auto r = Capture ? node(K::Return) : makeNode(K::Return, tok().line, {}, &storage);
            r->add(expr(2));
            b->add(std::move(r));
            f->add(std::move(b));
        }
        return withSource(std::move(f), start);
    }
    Tree functionLiteral(bool declaration, bool defaultExport = false,
                         const DynamicFunctionBoundaries *boundaries = nullptr) {
        const auto start = sourceStart(tok());
        bool async = take("async");
        expect("function");
        bool generator = take("*");
        std::string id;
        if (declaration)
            id = defaultExport && at("(") ? "default" : name(false, "function name expected");
        else if (!at("(")) {
            ContextScope expressionName(context, {generator, async, false});
            id = name();
        }
        return function(start, std::move(id), declaration, generator, async, boundaries);
    }
    Tree declareClass(Tree cls) const {
        if constexpr (Capture) {
            cls->declaration = true;
            return cls;
        }
        auto binding = node(K::Binding, cls->text);
        binding->declaration = true;
        binding->add(std::move(cls));
        auto decl = node(K::Let);
        decl->add(std::move(binding));
        return decl;
    }
    Tree classDefinition(bool declaration) {
        EnableFlag strict(context.strict);
        const auto start = sourceStart(tokens[pos - 1]);
        auto cls = node(K::Class);
        if constexpr (Capture)
            (*records)[*cls].id = range(tok());
        if (!at("{") && !at("extends"))
            cls->text = storage.copyText(name());
        const bool restricted = cls->text == "eval" || cls->text == "arguments";
        if ((declaration && cls->text.empty()) || (restricted && !grammar.quickJSCompatibility) ||
            cls->text == "yield" || cls->text == "let" || cls->text == "static")
            fail(grammar.quickJSCompatibility && cls->text.empty() ? "class statement requires a name"
                                                                   : "invalid class name");
        if (take("extends")) {
            cls->add(suffix(at("new") ? newExpression() : primary(), true));
        } else
            cls->add(node(K::Empty));
        if constexpr (Capture)
            (*records)[*cls].bodyStart = tok().begin;
        expect("{");
        bool constructor = false;
        while (!take("}")) {
            if (take(";"))
                continue;
            auto element = node(K::Property);
            if (at("static") && tokens[pos + 1].spelling() != "(" && tokens[pos + 1].spelling() != "=" &&
                tokens[pos + 1].spelling() != ";" && tokens[pos + 1].spelling() != "}") {
                ++pos;
                element->isStatic = true;
            }
            if (element->isStatic && at("{")) {
                element->text = "block";
                element->add(node(K::Empty));
                auto fn = node(K::Function);
                fn->functionKind = FunctionKind::StaticBlock;
                ContextScope nested(context, {});
                fn->add(functionBlock());
                element->add(std::move(fn));
                finish(*element);
                cls->add(std::move(element));
                continue;
            }
            if (tok().kind == TokenKind::End)
                fail(grammar.quickJSCompatibility ? "invalid property name" : "unterminated class");
            const auto methodStart = sourceStart(tok());
            bool async = asyncMethod();
            if (async)
                ++pos;
            bool generator = take("*");
            const auto &next = tokens[pos + 1];
            if (!async && !generator && (at("get") || at("set")) &&
                (literalPropertyName(next.kind) || next.kind == TokenKind::PrivateName || next.spelling() == "[")) {
                element->text = storage.copyText(tok().spelling());
                ++pos;
            }
            bool computed = take("[");
            if constexpr (Capture)
                (*records)[*element].computed = computed;
            std::string key;
            if (computed) {
                bool outerIn = allowIn;
                allowIn = true;
                element->add(expr(2));
                allowIn = outerIn;
                expect("]");
            } else {
                auto t = tok();
                ++pos;
                key = t.spelling();
                if (t.kind == TokenKind::PrivateName)
                    element->add(node(K::PrivateName, key));
                else if (literalPropertyName(t.kind))
                    element->add(propertyLiteral(t));
                else
                    fail("invalid class element name");
                if constexpr (Capture) {
                    auto &rec = (*records)[*element->children[0]];
                    rec.start = t.begin;
                    rec.end = t.end;
                    rec.word = t.kind == TokenKind::Word;
                }
                if (key == "#constructor" && t.kind == TokenKind::PrivateName)
                    fail("invalid private name");
                if (element->isStatic && key == "prototype")
                    fail("invalid static class element");
            }
            if (at("(")) {
                auto fn = function(methodStart, key, false, generator, async);
                fn->functionKind = FunctionKind::Method;
                if ((element->text == "get" && !fn->details().params.empty()) ||
                    (element->text == "set" && (fn->details().params.size() != 1 || fn->rest)))
                    fail("invalid accessor");
                if (!computed && key == "constructor" && !element->isStatic) {
                    if (constructor || async || generator || !element->text.empty())
                        fail("invalid class constructor");
                    constructor = true;
                    element->text = "constructor";
                    fn->functionKind = cls->children[0]->kind == K::Empty
                                           ? FunctionKind::BaseConstructor
                                           : FunctionKind::DerivedConstructor;
                }
                element->add(std::move(fn));
            } else {
                if (async || generator || !element->text.empty() || key == "constructor" ||
                    (grammar.quickJSCompatibility && !computed && key == "prototype"))
                    fail("invalid field declaration");
                element->text = "field";
                auto fn = node(K::Function);
                fn->functionKind = FunctionKind::Field;
                ContextScope nested(context, {});
                auto body = node(K::Block);
                if (take("=")) {
                    auto ret = node(K::Return);
                    ret->add(expr(2));
                    auto &v = *ret->children[0];
                    if ((v.kind == K::Function || v.kind == K::Class) && v.text.empty()) {
                        if (computed)
                            fn->ensureDetails().params.emplace_back("#fieldKey");
                        else
                            ret->text = storage.copyText(key);
                    }
                    body->add(std::move(ret));
                }
                fn->add(std::move(body));
                element->add(std::move(fn));
                semi();
            }
            finish(*element);
            cls->add(std::move(element));
        }
        return withSource(std::move(cls), start);
    }
    Tree templatePart(bool tagged) {
        auto &token = tokens[pos];
        if (!tagged && token.invalidTemplate)
            fail("invalid escape in template literal");
        auto segment = node(token.invalidTemplate ? K::Empty : K::String, std::move(token).takeSpelling());
        if (tagged) {
            auto suffix = token.kind == TokenKind::TemplateHead || token.kind == TokenKind::TemplateMiddle ? 2 : 1;
            auto raw = source.substr(token.begin + 1, token.end - token.begin - 1 - suffix);
            std::string normalized;
            normalized.reserve(raw.size());
            for (size_t i = 0; i < raw.size(); ++i) {
                if (raw[i] == '\r') {
                    normalized += '\n';
                    if (i + 1 < raw.size() && raw[i + 1] == '\n')
                        ++i;
                } else
                    normalized += raw[i];
            }
            segment->add(node(K::String, std::move(normalized)));
        }
        ++pos;
        return segment;
    }
    Tree templateLiteral(bool tagged) {
        const auto kind = tok().kind;
        if (!Capture && !tagged && kind == TokenKind::Template)
            return templatePart(false);
        auto literal = node(K::Template);
        literal->add(templatePart(tagged));
        if (kind == TokenKind::Template)
            return literal;
        for (;;) {
            literal->add(expressionWithIn());
            auto continuation = tok().kind;
            if (continuation != TokenKind::TemplateMiddle && continuation != TokenKind::TemplateTail)
                fail("expected template continuation");
            literal->add(templatePart(tagged));
            if (continuation == TokenKind::TemplateTail)
                return literal;
        }
    }
    Tree identifier(const Token &start, bool asyncArrow, bool allowArrow) {
        const auto &id = tokens[pos++];
        if (allowArrow && !tok().breaksArrow && take("=>")) {
            if (asyncArrow && id.spelling() == "await")
                fail("invalid async parameter");
            auto f = node(K::Function);
            if constexpr (Capture)
                parameter(*f, id.begin, range(id));
            f->ensureDetails().params.emplace_back(id.spelling());
            return arrowBody(std::move(f), asyncArrow, sourceStart(start));
        }
        return tokenNode(start, K::Name, id);
    }
    enum class PrimaryGoal { Operand, Assignment, Binding };
    Tree primary(PrimaryGoal goal = PrimaryGoal::Operand) {
        if constexpr (Capture) {
            const auto start = begin();
            auto result = primaryImpl(goal);
            locate(*result, start);
            return result;
        }
        return primaryImpl(goal);
    }
    Tree primaryImpl(PrimaryGoal goal = PrimaryGoal::Operand) {
        const bool allowArrow = goal == PrimaryGoal::Assignment;
        // Reuse source spellings. Escaped token payloads need a stable copy
        // before lookahead reuses the token slot.
        const auto &literalToken = tokens.expressionStart(pos);
        if (literalToken.kind == TokenKind::Regex) {
            auto &literal = tokens[pos++];
            auto n = tokenNode(literal, K::Regex, literal);
            n->ensureDetails().params.emplace_back(literal.regexpFlags());
            return n;
        }
        if (literalToken.kind == TokenKind::BigInt) {
            ++pos;
            return tokenNode(tok(), K::BigInt, tokens[pos - 1]);
        }
        if (literalToken.kind == TokenKind::Number) {
            ++pos;
            return numberLiteral(literalToken);
        }
        if (literalToken.templateStart)
            return templateLiteral(false);
        if (literalToken.kind == TokenKind::String) {
            ++pos;
            auto literal = tokenNode(tok(), K::String, tokens[pos - 1]);
            literal->directive = !literalToken.templateStart;
            literal->rawStrict = literalToken.rawStrict;
            literal->legacyEscape = literalToken.legacyEscape;
            return literal;
        }
        // An ordinary identifier needs neither keyword dispatch nor a copy
        // of the entire token. Only "async" can introduce a second token
        // before its parameter list.
        const auto &t = literalToken;
        if (t.kind == TokenKind::Word && t.shortSpelling != spellingCode("async") &&
            !reservedHere(t.spelling()))
            return identifier(t, false, allowArrow);
        if (take("true") || take("false"))
            return node(K::Bool, t.copySpelling());
        if (take("null"))
            return node(K::Null);
        if (take("class"))
            return classDefinition(false);
        if (take("super"))
            return node(K::Super);
        if (t.kind == TokenKind::PrivateName) {
            ++pos;
            if (!at("in") && grammar.quickJSCompatibility)
                fail("unexpected token in expression: '" + t.copySpelling() + "'", &tokens[pos - 1]);
            if (!at("in"))
                fail("private name requires an object", &tokens[pos - 1]);
            return node(K::PrivateName, t.copySpelling());
        }
        if (take("this"))
            return node(K::This);
        if (take("import")) {
            std::string phase;
            if (take(".")) {
                if (moduleGoal && take("meta"))
                    return node(K::ImportMeta);
                if (take("source")) {
                    phase = "source";
                } else {
                    expect("defer");
                    phase = "defer";
                }
            }
            if (take("(")) {
                bool outerIn = allowIn;
                allowIn = true;
                auto call = node(K::ImportCall, phase);
                call->add(expr(2));
                if (phase != "source" && take(",") && !at(")")) {
                    call->add(expr(2));
                    take(",");
                }
                expect(")");
                allowIn = outerIn;
                return call;
            }
            fail("expected import call or import.meta in a module");
        }
        if (at("function") || asyncFunction())
            return functionLiteral(false);
        const bool asyncArrow = allowArrow && asyncArrowStart();
        if (asyncArrow)
            ++pos;
        if (at("(")) {
            if (asyncArrow || (allowArrow && parenthesizedArrow(pos))) {
                const auto start = sourceStart(t);
                auto f = node(K::Function);
                ContextScope params(context, {context.generator, asyncArrow || context.async, true});
                formals(*f);
                expect("=>");
                return arrowBody(std::move(f), asyncArrow, start);
            }
            const auto open = begin();
            expect("(");
            auto e = expressionWithIn();
            expect(")");
            wrap(*e, open);
            e->parenthesized = true;
            e->directive = false;
            return e;
        }
        if (take("[")) {
            bool outerIn = allowIn;
            allowIn = true;
            auto a = node(K::Array);
            while (!take("]")) {
                if (take(",")) {
                    a->add(node(K::Hole));
                    if constexpr (Capture)
                        locate(*a->children.back(), tokens[pos - 1].begin);
                    continue;
                }
                if (take("...")) {
                    auto spread = node(K::Spread);
                    if constexpr (Capture)
                        (*records)[*spread].start = tokens[pos - 1].begin;
                    spread->add(expr(2));
                    finish(*spread);
                    a->add(std::move(spread));
                } else
                    a->add(expr(2));
                if (!take(",")) {
                    if (goal == PrimaryGoal::Binding && grammar.quickJSCompatibility && !at("]"))
                        fail("expecting ','");
                    expect("]");
                    break;
                }
                a->trailingComma = at("]");
                if (!Capture && a->children.size() == 32 && tok().kind == TokenKind::Number && depth < 40) {
                    if (auto dense = numericArray(*a)) {
                        allowIn = outerIn;
                        return dense;
                    }
                }
            }
            allowIn = outerIn;
            return a;
        }
        if (take("{")) {
            bool outerIn = allowIn;
            allowIn = true;
            auto obj = node(K::Object);
            while (!take("}")) {
                if (take("...")) {
                    auto spread = node(K::Spread);
                    if constexpr (Capture)
                        (*records)[*spread].start = tokens[pos - 1].begin;
                    spread->add(expr(2));
                    finish(*spread);
                    obj->add(std::move(spread));
                    if (!take(",")) {
                        expect("}");
                        break;
                    }
                    if (at("}"))
                        obj->children.back()->trailingComma = true;
                    continue;
                }
                auto p = node(K::Property);
                const auto methodStart = sourceStart(tok());
                bool async = asyncMethod();
                if (async)
                    ++pos;
                bool generator = take("*");
                const auto &next = tokens[pos + 1];
                if (!async && !generator && (at("get") || at("set")) &&
                    (literalPropertyName(next.kind) || next.spelling() == "[")) {
                    p->text = storage.copyText(tok().spelling());
                    ++pos;
                }
                bool shorthand = tok().kind == TokenKind::Word;
                bool computed = at("[");
                if constexpr (Capture)
                    (*records)[*p].computed = computed;
                if (take("[")) {
                    p->add(expr(2));
                    expect("]");
                } else {
                    if (!literalPropertyName(tok().kind))
                        fail("expected property name");
                    p->add(propertyLiteral(tok()));
                    ++pos;
                }
                auto key = p->children[0]->text;
                if (at("(")) {
                    auto f = function(methodStart, key, false, generator, async);
                    f->functionKind = FunctionKind::Method;
                    if ((p->text == "get" && !f->details().params.empty()) ||
                        (p->text == "set" && (f->details().params.size() != 1 || f->rest)))
                        fail("invalid accessor parameters");
                    p->add(std::move(f));
                } else if (generator || async || !p->text.empty())
                    fail("expected accessor");
                else if (take(":")) {
                    if (!computed && key == "__proto__")
                        p->text = "proto";
                    p->add(expr(2));
                } else if (shorthand && !reservedHere(key)) {
                    if constexpr (Capture)
                        (*records)[*p].shorthand = true;
                    if (take("=")) {
                        p->text = "bindingDefault";
                        auto assignment = node(K::Assign, "=");
                        assignment->add(node(K::Name, key));
                        assignment->add(expr(2));
                        p->add(std::move(assignment));
                    } else
                        p->add(node(K::Name, key));
                } else
                    fail("expected property value");
                finish(*p);
                obj->add(std::move(p));
                if (!take(",")) {
                    expect("}");
                    break;
                }
            }
            allowIn = outerIn;
            return obj;
        }
        if (t.kind != TokenKind::Word || reservedHere(t.spelling()))
            fail((grammar.quickJSCompatibility ? "unexpected token in expression: '" : "unexpected token '") +
                 t.copySpelling() + "'");
        if (asyncArrow && (tok().kind != TokenKind::Word || reservedHere(tok().spelling())))
            fail("expected identifier");
        // QuickJS treats unescaped async as the start of an async arrow
        // or a plain identifier. It leaves a bare following => unconsumed.
        return identifier(t, asyncArrow, allowArrow && (asyncArrow || !grammar.quickJSCompatibility ||
                                                       t.shortSpelling != spellingCode("async")));
    }
    void arguments(Node &n) {
        expect("(");
        bool outerIn = allowIn;
        allowIn = true;
        if (!at(")"))
            do {
                if (take("...")) {
                    auto spread = node(K::Spread);
                    if constexpr (Capture)
                        (*records)[*spread].start = tokens[pos - 1].begin;
                    spread->add(expr(2));
                    finish(*spread);
                    n.add(std::move(spread));
                } else
                    n.add(expr(2));
            } while (take(",") && !at(")"));
        if (grammar.quickJSCompatibility && !at(")"))
            fail("expecting ','");
        expect(")");
        allowIn = outerIn;
    }
    Tree suffix(Tree left, bool call) {
        size_t start = 0;
        if constexpr (Capture)
            start = (*records)[*left].start;
        bool chain = false;
        while (true) {
            const auto &next = tok();
            const auto op = next.shortSpelling;
            if (!next.templateStart && op != spellingCode("?.") && op != spellingCode("(") &&
                op != spellingCode(".") && op != spellingCode("["))
                break;
            bool optional = take("?.");
            if (optional && !call)
                fail(grammar.quickJSCompatibility ? "new keyword cannot be used with an optional chain" : "optional chain in constructor target", &tokens[pos - 1]);
            chain |= optional;
            if (tok().templateStart) {
                if (chain)
                    fail("tagged template after optional chain");
                auto tagged = node(K::TaggedTemplate);
                tagged->add(std::move(left));
                tagged->add(templateLiteral(true));
                finish(*tagged->children[1]);
                left = std::move(tagged);
            } else if (call && at("(")) {
                auto m = node(K::Call);
                m->optional = optional;
                m->add(std::move(left));
                arguments(*m);
                if (m->isDirectEvalCall())
                    m->containsDirectEval = true;
                left = std::move(m);
            } else if (optional || at(".") || at("[")) {
                auto m = node(K::Member);
                m->optional = optional;
                m->add(std::move(left));
                if (take("[")) {
                    m->computedMember = true;
                    m->add(expressionWithIn());
                    expect("]");
                } else {
                    if (!optional)
                        expect(".");
                    if (tok().kind == TokenKind::PrivateName) {
                        m->add(node(K::PrivateName, tok().copySpelling()));
                        ++pos;
                    } else
                        m->add(node(K::String, name(true)));
                    if constexpr (Capture)
                        locate(*m->children[1], tokens[pos - 1].begin);
                }
                left = std::move(m);
            } else
                break;
            locate(*left, start);
        }
        if (chain) {
            auto grouped = node(K::OptionalChain);
            grouped->add(std::move(left));
            locate(*grouped, start);
            return grouped;
        }
        return left;
    }
    Tree newExpression() {
        if constexpr (Capture) {
            const auto start = begin();
            auto result = newExpressionImpl();
            locate(*result, start);
            return result;
        }
        return newExpressionImpl();
    }
    Tree newExpressionImpl() {
        Guard guard(*this);
        expect("new");
        if (take(".")) {
            expect("target");
            return node(K::NewTarget);
        }
        auto callee = at("new") ? newExpression() : primary();
        if (callee->kind == K::ImportCall && !callee->parenthesized)
            fail("import call is not a constructor");
        callee = suffix(std::move(callee), false);
        auto construct = node(K::Construct);
        construct->add(std::move(callee));
        if (at("("))
            arguments(*construct);
        return construct;
    }
    void checkUpdate(const Node &operand) {
        if (grammar.quickJSCompatibility && operand.kind != K::Name && operand.kind != K::Member)
            fail("invalid increment/decrement operand");
    }
    Tree prefix(PrimaryGoal goal = PrimaryGoal::Operand) {
        if constexpr (Capture) {
            const auto start = begin();
            auto result = prefixImpl(goal);
            locate(*result, start);
            return result;
        }
        return prefixImpl(goal);
    }
    Tree prefixImpl(PrimaryGoal goal = PrimaryGoal::Operand) {
        Guard guard(*this);
        if (context.async && take("await")) {
            if (context.parameters)
                fail("await in parameter initializer");
            auto n = node(K::Await);
            n->add(prefix());
            return n;
        }
        const auto &token = tok();
        if (unaryPrefix(token.shortSpelling)) {
            auto op = token.copySpelling();
            auto n = nodeAt(token, op == "++" || op == "--" ? K::Update : K::Unary, op);
            ++pos;
            n->add(prefix());
            if (n->kind == K::Update)
                checkUpdate(*n->children[0]);
            else if (grammar.quickJSCompatibility && context.strict && op == "delete" &&
                     n->children[0]->kind == K::Name)
                fail("cannot delete a direct reference in strict mode");
            return n;
        }
        auto e = token.shortSpelling == spellingCode("new") ? newExpression() : primary(goal);
        if (e->arrow && !e->parenthesized)
            return e;
        e = suffix(std::move(e), true);
        const auto &postfix = tok();
        if (!postfix.newline && (postfix.shortSpelling == spellingCode("++") ||
                                 postfix.shortSpelling == spellingCode("--"))) {
            checkUpdate(*e);
            auto n = node(K::Update, postfix.copySpelling());
            ++pos;
            n->postfix = true;
            n->add(std::move(e));
            return n;
        }
        return e;
    }
    Tree expressionWithIn() {
        EnableFlag in(allowIn);
        return expr();
    }
    Tree expr(int minimum = 1) {
        Guard guard(*this);
        const auto start = begin();
        if (context.generator && at("yield")) {
            if (minimum > 2 || context.parameters)
                fail("invalid yield expression");
            ++pos;
            auto n = node(K::Yield);
            if (!tok().newline && take("*")) {
                n->text = "*";
                n->add(expr(2));
            } else if (!tok().newline && !at(";") && !at("}") && !at(")") && !at("]") && !at(",") &&
                       !at(":") && tok().kind != TokenKind::End &&
                       tok().kind != TokenKind::TemplateMiddle && tok().kind != TokenKind::TemplateTail)
                n->add(expr(2));
            locate(*n, start);
            if (minimum > 1 || !take(","))
                return n;
            auto seq = node(K::Sequence);
            seq->add(std::move(n));
            seq->add(expr());
            locate(*seq, start);
            return seq;
        }
        // An arrow starts an AssignmentExpression. Unary operands and
        // tighter binary operands must parse their own primary first.
        auto left = prefix(minimum <= 2 ? PrimaryGoal::Assignment : PrimaryGoal::Operand);
        if (left->kind == K::PrivateName && (minimum > precedence("in") || !allowIn))
            fail("invalid private name operand");
        for (;;) {
            const auto &token = tok();
            if (token.escaped || (token.kind != TokenKind::Punct && token.kind != TokenKind::Word))
                break;
            const int p = precedence(token.spelling());
            if (p < minimum || (!allowIn && token.spelling() == "in"))
                break;
            if (left->arrow && !left->parenthesized && p != 1)
                break;
            auto op = token.copySpelling();
            if (op == "**" && !left->parenthesized && (left->kind == K::Unary || left->kind == K::Await))
                fail("unparenthesized unary expression before exponentiation");
            auto n = nodeAt(token, p == 1   ? K::Sequence
                                   : p == 2 ? K::Assign
                                   : p == 3 ? K::Conditional
                                            : K::Binary,
                            op);
            ++pos;
            n->add(std::move(left));
            if (p == 3) {
                bool previous = allowIn;
                allowIn = true;
                n->add(expr(2));
                allowIn = previous;
                expect(":");
                n->add(expr(2));
            } else
                n->add(expr(p + (p == 2 || op == "**" ? 0 : 1)));
            if (p == 4 || p == 5) {
                auto conflicts = [&](const Node &operand) {
                    if (operand.parenthesized || operand.kind != K::Binary)
                        return false;
                    if (op == "??")
                        return operand.text == "||" || operand.text == "&&";
                    return operand.text == "??";
                };
                const bool leftConflict = conflicts(*n->children[0]);
                if (leftConflict || conflicts(*n->children[1]))
                    failAt(leftConflict ? *n : *n->children[1],
                           grammar.quickJSCompatibility ? "expecting ';'" : "nullish coalescing requires grouping with && or ||");
            }
            locate(*n, start);
            left = std::move(n);
        }
        return left;
    }
    bool lexicalLet() const {
        if (!at("let"))
            return false;
        const auto &next = tokens[pos + 1];
        if (next.kind == TokenKind::Punct)
            return next.spelling() == "[" || next.spelling() == "{";
        // Yield and await still select the declaration grammar. The binding
        // itself is rejected later when its context reserves the identifier.
        return next.kind == TokenKind::Word && !reserved(next.spelling());
    }
    ResourceKind resourceDeclaration(bool forHead = false) const {
        auto word = [&](size_t index, std::string_view expected) {
            const auto &token = tokens[index];
            return token.kind == TokenKind::Word && !token.escaped && token.spelling() == expected;
        };
        size_t keyword = pos;
        if (context.async && at("await") && word(pos + 1, "using") && !tokens[pos + 1].newline)
            ++keyword;
        if (!word(keyword, "using"))
            return ResourceKind::None;
        const auto &binding = tokens[keyword + 1];
        if (binding.newline || binding.kind != TokenKind::Word || reserved(binding.spelling()))
            return ResourceKind::None;
        if (forHead && keyword == pos && word(keyword + 1, "of")) {
            const auto &afterBinding = tokens[keyword + 2];
            if (afterBinding.kind != TokenKind::Punct || afterBinding.spelling() != "=")
                return ResourceKind::None;
        }
        return keyword == pos ? ResourceKind::Sync : ResourceKind::Async;
    }
    using StatementVisitor = std::function<void(const Node &)>;
    Tree declaration(ResourceKind resource = ResourceKind::None, const StatementVisitor *visit = nullptr) {
        if constexpr (Capture) {
            const auto start = begin();
            auto result = declarationImpl(resource, visit);
            locate(*result, start);
            return result;
        }
        return declarationImpl(resource, visit);
    }
    Tree declarationImpl(ResourceKind resource = ResourceKind::None, const StatementVisitor *visit = nullptr) {
        auto n = node(at("let") ? K::Let : (at("const") || resource != ResourceKind::None) ? K::Const : K::Var);
        n->resource = resource;
        if (resource == ResourceKind::Async)
            ++pos;
        ++pos;
        do {
            // Only the streamed top-level parser supplies a visitor. It can release
            // each batch because no surrounding syntax nodes use this arena.
            if (visit && n->children.size() == 64) {
                if (n->height >= 512)
                    throw std::length_error("expression nesting limit");
                (*visit)(*n);
                const auto kind = n->kind;
                n.reset();
                storage.release();
                n = node(kind);
                n->resource = resource;
                n->continuedDeclaration = true;
            }
            auto item = node(K::Binding);
            if constexpr (Capture)
                (*records)[*item].id = range(tok());
            if (resource == ResourceKind::None && (at("[") || at("{"))) {
                try {
                    item->setPattern(primary(PrimaryGoal::Binding));
                } catch (const SyntaxError &) {
                    if (!interactive && grammar.quickJSCompatibility &&
                        (tokens.atBufferedEnd(pos) || tokens.bufferedPunctuation(pos, "}")))
                        failAt(*item, grammar.quickJSCompatibility ? "variable name expected" : "expected a binding pattern");
                    throw;
                }
            } else
                item->text = storage.copyText(name());
            if (take("="))
                item->add(expr(2));
            else if (allowIn || (!at("of") && !at("in"))) {
                if (n->kind == K::Const)
                    fail(grammar.quickJSCompatibility ? "missing initializer for const variable" : "const requires initializer");
                if (item->details().pattern)
                    fail("destructuring declaration requires initializer");
            }
            finish(*item);
            n->add(std::move(item));
        } while (take(","));
        return n;
    }
    Tree statement(StatementSite site = StatementSite::Nested, const StatementVisitor *visit = nullptr) {
        if constexpr (Capture) {
            const auto start = begin();
            auto result = statementImpl(site, visit);
            locate(*result, start);
            return result;
        }
        return statementImpl(site, visit);
    }
    Tree statementImpl(StatementSite site = StatementSite::Nested, const StatementVisitor *visit = nullptr) {
        Guard guard(*this);
        bool declarationAllowed = site == StatementSite::List || site == StatementSite::ScriptList ||
                                  site == StatementSite::ModuleList || site == StatementSite::SwitchList;
        if (tok().kind == TokenKind::End)
            fail(grammar.quickJSCompatibility ? "unexpected token in expression: ''" : "unexpected end of input");
        if (tok().kind == TokenKind::Word && !reservedHere(tok().spelling()) && tokens[pos + 1].spelling() == ":" &&
            tokens[pos + 1].kind == TokenKind::Punct) {
            Range labelSpan{};
            if constexpr (Capture)
                labelSpan = range(tok());
            auto label = name();
            expect(":");
            auto n = statement(declarationAllowed || site == StatementSite::ListLabel
                                   ? StatementSite::ListLabel
                                   : StatementSite::Nested);
            wrap(*n, labelSpan.start, labelSpan);
            n->ensureDetails().labels.push_back(label);
            // A labelled string is not part of the Directive Prologue.
            if (n->kind == K::Expr)
                n->children[0]->directive = false;
            return n;
        }
        if (take(";"))
            return node(K::Empty);
        if (take("debugger")) {
            semi();
            return node(K::Empty);
        }
        if (at("{"))
            return block();
        if (take("class")) {
            if (!declarationAllowed)
                fail("class declaration requires a statement list");
            return declareClass(classDefinition(true));
        }
        if (at("function") || asyncFunction()) {
            if (!declarationAllowed &&
                ((site != StatementSite::IfArm && site != StatementSite::ListLabel) ||
                 asyncFunction() || tokens[pos + 1].spelling() == "*"))
                fail("function declaration requires a statement list");
            return functionLiteral(true);
        }
        const auto resource = resourceDeclaration();
        if (resource != ResourceKind::None || lexicalLet() || at("const") || at("var")) {
            if (resource != ResourceKind::None && site != StatementSite::List && site != StatementSite::ModuleList)
                fail("resource declarations require a block, function body, or module statement list");
            if (!declarationAllowed && at("let") && tokens[pos + 1].newline &&
                (tokens[pos + 1].spelling() == "{" || tokens[pos + 1].kind == TokenKind::Word)) {
                ++pos;
                auto n = node(K::Expr);
                n->add(node(K::Name, "let"));
                return n;
            }
            if (!declarationAllowed && !at("var"))
                fail("lexical declaration requires a statement list");
            auto n = declaration(resource, visit);
            semi();
            return n;
        }
        if (take("return")) {
            auto n = nodeAt(tokens[pos - 1], K::Return);
            if (!at(";") && !at("}") && !tok().newline && tok().kind != TokenKind::End)
                n->add(expr());
            semi();
            return n;
        }
        if (take("throw")) {
            if (tok().newline)
                fail(grammar.quickJSCompatibility ? "line terminator not allowed after throw" : "newline after throw");
            auto n = node(K::Throw);
            n->add(expr());
            semi();
            return n;
        }
        if (take("try")) {
            auto n = node(K::Try);
            n->add(block());
            bool caught = take("catch");
            if (caught) {
                if constexpr (Capture)
                    (*records)[*n].bodyStart = tokens[pos - 1].begin;
                if (take("(")) {
                    if constexpr (Capture)
                        (*records)[*n].id = range(tok());
                    if (at("[") || at("{"))
                        n->setPattern(primary(PrimaryGoal::Binding));
                    else
                        n->text = storage.copyText(name());
                    expect(")");
                }
                n->add(block());
            } else
                n->add(node(K::Empty));
            if (take("finally"))
                n->add(block());
            else if (!caught)
                fail("expected catch or finally");
            return n;
        }
        if (at("break") || at("continue")) {
            auto n = node(at("break") ? K::Break : K::Continue);
            ++pos;
            if constexpr (Capture)
                (*records)[*n].id = range(tok());
            if (!tok().newline && tok().kind == TokenKind::Word && !reservedHere(tok().spelling()))
                n->text = storage.copyText(name());
            semi();
            return n;
        }
        if (at("with")) {
            if (grammar.quickJSCompatibility && context.strict)
                fail("invalid keyword: with");
            auto n = node(K::With);
            ++pos;
            expect("(");
            n->add(expr());
            expect(")");
            n->add(statement());
            return n;
        }
        if (at("if") || at("while")) {
            bool cond = at("if");
            ++pos;
            auto n = node(cond ? K::If : K::While);
            expect("(");
            n->add(expr());
            expect(")");
            auto arm = [&] {
                auto child = statement(cond ? StatementSite::IfArm : StatementSite::Nested);
                if (cond && child->kind == K::Function) {
                    if (!child->details().labels.empty())
                        fail("labelled function cannot be an if statement arm");
                    auto block = node(K::Block);
                    block->implicitIfBlock = true;
                    block->add(std::move(child));
                    return block;
                }
                return child;
            };
            n->add(arm());
            if (cond && take("else"))
                n->add(arm());
            return n;
        }
        if (take("do")) {
            auto n = node(K::Do);
            n->add(statement());
            expect("while");
            expect("(");
            n->add(expr());
            expect(")");
            take(";");
            return n;
        }
        if (take("switch")) {
            auto n = node(K::Switch);
            expect("(");
            n->add(expr());
            expect(")");
            expect("{");
            bool seen = false;
            while (!take("}")) {
                auto part = node(K::Case);
                if (take("default")) {
                    if (seen)
                        fail("duplicate default");
                    seen = true;
                    part->add(node(K::Empty));
                } else {
                    expect("case");
                    part->add(expr());
                }
                expect(":");
                while (!at("case") && !at("default") && !at("}"))
                    part->add(statement(StatementSite::SwitchList));
                finish(*part);
                n->add(std::move(part));
            }
            return n;
        }
        if (take("for")) {
            auto n = node(K::For);
            bool async = context.async && take("await");
            expect("(");
            const bool bareAsync = at("async") && [&] {
                const auto &next = tokens[pos + 1];
                return next.kind == TokenKind::Word && !next.escaped && next.spelling() == "of";
            }();
            bool previous = allowIn;
            allowIn = false;
            const auto resource = resourceDeclaration(true);
            if (at(";"))
                n->add(node(K::Empty));
            else if (resource != ResourceKind::None || lexicalLet() || at("var") || at("const"))
                n->add(declaration(resource));
            else
                n->add(expr());
            allowIn = previous;
            if (at("of") || at("in")) {
                n->kind = K::ForEach;
                if (grammar.quickJSCompatibility && tok().begin < UINT32_MAX) {
                    n->sourceOffset = uint32_t(tok().begin);
                    n->line = tok().line;
                }
                const bool of = at("of");
                if (resource != ResourceKind::None && !of)
                    fail("resource declaration in a for loop requires of");
                if (async && !of)
                    fail("expected of");
                if (!async && of && bareAsync)
                    fail("a bare async identifier cannot precede of");
                n->text = storage.copyText(async ? "await" : tok().spelling());
                ++pos;
                allowIn = true;
                n->add(expr(of ? 2 : 1));
                allowIn = previous;
                expect(")");
                n->add(statement());
                return n;
            }
            if (async)
                fail("expected of");
            expect(";");
            n->add(at(";") ? node(K::Empty) : expr());
            expect(";");
            n->add(at(")") ? node(K::Empty) : expr());
            expect(")");
            n->add(statement());
            return n;
        }
        auto n = node(K::Expr);
        n->add(expr());
        semi();
        return n;
    }

    std::string moduleString() {
        if (tok().kind != TokenKind::String || tok().templateStart)
            fail("expected a string literal");
        return tokens[pos++].copySpelling();
    }
    std::string moduleName() {
        if (tok().kind == TokenKind::Word)
            return name(true);
        auto result = moduleString();
        auto units = utf16(result);
        for (size_t i = 0; i < units.size(); ++i) {
            if (units[i] >= 0xd800 && units[i] <= 0xdbff && i + 1 < units.size() &&
                units[i + 1] >= 0xdc00 && units[i + 1] <= 0xdfff)
                ++i;
            else if (units[i] >= 0xd800 && units[i] <= 0xdfff)
                fail("unpaired surrogate in a module export name");
        }
        return result;
    }
    int moduleRequest(ModuleSyntax &module, ModulePhase phase = ModulePhase::Evaluation) {
        ModuleRequest request{moduleString(), {}, phase};
        if (take("with")) {
            if (phase == ModulePhase::Source)
                fail("source imports do not take import attributes");
            expect("{");
            while (!take("}")) {
                auto key = tok().kind == TokenKind::Word ? name(true) : moduleString();
                expect(":");
                request.attributes.emplace_back(std::move(key), moduleString());
                if (!take(",")) {
                    expect("}");
                    break;
                }
            }
            std::sort(request.attributes.begin(), request.attributes.end());
            for (size_t i = 1; i < request.attributes.size(); ++i)
                if (request.attributes[i - 1].first == request.attributes[i].first)
                    fail("duplicate import attribute");
        }
        semi();
        auto same = std::find(module.requests.begin(), module.requests.end(), request);
        if (same != module.requests.end())
            return int(same - module.requests.begin());
        module.requests.push_back(std::move(request));
        return int(module.requests.size() - 1);
    }
    void importDeclaration(ModuleSyntax &module) {
        if (tok().kind == TokenKind::String) {
            moduleRequest(module);
            return;
        }
        if (at("source") && tokens[pos + 1].kind == TokenKind::Word &&
            tokens[pos + 2].kind == TokenKind::Word && tokens[pos + 2].spelling() == "from") {
            ++pos;
            auto local = name();
            expect("from");
            auto request = moduleRequest(module, ModulePhase::Source);
            module.imports.push_back({request, {}, std::move(local), false});
            return;
        }
        if (at("defer") && tokens[pos + 1].spelling() == "*") {
            ++pos;
            expect("*");
            expect("as");
            auto local = name();
            expect("from");
            auto request = moduleRequest(module, ModulePhase::Deferred);
            module.imports.push_back({request, {}, std::move(local), true});
            return;
        }
        auto first = module.imports.size();
        bool additional = true;
        if (tok().kind == TokenKind::Word) {
            module.imports.push_back({-1, "default", name(), false});
            additional = take(",");
        }
        if (additional) {
            if (take("*")) {
                expect("as");
                module.imports.push_back({-1, {}, name(), true});
            } else {
                expect("{");
                while (!take("}")) {
                    const bool identifier = tok().kind == TokenKind::Word;
                    auto imported = moduleName();
                    std::string local;
                    if (take("as"))
                        local = name();
                    else {
                        if (!identifier || reservedHere(imported))
                            fail("expected a local import binding");
                        local = imported;
                    }
                    module.imports.push_back({-1, std::move(imported), std::move(local), false});
                    if (!take(",")) {
                        expect("}");
                        break;
                    }
                }
            }
        }
        expect("from");
        int request = moduleRequest(module);
        for (size_t i = first; i < module.imports.size(); ++i)
            module.imports[i].request = request;
    }
    void exportDeclaration(ModuleSyntax &module) {
        using Entry = ExportDeclaration;
        if (take("*")) {
            if (take("as")) {
                auto exported = moduleName();
                expect("from");
                module.exports.push_back({Entry::Kind::Namespace, std::move(exported), {}, moduleRequest(module)});
            } else {
                expect("from");
                module.exports.push_back({Entry::Kind::Star, {}, {}, moduleRequest(module)});
            }
            return;
        }
        if (take("{")) {
            size_t start = module.exports.size();
            bool stringTarget = false;
            while (!take("}")) {
                stringTarget |= tok().kind == TokenKind::String;
                auto target = moduleName();
                auto exported = take("as") ? moduleName() : target;
                module.exports.push_back({Entry::Kind::Local, std::move(exported), std::move(target)});
                if (!take(",")) {
                    expect("}");
                    break;
                }
            }
            if (take("from")) {
                int request = moduleRequest(module);
                for (size_t i = start; i < module.exports.size(); ++i) {
                    module.exports[i].kind = Entry::Kind::Indirect;
                    module.exports[i].request = request;
                }
            } else {
                if (stringTarget)
                    fail("a local export requires an identifier");
                semi();
            }
            return;
        }
        if (take("default")) {
            Tree declared;
            std::string local = "default";
            if (at("function") || asyncFunction()) {
                declared = functionLiteral(true, true);
                local = declared->text;
            } else if (take("class")) {
                auto cls = classDefinition(false);
                if (cls->text.empty())
                    cls->text = storage.copyText(local);
                else
                    local = cls->text;
                declared = declareClass(std::move(cls));
            } else {
                auto value = expr(2);
                semi();
                auto binding = node(K::Binding, local);
                binding->add(std::move(value));
                declared = node(K::Const);
                declared->add(std::move(binding));
            }
            module.exports.push_back({Entry::Kind::Local, "default", std::move(local)});
            module.tree.root->add(std::move(declared));
            return;
        }
        if (!at("var") && !lexicalLet() && !at("const") && !at("function") && !asyncFunction() && !at("class"))
            fail("expected an export declaration");
        auto declared = statement(StatementSite::List);
        declared->ensureDetails().exportedBindings = true;
        module.tree.root->add(std::move(declared));
    }

  public:
    Parser(std::string_view s, std::string_view path, SyntaxArena &storage,
           ParseOptions grammar = {}, bool module = false, bool interactive = false)
        : tokens(s, path, module, grammar.quickJSCompatibility), storage(storage), source(s), file(path),
          grammar(grammar), moduleGoal(module), interactive(interactive) {
        context.async = grammar.mode == ScriptMode::Async;
        context.strict = module || grammar.strict;
    }
    Tree recorded(ast::detail::Records &info, ast::detail::Goal goal) requires Capture {
        using Goal = ast::detail::Goal;
        records = &info;
        if (goal == Goal::Block)
            return block();
        if (goal != Goal::Script)
            return expr(goal == Goal::Assignment ? 2 : 1);
        auto root = script();
        (*records)[*root].start = 0;
        (*records)[*root].end = source.size();
        return root;
    }
    void readDeclaration(const DeclarationReader &consume) {
        Guard guard(*this);
        reader = &consume;
        functionLiteral(true);
        if (tok().kind != TokenKind::End)
            throw std::logic_error("invalid streamed declaration");
    }
    // Before seeing a declaration we need no earlier expression for binding
    // analysis. Keep the suffix from the first non-expression so block-level
    // declarations, including Annex B conflicts, are analyzed as a unit.
    void visitBlock(const StatementVisitor &visit) {
        Guard statementLevel(*this), blockLevel(*this);
        EnableFlag in(allowIn);
        const auto begin = tok().begin;
        const int line = tok().line;
        expect("{");
        while (!at("}")) {
            auto child = statement(StatementSite::List);
            if (child->height >= 511)
                throw std::length_error("expression nesting limit");
            if (child->kind != K::Expr || !child->details().labels.empty()) {
                if (!declarationPass)
                    fail("inconsistent expression block");
                auto block = makeNode(K::Block, line, {}, &storage);
                block->add(std::move(child));
                while (!take("}"))
                    appendStatement(*block);
                if (block->height >= 512)
                    throw std::length_error("expression nesting limit");
                visit(*block);
                block.reset();
                storage.release();
                return;
            }
            if (!declarationPass)
                visit(*child);
            child.reset();
            storage.release();
        }
        if (declarationPass) {
            // A block ends the Directive Prologue even if the first expression
            // inside is a string. Only large blocks merit replaying separately.
            Node block(K::Block, line);
            visit(block);
            if (tok().end - begin >= 4096)
                plan->expressionBlocks.push_back(begin);
        }
        ++pos;
    }
    void visitScript(StatementPass pass, const StatementVisitor &visit, ScriptPlan *scriptPlan = nullptr) {
        plan = scriptPlan;
        declarationPass = pass == StatementPass::Declarations;
        bool emptyBlock = false, prologue = grammar.quickJSCompatibility;
        while (tok().kind != TokenKind::End) {
            if (emptyBlock && at("{") && tokens[pos + 1].kind == TokenKind::Punct &&
                tokens[pos + 1].spelling() == "}") {
                pos += 2;
                continue;
            }
            if (plan && at("{") &&
                (declarationPass || std::binary_search(plan->expressionBlocks.begin(),
                                                       plan->expressionBlocks.end(), tok().begin))) {
                const auto open = pos;
                prologue = false;
                visitBlock(visit);
                emptyBlock = pos == open + 2;
                continue;
            }
            auto stmt = statement(StatementSite::ScriptList, &visit);
            observeDirective(*stmt, prologue);
            if (stmt->height >= 512)
                throw std::length_error("expression nesting limit");
            emptyBlock = stmt->kind == K::Block && stmt->children.empty();
            visit(*stmt);
            stmt.reset();
            storage.release();
        }
    }
    void module(ModuleSyntax &parsed) {
        context.async = true;
        parsed.tree.root = node(K::Script);
        while (tok().kind != TokenKind::End) {
            if (at("import") && !(tokens[pos + 1].kind == TokenKind::Punct &&
                                  (tokens[pos + 1].spelling() == "." || tokens[pos + 1].spelling() == "("))) {
                ++pos;
                importDeclaration(parsed);
            } else if (take("export")) {
                exportDeclaration(parsed);
            } else
                appendStatement(*parsed.tree.root, StatementSite::ModuleList);
        }
    }
    Tree script() {
        auto n = node(K::Script);
        bool prologue = grammar.quickJSCompatibility;
        while (tok().kind != TokenKind::End) {
            appendStatement(*n, StatementSite::ScriptList);
            observeDirective(*n->children.back(), prologue);
        }
        return n;
    }
    Tree standaloneFunction(bool declaration) {
        Guard guard(*this);
        auto fn = functionLiteral(declaration);
        if (tok().kind != TokenKind::End)
            fail("unexpected trailing function source");
        return fn;
    }
    Tree dynamicFunction(DynamicFunctionBoundaries boundaries) {
        expect("(");
        auto fn = functionLiteral(false, false, &boundaries);
        fn->parenthesized = true;
        expect(")");
        if (tok().kind != TokenKind::End)
            fail("unexpected trailing function source");
        return fn;
    }
};
} // namespace
} // namespace rockjs
