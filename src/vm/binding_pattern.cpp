#include "vm/machine.hpp"
namespace rockjs {
bool Machine::canReadArrayPattern(Object *o, bool standardOnly) {
    // Before either iterator prototype exists, only Object.prototype can
    // contribute a return hook. Do not instantiate an entire family just
    // to prove that destructuring can read the elements directly.
    if (!iteratorProto)
        return !objectProto->prototype && !objectProto->hasNamedProperty("return") &&
               standardArrayIterator(o);
    // Never probe a custom prototype chain for "return" speculatively:
    // a proxy has trap would be an observable extra operation.
    if (iteratorProto->prototype != iteratorBase || iteratorBase->prototype != objectProto ||
        objectProto->prototype || iteratorBase->shape() || iteratorProto->shape() || objectProto->shape())
        return false;
    if (o->dictionary() || o->shape() || o->prototype != arrayProto ||
        arrayProto->prototype != objectProto || arrayProto->shape())
        return !standardOnly && standardArrayIterator(o) && !has(iteratorProto, "return");

    auto &cache = patternIterator;
    if (cache.arrayRevision != arrayProto->propertyRevision() ||
        cache.baseRevision != iteratorBase->propertyRevision() ||
        cache.iteratorRevision != iteratorProto->propertyRevision() ||
        cache.rootRevision != objectProto->propertyRevision()) {
        cache.baseRevision = iteratorBase->propertyRevision();
        cache.arrayRevision = arrayProto->propertyRevision();
        cache.iteratorRevision = iteratorProto->propertyRevision();
        cache.rootRevision = objectProto->propertyRevision();
        cache.factory = arrayProto->deferredArrayMethods ? nullptr : arrayProto->findProperty(iteratorKeyName);
        cache.next = iteratorProto->findProperty("next");
        cache.mayClose = has(iteratorProto, "return");
    }
    // Assigning to existing data properties can replace either function without
    // changing the descriptor's address or adding a property to its prototype.
    const bool builtin = arrayProto->deferredArrayMethods ||
                         (cache.factory && !cache.factory->isAccessor() && cache.factory->data().is(Tag::Object) &&
                          cache.factory->data().object() == arrayValuesFunction.object());
    return !cache.mayClose && builtin && cache.next &&
           !cache.next->isAccessor() && cache.next->data().is(Tag::Object) &&
           cache.next->data().object()->flavor == Flavor::Native &&
           cache.next->data().object()->functionIndex() == int(Native::ArrayIteratorNext);
}

bool Machine::applyPattern(const BindingPattern &pattern, Env *env, Value source) {
    if (!source.is(Tag::Object))
        return false;
    auto *o = source.object();
    if (pattern.array) {
        if (o->flavor != Flavor::Array || o->elements.size() != o->length || !canReadArrayPattern(o))
            return false;
    } else if (!o->shape())
        return false;
    std::array<Value *, BindingPattern::maxEntries> targets;
    std::array<Value, BindingPattern::maxEntries> values;
    for (size_t i = 0; i < pattern.entries.size(); ++i) {
        auto &entry = pattern.entries[i];
        if (entry.key != BindingPattern::Skip) {
            auto *dst = entry.target.depth == 0 ? &env->slots[entry.target.slot]
                                                : loopBinding(env, entry.target, true);
            if (!dst || (!pattern.init && dst->is(Tag::Empty)))
                return false;
            targets[i] = dst;
        }
        if (pattern.array) {
            if (entry.key == BindingPattern::Rest) {
                auto tail = std::span<const Value>(o->elements).subspan(std::min(i, o->elements.size()));
                for (auto value : tail)
                    if (value.is(Tag::Empty))
                        return false;
                values[i] = array(tail);
            } else if (i < o->length) {
                values[i] = o->elements[i];
                if (values[i].is(Tag::Empty))
                    return false;
            }
        } else {
            int offset = fieldOffset(o->shape(), entry.key, entry.field);
            if (offset < 0)
                return false;
            values[i] = o->elements[offset];
        }
    }
    // User code cannot run between writes once local/data-property targets and
    // ordinary source values have all been validated.
    for (size_t i = 0; i < pattern.entries.size(); ++i)
        if (pattern.entries[i].key != BindingPattern::Skip)
            *targets[i] = values[i];
    return true;
}
} // namespace rockjs
