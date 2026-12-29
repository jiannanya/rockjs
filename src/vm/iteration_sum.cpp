#include "runtime/typed_array.hpp"
#include "vm/machine.hpp"
#include <cstring>

namespace rockjs {
namespace {
// At most UINT32_MAX 64-bit elements contribute to a view. Accumulate
// their exact sum with a carry and add the arbitrary-size JS seed once.
class BigElementSum {
    uint64_t low = 0;
    int64_t high = 0;

  public:
    void add(uint64_t bits, bool signedElements) {
        low += bits;
        high += low < bits;
        if (signedElements)
            high -= int64_t(bits >> 63);
    }

    BigInt value() const {
        const bool negative = high < 0;
        const uint64_t magnitude = negative ? -low : low;
        const uint32_t top = negative ? uint32_t(-high - (low != 0)) : uint32_t(high);
        const uint32_t digits[]{uint32_t(magnitude), uint32_t(magnitude >> 32), top};
        return BigInt::fromLimbs(digits, negative);
    }
};

// Do not walk through a proxy or execute a getter speculatively. A missing
// own property on the expected prototype takes the ordinary iterator path.
Object *ownNative(Object *owner, const std::string &key, Native expected) {
    if (owner->shape())
        return nullptr;
    const auto *property = owner->findProperty(key);
    if (!property || property->isAccessor())
        return nullptr;
    const auto value = property->data();
    if (!value.is(Tag::Object))
        return nullptr;
    auto *method = value.object();
    return method->flavor == Flavor::Native && method->functionIndex() == int(expected) ? method : nullptr;
}

bool builtinNext(Object *prototype) {
    // The iterator prototype cannot have been observed or modified before
    // its lazy family was installed.
    return !prototype || ownNative(prototype, "next", Native::ArrayIteratorNext);
}

bool denseKeys(Object *array) {
    for (auto *p = array; p; p = p->prototype) {
        // Exotic prototypes can add virtual enumerable keys or user traps.
        // Only the receiver itself may be an integer-indexed view.
        if ((p != array && p->flavor != Flavor::Plain && p->flavor != Flavor::Array) ||
            p->indexedFields || p->shape() || p->stringBox() || !p->properties().sparseElements().empty() ||
            (p != array && !p->elements.empty()))
            return false;
        for (const auto &[key, descriptor] : p->properties().fields)
            if (descriptor.enumerable && (key.empty() || uint8_t(key.front()) != 255))
                return false;
    }
    return true;
}
} // namespace

bool Machine::standardArrayIterator(Object *array) {
    if (array->prototype != arrayProto || array->shape() || array->dictionary())
        return false;
    if (!arrayProto->deferredArrayMethods) {
        auto *factory = ownNative(arrayProto, iteratorKeyName, Native::ArrayValues);
        if (!factory || !usesCurrentRealm(factory))
            return false;
    }
    return builtinNext(iteratorProto);
}

bool Machine::runGeneratorSum(const EnumerableSum &plan, Env *env, Object *record) {
    auto &it = payload<IteratorObject>(record);
    if (it.iteration != IteratorState::SynchronousRecord || !it.target.is(Tag::Object) ||
        it.target.object()->flavor != Flavor::Continuation || !it.next.is(Tag::Object) ||
        it.next.object()->flavor != Flavor::Native ||
        it.next.object()->functionIndex() != int(Native::GeneratorNext))
        return false;
    auto *generator = static_cast<Continuation *>(it.target.object());
    if (!generator->range)
        return false;
    auto *total = loopBinding(env, plan.total, true);
    auto *item = plan.lexical ? nullptr : loopBinding(env, plan.item, true);
    if (!total || !total->is(Tag::Number) ||
        (!plan.lexical && (!item || item->is(Tag::Empty) || item == total)))
        return false;
    auto r = *generator->range;
    if (r.more()) {
        double sum = total->asNumber(), last;
        do {
            last = r.cursor;
            sum += last;
            r.cursor += r.direction;
        } while (r.more());
        *total = Value::number(sum, heap);
        if (item)
            *item = Value::number(last, heap);
    }
    generator->finish();
    return true;
}

bool Machine::runEnumerableSum(const EnumerableSum &plan, Env *env, Value base) {
    if (!base.is(Tag::Object))
        return false;
    auto *object = base.object();
    if (object->flavor != Flavor::Array && object->flavor != Flavor::Typed)
        return false;
    auto *item = plan.lexical ? nullptr : loopBinding(env, plan.item, true);
    auto *total = loopBinding(env, plan.total, true);
    if (!total || (!plan.lexical && (!item || item == total || item->is(Tag::Empty))))
        return false;
    if (plan.keys) {
        auto *source = loopBinding(env, plan.source);
        if (!source || !source->is(Tag::Object) || source->object() != object || !denseKeys(object))
            return false;
    }
    const bool bigElements = object->flavor == Flavor::Typed && payload<ViewObject>(object).bigElements();
    if (!total->is(bigElements ? Tag::BigInt : Tag::Number))
        return false;

    // Commit neither binding until the complete reduction succeeds. Each
    // addition rounds separately, just like the original left-to-right loop.
    double sum = bigElements ? 0 : total->asNumber();
    const bool compat = program.quickJSCompatibility;
    bool floating = compat && !bigElements && !total->integerOperand();
    if (object->flavor == Flavor::Array) {
        if (object->length < 8 || object->length != object->elements.size() || object->indexedFields)
            return false;
        if (!plan.keys && !standardArrayIterator(object))
            return false;
        for (const auto value : object->elements) {
            if (!value.is(Tag::Number))
                return false;
            if (compat && !floating)
                floating = !value.integerOperand() || !Value::fitsInt32(sum);
            sum += value.asNumber();
        }
        if (item)
            *item = plan.keys ? stringValue(Value::number(object->length - 1)) : object->elements.back();
    } else {
        const auto &view = payload<ViewObject>(object);
        const auto &storage = payload<BufferObject>(view.buffer);
        if (storage.shared() || view.outOfBounds() || object->shape() || object->dictionary())
            return false;
        const auto length = view.length();
        if (length < 8)
            return false;
        if (!plan.keys) {
            auto *proto = object->prototype;
            if (!proto || proto != typedProtos[size_t(view.type)] || proto->shape() ||
                proto->findProperty(iteratorKeyName) || !proto->prototype || proto->prototype->flavor != Flavor::Plain)
                return false;
            constexpr auto values = Native(int(Native::TypedMethodFirst) + int(TypedMethod::Values));
            auto *factory = ownNative(proto->prototype, iteratorKeyName, values);
            if (!factory || !usesCurrentRealm(factory) || !builtinNext(iteratorProto))
                return false;
        }
        const auto &input = storage.local();
        if (bigElements) {
            BigElementSum elements;
            uint64_t bits = 0;
            for (uint32_t i = 0; i < length; ++i) {
                if ((i & 4095) == 0)
                    checkAgentStop();
                std::memcpy(&bits, input.element(view.offset + size_t(i) * 8, 8), sizeof bits);
                elements.add(bits, view.type == ElementType::BigI64);
            }
            BigInt seed;
            auto result = total->big().get(seed).add(elements.value());
            if (item)
                *item = plan.keys ? stringValue(Value::number(length - 1)) : typedBigInt(view.type, bits);
            *total = big(std::move(result));
            return true;
        }
        const auto width = elementSize(view.type);
        floating |= compat && view.type >= ElementType::F32;
        double last = 0;
        for (uint32_t i = 0; i < length; ++i) {
            if ((i & 4095) == 0)
                checkAgentStop();
            last = decodeElement(view.type, input.element(view.offset + i * width, width));
            if (compat && !floating)
                floating = !Value::fitsInt32(sum) || !Value::fitsInt32(last);
            sum += last;
        }
        if (item)
            *item = plan.keys ? stringValue(Value::number(length - 1)) : view.numericValue(last, compat, heap);
    }
    *total = floating ? Value::floating(sum, heap) : Value::number(sum, heap);
    return true;
}
} // namespace rockjs
