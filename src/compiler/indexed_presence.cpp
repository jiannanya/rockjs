#include "compiler/indexed_presence.hpp"
#include "compiler/counted_loop.hpp"
#include <bit>
#include <cmath>

namespace rockjs {
namespace {
using K = Kind;

bool named(const Node &node, std::string_view name) {
    return node.kind == K::Name && node.text == name;
}

std::optional<uint32_t> keyPeriod(const Node &key, std::string_view index) {
    if (named(key, index))
        return 0;
    if (key.kind != K::Binary || (key.text != "&" && key.text != "%") ||
        !named(*key.children[0], index) || key.children[1]->kind != K::Number)
        return {};
    const auto amount = key.children[1]->number();
    if (!(amount >= 0 && amount <= INT32_MAX) || amount != std::trunc(amount))
        return {};
    const auto period = uint32_t(amount) + unsigned(key.text == "&");
    if (!period || (key.text == "&" && !std::has_single_bit(period)))
        return {};
    return period;
}

enum class QueryKind { In, Static, Prototype };

struct Query {
    const Node &receiver, &key;
    QueryKind kind;
};

const Node *propertyBase(const Node &method, std::string_view name) {
    if (method.kind != K::Member || method.optional)
        return nullptr;
    const auto &property = *method.children[1];
    return property.kind == K::String && property.text == name ? method.children[0].get() : nullptr;
}

const Node *keyArray(const Node &expression, std::string_view index) {
    if (expression.kind != K::Member || expression.optional || expression.children[0]->kind != K::Name)
        return nullptr;
    const auto &key = *expression.children[1];
    if (key.kind != K::Binary || key.text != "%" || !named(*key.children[0], index))
        return nullptr;
    const auto &array = *expression.children[0];
    const auto *lengthBase = propertyBase(*key.children[1], "length");
    return lengthBase && named(*lengthBase, array.text) ? &array : nullptr;
}

std::optional<Query> presenceQuery(const Node &test) {
    if (test.kind == K::Binary && test.text == "in")
        return Query{*test.children[1], *test.children[0], QueryKind::In};
    if (test.kind != K::Call || test.optional || test.children.size() != 3)
        return {};
    const auto &method = *test.children[0];
    const auto *object = propertyBase(method, "hasOwn");
    if (object && named(*object, "Object"))
        return Query{*test.children[1], *test.children[2], QueryKind::Static};

    const auto *predicate = propertyBase(method, "call");
    const auto *prototype = predicate ? propertyBase(*predicate, "hasOwnProperty") : nullptr;
    object = prototype ? propertyBase(*prototype, "prototype") : nullptr;
    if (object && named(*object, "Object"))
        return Query{*test.children[1], *test.children[2], QueryKind::Prototype};
    return {};
}

const Node *countedName(const Node &statement) {
    const auto &branch = detail::singleBlockStatement(statement);
    if (branch.kind != K::Expr)
        return nullptr;
    const auto &increment = *branch.children[0];
    return increment.kind == K::Update && increment.text == "++" &&
                   increment.children[0]->kind == K::Name
               ? increment.children[0].get() : nullptr;
}
} // namespace

std::optional<IndexedPresence> compileIndexedPresence(const Node &loop, const ResolveLocal &resolve) {
    const auto &condition = *loop.children[1], &advance = *loop.children[2], &body = *loop.children[3];
    if (condition.kind != K::Binary || (condition.text != "<" && condition.text != "<=") ||
        condition.children[0]->kind != K::Name || advance.kind != K::Update || advance.text != "++")
        return {};
    const auto &index = condition.children[0]->text;
    if (!named(*advance.children[0], index))
        return {};
    const auto position = resolve(index, true);
    if (!position)
        return {};

    std::optional<uint32_t> aliasPeriod;
    std::optional<Location> keys;
    std::string_view alias;
    size_t first = 0;
    const bool block = body.kind == K::Block;
    const auto statements = block ? body.children.size() : 1;
    if (block && statements > 1) {
        const auto &initial = *body.children[0];
        if (initial.kind == K::Let || initial.kind == K::Const) {
            if (initial.children.size() != 1)
                return {};
            const auto &binding = *initial.children[0];
            if (binding.text.empty() || binding.text == index || binding.children.size() != 1)
                return {};
            aliasPeriod = keyPeriod(*binding.children[0], index);
            if (!aliasPeriod) {
                const auto *array = keyArray(*binding.children[0], index);
                if (!array || array->text == binding.text)
                    return {};
                keys = resolve(array->text, false);
                if (!keys)
                    return {};
            }
            alias = binding.text;
            first = 1;
        }
    }

    IndexedPresence plan{.index = *position, .receiver = {-1, -1}, .total = {-1, -1}, .limit = {-1, -1},
                         .keys = keys.value_or(Location{-1, -1}), .ownQuery = {}, .inclusive = condition.text == "<="};
    std::string_view receiver, total;
    for (size_t i = first; i < statements; ++i) {
        const auto &branch = detail::singleBlockStatement(block ? *body.children[i] : body);
        if (branch.kind != K::If || branch.children.size() != 2)
            return {};
        const auto query = presenceQuery(*branch.children[0]);
        const auto *sum = countedName(*branch.children[1]);
        if (!query || !sum || query->receiver.kind != K::Name || query->receiver.text == alias ||
            sum->text == alias)
            return {};
        const bool usesAlias = !alias.empty() && named(query->key, alias);
        auto period = usesAlias ? aliasPeriod : keyPeriod(query->key, index);
        if (keys) {
            if (!usesAlias)
                return {};
            period = 0;
        }
        if (!period)
            return {};
        if (i == first) {
            receiver = query->receiver.text;
            total = sum->text;
            plan.period = *period;
        } else if (receiver != query->receiver.text || total != sum->text || plan.period != *period) {
            return {};
        }
        if (query->kind == QueryKind::In) {
            ++plan.inheritedQueries;
        } else {
            if (!plan.ownQuery) {
                if (alias == "Object")
                    return {};
                const auto factory = resolve("Object", false);
                if (!factory)
                    return {};
                plan.ownQuery.emplace(IndexedPresence::OwnQueries{*factory});
            }
            plan.ownQuery->staticMethod |= query->kind == QueryKind::Static;
            plan.ownQuery->prototypeMethod |= query->kind == QueryKind::Prototype;
        }
        ++plan.queries;
    }

    if (!plan.queries || total == index || receiver == index || total == receiver)
        return {};
    const auto source = resolve(std::string(receiver), false), sum = resolve(std::string(total), true);
    if (!source || !sum)
        return {};
    plan.receiver = *source;
    plan.total = *sum;
    const auto &end = *condition.children[1];
    if (end.kind == K::Number) {
        plan.fixedLimit = end.number();
    } else if (end.kind == K::Name) {
        const auto bound = resolve(end.text, false);
        if (!bound)
            return {};
        plan.limit = *bound;
    } else {
        return {};
    }
    return plan;
}
} // namespace rockjs
