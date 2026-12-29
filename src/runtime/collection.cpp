#include "compiler/numeric_leaf.hpp"
#include "runtime/collection.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <new>
#include <type_traits>
namespace rockjs {
bool KeyEqual::operator()(Value a, Value b) const {
    return equal(a, b) || (a.is(Tag::Number) && b.is(Tag::Number) && std::isnan(a.asNumber()) &&
                           std::isnan(b.asNumber()));
}
size_t KeyHash::operator()(Value v) const {
    switch (v.tag()) {
    case Tag::Number:
        return std::isnan(v.asNumber()) ? 11 : std::hash<double>{}(v.asNumber());
    case Tag::Boolean:
        return size_t(v.asBoolean());
    case Tag::String:
        return v.stringCell()->hashCodeUnits();
    case Tag::BigInt:
        return v.big().hash();
    case Tag::Object:
    case Tag::Symbol:
        return std::hash<Cell *>{}(v.cell());
    default:
        return size_t(v.tag());
    }
}
namespace {
using IteratorBrand = IteratorState::Brand;
Native iteratorNext(IteratorBrand brand) {
    return Native(int(Native::ArrayIteratorNext) + int(brand));
}

Value canonicalCollectionKey(Value key) {
    return key.is(Tag::Number) && key.asNumber() == 0 ? Value::number(0) : key;
}

// A sequence of homogeneous integer keys can use insertion-order slots directly.
// Preserve string identity: only canonical unsigned decimal spellings qualify.
size_t denseIndex(Value key) {
    if (key.is(Tag::Number) && key.asNumber() >= 0 && key.asNumber() < UINT32_MAX &&
        key.asNumber() == std::trunc(key.asNumber()))
        return size_t(key.asNumber());
    if (key.is(Tag::BigInt)) {
        auto index = key.big().asUint32();
        return index && *index < UINT32_MAX ? size_t(*index) : Collection::missing;
    }
    if (key.is(Tag::String) && key.stringCell()->length <= 10) {
        auto digits = [](auto text) -> size_t {
            if (text.empty() || (text.size() > 1 && text.front() == '0'))
                return Collection::missing;
            uint64_t value = 0;
            for (auto ch : text) {
                if (ch < '0' || ch > '9')
                    return Collection::missing;
                value = value * 10 + unsigned(ch - '0');
            }
            return value < UINT32_MAX ? size_t(value) : Collection::missing;
        };
        if (auto latin = key.stringCell()->latin1View())
            return digits(*latin);
        return digits(std::u16string_view(key.string()));
    }
    return Collection::missing;
}
size_t bucketIndex(uint64_t hash, size_t mask) {
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdULL;
    hash ^= hash >> 33;
    return size_t(hash) & mask;
}
size_t bucket(Value key, size_t mask) { return bucketIndex(KeyHash{}(key), mask); }
} // namespace
Collection::Cursor::Cursor(Collection &owner) noexcept : collection(&owner), nextCursor(owner.cursors) {
    if (nextCursor)
        nextCursor->previous = this;
    owner.cursors = this;
}
void Collection::Cursor::detach() noexcept {
    if (!collection)
        return;
    if (previous)
        previous->nextCursor = nextCursor;
    else
        collection->cursors = nextCursor;
    if (nextCursor)
        nextCursor->previous = previous;
    collection = nullptr;
}
const Collection::Entry *Collection::Cursor::next() {
    if (!collection)
        return nullptr;
    while (position < collection->entries.size()) {
        auto &entry = collection->entries[position++];
        if (!entry.first.is(Tag::Empty))
            return &entry;
    }
    return nullptr;
}
Collection::~Collection() {
    if (budget && budget->account())
        budget->account()->release(slots.bytes());
    // A collection and its unreachable iterators may be swept in either order.
    while (cursors)
        cursors->detach();
}
void Collection::SlotIndex::set(size_t index, size_t value) {
    std::visit([&](auto &storage) {
        using Slot = std::remove_reference_t<decltype(storage[index])>;
        storage[index] = value == missing ? std::numeric_limits<Slot>::max() : Slot(value);
    }, data);
}
void Collection::SlotIndex::clear() {
    if (count)
        std::visit([&](auto &storage) { std::fill_n(storage.get(), count, 0); }, data);
}
bool Collection::SlotIndex::canAppend(size_t entries) const {
    constexpr uint64_t limits[] = {UINT8_MAX - 1, UINT16_MAX - 1, UINT32_MAX - 1, UINT64_MAX - 1};
    return entries < limits[data.index()];
}
size_t Collection::SlotIndex::bytes() const {
    return std::visit([&](const auto &storage) { return count * sizeof(*storage.get()); }, data);
}

template <class Match> Collection::Probe Collection::probeHashed(size_t hash, Match match) const {
    return std::visit([&](const auto &storage) -> Probe {
        using Slot = std::remove_reference_t<decltype(storage[0])>;
        size_t mask = slots.count - 1, at = bucketIndex(hash, mask), vacant = missing;
        for (;; at = (at + 1) & mask) {
            const auto id = storage[at];
            if (!id)
                return vacant == missing ? Probe{at, 0} : Probe{vacant, missing};
            if (id == std::numeric_limits<Slot>::max()) {
                if (vacant == missing)
                    vacant = at;
            } else if (match(entries[id - 1].first))
                return {at, size_t(id)};
        }
    }, slots.data);
}
Collection::Probe Collection::probe(Value key) const {
    if (weak) {
        assert(weakKey(key));
        auto *identity = key.cell();
        return probeHashed(std::hash<Cell *>{}(identity), [identity](Value candidate) {
            return candidate.cell() == identity;
        });
    }
    return probeHashed(KeyHash{}(key), [key](Value candidate) { return KeyEqual{}(candidate, key); });
}
void Collection::rehash(size_t count) {
    replaceSlots(hashEntries(entries, count));
}
Collection::SlotIndex Collection::hashEntries(std::span<const Entry> data, size_t count) {
    if (data.size() >= UINT32_MAX - 1)
        return hashSlots<uint64_t>(data, count);
    if (data.size() >= UINT16_MAX - 1)
        return hashSlots<uint32_t>(data, count);
    if (data.size() >= UINT8_MAX - 1)
        return hashSlots<uint16_t>(data, count);
    return hashSlots<uint8_t>(data, count);
}
template <class Slot>
Collection::SlotIndex Collection::hashSlots(std::span<const Entry> data, size_t count) {
    auto rebuilt = std::make_unique<Slot[]>(count);
    for (size_t i = 0; i < data.size(); ++i) {
        auto key = data[i].first;
        if (key.is(Tag::Empty))
            continue;
        size_t at = bucket(key, count - 1);
        while (rebuilt[at])
            at = (at + 1) & (count - 1);
        rebuilt[at] = Slot(i + 1);
    }
    return {std::move(rebuilt), count};
}
void Collection::replaceSlots(SlotIndex replacement) {
    const auto bytes = replacement.bytes(), previous = slots.bytes();
    if (budget && budget->account()) {
        if (bytes > previous)
            budget->account()->reserve(bytes - previous);
        else
            budget->account()->release(previous - bytes);
    }
    if (budget && bytes > previous)
        budget->chargeStorage(bytes - previous);
    used = live;
    slots = std::move(replacement);
}
bool Collection::shouldCompact() const {
    return entries.size() == entries.capacity() && entries.size() >= 128 && live <= entries.size() / 3;
}
size_t Collection::densePosition(Value key) const {
    if (key.tag() != denseTag)
        return missing;
    const auto index = denseIndex(key);
    return index != missing && index >= denseStart ? index - denseStart : missing;
}
bool Collection::compactDensePrefix() {
    const auto discarded = entries.size() - live;
    const auto first = entries.begin() + discarded;
    if (std::any_of(first, entries.end(), [](const Entry &entry) { return entry.first.is(Tag::Empty); }))
        return false;
    for (auto *cursor = cursors; cursor; cursor = cursor->nextCursor)
        cursor->position -= std::min(cursor->position, discarded);
    std::move(first, entries.end(), entries.begin());
    entries.resize(live);
    denseStart += uint32_t(discarded);
    return true;
}
void Collection::compactEntries() {
    std::vector<Cursor *> ordered;
    for (auto *cursor = cursors; cursor; cursor = cursor->nextCursor)
        ordered.push_back(cursor);
    std::sort(ordered.begin(), ordered.end(), [](const Cursor *left, const Cursor *right) {
        return left->position < right->position;
    });

    std::pmr::vector<Entry> retained(entries.get_allocator());
    retained.reserve(std::max<size_t>(live * 2, 32));
    for (const auto &entry : entries)
        if (!entry.first.is(Tag::Empty))
            retained.push_back(entry);
    auto replacement = hashEntries(retained, std::bit_ceil(std::max<size_t>(16, 2 * live + 1)));

    replaceSlots(std::move(replacement));
    // Each cursor resumes at the first live entry that followed its old position.
    size_t oldPosition = 0, newPosition = 0;
    for (auto *cursor : ordered) {
        while (oldPosition < cursor->position)
            newPosition += !entries[oldPosition++].first.is(Tag::Empty);
        cursor->position = newPosition;
    }
    entries.swap(retained);
}
size_t Collection::find(Value key) const {
    if (!live || (weak && !weakKey(key)))
        return missing;
    if (!slots.count) {
        const auto i = densePosition(key);
        return i < entries.size() && !entries[i].first.is(Tag::Empty) ? i : missing;
    }
    const auto id = probe(key).id;
    return id && id != missing ? id - 1 : missing;
}
void Collection::append(Value key, Value value) {
    auto before = entries.capacity();
    entries.emplace_back(key, value);
    if (budget && entries.capacity() != before)
        budget->chargeStorage((entries.capacity() - before) * sizeof(entries[0]));
}
void Collection::reserveInitialEntries(size_t capacity) {
    const auto previous = entries.capacity();
    if (!entries.empty() || capacity <= previous)
        return;
    try {
        entries.reserve(capacity);
    } catch (const std::bad_alloc &) {
        return;
    }
    if (budget)
        budget->chargeStorage((entries.capacity() - previous) * sizeof(Entry));
}
void Collection::put(Value key, Value value) {
    store<true>(key, value);
}
Value Collection::getOrInsert(Value key, Value value) {
    return store<false>(key, value);
}
template <bool Overwrite> Value Collection::store(Value key, Value value) {
    key = canonicalCollectionKey(key);
    if (set)
        value = key;
    if (weak && !set && value.needsTracing())
        hasTraceableWeakValues = true;
    auto existing = [&](size_t i) {
        auto &entry = entries[i].second;
        if constexpr (Overwrite)
            entry = value;
        return entry;
    };
    if (!slots.count) {
        if (entries.empty()) {
            const auto start = denseIndex(key);
            if (start != missing) {
                denseStart = uint32_t(start);
                denseTag = key.tag();
            }
        }
        const auto i = densePosition(key);
        if (i == entries.size() && (!shouldCompact() || compactDensePrefix())) {
            append(key, value);
            ++live;
            return value;
        }
        if (i < entries.size() && !entries[i].first.is(Tag::Empty))
            return existing(i);
        if (shouldCompact())
            compactEntries();
        else
            rehash(std::bit_ceil(std::max<size_t>(16, 2 * live + 1)));
    }
    auto location = probe(key);
    if (location.id && location.id != missing)
        return existing(location.id - 1);
    const auto growAt = slots.count - slots.count / 4;
    if (shouldCompact()) {
        compactEntries();
        location = probe(key);
    } else if (used + 1 >= growAt || !slots.canAppend(entries.size())) {
        rehash(live + 1 >= growAt ? slots.count * 2 : slots.count);
        location = probe(key);
    }
    append(key, value);
    if (!location.id)
        ++used;
    slots.set(location.slot, entries.size());
    ++live;
    return value;
}
bool Collection::erase(Value key) {
    if (!live || (weak && !weakKey(key)))
        return false;
    if (!slots.count) {
        auto i = find(key);
        if (i == missing)
            return false;
        entries[i] = {Value::empty(), {}};
        --live;
        return true;
    }
    const auto [at, id] = probe(key);
    if (!id || id == missing)
        return false;
    entries[id - 1] = {Value::empty(), {}};
    slots.set(at, missing);
    --live;
    return true;
}
void Collection::clear() {
    for (auto *cursor = cursors; cursor; cursor = cursor->nextCursor)
        cursor->position = 0;
    if (entries.capacity() > 512) {
        replaceSlots({});
        std::pmr::vector<Entry>(entries.get_allocator()).swap(entries);
    } else {
        slots.clear();
        entries.clear();
    }
    used = live = 0;
    denseTag = Tag::Empty;
    hasTraceableWeakValues = false;
}
void Collection::eraseUnmarkedKeys() {
    auto liveKey = [](const Entry &entry) { return !entry.first.is(Tag::Empty) && entry.first.cell()->marked; };
    if (std::none_of(entries.begin(), entries.end(), liveKey)) {
        if (!entries.empty())
            clear();
        return;
    }
    for (const auto &[key, value] : entries)
        if (!key.is(Tag::Empty) && !key.cell()->marked)
            erase(key);
    if (entries.capacity() >= 1024 && live <= entries.size() / 4) {
        // Weak collections may stay reachable without another insertion.
        // Compact only after pruning, and keep the existing index if allocation fails.
        try {
            compactEntries();
        } catch (const MemoryLimitExceeded &) {
            return;
        } catch (const std::bad_alloc &) {
            return;
        }
        if (hasTraceableWeakValues)
            hasTraceableWeakValues = std::any_of(entries.begin(), entries.end(), [](const auto &entry) {
                return entry.second.needsTracing();
            });
    }
}
Value Machine::collectionUpsert(Native method, Value receiver, Value key, Value value) {
    const bool weak = method == Native::WeakMapGetOrInsert ||
                      method == Native::WeakMapGetOrInsertComputed;
    auto *map = receiver.is(Tag::Object) ? payloadIf<CollectionObject>(receiver.object()) : nullptr;
    if (!map || map->set || map->weak != weak)
        error("TypeError", "invalid map receiver");
    if (weak && !Collection::weakKey(key))
        error("TypeError", "invalid weak key");
    const bool computed = method == Native::MapGetOrInsertComputed ||
                          method == Native::WeakMapGetOrInsertComputed;
    if (!computed)
        return map->getOrInsert(key, value);
    if (!value.is(Tag::Object) || !value.object()->callable())
        error("TypeError", "map insertion callback must be callable");
    key = canonicalCollectionKey(key);
    // A numeric leaf performs no calls or property accesses. It is safe to
    // compute eagerly and use the same probe for the hit and insertion cases.
    if (value.object()->flavor == Flavor::Function && usesCurrentRealm(value.object()) &&
        frames.size() <= 256 && protectedDepth <= 256) {
        const auto &code = program.functions[value.object()->functionIndex()];
        if (code.hasNumericLeaf())
            if (auto result = runNumericLeaf(code, {&key, 1}))
                return map->getOrInsert(key, Value::number(*result, heap));
    }
    auto found = map->find(key);
    if (found != Collection::missing)
        return map->entries[found].second;
    auto result = call(value, {}, {&key, 1});
    // The callback can delete and reinsert the key. Update its current entry if present.
    map->put(key, result);
    return result;
}
// Keep existing entries in place and index their addresses only. An entry
// remains stable until the sweep, including when tracing discovers new maps.
class Marker::EphemeronIndex {
    using Entry = Collection::Entry;
    std::vector<const Entry *> edges;
    std::vector<uint32_t> successors;
    std::vector<uint32_t> slots;

