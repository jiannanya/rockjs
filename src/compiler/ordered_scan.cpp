#include "compiler/bytecode.hpp"

namespace rockjs {
namespace {
using K = Kind;

const Node *assignment(const Node &statement) {
    if (statement.kind != K::Expr)
        return nullptr;
    const auto *expression = statement.children[0].get();
    return expression->kind == K::Assign && expression->text == "=" && expression->children[0]->kind == K::Name
               ? expression : nullptr;
}

const Node *breakTest(const Node &statement) {
    if (statement.kind != K::If || statement.children.size() != 2)
        return nullptr;
    const auto *body = statement.children[1].get();
    if (body->kind == K::Block && body->children.size() == 1)
        body = body->children[0].get();
    return body->kind == K::Break && body->text.empty() ? statement.children[0].get() : nullptr;
}

bool name(const Node &value, std::string_view expected) {
    return value.kind == K::Name && value.text == expected;
}

bool isUndefined(const Node &value) {
    return value.kind == K::Unary && value.text == "void" && value.children[0]->kind == K::Number;
}

std::optional<Operator> stopOperator(const Node &test, std::string_view previous, std::string_view current) {
    if (test.kind != K::Binary)
        return {};
    const auto &left = *test.children[0], &right = *test.children[1];
    const bool flipped = name(left, current) && name(right, previous);
    if (!flipped && !(name(left, previous) && name(right, current)))
        return {};
    if (test.text == ">")
        return flipped ? Operator::Lt : Operator::Gt;
    if (test.text == "<")
        return flipped ? Operator::Gt : Operator::Lt;
    if (test.text == ">=")
        return flipped ? Operator::Le : Operator::Ge;
    if (test.text == "<=")
        return flipped ? Operator::Ge : Operator::Le;
    return {};
}
} // namespace

std::optional<OrderedScan> compileOrderedScan(const Node &loop, const ResolveLocal &resolve) {
    if (loop.kind != K::For)
        return {};
    const auto &test = *loop.children[1], &advance = *loop.children[2], &body = *loop.children[3];
    if (test.kind != K::Binary || (test.text != "<" && test.text != "<=") || test.children[0]->kind != K::Name ||
        advance.kind != K::Update || advance.text != "++" || !name(*advance.children[0], test.children[0]->text) ||
        body.kind != K::Block || (body.children.size() != 3 && body.children.size() != 4))
        return {};

    const auto *read = assignment(*body.children.front()), *remember = assignment(*body.children.back());
    if (!read || !remember)
        return {};
    const auto &index = test.children[0]->text, &current = read->children[0]->text,
               &previous = remember->children[0]->text;
    const auto &access = *read->children[1], &bound = *test.children[1];
    if (access.kind != K::Member || access.children[0]->kind != K::Name || !name(*access.children[1], index) ||
        !name(*remember->children[1], current))
        return {};
    const bool sentinel = body.children.size() == 4;
    if (sentinel) {
        const auto *check = breakTest(*body.children[1]);
        if (!check || check->kind != K::Binary || check->text != "===" ||
            !((name(*check->children[0], current) && isUndefined(*check->children[1])) ||
              (isUndefined(*check->children[0]) && name(*check->children[1], current))))
            return {};
    }
    const auto *comparison = breakTest(*body.children[body.children.size() - 2]);
    const auto stop = comparison ? stopOperator(*comparison, previous, current) : std::nullopt;
    if (!stop)
        return {};

    const auto position = resolve(index, true), input = resolve(access.children[0]->text, false),
               item = resolve(current, true), last = resolve(previous, true);
    if (!position || !input || !item || !last)
        return {};
    Location limit{-1, -1};
    double fixed = 0;
    if (bound.kind == K::Number) {
        fixed = bound.number();
    } else if (bound.kind == K::Name) {
        const auto binding = resolve(bound.text, false);
        if (!binding)
            return {};
        limit = *binding;
    } else
        return {};
    return OrderedScan{*position, limit, *input, *item, *last, fixed, *stop, test.text == "<=", sentinel};
}
} // namespace rockjs
