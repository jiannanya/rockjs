#include "compiler/collection_loop.hpp"
#include "compiler/counted_loop.hpp"
#include <cmath>

namespace rockjs {
namespace {
using K = Kind;
using Mask = std::optional<uint32_t>;

Mask indexMask(const Node &expression, std::string_view counter) {
    if (expression.kind == K::Name && expression.text == counter)
        return UINT32_MAX;
    if (expression.kind != K::Binary || expression.text != "&")
        return {};
    const auto &left = *expression.children[0], &right = *expression.children[1];
    if (left.kind != K::Name || left.text != counter || right.kind != K::Number)
        return {};
    auto mask = right.number();
    if (!(mask >= 0 && mask <= INT32_MAX) || mask != std::trunc(mask))
        return {};
    return uint32_t(mask);
}
} // namespace

std::optional<CollectionLoop> compileCollectionLoop(const Node &loop, const ResolveLocal &resolve) {
    using Action = CollectionLoop::Action;
    using Insert = CollectionLoop::Insert;
    using Key = CollectionLoop::Key;
    auto &test = *loop.children[1], &step = *loop.children[2];
    if (test.kind != K::Binary || (test.text != "<" && test.text != "<=") || step.kind != K::Update ||
        step.text != "++")
        return {};
    auto &counter = *test.children[0];
    auto isCounter = [&](const Node &n) { return n.kind == K::Name && n.text == counter.text; };
    if (counter.kind != K::Name || !isCounter(*step.children[0]))
        return {};
    auto *body = &detail::singleBlockStatement(*loop.children[3]);
    const Node *temporary = nullptr, *reset = nullptr;
    Mask temporaryMask;
    if (body->kind == K::Block && body->children.size() > 1) {
        size_t next = 0;
        const auto &first = *body->children[0];
        if (first.kind == K::Let || first.kind == K::Const) {
            if (first.children.size() != 1)
                return {};
            temporary = first.children[0].get();
            if (temporary->text.empty() || temporary->text == counter.text || temporary->children.size() != 1)
                return {};
            temporaryMask = indexMask(*temporary->children[0], counter.text);
            if (!temporaryMask)
                return {};
            ++next;
        }
        if (body->children.size() == next + 2) {
            reset = &detail::singleBlockStatement(*body->children[next]);
            ++next;
        }
        if (body->children.size() != next + 1)
            return {};
        body = &detail::singleBlockStatement(*body->children[next]);
    }
    auto maskOf = [&](const Node &expression) -> Mask {
        if (temporary && expression.kind == K::Name && expression.text == temporary->text)
            return temporaryMask;
        return indexMask(expression, counter.text);
    };
    auto resolveBody = [&](std::string_view name, bool write) -> std::optional<Location> {
        if (temporary && name == temporary->text)
            return {};
        return resolve(name, write);
    };
    CollectionLoop plan;
    const Node *call;
    const Node *total = nullptr;
    bool checkPresent = body->kind == K::If && body->children.size() == 2;
    if (checkPresent) {
        auto &test = *body->children[0];
        if (test.kind != K::Unary || test.text != "!")
            return {};
        call = test.children[0].get();
    } else if (body->kind == K::Expr) {
        call = body->children[0].get();
        if (call->kind == K::Assign && call->text == "+=" && call->children[0]->kind == K::Name) {
            total = call->children[0].get();
            call = call->children[1].get();
        }
    } else
        return {};
    if (call->kind != K::Call || call->optional || call->children.size() < 2)
        return {};
    auto &member = *call->children[0];
    if (member.kind != K::Member || member.optional || member.children[0]->kind != K::Name ||
        member.children[1]->kind != K::String)
        return {};
    auto &name = member.children[1]->text;
    if (total) {
        if ((name != "getOrInsert" && name != "getOrInsertComputed") || isCounter(*total) ||
            call->children.size() != 3)
            return {};
        auto accumulator = resolveBody(total->text, true);
        if (!accumulator)
            return {};
        plan.action = Action::SumInserted;
        plan.total = *accumulator;
    } else if (checkPresent && name == "has")
        plan.action = Action::CheckPresent;
    else if (!checkPresent && name == "set")
        plan.action = Action::Set;
    else if (!checkPresent && name == "add")
        plan.action = Action::Add;
    else if (!checkPresent && name == "delete")
        plan.action = Action::Delete;
    else
        return {};
    if ((reset || temporary) && !total)
        return {};
    if (plan.action == Action::Set) {
        if (call->children.size() != 3)
            return {};
        const auto &value = *call->children[2];
        if (!isCounter(value)) {
            if (value.kind != K::Binary || value.text != "+")
                return {};
            const auto &left = *value.children[0], &right = *value.children[1];
            const auto *addend = isCounter(left) ? &right : isCounter(right) ? &left : nullptr;
            if (!addend || isCounter(*addend))
                return {};
            if (addend->kind == K::Number) {
                plan.literalValueOffset = addend->number();
            } else if (addend->kind == K::Name) {
                auto location = resolveBody(addend->text, false);
                if (!location)
                    return {};
                plan.valueOffset = *location;
            } else
                return {};
        }
    } else if (!total && call->children.size() != 2)
        return {};
    auto index = resolve(counter.text, true);
    auto receiver = resolveBody(member.children[0]->text, reset != nullptr);
    if (!index || !receiver || isCounter(*member.children[0]))
        return {};
    plan.index = *index;
    plan.receiver = *receiver;
    plan.inclusive = test.text == "<=";
    auto &limit = *test.children[1];
    if (limit.kind == K::Number)
        plan.literalBound = limit.number();
    else if (limit.kind == K::Name && !isCounter(limit) && (!total || limit.text != total->text)) {
        auto bound = resolve(limit.text, false);
        if (!bound)
            return {};
        plan.bound = *bound;
    } else if (limit.kind == K::Member && !limit.optional && limit.children[0]->kind == K::Name &&
               limit.children[1]->kind == K::String && limit.children[1]->text == "length" &&
               !isCounter(*limit.children[0])) {
        auto bound = resolve(limit.children[0]->text, false);
        if (!bound)
            return {};
        plan.bound = *bound;
        plan.arrayLengthBound = true;
    } else
        return {};
    auto &key = *call->children[1];
    auto mask = maskOf(key);
    if (!mask) {
        if (key.children.size() != 2 || key.children[0]->kind != K::Name || isCounter(*key.children[0]))
            return {};
        mask = maskOf(*key.children[1]);
        if (!mask)
            return {};
        const auto &base = key.children[0]->text;
        if (key.kind == K::Member && !key.optional)
            plan.key = Key::Element;
        else if (key.kind == K::Call && !key.optional && base == "BigInt")
            plan.key = Key::BigInt;
        else if (key.kind == K::Call && !key.optional && base == "String")
            plan.key = Key::String;
        else
            return {};
        auto source = resolveBody(base, false);
        if (!source)
            return {};
        plan.source = *source;
    }
    plan.indexMask = *mask;
    if (reset) {
        if (reset->kind != K::If || reset->children.size() != 2)
            return {};
        const auto &condition = *reset->children[0];
        const auto &arm = detail::singleBlockStatement(*reset->children[1]);
        if (condition.kind != K::Unary || condition.text != "!" || maskOf(*condition.children[0]) != mask ||
            arm.kind != K::Expr)
            return {};
        const auto &set = *arm.children[0];
        if (set.kind != K::Assign || set.text != "=" || set.children[0]->kind != K::Name ||
            set.children[0]->text != member.children[0]->text)
            return {};
        const auto &constructor = *set.children[1];
        if (constructor.kind != K::Construct || constructor.children.size() != 1 ||
            constructor.children[0]->kind != K::Name)
            return {};
        auto binding = resolveBody(constructor.children[0]->text, false);
        if (!binding)
            return {};
        plan.resetConstructor = *binding;
    }
    if (total) {
        const auto &insert = *call->children[2];
        if (name == "getOrInsertComputed") {
            if (insert.kind != K::Name)
                return {};
            auto callback = resolveBody(insert.text, false);
            if (!callback)
                return {};
            plan.insert = Insert::Callback;
            plan.callback = *callback;
        } else if (insert.kind == K::Number)
            plan.insertValue = insert.number();
        else if (plan.key == Key::Index && maskOf(insert) == mask)
            plan.insert = Insert::Key;
        else
            return {};
    }
    return plan;
}
} // namespace rockjs