    size_t findSlot(std::span<const uint32_t> table, const Cell *key) const {
        const size_t mask = table.size() - 1;
        const auto address = reinterpret_cast<uintptr_t>(key);
        size_t at = ((address >> 3) ^ (address >> 13)) & mask;
        while (table[at] && edges[table[at] - 1]->first.cell() != key)
            at = (at + 1) & mask;
        return at;
    }

  public:
    bool reserve(size_t more) {
        if (!more)
            return true;
        const auto maximumEdges = std::min({edges.max_size(), successors.max_size(), size_t(UINT32_MAX)});
        if (more > maximumEdges - edges.size())
            return false;
        const auto required = edges.size() + more;
        size_t capacity = std::max<size_t>(16, slots.size());
        for (; required > capacity - capacity / 4; capacity *= 2)
            if (capacity > slots.max_size() / 2)
                return false;
        try {
            const auto reserved = std::min(edges.capacity(), successors.capacity());
            if (required > reserved) {
                const auto grown = std::max(required, reserved + std::min(reserved, maximumEdges - reserved));
                edges.reserve(grown);
                successors.reserve(grown);
            }
            if (capacity != slots.size()) {
                std::vector<uint32_t> expanded(capacity);
                for (const auto id : slots)
                    if (id)
                        expanded[findSlot(expanded, edges[id - 1]->first.cell())] = id;
                slots.swap(expanded);
            }
        } catch (const std::bad_alloc &) {
            return false;
        }
        return true;
    }
    void add(const Entry &entry) {
        auto &head = slots[findSlot(slots, entry.first.cell())];
        edges.push_back(&entry);
        successors.push_back(head);
        head = uint32_t(edges.size());
    }
    void activate(Marker &marker, Cell *key) const {
        if (slots.empty())
            return;
        for (auto id = slots[findSlot(slots, key)]; id; id = successors[id - 1])
            marker.mark(edges[id - 1]->second);
    }
};

void Marker::markEphemeronValues(Cell *key) {
    ephemerons->activate(*this, key);
}
bool Marker::finishEphemerons() {
    EphemeronIndex pending;
    ephemerons = &pending;
    struct Restore {
        EphemeronIndex *&active;
        ~Restore() { active = nullptr; }
    } restore{ephemerons};
    size_t next = 0;
    do {
        while (next < weakCollections.size()) {
            const auto *data = weakCollections[next++];
            if (!data->hasTraceableWeakValues)
                continue;
            const auto deferred = std::count_if(data->entries.begin(), data->entries.end(), [](const auto &entry) {
                return !entry.first.is(Tag::Empty) && entry.second.needsTracing() && !entry.first.cell()->marked;
            });
            if (!pending.reserve(deferred))
                return false;
            for (const auto &entry : data->entries) {
                const auto &[key, value] = entry;
                if (!key.is(Tag::Empty) && value.needsTracing()) {
                    if (key.cell()->marked)
                        mark(value);
                    else
                        pending.add(entry);
                }
            }
        }
        drain();
    } while (next < weakCollections.size());
    return true;
}
void Marker::finishWeak() {
    if (weakCollections.empty() && weakReferences.empty())
        return;
    // Marking a weak map value can make further keys and weak maps reachable.
    for (unsigned pass = 0; ; ++pass) {
        bool changed = false;
        size_t deferred = 0;
        for (auto *data : weakCollections) {
            if (!data->hasTraceableWeakValues)
                continue;
            for (const auto &[key, value] : data->entries) {
                if (key.is(Tag::Empty) || !value.needsTracing())
                    continue;
                if (key.cell()->marked)
                    changed |= markReference(value);
                else
                    ++deferred;
            }
        }
        if (!changed)
            break;
        drain();
        if (pass == 2 || (pass == 0 && deferred >= 256)) {
            if (finishEphemerons())
                break;
            // The index is optional. Complete any newly enqueued tracing
            // before resuming the fixed-point scan.
            drain();
        }
    }
    for (auto *data : weakCollections)
        data->eraseUnmarkedKeys();
    for (auto *ref : weakReferences)
        if (!ref->cell()->marked)
            *ref = {};
}
Value Machine::collectionBuiltin(Native n, Value self, std::span<const Value> args, bool construct,
                                 Object *newTarget) {
    using N = Native;
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    if (n == N::MapCtor || n == N::SetCtor || n == N::WeakMapCtor || n == N::WeakSetCtor) {
        if (!construct)
            error("TypeError", "collection constructor requires new");
        bool weak = n == N::WeakMapCtor || n == N::WeakSetCtor,
             set = n == N::SetCtor || n == N::WeakSetCtor;
        auto *prototype = collectionProtos[2 * int(weak) + int(set)];
        if (newTarget)
            prototype = prototypeFromConstructor(newTarget, n);
        auto *o = heap.make<CollectionObject>(prototype, weak, set);
        if (!arg(0).nullish()) {
            auto add = get(obj(o), set ? "add" : "set");
            if (!add.is(Tag::Object) || !add.object()->callable())
                error("TypeError", "collection adder is not callable");
            auto *it = iterator(arg(0));
            Value item;
            while (advance(it, item)) {
                try {
                    if (set) {
                        call(add, obj(o), {&item, 1});
                    } else {
                        if (!item.is(Tag::Object))
                            error("TypeError", "expected entry");
                        Value pair[] = {get(item, "0"), get(item, "1")};
                        call(add, obj(o), pair);
                    }
                } catch (Signal &) {
                    closeAfterThrow(it);
                    throw;
                }
            }
        }
        return obj(o);
    }
    if (n >= N::ArrayIteratorNext && n <= N::SetIteratorNext) {
        if (!self.is(Tag::Object) || self.object()->flavor != Flavor::Iterator ||
            n != iteratorNext(payload<IteratorObject>(self.object()).brand))
            error("TypeError", "expected iterator");
        Value v;
        bool more = advance(self.object(), v);
        return iteratorResult(v, !more);
    }
    if (!self.is(Tag::Object) || !payloadIf<CollectionObject>(self.object()))
        error("TypeError", "invalid collection receiver");
    auto &data = payload<CollectionObject>(self.object());
    auto key = arg(0), value = arg(1);
    if (n == N::CollectionSize)
        return Value::number(data.size());
    if (n == N::CollectionPut) {
        if (data.weak && !Collection::weakKey(key))
            error("TypeError", "invalid weak key");
        data.put(key, value);
        return self;
    }
    if (n == N::CollectionGet || n == N::CollectionHas)
        return data.lookup(key, n == N::CollectionHas);
    if (n == N::CollectionDelete) {
        const bool removed = data.erase(key);
        if (removed && data.weak && !data.size())
            data.clear();
        return Value::boolean(removed);
    }
    if (n == N::CollectionClear) {
        data.clear();
        return {};
    }
    if (n == N::CollectionEach) {
        if (!key.is(Tag::Object) || !key.object()->callable())
            error("TypeError", "invalid callback");
        Collection::Cursor cursor(data);
        while (auto *entry = cursor.next()) {
            const auto [k, v] = *entry;
            Value tuple[] = {v, k, self};
            call(key, value, tuple);
        }
        return {};
    }
    return obj(builtinIterator(self, n == N::CollectionKeys ? 1 : n == N::CollectionValues ? 2 : 3));
}
void Machine::finishIterator(Object *it) {
    const auto &state = payload<IteratorObject>(it);
    if (state.target.nullish())
        return;
    auto receiver = state.iteration == IteratorState::SynchronousRecord ? state.target : obj(it);
    auto close = get(receiver, "return");
    if (!close.nullish() && !call(close, receiver, {}).is(Tag::Object))
        error("TypeError", "iterator return must produce an object");
}
void Machine::closeAfterThrow(Object *it) {
    try {
        finishIterator(it);
    } catch (Signal const &) { /* Preserve the original throw completion. */
    }
}
Object *Machine::iterator(Value target) {
    return iteratorFrom(target, get(target, iteratorKeyName));
}
Object *Machine::spreadIterator(Value target) {
    // Both property lookups and the iterator factory are observable. With
    // the original array methods QuickJS then reads packed elements directly.
    auto probe = get(target, iteratorKeyName);
    if (!target.is(Tag::Object) || target.object()->flavor != Flavor::Array ||
        !probe.is(Tag::Object) || !arrayValuesFunction.is(Tag::Object) ||
        probe.object() != arrayValuesFunction.object())
        return iterator(target);
    auto *a = target.object();
    auto packed = [&] {
        return a->elements.size() == a->length &&
               std::ranges::none_of(a->elements.view(), [](Value item) { return item.is(Tag::Empty); });
    };
    bool wasPacked = packed();
    auto *it = iterator(target);
    auto &state = payload<IteratorObject>(it);
    if (wasPacked && state.brand == IteratorBrand::Array && !state.target.nullish() &&
        (!state.target.is(Tag::Object) || state.target.object() != a) && packed())
        return builtinIterator(target);
    return it;
}
Object *Machine::iteratorFrom(Value target, Value fn, bool closeOnError) {
    auto result = call(fn, target, {});
    if (!result.is(Tag::Object))
        error("TypeError", "iterator method did not return an object");
    auto next = closeOnError ? nextOrClose(result) : get(result, "next");
    if (result.object()->flavor == Flavor::Iterator && next.is(Tag::Object) &&
        next.object()->flavor == Flavor::Native &&
        payload<IteratorObject>(result.object()).brand != IteratorBrand::Internal) {
        if (next.object()->functionIndex() == int(iteratorNext(payload<IteratorObject>(result.object()).brand)))
            return result.object();
    }
    ensureIterators();
    auto *wrapper = make(Flavor::Iterator, iteratorBase);
    auto &state = payload<IteratorObject>(wrapper);
    state.iteration = IteratorState::SynchronousRecord;
    state.next = next;
    state.values = true;
    state.target = result;
    return wrapper;
}
Object *Machine::builtinIterator(Value target, int kind) {
    ensureIterators();
    auto brand = IteratorBrand::Array;
    if (target.is(Tag::String))
        brand = IteratorBrand::String;
    else if (target.is(Tag::Object) && kind > 0 && kind < IteratorState::SynchronousRecord)
        brand = payload<CollectionObject>(target.object()).set ? IteratorBrand::Set : IteratorBrand::Map;
    else if (!target.is(Tag::Object))
        error("TypeError", "value is not iterable");
    auto *prototype = iteratorProto;
    if (brand != IteratorBrand::Array) {
        constexpr const char *names[] = {"String Iterator", "Map Iterator", "Set Iterator"};
        const size_t slot = size_t(brand) - 1;
        auto *&cached = extraIteratorProtos[slot];
        if (!cached) {
            cached = make(Flavor::Plain, iteratorBase);
            deferMethod(cached, "next", iteratorNext(brand));
            cached->define(propertyKey(tagSymbol), text(names[slot]), false, false);
        }
        prototype = cached;
    }
    IteratorObject *it;
    if (brand == IteratorBrand::Map || brand == IteratorBrand::Set)
        it = heap.make<CollectionIteratorObject>(prototype, payload<CollectionObject>(target.object()));
    else
        it = heap.make<IteratorObject>(prototype);
    auto &state = it->data;
    state.values = true;
    state.brand = brand;
    state.iteration = kind;
    state.target = target;
    return it;
}
} // namespace rockjs
