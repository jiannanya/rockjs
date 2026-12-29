#pragma once
#include "vm/machine.hpp"

namespace rockjs {
// A hit must require no allocations or callbacks during either read. This
// lets a miss resume at the original read even if a getter would run there.
inline const Value *cachedOwnField(Value base, const WindowSite &site) {
    if (!base.is(Tag::Object) || site.offset < 0 || !site.layout())
        return nullptr;
    const auto *receiver = base.object();
    return receiver->shape() == site.layout() ? &receiver->elements[site.offset] : nullptr;
}

inline bool copyCachedFields(Value to, Value from, const WindowSite &outer, const WindowSite &inner,
                             const WindowSite &store, AllocationBudget &budget, Value &first, Value &value) {
    const auto *middle = cachedOwnField(from, outer);
    const auto *source = middle ? cachedOwnField(*middle, inner) : nullptr;
    if (!source || !to.is(Tag::Object) || store.offset < 0 || !store.layout() ||
        to.object()->shape() != store.layout() || !store.layout()->writable(unsigned(store.offset)))
        return false;
    // Detaching the destination may invalidate a pointer into a shared field array.
    first = *middle;
    value = *source;
    to.object()->elements.edit(budget)[store.offset] = value;
    return true;
}

inline bool Machine::siteGet(Value base, int key, const WindowSite &site, Frame &frame, int position,
                             Value &out, std::optional<Signal> *escape) {
    if (base.is(Tag::Object)) {
        const auto *object = base.object();
        const auto *shape = object->shape();
        if (!shape || shape == site.layout()) {
            if (shape && site.offset >= 0) {
                out = object->elements[site.offset];
                return true;
            }
            const auto *owner = shape ? object->prototype : object;
            if (!site.inherited() && owner && site.dictionary.owner == owner && site.epoch == collectionEpoch &&
                !owner->shape() && site.revision == owner->propertyRevision() && site.dictionary.property &&
                !site.dictionary.property->isAccessor()) {
                out = site.dictionary.property->data();
                return true;
            }
        }
    }
    frame.line = position;
    auto result = siteGetSlow(base, key, site, escape);
    if (escape && *escape) [[unlikely]]
        return false;
    out = result;
    return true;
}
} // namespace rockjs
