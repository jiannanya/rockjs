#include "compiler/numeric_leaf.hpp"
#include "runtime/collection.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <cmath>

namespace rockjs {
bool Machine::runCollectionLoop(const CollectionLoop &plan, Env *env) {
    using Action = CollectionLoop::Action;
    using Insert = CollectionLoop::Insert;
    using Key = CollectionLoop::Key;
    if (frames.size() > 256 || protectedDepth > 256)
        return false;
    auto *index = loopBinding(env, plan.index, true);
    auto *receiver = loopBinding(env, plan.receiver, plan.resetConstructor.slot >= 0);
    if (!index || !index->is(Tag::Number) || !receiver || !receiver->is(Tag::Object))
        return false;
    auto *o = receiver->object();
    if (o->flavor != Flavor::Collection || !payloadIf<CollectionObject>(o))
        return false;
    auto *data = &payload<CollectionObject>(o);
    const bool sums = plan.action == Action::SumInserted;
    if ((plan.action == Action::Add && !data->set) || ((plan.action == Action::Set || sums) && data->set))
        return false;
    auto *limit = plan.bound.slot >= 0 ? loopBinding(env, plan.bound) : nullptr;
    double end = plan.literalBound;
    if (plan.bound.slot >= 0) {
        if (!limit)
            return false;
        if (plan.arrayLengthBound) {
            if (!limit->is(Tag::Object) || limit->object()->flavor != Flavor::Array)
                return false;
            end = limit->object()->length;
        } else {
            if (!limit->is(Tag::Number))
                return false;
            end = limit->asNumber();
        }
    }
    end = plan.inclusive ? std::floor(end) + 1 : std::ceil(end);
    double start = index->asNumber();
    const bool boundedKeys = plan.indexMask < 65536 && (plan.key == Key::Index || plan.key == Key::Element);
    if (!(start >= 0 && end <= UINT32_MAX && end - start >= 4) ||
        (end - start > 65536 && !boundedKeys) ||
        std::trunc(start) != start || std::signbit(start))
        return false;
    const bool callback = plan.insert == Insert::Callback;
    const char *name = sums                             ? (callback ? "getOrInsertComputed" : "getOrInsert")
                       : plan.action == Action::Set    ? "set"
                       : plan.action == Action::Add    ? "add"
                       : plan.action == Action::Delete ? "delete"
                                                       : "has";
    auto mapMethod = data->weak ? (callback ? Native::WeakMapGetOrInsertComputed : Native::WeakMapGetOrInsert)
                                : (callback ? Native::MapGetOrInsertComputed : Native::MapGetOrInsert);
    Native native = sums                                  ? mapMethod
                    : plan.action == Action::Delete       ? Native::CollectionDelete
                    : plan.action == Action::CheckPresent ? Native::CollectionHas
                                                          : Native::CollectionPut;
    // Accessors, shadowed methods, and borrowed methods with the wrong brand use ordinary bytecode.
    auto usesMethod = [&](Object *object) {
        Value fn;
        for (auto *p = object; p; p = p->prototype) {
            if (p->flavor == Flavor::Proxy)
                return false;
            if (p->shape()) {
                if (const auto *v = p->readShapedField(name)) {
                    fn = *v;
                    break;
                }
            } else if (auto *prop = p->findProperty(name)) {
                if (prop->isAccessor())
                    return false;
                fn = prop->data();
                break;
            }
        }
        return fn.is(Tag::Object) && fn.object()->flavor == Flavor::Native &&
               fn.object()->functionIndex() == int(native) &&
               (sums || fn.object()->collectionBrand == 2 * int(data->weak) + int(data->set));
    };
    if (!usesMethod(o))
        return false;
    Object *freshPrototype = nullptr;
    if (plan.resetConstructor.slot >= 0) {
        auto *constructor = loopBinding(env, plan.resetConstructor);
        Native required = data->weak ? Native::WeakMapCtor : Native::MapCtor;
        if (!constructor || !constructor->is(Tag::Object) || constructor->object()->flavor != Flavor::Native ||
            constructor->object()->functionIndex() != int(required))
            return false;
        auto *prototype = constructor->object()->findProperty("prototype");
        if (!prototype || prototype->isAccessor() || !prototype->data().is(Tag::Object) ||
            prototype->data().object() != collectionProtos[data->weak ? 2 : 0] ||
            !usesMethod(prototype->data().object()))
            return false;
        freshPrototype = prototype->data().object();
    }
    auto *source = plan.key != Key::Index ? loopBinding(env, plan.source) : nullptr;
    if (plan.key != Key::Index && (!source || !source->is(Tag::Object)))
        return false;
    Object *array = nullptr;
    if (plan.key == Key::Element) {
        array = source->object();
        if (array->flavor != Flavor::Array || std::min(end, double(plan.indexMask) + 1) > array->elements.size())
            return false;
    } else if (source && (source->object()->flavor != Flavor::Native ||
                          source->object()->functionIndex() !=
                              int(plan.key == Key::BigInt ? Native::BigIntFn : Native::String)))
        return false;
    auto keyAt = [&](uint32_t i) {
        auto position = i & plan.indexMask;
        if (array)
            return array->elements[position];
        if (plan.key == Key::BigInt)
            return integralBigInt(position);
        auto key = Value::number(position);
        return plan.key == Key::String ? stringValue(key) : key;
    };
    if (sums) {
        auto *total = loopBinding(env, plan.total, true);
        if (!total || !total->is(Tag::Number) || total == index || total == limit)
            return false;
        const Code *callbackCode = nullptr;
        std::optional<double> constant;
        if (callback) {
            auto *value = loopBinding(env, plan.callback);
            if (!value || protectedDepth >= 256)
                return false;
            callbackCode = loopCallee(*value, program.collectionLoops);
            if (!callbackCode || !callbackCode->hasNumericLeaf())
                return false;
            constant = runNumericLeaf(*callbackCode, {});
        }
        double sum = total->asNumber();
        const bool weak = data->weak;
        uint32_t i = uint32_t(start);
        for (; i < uint32_t(end); ++i) {
            auto key = keyAt(i);
            if (key.is(Tag::Empty) || (weak && !Collection::weakKey(key)))
                break;
            double fallback = plan.insertValue;
            if (plan.insert == Insert::Key)
                fallback = key.asNumber();
            else if (callbackCode) {
                if (key.is(Tag::Number) && key.asNumber() == 0)
                    key = Value::number(0);
                auto result = constant ? constant : runNumericLeaf(*callbackCode, {&key, 1});
                if (!result)
                    break;
                fallback = *result;
            }
            // Once all guards for the current iteration pass, the replacement
            // remains visible through the ordinary binding and roots its entries.
            const bool reset = freshPrototype && !(i & plan.indexMask);
            if (reset) {
                auto *replacement = heap.make<CollectionObject>(freshPrototype, weak, false);
                *receiver = obj(replacement);
                data = &replacement->data;
            }
            auto result = data->getOrInsert(key, Value::number(fallback, heap));
            if (!result.is(Tag::Number))
                break;
            sum += result.asNumber();
            if (reset && heap.due() && !protectedDepth)
                collect();
        }
        *total = Value::number(sum, heap);
        *index = Value::number(i);
        return i == uint32_t(end);
    }
    double valueOffset = plan.literalValueOffset;
    if (plan.valueOffset.slot >= 0) {
        const auto *offset = loopBinding(env, plan.valueOffset);
        if (!offset || offset == index || !offset->is(Tag::Number))
            return false;
        valueOffset = offset->asNumber();
    }
    if (plan.action == Action::Set || plan.action == Action::Add) {
        const auto length = uint32_t(end) - uint32_t(start);
        const auto distinctBound = std::min<uint64_t>(length, uint64_t(plan.indexMask) + 1);
        if (distinctBound >= 64 && distinctBound <= 4096)
            data->reserveInitialEntries(size_t(distinctBound));
    }
    for (uint32_t i = uint32_t(start); i < uint32_t(end); ++i) {
        auto key = keyAt(i);
        // Resume at the first operation which can observe user code or throw.
        if (key.is(Tag::Empty) ||
            ((plan.action == Action::Set || plan.action == Action::Add) && data->weak &&
             !Collection::weakKey(key)) ||
            (plan.action == Action::CheckPresent && data->find(key) == Collection::missing)) {
            *index = Value::number(i);
            return false;
        }
        if (plan.action == Action::Delete)
            data->erase(key);
        else if (plan.action != Action::CheckPresent)
            data->put(key, Value::number(double(i) + valueOffset, heap));
    }
    *index = Value::constant(end);
    return true;
}
} // namespace rockjs
