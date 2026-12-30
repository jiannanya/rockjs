#include "frontend/lexer.hpp"
#include "vm/machine.hpp"
#include <array>
#include <bit>
namespace rockjs {
namespace {
uint64_t fingerprintOf(std::string_view name) {
    constexpr uint64_t longKey = UINT64_C(1) << 63;
    if (name.size() > 7)
        return longKey | std::hash<std::string_view>{}(name);
    uint64_t bits = 1;
    for (unsigned char c : name)
        bits = bits * 256 + c;
    return bits;
}
bool matches(const Shape &shape, uint64_t fingerprint, std::string_view name) {
    return shape.fingerprint == fingerprint && (name.size() <= 7 || shape.key == name);
}
} // namespace
int Shape::find(std::string_view name) const {
    auto fingerprint = fingerprintOf(name);
    for (auto *s = this; s->parent; s = s->parent)
        if (matches(*s, fingerprint, name))
            return int(s->size - 1);
    return -1;
}
// A computed string key can often be compared without allocating a UTF-8
// string or flattening a rope. All misses retain the ordinary lookup path.
int Shape::findFlatString(const String &name) const {
    if (name.length > maxKeyBytes)
        return -1;
    char bytes[maxKeyBytes];
    if (const auto units = name.flatWide()) {
        const auto key = utf8Into(*units, bytes);
        return key ? find(*key) : -1;
    }
    if (const auto key = name.asciiView())
        return find(*key);
    if (const auto latin = name.latin1View()) {
        if (const auto key = utf8FromLatin1Into(*latin, bytes))
            return find(*key);
    }
    return -1;
}
Shape *Shape::extend(const std::string &name, bool enumerable, bool writable, bool configurable) {
    if (size >= maxFields || name.size() > maxKeyBytes ||
        (!name.empty() && uint8_t(name.front()) == 255))
        return nullptr;
    auto fingerprint = fingerprintOf(name);
    for (auto &child : children)
        if (matches(*child, fingerprint, name) && child->enumerable(size) == enumerable &&
            child->writable(size) == writable && child->configurable(size) == configurable)
            return child.get();
    if (children.size() >= (parent ? 32 : 128) || !budget->remaining)
        return nullptr;
    auto s = std::make_unique<Shape>();
    s->parent = this;
    s->budget = budget;
    s->key = name;
    s->fingerprint = fingerprint;
    s->size = size + 1;
    s->nonEnumerable = nonEnumerable | (uint32_t(!enumerable) << size);
    s->nonWritable = nonWritable | (uint32_t(!writable) << size);
    s->nonConfigurable = nonConfigurable | (uint32_t(!configurable) << size);
    uint32_t index;
    s->indexed = indexed || indexOf(name, index);
    s->simpleJsonKey = std::ranges::all_of(
        name, [](unsigned char c) { return c >= 32 && c < 128 && c != '"' && c != '\\'; });
    children.push_back(std::move(s));
    --budget->remaining;
    return children.back().get();
}
std::vector<std::string> Shape::names(bool enumerableOnly) const {
    size_t count = size - (enumerableOnly ? std::popcount(nonEnumerable) : 0);
    std::vector<std::string> ordered(count);
    for (auto *s = this; s->parent; s = s->parent)
        if (!enumerableOnly || enumerable(s->size - 1))
            ordered[--count] = s->key;
    return ordered;
}
Shape *Shape::withoutMask(uint32_t fields) {
    assert(fields && std::bit_width(fields) <= size);
    const unsigned first = std::countr_zero(fields);
    if (first == size - 1)
        return parent;
    for (auto [mask, next] : removed)
        if (mask == fields)
            return next;
    // The unchanged prefix is already represented by an ancestor.
    // Replay only surviving transitions after the first deleted key.
    std::array<const Shape *, maxFields> suffix;
    auto *next = this;
    while (next->size > first) {
        suffix[next->size - 1] = next;
        next = next->parent;
    }
    for (unsigned i = first + 1; i < size; ++i) {
        if (fields & (uint32_t(1) << i))
            continue;
        next = next->extend(suffix[i]->key, enumerable(i), writable(i), configurable(i));
        if (!next)
            return nullptr;
    }
    if (removed.size() < maxFields)
        removed.emplace_back(fields, next);
    return next;
}

// All fields selected by the interpreter refer to this original shape.
// Establish the replacement shape before changing any object storage.
bool Object::eraseShapedFields(uint32_t fields) {
    auto *layout = shape();
    assert(layout && !(layout->nonConfigurable & fields));
    auto *remaining = layout->withoutMask(fields);
    if (!remaining)
        return false;
    auto &allocations = layout->budget->allocations;
    const unsigned first = std::countr_zero(fields);
    if (!remaining->size)
        elements.clear();
    else if (first == remaining->size)
        elements.resize(allocations, first);
    else if (std::has_single_bit(fields))
        elements.erase(allocations, first);
    else {
        auto values = elements.edit(allocations);
        unsigned out = first;
        for (unsigned i = first + 1; i < layout->size; ++i)
            if (!(fields & (uint32_t(1) << i)))
                values[out++] = values[i];
        elements.resize(allocations, remaining->size);
    }
    setShape(remaining);
    return true;
}
Value *Object::shapedField(const std::string &name, bool writing) {
    auto *layout = shape();
    int offset = layout->find(name);
    return offset < 0 || (writing && !layout->writable(unsigned(offset)))
               ? nullptr : &elements.edit(layout->budget->allocations)[offset];
}
const Value *Object::readShapedField(std::string_view name) const {
    int offset = shape()->find(name);
    return offset < 0 ? nullptr : &elements[offset];
}
void Object::materializeProperties() {
    auto *layout = shape();
    if (!layout)
        return;
    if (layout->size) {
        std::array<const Shape *, Shape::maxFields> fields;
        for (const auto *entry = layout; entry->parent; entry = entry->parent)
            fields[entry->size - 1] = entry;
        PropertyStorage expanded;
        expanded.reserve(layout->size);
        for (unsigned i = 0; i < layout->size; ++i)
            expanded.insert(fields[i]->key).first = Property(elements[i], layout->enumerable(i), layout->writable(i),
                                                            layout->configurable(i));
        // Prepare both ordered structures before changing the object's layout.
        // An existing dictionary can also own a class instance's private fields.
        auto &storage = ensureProperties();
        assert(storage.fields.empty() && storage.order.empty());
        storage.fields.swap(expanded.fields);
        storage.order.swap(expanded.order);
        indexedFields |= layout->indexed;
    }
    if (auto *storage = dictionary())
        ++storage->revision;
    setShape(nullptr);
    elements.clear();
}
void Machine::defineNamed(Object *o, int key, Value value) {
    if (auto *shape = o->shape()) {
        int off = shapedOffset(shape, key);
        if (off >= 0) {
            o->elements.edit(heap.allocationBudget())[off] = value;
            return;
        }
        auto &entry = transitions[((reinterpret_cast<uintptr_t>(shape) >> 4) ^ unsigned(key))];
        if (entry.from != shape || entry.key != key)
            entry = {shape, key, shape->extend(program.strings[key])};
        if (entry.to) {
            o->elements.push_back(heap.allocationBudget(), value);
            o->setShape(entry.to);
            o->indexedFields |= entry.to->indexed;
            return;
        }
    }
    o->define(program.strings[key], value);
}
int Machine::shapedOffset(Shape *shape, int key) {
    auto &entry = shapeCache[((reinterpret_cast<uintptr_t>(shape) >> 4) ^ unsigned(key))];
    if (entry.shape != shape || entry.key != key)
        entry = {shape, key, shape->find(program.strings[key])};
    return entry.offset;
}
} // namespace rockjs
