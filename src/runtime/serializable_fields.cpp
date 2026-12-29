#include "runtime/serializable_fields.hpp"
#include "vm/machine.hpp"
#include <array>
#include <bit>

namespace rockjs {
Value SerializableFields::dataValue(Object *object, const std::string &name) {
    const auto property = machine.ownDescriptor(object, name);
    if (!property)
        return Value{};
    if (property->isAccessor())
        machine.error("TypeError", "only value properties are supported");
    return property->data();
}

std::optional<std::span<const Value>> SerializableFields::denseElements(Object *object) {
    if (!object->indexedFields && object->properties().sparseElements().empty()) {
        return object->elements.view();
    }
    return {};
}

void SerializableFields::visitIndexedProperties(Object *object, const std::function<void(uint32_t, Value)> &visit) {
    for (const auto &name : machine.keys(object, false)) {
        uint32_t index;
        if (indexOf(name, index))
            visit(index, dataValue(object, name));
    }
}

void SerializableFields::visitProperties(Object *object, const std::function<void(size_t)> &begin,
                                   const std::function<void(const std::string &, Value)> &visit) {
    if (const auto *shape = object->shape(); shape && !shape->indexed) {
        std::array<const Shape *, Shape::maxFields> entries;
        for (auto *entry = shape; entry->parent; entry = entry->parent)
            entries[entry->size - 1] = entry;
        begin(shape->size - std::popcount(shape->nonEnumerable));
        for (unsigned i = 0; i < shape->size; ++i)
            if (shape->enumerable(i))
                visit(entries[i]->key, object->elements[i]);
        return;
    }
    const auto names = machine.keys(object);
    begin(names.size());
    for (const auto &name : names)
        visit(name, dataValue(object, name));
}

void SerializableFields::reject(const char *type, const char *message) {
    machine.error(type, message);
}
} // namespace rockjs
