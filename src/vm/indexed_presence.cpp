#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>

namespace rockjs {
namespace {
Object *nativeMethod(Object *receiver, const std::string &name, Native expected) {
    const auto *property = receiver->findProperty(name);
    if (!property || property->isAccessor() || !property->data().is(Tag::Object))
        return nullptr;
    auto *function = property->data().object();
    return function->flavor == Flavor::Native && function->functionIndex() == int(expected) ? function : nullptr;
}

bool noAdditionalStringIndices(const Object *object, uint64_t length, bool inherited) {
    for (auto *current = object; current; current = inherited ? current->prototype : nullptr) {
        if (current->indexedFields || current->indexed() || current->flavor == Flavor::Proxy ||
            current->flavor == Flavor::ModuleNamespace)
            return false;
        if (current->stringBox() && current->primitiveValue().stringCell()->length > length)
            return false;
    }
    return true;
}
} // namespace

bool Machine::runIndexedPresence(const IndexedPresence &plan, Env *env) {
    auto *index = loopBinding(env, plan.index, true);
    auto *total = loopBinding(env, plan.total, true);
    const auto *source = loopBinding(env, plan.receiver);
    const auto fixedLimit = Value::number(plan.fixedLimit, heap);
    const auto *bound = plan.limit.slot < 0 ? &fixedLimit : loopBinding(env, plan.limit);
    if (!index || !total || !source || !bound || index == total || bound == index || bound == total ||
        !index->is(Tag::Number) || !total->is(Tag::Number) || !bound->is(Tag::Number) || !source->is(Tag::Object))
        return false;

    const auto begin = index->asNumber(), limit = bound->asNumber(), initial = total->asNumber();
    const auto end = plan.inclusive ? std::floor(limit) + 1 : std::ceil(limit);
    if (!(begin >= 0 && end - begin >= 8 && end <= UINT32_MAX) || std::trunc(begin) != begin ||
        !(std::abs(initial) <= 0x1p52) || std::trunc(initial) != initial)
        return false;

    auto *receiver = source->object();
    if (plan.ownQuery) {
        if (hasNativeStackLimit() || frames.size() >= stackProbeDepth || protectedDepth >= int(stackProbeDepth))
            return false;
        const auto *object = loopBinding(env, plan.ownQuery->factory);
        if (!object || !object->is(Tag::Object) || object->object()->flavor != Flavor::Native ||
            object->object()->functionIndex() != int(Native::Object) || !usesCurrentRealm(object->object()))
            return false;
        if (plan.ownQuery->staticMethod && !nativeMethod(object->object(), "hasOwn", Native::HasOwnStatic))
            return false;
        if (plan.ownQuery->prototypeMethod) {
            const auto *prototype = object->object()->findProperty("prototype");
            if (!prototype || prototype->isAccessor() || !prototype->data().is(Tag::Object) ||
                prototype->data().object() != objectProto)
                return false;
            // A writable own property can replace Function.prototype.call.
            auto *predicate = nativeMethod(objectProto, "hasOwnProperty", Native::HasOwn);
            if (!predicate)
                return false;
            if (predicate->hasNamedProperty("call")) {
                if (!nativeMethod(predicate, "call", Native::Call))
                    return false;
            } else if (predicate->prototype != functionProto || !nativeMethod(functionProto, "call", Native::Call)) {
                return false;
            }
        }
    }
    const auto first = uint64_t(begin), past = uint64_t(end);
    uint64_t hits = 0;
    if (plan.keys.slot >= 0) {
        const auto *keys = loopBinding(env, plan.keys);
        if (!keys || !keys->is(Tag::Object) || keys->object()->flavor != Flavor::Array)
            return false;
        auto *array = keys->object();
        const uint32_t count = array->length;
        if (!count || count > 64 || count > array->elements.size() || past - first < 4 * count)
            return false;
        for (uint32_t slot = 0; slot < count; ++slot) {
            const auto value = array->elements[slot];
            if (!value.is(Tag::String) && !value.is(Tag::Symbol))
                return false;
        }
        for (auto *current = receiver; current;
             current = plan.inheritedQueries ? current->prototype : nullptr) {
            if (current->flavor == Flavor::Proxy || current->flavor == Flavor::ModuleNamespace ||
                payloadIf<ViewObject>(current))
                return false;
        }
        for (uint32_t slot = 0; slot < count; ++slot) {
            const auto key = propertyKey(array->elements[slot]);
            uint64_t matches = 0;
            if (hasOrdinaryOwnProperty(receiver, key))
                matches = plan.queries;
            else if (plan.inheritedQueries && receiver->prototype && has(receiver->prototype, key))
                matches = plan.inheritedQueries;
            // Number of occurrences of this position in each exclusive prefix.
            const auto before = [&](uint64_t length) { return length / count + (length % count > slot); };
            hits += matches * (before(past) - before(first));
        }
    } else {
        uint64_t length;
        if (const auto *view = payloadIf<ViewObject>(receiver)) {
            // A shared growable buffer can change length concurrently.
            if (payload<BufferObject>(view->buffer).shared())
                return false;
            length = view->length();
        } else if (receiver->stringBox()) {
            length = receiver->primitiveValue().stringCell()->length;
            auto keyBound = uint64_t(end);
            if (plan.period)
                keyBound = std::min(keyBound, uint64_t(plan.period));
            // Own string indices always win. Outside that range ordinary numeric
            // properties and inherited proxy traps may affect the query.
            if (keyBound > length && !noAdditionalStringIndices(receiver, length, plan.inheritedQueries != 0))
                return false;
        } else {
            return false;
        }

        const auto presentBefore = [&](uint64_t n) {
            if (!plan.period)
                return std::min(n, length);
            const auto hitsPerPeriod = std::min(uint64_t(plan.period), length);
            return (n / plan.period) * hitsPerPeriod + std::min(n % plan.period, hitsPerPeriod);
        };
        hits = (presentBefore(past) - presentBefore(first)) * plan.queries;
    }
    // For this range, repeated ++ has the same result as one addition.
    if (hits > uint64_t(0x1p52))
        return false;
    if (hits)
        *total = Value::number(initial + double(hits), heap);
    *index = Value::constant(end);
    if (stats)
        stats->indexedSteps += uint64_t(end - begin) * plan.queries;
    return true;
}
} // namespace rockjs
